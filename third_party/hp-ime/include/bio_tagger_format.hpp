#pragma once
#include "dict_format.hpp"
#include <cstddef>
#include <cstdint>

namespace hp_ime {

// OOV 限定・文字レベル 1D-CNN BIO Tagger バイナリヘッダ（64 バイト固定・64B アライメント）
// クラス定義: 0 = B-EN, 1 = I-EN, 2 = B-JA, 3 = I-JA
struct alignas(64) BioTaggerHeader {
    char     magic[8];        // [0..7]   "MOKZBIO1"
    uint32_t version;         // [8..11]  Format version == 1
    uint32_t vocab_size;      // [12..15] ASCII 語彙サイズ == 128
    uint32_t max_len;         // [16..19] 最大入力長 == 64
    uint32_t embed_dim;       // [20..23] 埋め込み次元（例: 64）
    uint32_t hidden_dim;      // [24..27] 隠れチャネル数（例: 96）
    uint32_t num_layers;      // [28..31] 1D-CNN 層数（2〜3）
    uint32_t num_classes;     // [32..35] 出力クラス数 == 4
    uint8_t  kernel_sizes[4]; // [36..39] 各層のカーネル幅（例: {5, 3, 3, 0}）
    uint32_t weights_offset;  // [40..43] 64B アライメント済み重みブロック開始位置
    uint32_t total_params;    // [44..47] 総パラメータ数（メタデータ）
    uint8_t  reserved[16];    // [48..63] 予約領域 (0)
};
static_assert(sizeof(BioTaggerHeader) == 64, "BioTaggerHeader must be strictly 64 bytes");
static_assert(alignof(BioTaggerHeader) == 64, "BioTaggerHeader must be 64-byte aligned");

inline constexpr uint32_t kBioTaggerFormatVersion = 1u;
inline constexpr uint32_t kBioTaggerMaxLen        = 64u;
inline constexpr uint32_t kBioTaggerMaxHidden     = 128u;
inline constexpr uint32_t kBioTaggerMaxLayers     = 3u;
inline constexpr uint32_t kBioTaggerNumClasses    = 4u;

enum BioClass : uint8_t {
    kBioBEn = 0,
    kBioIEn = 1,
    kBioBJa = 2,
    kBioIJa = 3,
};

} // namespace hp_ime
