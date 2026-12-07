#pragma once

#include "stage1_features.hpp"
#include <cstddef>
#include <cstdint>

namespace hp_ime {

static constexpr uint32_t kRerankerV2FormatVersion = 1;
static constexpr size_t   kRerankerV2MaxSeqLen     = 81; // left_ctx(<=16) + <SEP>(1) + cand(<=64)
static constexpr size_t   kRerankerV2MaxCandChars  = 64;
static constexpr size_t   kRerankerV2CnnOutDim     = 5;  // [0]=cnn_logit, [1..4]=cnn_embed[0..3]

// Special token IDs in char_map
static constexpr uint16_t kRnkV2TokPad = 0;
static constexpr uint16_t kRnkV2TokUnk = 1;
static constexpr uint16_t kRnkV2TokSep = 2;

// GBDT 入力特徴量レイアウト（全 69 次元：Stage1 46 + LeftCtx 8 + CNN 8 + 交互作用/相対 7）
enum GbdtFeatIdx : uint32_t {
    // 0..45: Stage1CandidateFeatures (kStage1FeatureDim == 46)
    GF_STAGE1_BASE = 0,

    // 46..53: LeftContextView.features (kLeftContextFeatureDim == 8)
    GF_LEFT_CTX_BASE = kStage1FeatureDim,

    // 54..61: Bidirectional 1D-CNN outputs & group-relative CNN stats (8)
    GF_CNN_LOGIT = static_cast<uint32_t>(kStage1FeatureDim) + static_cast<uint32_t>(kLeftContextFeatureDim),
    GF_CNN_LOGIT_DIFF_BEST,
    GF_CNN_LOGIT_ZSCORE,
    GF_CNN_PROB,
    GF_CNN_EMB0,
    GF_CNN_EMB1,
    GF_CNN_EMB2,
    GF_CNN_EMB3,

    // 62..68: Group-relative & LeftContext×Candidate interaction features (7)
    GF_COST_RATIO_TO_BEST,
    GF_SEG_DIFF_FROM_MIN,
    GF_LM_LP_DIFF_FROM_MAX,
    GF_EN_X_LC_ASCII,
    GF_EN_X_LC_EN_DICT,
    GF_EN_X_LC_KANJI,
    GF_KANJI_X_LC_KANJI,

    kGbdtFeatureDim
};
static_assert(kGbdtFeatureDim == 69, "GBDT feature dimension must match trainer");

struct alignas(8) RerankerV2CharEntry {
    uint32_t codepoint;
    uint16_t char_id;
    uint16_t pad;
};
static_assert(sizeof(RerankerV2CharEntry) == 8, "RerankerV2CharEntry must be 8 bytes");

struct alignas(16) GbdtNode {
    float    value;       // internal: split threshold (go left if x[feat] <= value); leaf: leaf score
    int32_t  left_child;  // -1 if leaf; else index within this tree's node slice
    int32_t  right_child; // -1 if leaf; else index within this tree's node slice
    uint16_t feature_idx; // 0 .. kGbdtFeatureDim - 1
    uint16_t is_leaf;     // 0 = internal, 1 = leaf
};
static_assert(sizeof(GbdtNode) == 16, "GbdtNode must be 16 bytes");

struct alignas(8) GbdtTreeMeta {
    uint32_t node_offset; // offset into flat GbdtNode array
    uint32_t node_count;  // number of nodes in this tree
};
static_assert(sizeof(GbdtTreeMeta) == 8, "GbdtTreeMeta must be 8 bytes");

// 64 バイト固定長ヘッダ（全セクション 64 バイトアライメント）
// セクション配置順:
//   [0] Header (64B)
//   [1] char_map: RerankerV2CharEntry[char_map_count] (sorted by codepoint)
//   [2] cnn_blob:
//         emb_q[vocab_size * emb_dim] (int8, 64B aligned)
//         emb_s[vocab_size]           (float, 64B aligned)
//         conv1a_q[c1a_out * 3 * emb_dim] (int8, 64B aligned) + conv1a_s[c1a_out] + conv1a_b[c1a_out]
//         conv1b_q[c1b_out * 5 * emb_dim] (int8, 64B aligned) + conv1b_s[c1b_out] + conv1b_b[c1b_out]
//         conv2_q[c2_out * 3 * c1_total]  (int8, 64B aligned) + conv2_s[c2_out]   + conv2_b[c2_out]
//         fc1_q[fc1_out * (2 * c2_out)]   (int8, 64B aligned) + fc1_s[fc1_out]    + fc1_b[fc1_out]
//         fc2_w[cnn_out_dim * fc1_out]    (float, 64B aligned) + fc2_b[cnn_out_dim]
//   [3] gbdt_trees: GbdtTreeMeta[num_trees] (64B aligned)
//   [4] gbdt_nodes: GbdtNode[total_nodes]   (64B aligned)
struct alignas(64) RerankerV2Header {
    char     magic[8];          // "MYRNKV2\0" (0..7)
    uint32_t version;           // 1           (8..11)
    uint32_t flags;             // bit0=cnn, bit1=gbdt (12..15)

    uint16_t vocab_size;        // embedding rows (<= 8192) (16..17)
    uint16_t char_map_count;    // sorted codepoint entries (18..19)
    uint16_t emb_dim;           // 32 (multiple of 8)       (20..21)
    uint16_t c1a_out;           // 16 (kernel=3)            (22..23)
    uint16_t c1b_out;           // 16 (kernel=5)            (24..25)
    uint16_t c2_out;            // 32 (kernel=3, residual)  (26..27)
    uint16_t fc1_out;           // 16                       (28..29)
    uint16_t cnn_out_dim;       // 5                        (30..31)

    uint16_t num_trees;         // GBDT tree count          (32..33)
    uint16_t gbdt_feature_dim;  // must equal 69            (34..35)
    uint32_t total_nodes;       // total flat GbdtNode cnt  (36..39)
    float    gbdt_base_score;   // initial prediction bias  (40..43)
    uint32_t reserved;          // 0                        (44..47)

    uint32_t char_map_offset;   // 64B aligned              (48..51)
    uint32_t cnn_blob_offset;   // 64B aligned              (52..55)
    uint32_t gbdt_trees_offset; // 64B aligned              (56..59)
    uint32_t gbdt_nodes_offset; // 64B aligned              (60..63)
};
static_assert(sizeof(RerankerV2Header) == 64, "RerankerV2Header must be exactly 64 bytes");

inline constexpr size_t align64RnkV2(size_t n) noexcept {
    return (n + 63u) & ~static_cast<size_t>(63u);
}

} // namespace hp_ime
