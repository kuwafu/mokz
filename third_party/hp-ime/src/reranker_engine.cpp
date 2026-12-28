#include "../include/reranker_engine.hpp"
#include "reranker_kernels.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace hp_ime {

namespace {

inline size_t align64(size_t off) noexcept {
    return (off + 63) & ~size_t(63);
}

struct CpuFeatures {
    bool avx2_fma = false;
    bool avx512   = false;
};

CpuFeatures detectCpuFeatures() noexcept {
    CpuFeatures f{};
#if defined(__x86_64__) || defined(_M_X64)
    auto cpuid = [](int info[4], int leaf, int subleaf) noexcept {
#if defined(_MSC_VER)
        __cpuidex(info, leaf, subleaf);
#else
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        __cpuid_count(static_cast<unsigned int>(leaf),
                      static_cast<unsigned int>(subleaf),
                      eax, ebx, ecx, edx);
        info[0] = static_cast<int>(eax);
        info[1] = static_cast<int>(ebx);
        info[2] = static_cast<int>(ecx);
        info[3] = static_cast<int>(edx);
#endif
    };

    auto readXcr0 = []() noexcept -> uint64_t {
#if defined(_MSC_VER)
        return _xgetbv(0);
#else
        uint32_t eax = 0, edx = 0;
        __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
        return (static_cast<uint64_t>(edx) << 32) | eax;
#endif
    };

    int info[4] = {0, 0, 0, 0};
    cpuid(info, 0, 0);
    const int max_leaf = info[0];
    if (max_leaf < 7) return f;

    cpuid(info, 1, 0);
    const bool has_fma     = (info[2] & (1 << 12)) != 0;
    const bool has_osxsave = (info[2] & (1 << 27)) != 0;
    const bool has_avx     = (info[2] & (1 << 28)) != 0;
    if (!has_osxsave || !has_avx) return f;

    const uint64_t xcr0    = readXcr0();
    const bool os_avx      = (xcr0 & 0x06ULL) == 0x06ULL;
    const bool os_avx512   = (xcr0 & 0xE6ULL) == 0xE6ULL;

    cpuid(info, 7, 0);
    const bool has_avx2     = (info[1] & (1 << 5)) != 0;
    const bool has_avx512f  = (info[1] & (1 << 16)) != 0;
    const bool has_avx512bw = (info[1] & (1 << 30)) != 0;

    f.avx2_fma = os_avx && has_fma && has_avx2;
    f.avx512   = os_avx512 && f.avx2_fma && has_avx512f && has_avx512bw;
#endif
    return f;
}

} // namespace

void RerankerEngine::resetPointers() noexcept {
    hdr_           = nullptr;
    char_map_      = nullptr;
    q_emb_         = nullptr;
    s_emb_         = nullptr;
    q_ih0_         = nullptr;
    s_ih0_         = nullptr;
    b_ih0_         = nullptr;
    q_hh0_         = nullptr;
    s_hh0_         = nullptr;
    b_hh0_         = nullptr;
    q_ih1_         = nullptr;
    s_ih1_         = nullptr;
    b_ih1_         = nullptr;
    q_hh1_         = nullptr;
    s_hh1_         = nullptr;
    b_hh1_         = nullptr;
    q_proj_        = nullptr;
    s_proj_        = nullptr;
    b_proj_        = nullptr;
    b_char_        = nullptr;
    gru_step_fn_   = nullptr;
    proj_score_fn_ = nullptr;
    backend_name_  = "uninitialized";
}

bool RerankerEngine::init(const std::filesystem::path& model_path) {
    resetPointers();
    mapped_file_.close();
    if (!mapped_file_.open(model_path, false)) {
        return false;
    }
    if (!initFromMemory(mapped_file_.data(), mapped_file_.size())) {
        mapped_file_.close();
        resetPointers();
        return false;
    }
    return true;
}

bool RerankerEngine::init(const char* model_path_utf8) {
    resetPointers();
    mapped_file_.close();
    if (!model_path_utf8 || !*model_path_utf8) return false;
    if (!mapped_file_.openUtf8(model_path_utf8, false)) {
        return false;
    }
    if (!initFromMemory(mapped_file_.data(), mapped_file_.size())) {
        mapped_file_.close();
        resetPointers();
        return false;
    }
    return true;
}

bool RerankerEngine::initFromMemory(const void* data, size_t size) {
    resetPointers();
    if (!data || size < sizeof(RerankerHeader)) return false;

    const char* base = static_cast<const char*>(data);
    RerankerHeader hdr{};
    std::memcpy(&hdr, base, sizeof(hdr));
    if (std::memcmp(hdr.magic, "MYGRULM1", 8) != 0) return false;
    if (hdr.version != kFormatVersion || hdr.num_layers != kExpectedNumLayers) {
        return false;
    }
    if (hdr.vocab_size < kMinVocabSize || hdr.vocab_size > kMaxVocabSize ||
        hdr.embed_dim != kEmbedDim || hdr.hidden_dim != kHiddenDim) {
        return false;
    }
    if (hdr.char_map_count > kMaxCharMapCount) {
        return false;
    }

    // 32-bit size_t 乗算オーバーフロー対策（除算ベース検証）
    if (static_cast<size_t>(hdr.char_map_count) > (std::numeric_limits<size_t>::max)() / sizeof(CharMapEntry)) {
        return false;
    }
    const size_t char_map_bytes = static_cast<size_t>(hdr.char_map_count) * sizeof(CharMapEntry);
    if (static_cast<size_t>(hdr.char_map_offset) > size ||
        char_map_bytes > size - static_cast<size_t>(hdr.char_map_offset)) {
        return false;
    }
    if ((hdr.char_map_offset & (alignof(CharMapEntry) - 1u)) != 0u ||
        (hdr.char_map_count > 0u && hdr.char_map_offset < sizeof(RerankerHeader)) ||
        (hdr.weights_offset & 63u) != 0u ||
        hdr.weights_offset < sizeof(RerankerHeader) ||
        static_cast<size_t>(hdr.weights_offset) > size) {
        return false;
    }

    auto isPtrAligned = [](const void* p, size_t align) noexcept -> bool {
        return (reinterpret_cast<uintptr_t>(p) & (align - 1u)) == 0u;
    };
    auto allFinite = [](const float* p, size_t n) noexcept -> bool {
        for (size_t i = 0; i < n; ++i) {
            if (!std::isfinite(p[i])) return false;
        }
        return true;
    };

    const char* cm_ptr = base + hdr.char_map_offset;
    if (!isPtrAligned(cm_ptr, alignof(CharMapEntry)) ||
        !isPtrAligned(base + hdr.weights_offset, alignof(float))) {
        return false;
    }

    // AUD-09: char_map の token_id 範囲および codepoint 厳密昇順を検証（二分探索前提保証）
    const auto* char_map = reinterpret_cast<const CharMapEntry*>(cm_ptr);
    for (uint32_t i = 0; i < hdr.char_map_count; ++i) {
        if (char_map[i].token_id >= hdr.vocab_size) return false;
        if (i > 0u && char_map[i].codepoint <= char_map[i - 1u].codepoint) return false;
    }

    size_t off = hdr.weights_offset;
    bool bounds_ok = true;
    auto next_block = [&](size_t byte_len, size_t required_align) -> const void* {
        if (!bounds_ok) return nullptr;
        if (off > (std::numeric_limits<size_t>::max)() - 63u) {
            bounds_ok = false;
            return nullptr;
        }
        off = align64(off);
        if (off > size || byte_len > size - off) {
            bounds_ok = false;
            return nullptr;
        }
        const void* ptr = base + off;
        if (!isPtrAligned(ptr, required_align)) {
            bounds_ok = false;
            return nullptr;
        }
        off += byte_len;
        return ptr;
    };

    const size_t V = hdr.vocab_size;
    if (V > (std::numeric_limits<size_t>::max)() / kEmbedDim ||
        V > (std::numeric_limits<size_t>::max)() / sizeof(float)) {
        return false;
    }

    const auto* q_emb  = static_cast<const int8_t*>(next_block(V * kEmbedDim, alignof(int8_t)));
    const auto* s_emb  = static_cast<const float*>(next_block(V * sizeof(float), alignof(float)));

    const auto* q_ih0  = static_cast<const int8_t*>(next_block(kGateDim * kEmbedDim, alignof(int8_t)));
    const auto* s_ih0  = static_cast<const float*>(next_block(kGateDim * sizeof(float), alignof(float)));
    const auto* b_ih0  = static_cast<const float*>(next_block(kGateDim * sizeof(float), alignof(float)));
    const auto* q_hh0  = static_cast<const int8_t*>(next_block(kGateDim * kHiddenDim, alignof(int8_t)));
    const auto* s_hh0  = static_cast<const float*>(next_block(kGateDim * sizeof(float), alignof(float)));
    const auto* b_hh0  = static_cast<const float*>(next_block(kGateDim * sizeof(float), alignof(float)));

    const auto* q_ih1  = static_cast<const int8_t*>(next_block(kGateDim * kHiddenDim, alignof(int8_t)));
    const auto* s_ih1  = static_cast<const float*>(next_block(kGateDim * sizeof(float), alignof(float)));
    const auto* b_ih1  = static_cast<const float*>(next_block(kGateDim * sizeof(float), alignof(float)));
    const auto* q_hh1  = static_cast<const int8_t*>(next_block(kGateDim * kHiddenDim, alignof(int8_t)));
    const auto* s_hh1  = static_cast<const float*>(next_block(kGateDim * sizeof(float), alignof(float)));
    const auto* b_hh1  = static_cast<const float*>(next_block(kGateDim * sizeof(float), alignof(float)));

    const auto* q_proj = static_cast<const int8_t*>(next_block(kEmbedDim * kHiddenDim, alignof(int8_t)));
    const auto* s_proj = static_cast<const float*>(next_block(kEmbedDim * sizeof(float), alignof(float)));
    const auto* b_proj = static_cast<const float*>(next_block(kEmbedDim * sizeof(float), alignof(float)));
    const auto* b_char = static_cast<const float*>(next_block(V * sizeof(float), alignof(float)));

    if (!bounds_ok) {
        resetPointers();
        return false;
    }

    // P-4: 全スケール・バイアスの NaN / ±Inf をロード時に拒否
    if (!allFinite(s_emb, V) ||
        !allFinite(s_ih0, kGateDim) || !allFinite(b_ih0, kGateDim) ||
        !allFinite(s_hh0, kGateDim) || !allFinite(b_hh0, kGateDim) ||
        !allFinite(s_ih1, kGateDim) || !allFinite(b_ih1, kGateDim) ||
        !allFinite(s_hh1, kGateDim) || !allFinite(b_hh1, kGateDim) ||
        !allFinite(s_proj, kEmbedDim) || !allFinite(b_proj, kEmbedDim) ||
        !allFinite(b_char, V)) {
        resetPointers();
        return false;
    }

    hdr_storage_ = hdr;
    hdr_         = &hdr_storage_;
    char_map_    = reinterpret_cast<const CharMapEntry*>(cm_ptr);
    q_emb_       = q_emb;
    s_emb_       = s_emb;
    q_ih0_       = q_ih0;
    s_ih0_       = s_ih0;
    b_ih0_       = b_ih0;
    q_hh0_       = q_hh0;
    s_hh0_       = s_hh0;
    b_hh0_       = b_hh0;
    q_ih1_       = q_ih1;
    s_ih1_       = s_ih1;
    b_ih1_       = b_ih1;
    q_hh1_       = q_hh1;
    s_hh1_       = s_hh1;
    b_hh1_       = b_hh1;
    q_proj_      = q_proj;
    s_proj_      = s_proj;
    b_proj_      = b_proj;
    b_char_      = b_char;

    // Runtime CPU Dispatch (起動時1回のみ判定)
    gru_step_fn_   = detail::gru_step_scalar;
    proj_score_fn_ = detail::proj_score_scalar;
    backend_name_  = "scalar";

#if defined(__x86_64__) || defined(_M_X64)
    const CpuFeatures cpu = detectCpuFeatures();
    if (cpu.avx512) {
        gru_step_fn_   = detail::gru_step_avx512;
        proj_score_fn_ = detail::proj_score_avx2;
        backend_name_  = "avx512";
    } else if (cpu.avx2_fma) {
        gru_step_fn_   = detail::gru_step_avx2;
        proj_score_fn_ = detail::proj_score_avx2;
        backend_name_  = "avx2";
    }
#endif
    return true;
}

uint16_t RerankerEngine::lookupCharId(uint32_t cp) const noexcept {
    const auto* end = char_map_ + hdr_->char_map_count;
    const auto it = std::lower_bound(char_map_, end, cp,
        [](const CharMapEntry& e, uint32_t k) { return e.codepoint < k; });
    if (it != end && it->codepoint == cp && it->token_id < hdr_->vocab_size) {
        return it->token_id;
    }
    return 3; // <UNK>
}

float RerankerEngine::scoreNextToken(const float* p_vec, uint16_t target_id) const noexcept {
    const int8_t* emb_row = q_emb_ + static_cast<size_t>(target_id) * 64;
    const float scale = s_emb_[target_id];
    float dot = 0.0f;
    for (int i = 0; i < 64; ++i) {
        dot += static_cast<float>(emb_row[i]) * p_vec[i];
    }
    return dot * scale + b_char_[target_id];
}

void RerankerEngine::scoreCandidatesTrie(
    RerankerWorkspace& ws,
    const std::vector<std::string>& candidates,
    float* out_scores,
    size_t& out_evaluated_nodes
) const noexcept {
    scoreCandidatesSpan(ws, candidates.data(), candidates.size(), out_scores, out_evaluated_nodes);
}

void RerankerEngine::scoreCandidatesSpan(
    RerankerWorkspace& ws,
    const std::string* candidates,
    size_t candidate_count,
    float* out_scores,
    size_t& out_evaluated_nodes
) const noexcept {
    out_evaluated_nodes = 0;
    if (!candidates || candidate_count == 0 || !isInitialized() || !out_scores) return;

    auto& trie_arena = ws.trie_arena;
    auto& p_cache    = ws.p_cache;

    // Root Node 0: <BOS> (char_id = 1)
    size_t num_nodes = 1;
    std::memset(trie_arena[0].h0, 0, sizeof(trie_arena[0].h0));
    std::memset(trie_arena[0].h1, 0, sizeof(trie_arena[0].h1));
    trie_arena[0].cum_logprob = 0.0f;
    trie_arena[0].parent_idx  = -1;
    trie_arena[0].char_id     = 1; // <BOS>
    trie_arena[0].depth       = 0;

    // Root (<BOS>) の隠れ状態更新と次文字予測ベクトル p_vec キャッシュ
    {
        alignas(64) float x_emb[64];
        const int8_t* erow = q_emb_ + 1 * 64;
        const float escale = s_emb_[1];
        for (int i = 0; i < 64; ++i) x_emb[i] = static_cast<float>(erow[i]) * escale;

        alignas(64) float zero_h[128] = {0.0f};
        gru_step_fn_(q_ih0_, s_ih0_, b_ih0_, q_hh0_, s_hh0_, b_hh0_, x_emb, 64, zero_h, trie_arena[0].h0);
        gru_step_fn_(q_ih1_, s_ih1_, b_ih1_, q_hh1_, s_hh1_, b_hh1_, trie_arena[0].h0, 128, zero_h, trie_arena[0].h1);
        proj_score_fn_(q_proj_, s_proj_, b_proj_, trie_arena[0].h1, p_cache[0]);
        ++out_evaluated_nodes;
    }

    // 各候補文字列を UTF-8 -> Unicode Codepoint -> Char ID 列に変換し、Trie 上を遷移
    for (size_t c_idx = 0; c_idx < candidate_count; ++c_idx) {
        const std::string_view sv = candidates[c_idx];
        int16_t cur_node = 0;

        for (size_t i = 0; i < sv.size();) {
            const unsigned char b0 = static_cast<unsigned char>(sv[i]);
            uint32_t cp = 0;
            size_t step = 1;
            if ((b0 & 0x80) == 0) {
                cp = b0; step = 1;
            } else if ((b0 & 0xE0) == 0xC0 && i + 1 < sv.size()) {
                cp = ((static_cast<uint32_t>(b0) & 0x1F) << 6) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(sv[i + 1])) & 0x3F);
                step = 2;
            } else if ((b0 & 0xF0) == 0xE0 && i + 2 < sv.size()) {
                cp = ((static_cast<uint32_t>(b0) & 0x0F) << 12) |
                     ((static_cast<uint32_t>(static_cast<unsigned char>(sv[i + 1])) & 0x3F) << 6) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(sv[i + 2])) & 0x3F);
                step = 3;
            } else if (i + 3 < sv.size()) {
                cp = ((static_cast<uint32_t>(b0) & 0x07) << 18) |
                     ((static_cast<uint32_t>(static_cast<unsigned char>(sv[i + 1])) & 0x3F) << 12) |
                     ((static_cast<uint32_t>(static_cast<unsigned char>(sv[i + 2])) & 0x3F) << 6) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(sv[i + 3])) & 0x3F);
                step = 4;
            }
            i += step;

            const uint16_t cid = lookupCharId(cp);

            // 既存の共通接頭辞子ノードがあるか検索
            int16_t found_child = -1;
            for (size_t n = 1; n < num_nodes; ++n) {
                if (trie_arena[n].parent_idx == cur_node && trie_arena[n].char_id == cid) {
                    found_child = static_cast<int16_t>(n);
                    break;
                }
            }

            if (found_child >= 0) {
                cur_node = found_child;
                continue;
            }

            if (num_nodes >= kMaxTrieNodes) break;

            // 新規 Trie ノード生成 & GRU 1ステップ推論
            const int16_t new_idx = static_cast<int16_t>(num_nodes++);
            TrieNode& child        = trie_arena[new_idx];
            const TrieNode& parent = trie_arena[cur_node];

            child.parent_idx  = cur_node;
            child.char_id     = cid;
            child.depth       = static_cast<uint8_t>(parent.depth < 254 ? parent.depth + 1 : 254);
            child.cum_logprob = parent.cum_logprob + scoreNextToken(p_cache[cur_node], cid);

            alignas(64) float x_emb[64];
            const int8_t* erow = q_emb_ + static_cast<size_t>(cid) * 64;
            const float escale = s_emb_[cid];
            for (int k = 0; k < 64; ++k) x_emb[k] = static_cast<float>(erow[k]) * escale;

            gru_step_fn_(q_ih0_, s_ih0_, b_ih0_, q_hh0_, s_hh0_, b_hh0_, x_emb, 64, parent.h0, child.h0);
            gru_step_fn_(q_ih1_, s_ih1_, b_ih1_, q_hh1_, s_hh1_, b_hh1_, child.h0, 128, parent.h1, child.h1);
            proj_score_fn_(q_proj_, s_proj_, b_proj_, child.h1, p_cache[new_idx]);

            cur_node = new_idx;
            ++out_evaluated_nodes;
        }

        // <EOS> (char_id = 2) 遷移スコアを加算し、文字長で緩やかに正規化
        const float eos_lp      = scoreNextToken(p_cache[cur_node], 2);
        const float total_lp    = trie_arena[cur_node].cum_logprob + eos_lp;
        const float norm_factor = std::pow(static_cast<float>(trie_arena[cur_node].depth + 1), 0.7f);
        const float raw_score   = total_lp / norm_factor;
        out_scores[c_idx]       = std::isfinite(raw_score) ? raw_score : 0.0f;
    }
}

void RerankerEngine::rerankTopN(
    RerankerWorkspace& ws,
    std::vector<std::string>& candidates,
    const int32_t* stage1_costs,
    float lm_weight
) const noexcept {
    constexpr size_t kMaxRankN = 16;
    const size_t n = std::min(candidates.size(), kMaxRankN);
    if (n <= 1 || !isInitialized()) return;

    // M-2: noexcept 内でヒープ確保・文字列コピーを一切行わず先頭 n 件を直接採点・インプレース並べ替え
    float lm_scores[kMaxRankN] = {0.0f};
    size_t eval_nodes = 0;
    scoreCandidatesSpan(ws, candidates.data(), n, lm_scores, eval_nodes);

    const float safe_weight = std::isfinite(lm_weight) ? lm_weight : 0.0f;
    struct RankedItem {
        float combined_score; // 大きいほど良い
        size_t orig_idx;
    };
    RankedItem items[kMaxRankN];
    for (size_t i = 0; i < n; ++i) {
        const float s1_prior = stage1_costs ? (-0.001f * static_cast<float>(stage1_costs[i]))
                                            : (-0.35f * static_cast<float>(i));
        const float lm_term  = std::isfinite(lm_scores[i]) ? (safe_weight * lm_scores[i]) : 0.0f;
        const float combined = s1_prior + lm_term;
        items[i] = {std::isfinite(combined) ? combined : s1_prior, i};
    }

    // n <= 16 のため単純挿入ソートの方が高速かつ配列境界警告ゼロ
    for (size_t i = 1; i < n; ++i) {
        const RankedItem key = items[i];
        size_t j = i;
        while (j > 0 && key.combined_score > items[j - 1].combined_score) {
            items[j] = items[j - 1];
            --j;
        }
        items[j] = key;
    }

    // インプレース巡回置換（std::string の move は noexcept・ゼロヒープ確保）
    bool placed[kMaxRankN] = {};
    for (size_t i = 0; i < n; ++i) {
        if (placed[i] || items[i].orig_idx == i) {
            placed[i] = true;
            continue;
        }
        std::string saved = std::move(candidates[i]);
        size_t cur = i;
        for (;;) {
            const size_t src = items[cur].orig_idx;
            placed[cur] = true;
            if (src == i) {
                candidates[cur] = std::move(saved);
                break;
            }
            candidates[cur] = std::move(candidates[src]);
            cur = src;
        }
    }
}

} // namespace hp_ime
