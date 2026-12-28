#pragma once

#include "mapped_file.hpp"
#include "reranker_v2_format.hpp"
#include "stage1_features.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if defined(__SSE4_1__) || defined(__AVX2__)
#include <smmintrin.h>
#endif

namespace hp_ime {

// スレッド毎（EngineWorkspace 内）にヒープ確保して再利用する Stage 2 v2 スクラッチパッド。
// 推論時の動的メモリ確保ゼロ・スタック消費最小（-Wstack-usage=8192 完全準拠）。
struct RerankerV2Workspace {
    static constexpr size_t kMaxSeq   = kRerankerV2MaxSeqLen; // 81
    static constexpr size_t kMaxDim   = 32;
    static constexpr size_t kMaxFc1   = 16;
    static constexpr size_t kMaxPad   = 2;

    alignas(64) uint16_t token_ids[kMaxSeq];
    alignas(64) float    emb_buf[kMaxSeq][kMaxDim];
    alignas(64) float    h1_buf[kMaxSeq][kMaxDim];
    alignas(64) float    h2_buf[kMaxSeq][kMaxDim];
    alignas(64) int16_t  q_act[kMaxSeq + 2 * kMaxPad][kMaxDim];
    alignas(64) float    cnn_out[kMaxRankCandidates][kRerankerV2CnnOutDim];
    alignas(64) float    gbdt_feats[kMaxRankCandidates][kGbdtFeatureDim];
};

// Stage 6 識別的リランカー: 双方向 1D-CNN（表面＋左文脈）＋ GBDT / LambdaMART
// 純粋 C++20・外部 ML ライブラリ依存ゼロ・ゼロコピー mmap・完全 const スレッド安全。
class RerankerV2Engine {
public:
    static constexpr size_t   kEmbDim          = 32;
    static constexpr size_t   kC1aOut          = 16;
    static constexpr size_t   kC1bOut          = 16;
    static constexpr size_t   kC1Total         = kC1aOut + kC1bOut; // 32
    static constexpr size_t   kC2Out           = 32;
    static constexpr size_t   kFc1Out          = 16;
    static constexpr size_t   kCnnOutDim       = kRerankerV2CnnOutDim; // 5
    static constexpr uint32_t kMinVocabSize    = 4u;
    static constexpr uint32_t kMaxVocabSize    = 8192u;
    static constexpr uint32_t kMaxTotalNodes   = 1048576u;
    static constexpr float    kQuantMinAbs     = 1e-8f;
    static constexpr float    kQuantScale      = 1024.0f;

    RerankerV2Engine() = default;
    ~RerankerV2Engine() = default;

    RerankerV2Engine(const RerankerV2Engine&) = delete;
    RerankerV2Engine& operator=(const RerankerV2Engine&) = delete;

    bool init(const std::filesystem::path& path) {
        reset();
        if (path.empty()) return false;
        if (!mapped_.open(path, true)) return false;
        if (!initFromMemory(mapped_.data(), mapped_.size())) {
            reset();
            return false;
        }
        return true;
    }

    bool init(const char* path_utf8) {
        reset();
        if (!path_utf8 || !*path_utf8) return false;
        if (!mapped_.openUtf8(path_utf8, true)) return false;
        if (!initFromMemory(mapped_.data(), mapped_.size())) {
            reset();
            return false;
        }
        return true;
    }

    bool initFromMemory(const void* data, size_t size) noexcept {
        resetPointers();
        if (!data || size < sizeof(RerankerV2Header)) return false;

        const char* base = static_cast<const char*>(data);
        RerankerV2Header hdr{};
        std::memcpy(&hdr, base, sizeof(hdr));
        if (std::memcmp(hdr.magic, "MYRNKV2\0", 8) != 0) return false;
        if (hdr.version != kRerankerV2FormatVersion) return false;
        if (hdr.gbdt_feature_dim != kGbdtFeatureDim) return false;
        if (hdr.vocab_size < kMinVocabSize || hdr.vocab_size > kMaxVocabSize) return false;
        if (hdr.emb_dim != kEmbDim || hdr.c1a_out != kC1aOut || hdr.c1b_out != kC1bOut ||
            hdr.c2_out != kC2Out || hdr.fc1_out != kFc1Out || hdr.cnn_out_dim != kCnnOutDim) {
            return false;
        }
        if (hdr.total_nodes > kMaxTotalNodes || !std::isfinite(hdr.gbdt_base_score)) {
            return false;
        }

        auto inBounds = [size](size_t off, size_t len) noexcept -> bool {
            return off <= size && len <= size - off;
        };
        auto safeMulSize = [](size_t a, size_t b, size_t& out) noexcept -> bool {
            if (a != 0u && b > (std::numeric_limits<size_t>::max)() / a) return false;
            out = a * b;
            return true;
        };
        auto isPtrAligned = [](const void* p, size_t align) noexcept -> bool {
            return (reinterpret_cast<uintptr_t>(p) & (align - 1u)) == 0u;
        };
        auto allFinite = [](const float* p, size_t n) noexcept -> bool {
            for (size_t i = 0; i < n; ++i) {
                if (!std::isfinite(p[i])) return false;
            }
            return true;
        };

        // 1. char_map（32-bit size_t 乗算オーバーフロー・アラインメント・厳密昇順検証）
        if ((hdr.char_map_offset & 63u) != 0u) return false;
        if (hdr.char_map_count > 0u && hdr.char_map_offset < sizeof(RerankerV2Header)) return false;
        size_t char_map_bytes = 0;
        if (!safeMulSize(static_cast<size_t>(hdr.char_map_count), sizeof(RerankerV2CharEntry), char_map_bytes) ||
            !inBounds(hdr.char_map_offset, char_map_bytes)) {
            return false;
        }
        const char* cm_ptr = base + hdr.char_map_offset;
        if (!isPtrAligned(cm_ptr, alignof(RerankerV2CharEntry))) return false;
        const auto* char_map = reinterpret_cast<const RerankerV2CharEntry*>(cm_ptr);
        for (uint32_t i = 0; i < hdr.char_map_count; ++i) {
            if (char_map[i].char_id >= hdr.vocab_size) return false;
            if (i > 0u && char_map[i].codepoint <= char_map[i - 1u].codepoint) return false;
        }

        // 2. cnn_blob
        if ((hdr.cnn_blob_offset & 63u) != 0u ||
            hdr.cnn_blob_offset < sizeof(RerankerV2Header) ||
            hdr.cnn_blob_offset > size) {
            return false;
        }
        size_t off = hdr.cnn_blob_offset;
        auto take = [&](size_t bytes, size_t required_align) noexcept -> const char* {
            if (off > (std::numeric_limits<size_t>::max)() - 63u) return nullptr;
            off = align64RnkV2(off);
            if (!inBounds(off, bytes)) return nullptr;
            const char* p = base + off;
            if (!isPtrAligned(p, required_align)) return nullptr;
            off += bytes;
            return p;
        };

        const size_t V = hdr.vocab_size;
        const auto* emb_q = reinterpret_cast<const int8_t*>(take(V * kEmbDim * sizeof(int8_t), alignof(int8_t)));
        const auto* emb_s = reinterpret_cast<const float*>(take(V * sizeof(float), alignof(float)));

        const auto* c1a_q = reinterpret_cast<const int8_t*>(take(kC1aOut * 3 * kEmbDim * sizeof(int8_t), alignof(int8_t)));
        const auto* c1a_s = reinterpret_cast<const float*>(take(kC1aOut * sizeof(float), alignof(float)));
        const auto* c1a_b = reinterpret_cast<const float*>(take(kC1aOut * sizeof(float), alignof(float)));

        const auto* c1b_q = reinterpret_cast<const int8_t*>(take(kC1bOut * 5 * kEmbDim * sizeof(int8_t), alignof(int8_t)));
        const auto* c1b_s = reinterpret_cast<const float*>(take(kC1bOut * sizeof(float), alignof(float)));
        const auto* c1b_b = reinterpret_cast<const float*>(take(kC1bOut * sizeof(float), alignof(float)));

        const auto* c2_q  = reinterpret_cast<const int8_t*>(take(kC2Out * 3 * kC1Total * sizeof(int8_t), alignof(int8_t)));
        const auto* c2_s  = reinterpret_cast<const float*>(take(kC2Out * sizeof(float), alignof(float)));
        const auto* c2_b  = reinterpret_cast<const float*>(take(kC2Out * sizeof(float), alignof(float)));

        const auto* fc1_q = reinterpret_cast<const int8_t*>(take(kFc1Out * (2 * kC2Out) * sizeof(int8_t), alignof(int8_t)));
        const auto* fc1_s = reinterpret_cast<const float*>(take(kFc1Out * sizeof(float), alignof(float)));
        const auto* fc1_b = reinterpret_cast<const float*>(take(kFc1Out * sizeof(float), alignof(float)));

        const auto* fc2_w = reinterpret_cast<const float*>(take(kCnnOutDim * kFc1Out * sizeof(float), alignof(float)));
        const auto* fc2_b = reinterpret_cast<const float*>(take(kCnnOutDim * sizeof(float), alignof(float)));

        if (!emb_q || !emb_s || !c1a_q || !c1a_s || !c1a_b ||
            !c1b_q || !c1b_s || !c1b_b || !c2_q || !c2_s || !c2_b ||
            !fc1_q || !fc1_s || !fc1_b || !fc2_w || !fc2_b) {
            return false;
        }

        // P-4: 全 CNN 重み・スケール・バイアスの NaN / ±Inf をロード時に拒否
        if (!allFinite(emb_s, V) ||
            !allFinite(c1a_s, kC1aOut) || !allFinite(c1a_b, kC1aOut) ||
            !allFinite(c1b_s, kC1bOut) || !allFinite(c1b_b, kC1bOut) ||
            !allFinite(c2_s, kC2Out) || !allFinite(c2_b, kC2Out) ||
            !allFinite(fc1_s, kFc1Out) || !allFinite(fc1_b, kFc1Out) ||
            !allFinite(fc2_w, kCnnOutDim * kFc1Out) || !allFinite(fc2_b, kCnnOutDim)) {
            return false;
        }

        // 3. gbdt_trees & gbdt_nodes（32-bit size_t 乗算オーバーフロー・アラインメント検証）
        if ((hdr.gbdt_trees_offset & 63u) != 0u || (hdr.gbdt_nodes_offset & 63u) != 0u) return false;
        if ((hdr.num_trees > 0u && hdr.gbdt_trees_offset < sizeof(RerankerV2Header)) ||
            (hdr.total_nodes > 0u && hdr.gbdt_nodes_offset < sizeof(RerankerV2Header))) {
            return false;
        }
        size_t trees_bytes = 0;
        size_t nodes_bytes = 0;
        if (!safeMulSize(static_cast<size_t>(hdr.num_trees), sizeof(GbdtTreeMeta), trees_bytes) ||
            !safeMulSize(static_cast<size_t>(hdr.total_nodes), sizeof(GbdtNode), nodes_bytes) ||
            !inBounds(hdr.gbdt_trees_offset, trees_bytes) ||
            !inBounds(hdr.gbdt_nodes_offset, nodes_bytes)) {
            return false;
        }

        const char* trees_raw = base + hdr.gbdt_trees_offset;
        const char* nodes_raw = base + hdr.gbdt_nodes_offset;
        if (!isPtrAligned(trees_raw, alignof(GbdtTreeMeta)) ||
            !isPtrAligned(nodes_raw, alignof(GbdtNode))) {
            return false;
        }
        const auto* trees = reinterpret_cast<const GbdtTreeMeta*>(trees_raw);
        const auto* nodes = reinterpret_cast<const GbdtNode*>(nodes_raw);

        // 全ツリー・全ノードの静的境界・有限値検証（範囲外アクセス・無限ループ・NaN/Inf 汚染を構造的に排除）
        const uint32_t ntrees = hdr.num_trees;
        const uint32_t tnodes = hdr.total_nodes;
        for (uint32_t t = 0; t < ntrees; ++t) {
            const uint32_t noff = trees[t].node_offset;
            const uint32_t ncnt = trees[t].node_count;
            if (ncnt == 0 || noff > tnodes || ncnt > tnodes - noff) return false;
            for (uint32_t ni = 0; ni < ncnt; ++ni) {
                const GbdtNode& nd = nodes[noff + ni];
                if (!std::isfinite(nd.value) || nd.is_leaf > 1u) return false;
                if (nd.is_leaf == 0) {
                    if (nd.feature_idx >= kGbdtFeatureDim) return false;
                    if (nd.left_child <= static_cast<int32_t>(ni) || nd.left_child >= static_cast<int32_t>(ncnt)) return false;
                    if (nd.right_child <= static_cast<int32_t>(ni) || nd.right_child >= static_cast<int32_t>(ncnt)) return false;
                }
            }
        }

        hdr_storage_ = hdr;
        hdr_         = &hdr_storage_;
        byte_size_   = size;
        char_map_    = char_map;
        emb_q_       = emb_q;
        emb_s_       = emb_s;
        c1a_q_       = c1a_q;
        c1a_s_       = c1a_s;
        c1a_b_       = c1a_b;
        c1b_q_       = c1b_q;
        c1b_s_       = c1b_s;
        c1b_b_       = c1b_b;
        c2_q_        = c2_q;
        c2_s_        = c2_s;
        c2_b_        = c2_b;
        fc1_q_       = fc1_q;
        fc1_s_       = fc1_s;
        fc1_b_       = fc1_b;
        fc2_w_       = fc2_w;
        fc2_b_       = fc2_b;
        trees_       = trees;
        nodes_       = nodes;
        return true;
    }

    void reset() noexcept {
        resetPointers();
        mapped_.close();
    }

    bool isInitialized() const noexcept { return hdr_ != nullptr; }
    size_t byteSize() const noexcept { return byte_size_; }
    uint32_t numTrees() const noexcept { return hdr_ ? hdr_->num_trees : 0u; }
    uint32_t vocabSize() const noexcept { return hdr_ ? hdr_->vocab_size : 0u; }

    // 単一候補に対する双方向 1D-CNN 順伝播（Python 学習モデルとの数値一致テストにも使用可能）
    void runCnnSingle(
        RerankerV2Workspace& ws,
        const LeftContextView* left_ctx,
        std::string_view candidate,
        float out_5[kCnnOutDim]
    ) const noexcept {
        if (!hdr_) {
            for (size_t i = 0; i < kCnnOutDim; ++i) out_5[i] = 0.0f;
            return;
        }

        // 1. トークン列構築: [left_ctx(<=16)] <SEP> [cand(<=64)]
        size_t seq_len = 0;
        if (left_ctx != nullptr && left_ctx->trailing_len > 0) {
            const size_t lc_n = std::min<size_t>(left_ctx->trailing_len, kMaxLeftContextChars);
            for (size_t i = 0; i < lc_n; ++i) {
                ws.token_ids[seq_len++] = lookupCharId(left_ctx->trailing_cps[i]);
            }
        }
        ws.token_ids[seq_len++] = kRnkV2TokSep;
        const size_t cand_start = seq_len;
        for (size_t pos = 0; pos < candidate.size() && (seq_len - cand_start) < kRerankerV2MaxCandChars;) {
            const uint32_t cp = decodeUtf8Cp(candidate.data(), candidate.size(), pos);
            if (cp == 0) continue;
            ws.token_ids[seq_len++] = lookupCharId(cp);
        }
        const size_t cand_end = seq_len;
        const uint32_t vocab  = hdr_->vocab_size;

        // 2. INT8 Embedding 展開
        for (size_t t = 0; t < seq_len; ++t) {
            const uint16_t tid = ws.token_ids[t] < vocab ? ws.token_ids[t] : kRnkV2TokUnk;
            const int8_t* row_q = emb_q_ + static_cast<size_t>(tid) * kEmbDim;
            const float sc = emb_s_[tid];
            float* dst = ws.emb_buf[t];
            for (size_t d = 0; d < kEmbDim; ++d) {
                dst[d] = static_cast<float>(row_q[d]) * sc;
            }
        }

        // 3. Block 1: Multi-scale Bidirectional Conv1d (k=3 -> 16ch, k=5 -> 16ch) -> h1[T][32]
        const float act_sc1 = quantizeInputPadded(ws.emb_buf, seq_len, 2, ws.q_act);
        conv1dBlock(ws.q_act + 1, seq_len, 3, kC1aOut, c1a_q_, c1a_s_, c1a_b_, act_sc1, ws.h1_buf, 0, false);
        conv1dBlock(ws.q_act + 0, seq_len, 5, kC1bOut, c1b_q_, c1b_s_, c1b_b_, act_sc1, ws.h1_buf, kC1aOut, false);

        // 4. Block 2: Context Conv1d (k=3, 32 -> 32) + Residual -> h2[T][32]
        const float act_sc2 = quantizeInputPadded(ws.h1_buf, seq_len, 1, ws.q_act);
        conv1dBlock(ws.q_act + 0, seq_len, 3, kC2Out, c2_q_, c2_s_, c2_b_, act_sc2, ws.h2_buf, 0, true, ws.h1_buf);

        // 5. Candidate-span Masked Global Avg + Max Pooling -> pooled[64]
        float pooled[2 * kC2Out];
        const size_t p_start = (cand_end > cand_start) ? cand_start : (cand_start > 0 ? cand_start - 1 : 0);
        const size_t p_end   = (cand_end > cand_start) ? cand_end   : (p_start + 1);
        const float inv_len  = 1.0f / static_cast<float>(p_end - p_start);

        for (size_t c = 0; c < kC2Out; ++c) {
            float sum = 0.0f;
            float mx  = ws.h2_buf[p_start][c];
            for (size_t t = p_start; t < p_end; ++t) {
                const float v = ws.h2_buf[t][c];
                sum += v;
                if (v > mx) mx = v;
            }
            pooled[c]          = sum * inv_len;
            pooled[kC2Out + c] = mx;
        }

        // 6. Head MLP: fc1 (64 -> 16, INT8 + ReLU) -> fc2 (16 -> 5, FP32)
        float fc1_act[kFc1Out];
        for (size_t o = 0; o < kFc1Out; ++o) {
            const int8_t* wrow = fc1_q_ + o * (2 * kC2Out);
            float acc = 0.0f;
            for (size_t i = 0; i < 2 * kC2Out; ++i) {
                acc += pooled[i] * static_cast<float>(wrow[i]);
            }
            const float v = acc * fc1_s_[o] + fc1_b_[o];
            fc1_act[o] = v > 0.0f ? v : 0.0f;
        }
        for (size_t o = 0; o < kCnnOutDim; ++o) {
            const float* wrow = fc2_w_ + o * kFc1Out;
            float acc = fc2_b_[o];
            for (size_t i = 0; i < kFc1Out; ++i) {
                acc += fc1_act[i] * wrow[i];
            }
            out_5[o] = acc;
        }
    }

    // Top-N 候補（最大 16 件）を双方向 1D-CNN ＋ Stage 1 白箱特徴量 ＋ 左文脈 ＋ GBDT で一括採点。
    // out_scores[i] は大きいほど上位（降順ソートで 1 位を選ぶ）。
    void scoreCandidates(
        RerankerV2Workspace& ws,
        const std::vector<std::string>& candidates,
        const Stage1CandidateFeatures* s1_feats,
        size_t s1_feat_count,
        const LeftContextView* left_ctx,
        float* out_scores
    ) const noexcept {
        const size_t n = std::min(candidates.size(), std::min(s1_feat_count, kMaxRankCandidates));
        if (!hdr_ || n == 0 || !s1_feats || !out_scores) return;

        // 1. 全候補の双方向 1D-CNN 順伝播
        float max_l  = -1e9f;
        float sum_l  = 0.0f;
        float best_c = s1_feats[0].v[S1F_STAGE1_TOTAL_COST];
        float min_sg = s1_feats[0].v[S1F_NUM_SEGMENTS];
        float max_lp = s1_feats[0].v[S1F_LM_LOGPROB_MEAN];

        for (size_t i = 0; i < n; ++i) {
            runCnnSingle(ws, left_ctx, candidates[i], ws.cnn_out[i]);
            const float lg = ws.cnn_out[i][0];
            if (lg > max_l) max_l = lg;
            sum_l += lg;

            const float c  = s1_feats[i].v[S1F_STAGE1_TOTAL_COST];
            const float sg = s1_feats[i].v[S1F_NUM_SEGMENTS];
            const float lp = s1_feats[i].v[S1F_LM_LOGPROB_MEAN];
            if (c < best_c) best_c = c;
            if (sg < min_sg) min_sg = sg;
            if (lp > max_lp) max_lp = lp;
        }

        const float mean_l = sum_l / static_cast<float>(n);
        float var_l = 0.0f;
        float exp_l[kMaxRankCandidates];
        float sum_exp = 0.0f;
        for (size_t i = 0; i < n; ++i) {
            const float d = ws.cnn_out[i][0] - mean_l;
            var_l += d * d;
            float clipped = ws.cnn_out[i][0] - max_l;
            if (clipped < -20.0f) clipped = -20.0f;
            if (clipped > 0.0f) clipped = 0.0f;
            exp_l[i] = std::exp(clipped);
            sum_exp += exp_l[i];
        }
        const float std_l = std::sqrt(var_l / static_cast<float>(n));
        const float inv_exp = 1.0f / (sum_exp + 1e-8f);

        static constexpr float kZeroLc[kLeftContextFeatureDim] = {};
        const float* lc = (left_ctx != nullptr) ? left_ctx->features : kZeroLc;

        // 2. 69 次元 GBDT 特徴量ベクトル組み立て（Python build_gbdt_features と完全同一）
        for (size_t i = 0; i < n; ++i) {
            float* x = ws.gbdt_feats[i];
            const float* s1 = s1_feats[i].v;
            std::memcpy(x + GF_STAGE1_BASE, s1, kStage1FeatureDim * sizeof(float));
            std::memcpy(x + GF_LEFT_CTX_BASE, lc, kLeftContextFeatureDim * sizeof(float));

            const float lg = ws.cnn_out[i][0];
            x[GF_CNN_LOGIT]           = lg;
            x[GF_CNN_LOGIT_DIFF_BEST] = lg - max_l;
            x[GF_CNN_LOGIT_ZSCORE]    = (lg - mean_l) / (std_l + 1e-3f);
            x[GF_CNN_PROB]            = exp_l[i] * inv_exp;
            x[GF_CNN_EMB0]            = ws.cnn_out[i][1];
            x[GF_CNN_EMB1]            = ws.cnn_out[i][2];
            x[GF_CNN_EMB2]            = ws.cnn_out[i][3];
            x[GF_CNN_EMB3]            = ws.cnn_out[i][4];

            const float has_en = (s1[S1F_EN_NODE_COUNT] > 0.5f) ? 1.0f : 0.0f;
            x[GF_COST_RATIO_TO_BEST]  = (s1[S1F_STAGE1_TOTAL_COST] - best_c) / (std::fabs(best_c) + 1000.0f);
            x[GF_SEG_DIFF_FROM_MIN]   = s1[S1F_NUM_SEGMENTS] - min_sg;
            x[GF_LM_LP_DIFF_FROM_MAX] = s1[S1F_LM_LOGPROB_MEAN] - max_lp;
            x[GF_EN_X_LC_ASCII]       = has_en * lc[LCF_ASCII_RATIO_32];
            x[GF_EN_X_LC_EN_DICT]     = has_en * lc[LCF_HAS_EN_DICT_WORD];
            x[GF_EN_X_LC_KANJI]       = has_en * lc[LCF_KANJI_RATIO_32];
            x[GF_KANJI_X_LC_KANJI]    = s1[S1F_KANJI_RATIO] * lc[LCF_KANJI_RATIO_32];
        }

        // 3. Flat GBDT アンサンブル推論
        const uint32_t ntrees = hdr_->num_trees;
        const float base_sc   = hdr_->gbdt_base_score;
        for (size_t i = 0; i < n; ++i) {
            const float* x = ws.gbdt_feats[i];
            float score = base_sc;
            for (uint32_t t = 0; t < ntrees; ++t) {
                const GbdtNode* tnodes = nodes_ + trees_[t].node_offset;
                int32_t ni = 0;
                while (tnodes[ni].is_leaf == 0) {
                    const GbdtNode& nd = tnodes[ni];
                    ni = (x[nd.feature_idx] <= nd.value) ? nd.left_child : nd.right_child;
                }
                score += tnodes[ni].value;
            }
            out_scores[i] = std::isfinite(score) ? score : 0.0f;
        }
    }

private:
    uint16_t lookupCharId(uint32_t cp) const noexcept {
        const uint32_t cnt = hdr_->char_map_count;
        uint32_t lo = 0;
        uint32_t hi = cnt;
        while (lo < hi) {
            const uint32_t mid = lo + ((hi - lo) >> 1);
            const uint32_t mcp = char_map_[mid].codepoint;
            if (mcp < cp) {
                lo = mid + 1;
            } else if (mcp > cp) {
                hi = mid;
            } else {
                return char_map_[mid].char_id;
            }
        }
        return kRnkV2TokUnk;
    }

    // 10-bit 精度 (1024.0f) で活性化を量子化し、前後 pad 行を 0 パディングする
    static float quantizeInputPadded(
        const float src[][kEmbDim],
        size_t seq_len,
        size_t pad,
        int16_t dst[][kEmbDim]
    ) noexcept {
        float max_abs = 0.0f;
        for (size_t t = 0; t < seq_len; ++t) {
            for (size_t d = 0; d < kEmbDim; ++d) {
                const float v = std::isfinite(src[t][d]) ? src[t][d] : 0.0f;
                const float a = std::fabs(v);
                if (a > max_abs) max_abs = a;
            }
        }
        std::memset(dst, 0, pad * kEmbDim * sizeof(int16_t));
        std::memset(dst + pad + seq_len, 0, pad * kEmbDim * sizeof(int16_t));
        if (max_abs < kQuantMinAbs || !std::isfinite(max_abs)) {
            std::memset(dst + pad, 0, seq_len * kEmbDim * sizeof(int16_t));
            return 1.0f;
        }
        const float inv_sc = kQuantScale / max_abs;
        for (size_t t = 0; t < seq_len; ++t) {
            int16_t* row = dst[pad + t];
            for (size_t d = 0; d < kEmbDim; ++d) {
                const float v = std::isfinite(src[t][d]) ? src[t][d] : 0.0f;
                const float q = std::clamp(v * inv_sc, -kQuantScale, kQuantScale);
                row[d] = static_cast<int16_t>(q >= 0.0f ? (q + 0.5f) : (q - 0.5f));
            }
        }
        return max_abs / kQuantScale;
    }

    // 4 出力チャネルタイリング SSE4.1 _mm_madd_epi16（非 SSE4.1 環境はスカラフォールバック）
    static void conv1dBlock(
        const int16_t (*q_in)[kEmbDim],
        size_t seq_len,
        size_t kernel_size,
        size_t out_c,
        const int8_t* w_q,
        const float* w_s,
        const float* b,
        float act_scale,
        float (*dst)[kEmbDim],
        size_t dst_c_offset,
        bool add_residual,
        const float (*res_src)[kEmbDim] = nullptr
    ) noexcept {
        const size_t k_dim = kernel_size * kEmbDim; // 96 (k=3) or 160 (k=5), always multiple of 8
        for (size_t t = 0; t < seq_len; ++t) {
            const int16_t* x_ptr = &q_in[t][0];
            float* out_row = &dst[t][dst_c_offset];
            const float* res_row = (add_residual && res_src) ? &res_src[t][dst_c_offset] : nullptr;

            size_t oc = 0;
#if defined(__SSE4_1__) || defined(__AVX2__)
            for (; oc + 4 <= out_c; oc += 4) {
                const int8_t* w0 = w_q + (oc + 0) * k_dim;
                const int8_t* w1 = w_q + (oc + 1) * k_dim;
                const int8_t* w2 = w_q + (oc + 2) * k_dim;
                const int8_t* w3 = w_q + (oc + 3) * k_dim;

                __m128i a0 = _mm_setzero_si128();
                __m128i a1 = _mm_setzero_si128();
                __m128i a2 = _mm_setzero_si128();
                __m128i a3 = _mm_setzero_si128();

                for (size_t k = 0; k < k_dim; k += 8) {
                    const __m128i xv  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(x_ptr + k));
                    const __m128i w0v = _mm_cvtepi8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(w0 + k)));
                    const __m128i w1v = _mm_cvtepi8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(w1 + k)));
                    const __m128i w2v = _mm_cvtepi8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(w2 + k)));
                    const __m128i w3v = _mm_cvtepi8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(w3 + k)));
                    a0 = _mm_add_epi32(a0, _mm_madd_epi16(xv, w0v));
                    a1 = _mm_add_epi32(a1, _mm_madd_epi16(xv, w1v));
                    a2 = _mm_add_epi32(a2, _mm_madd_epi16(xv, w2v));
                    a3 = _mm_add_epi32(a3, _mm_madd_epi16(xv, w3v));
                }

                // Horizontal sum of 4 int32 lanes per accumulator
                const __m128i h01 = _mm_hadd_epi32(a0, a1);
                const __m128i h23 = _mm_hadd_epi32(a2, a3);
                const __m128i sum4 = _mm_hadd_epi32(h01, h23);
                alignas(16) int32_t lanes[4];
                _mm_store_si128(reinterpret_cast<__m128i*>(lanes), sum4);

                for (size_t u = 0; u < 4; ++u) {
                    float v = static_cast<float>(lanes[u]) * (act_scale * w_s[oc + u]) + b[oc + u];
                    if (res_row) v += res_row[oc + u];
                    out_row[oc + u] = v > 0.0f ? v : 0.0f;
                }
            }
#endif
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ == 11
// GCC 11 false positive: out_c <= 32 and dst_c_offset + out_c <= kEmbDim (32) at all call sites.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waggressive-loop-optimizations"
#endif
            for (; oc < out_c; ++oc) {
                const int8_t* wrow = w_q + oc * k_dim;
                int32_t acc = 0;
                for (size_t k = 0; k < k_dim; ++k) {
                    acc += static_cast<int32_t>(x_ptr[k]) * static_cast<int32_t>(wrow[k]);
                }
                float v = static_cast<float>(acc) * (act_scale * w_s[oc]) + b[oc];
                if (res_row) v += res_row[oc];
                out_row[oc] = v > 0.0f ? v : 0.0f;
            }
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ == 11
#pragma GCC diagnostic pop
#endif
        }
    }

    void resetPointers() noexcept {
        hdr_       = nullptr;
        byte_size_ = 0;
        char_map_  = nullptr;
        emb_q_     = nullptr;
        emb_s_     = nullptr;
        c1a_q_     = nullptr;
        c1a_s_     = nullptr;
        c1a_b_     = nullptr;
        c1b_q_     = nullptr;
        c1b_s_     = nullptr;
        c1b_b_     = nullptr;
        c2_q_      = nullptr;
        c2_s_      = nullptr;
        c2_b_      = nullptr;
        fc1_q_     = nullptr;
        fc1_s_     = nullptr;
        fc1_b_     = nullptr;
        fc2_w_     = nullptr;
        fc2_b_     = nullptr;
        trees_     = nullptr;
        nodes_     = nullptr;
    }

    MappedFile mapped_;

    RerankerV2Header           hdr_storage_{};
    const RerankerV2Header*    hdr_       = nullptr;
    size_t                     byte_size_ = 0;
    const RerankerV2CharEntry* char_map_  = nullptr;

    const int8_t* emb_q_ = nullptr;
    const float*  emb_s_ = nullptr;
    const int8_t* c1a_q_ = nullptr;
    const float*  c1a_s_ = nullptr;
    const float*  c1a_b_ = nullptr;
    const int8_t* c1b_q_ = nullptr;
    const float*  c1b_s_ = nullptr;
    const float*  c1b_b_ = nullptr;
    const int8_t* c2_q_  = nullptr;
    const float*  c2_s_  = nullptr;
    const float*  c2_b_  = nullptr;
    const int8_t* fc1_q_ = nullptr;
    const float*  fc1_s_ = nullptr;
    const float*  fc1_b_ = nullptr;
    const float*  fc2_w_ = nullptr;
    const float*  fc2_b_ = nullptr;

    const GbdtTreeMeta* trees_ = nullptr;
    const GbdtNode*     nodes_ = nullptr;
};

} // namespace hp_ime
