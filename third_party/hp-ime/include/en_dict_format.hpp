#pragma once
#include "dict_format.hpp"
#include <cstddef>
#include <cstdint>

namespace hp_ime {

// docs/en_dict_format.yaml 準拠: 64 バイト固定幅・64B アライメントヘッダ
struct alignas(64) EnDictHeader {
    char     magic[8];           // [0..7]   "MOKZENDC" (8B)
    uint32_t version;            // [8..11]  Format version == 1 (4B)
    uint32_t entry_count;        // [12..15] Total entries == MARISA key count (4B)
    uint64_t marisa_offset;      // [16..23] 64B-aligned offset to MARISA-Trie blob (8B)
    uint32_t marisa_size;        // [24..27] MARISA-Trie byte size (4B)
    uint32_t entry_stride;       // [28..31] sizeof(EnDictEntry) == 8 (4B)
    uint64_t entry_table_offset; // [32..39] 64B-aligned offset to EnDictEntry[entry_count] (8B)
    uint64_t string_pool_offset; // [40..47] 64B-aligned offset to canonical string pool (8B)
    uint32_t string_pool_size;   // [48..51] String pool byte size (4B)
    uint32_t tier1_count;        // [52..55] Tier 1 (SAFE_EN) entry count (4B)
    uint32_t tier2_count;        // [56..59] Tier 2 (AMBIGUOUS_EN) entry count (4B)
    uint32_t reserved;           // [60..63] Reserved == 0 (4B)
};
static_assert(sizeof(EnDictHeader) == 64, "EnDictHeader must be strictly 64 bytes");
static_assert(alignof(EnDictHeader) == 64, "EnDictHeader must be 64-byte aligned");

#pragma pack(push, 1)
struct EnDictEntry {
    uint32_t canonical_offset;   // Offset into string_pool, or 0xFFFFFFFF if identical to lowercase key
    uint8_t  tier;               // 1 = TIER1_SAFE_EN, 2 = TIER2_AMBIGUOUS_EN
    uint8_t  flags;              // Bitmask of EnDictFlags
    int16_t  base_cost;          // Base emission cost for Stage 1 lattice
};
#pragma pack(pop)
static_assert(sizeof(EnDictEntry) == 8, "EnDictEntry must be strictly 8 bytes");

inline constexpr uint32_t kEnDictFormatVersion      = 1u;
inline constexpr uint32_t kEnDictCanonicalSameAsKey = 0xFFFFFFFFu;
inline constexpr uint8_t  kEnDictTier1Safe          = 1u;
inline constexpr uint8_t  kEnDictTier2Ambiguous     = 2u;

enum EnDictFlags : uint8_t {
    kEnFlagCaseSensitiveOnly     = 0x01u,
    kEnFlagAllowSuffixParticle   = 0x02u,
    kEnFlagHasUppercaseCanonical = 0x04u,
    kEnFlagCliOrTechTerm         = 0x08u,
};

// Stage 1 探索へ渡すゼロコピー・読み取り専用アライメント情報（mokz::DualBufferView から非所有参照）
struct EnAlignmentMeta {
    uint16_t raw_start = 0;
    uint16_t raw_end   = 0;
    uint8_t  flags     = 0; // bit0=ROMAJI_BROKEN, bit1=EXPLICIT_ASCII, bit2=MULTI_CHAR_CONT
};

struct EnAlignmentView {
    static constexpr uint8_t kFlagRomajiBroken  = 0x01u;
    static constexpr uint8_t kFlagExplicitAscii = 0x02u;
    static constexpr uint8_t kFlagMultiCharCont = 0x04u;

    const char*            raw_ascii  = nullptr;
    size_t                 raw_size   = 0;
    const EnAlignmentMeta* meta       = nullptr;
    size_t                 meta_count = 0;

    inline bool isValid() const noexcept {
        return raw_ascii != nullptr && meta != nullptr && meta_count > 0;
    }

    inline bool isValidBoundary(size_t local_pos) const noexcept {
        if (local_pos > meta_count) return false;
        if (local_pos == 0 || local_pos == meta_count) return true;
        return (meta[local_pos].flags & kFlagMultiCharCont) == 0u;
    }

    inline bool hasRomajiBrokenInRange(size_t local_start, size_t local_end) const noexcept {
        if (local_start >= local_end || local_start >= meta_count) return false;
        const size_t e = (local_end < meta_count) ? local_end : meta_count;
        for (size_t i = local_start; i < e; ++i) {
            if ((meta[i].flags & kFlagRomajiBroken) != 0u) return true;
        }
        return false;
    }

    inline bool hasUppercaseInRange(size_t local_start, size_t local_end) const noexcept {
        if (local_start >= local_end || local_start >= meta_count) return false;
        const size_t e = (local_end < meta_count) ? local_end : meta_count;
        const size_t rs = meta[local_start].raw_start;
        const size_t re = meta[e - 1].raw_end;
        if (rs > re || re > raw_size) return false;
        for (size_t i = rs; i < re; ++i) {
            const char c = raw_ascii[i];
            if (c >= 'A' && c <= 'Z') return true;
        }
        return false;
    }
};

} // namespace hp_ime
