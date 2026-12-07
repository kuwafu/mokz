#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hp_ime {

static constexpr size_t kMaxRankCandidates     = 16;
static constexpr size_t kMaxLeftContextChars   = 16;

// Stage 1 白箱特徴量インデックス（C++ 推論・データ収集・Python 学習間で厳密共有）
enum Stage1FeatIdx : uint32_t {
    // 1. コスト統計
    S1F_STAGE1_TOTAL_COST = 0,
    S1F_COST_DIFF_FROM_BEST,
    S1F_COST_ZSCORE,
    S1F_STAGE1_RANK,
    S1F_WORD_COST_SUM,
    S1F_WORD_COST_MAX,
    S1F_WORD_COST_MEAN,
    S1F_POS_COST_SUM,
    S1F_POS_COST_MAX,
    S1F_POS_COST_MEAN,
    S1F_EOS_POS_COST,
    S1F_LM_COST_SUM,
    S1F_LM_LOGPROB_MEAN,
    S1F_LM_LOGPROB_MIN,

    // 2. 分割・構造統計
    S1F_NUM_SEGMENTS,
    S1F_NUM_CHARS,
    S1F_YOMI_CHARS,
    S1F_AVG_SEG_LEN,
    S1F_OOV_COUNT,
    S1F_SHORT_PENALTY_COUNT,

    // 3. 4-gram KenLM 統計
    S1F_LM_4G_COUNT,
    S1F_LM_3G_COUNT,
    S1F_LM_2G_COUNT,
    S1F_LM_1G_COUNT,
    S1F_LM_UNK_COUNT,
    S1F_LM_4G_RATE,
    S1F_LM_3G_RATE,
    S1F_LM_2G_RATE,
    S1F_LM_1G_RATE,
    S1F_LM_UNK_RATE,
    S1F_MIN_LM_ORDER,

    // 4. 英日ノード・文字種統計
    S1F_EN_NODE_COUNT,
    S1F_EN_TIER1_COUNT,
    S1F_EN_TIER2_COUNT,
    S1F_BIO_OOV_COUNT,
    S1F_SCRIPT_SWITCH_COUNT,
    S1F_COVERS_ROMAJI_BROKEN,
    S1F_INPUT_HAS_ROMAJI_BROKEN,
    S1F_FULL_SPAN_EN_EXACT,
    S1F_EN_CHAR_RATIO,
    S1F_KANJI_RATIO,
    S1F_HIRA_RATIO,
    S1F_KATA_RATIO,
    S1F_ASCII_RATIO,

    // 5. 履歴統計（ViterbiEngine で付与）
    S1F_HISTORY_DECAY_EXACT,
    S1F_HISTORY_COMMIT_EXACT,

    kStage1FeatureDim
};

struct alignas(16) Stage1CandidateFeatures {
    float v[kStage1FeatureDim];

    void clear() noexcept {
        std::memset(v, 0, sizeof(v));
    }
};
static_assert(kStage1FeatureDim == 46, "Keep Stage1 feature dimension in sync with trainer");

// 左文脈（直前確定テキスト）特徴量インデックス
enum LeftCtxFeatIdx : uint32_t {
    LCF_HAS_CONTEXT = 0,
    LCF_LAST_CHAR_SCRIPT,   // 0=None, 1=ASCII, 2=Kanji, 3=Hira, 4=Kata, 5=Punct/Other
    LCF_ASCII_RATIO_32,
    LCF_KANJI_RATIO_32,
    LCF_HAS_TECH_SYMBOL,
    LCF_HAS_EN_DICT_WORD,
    LCF_ENDS_WITH_SPACE,
    LCF_CTX_LEN_NORM,

    kLeftContextFeatureDim
};

// Stage 2 へ渡す読み取り専用・ゼロヒープ左文脈ビュー
struct LeftContextView {
    float    features[kLeftContextFeatureDim]{};
    uint32_t trailing_cps[kMaxLeftContextChars]{}; // 直近 <= 16 UTF-8 コードポイント（時系列昇順）
    uint8_t  trailing_len = 0;

    bool empty() const noexcept { return trailing_len == 0 && features[LCF_HAS_CONTEXT] == 0.0f; }
};

// UTF-8 文字種分類（Stage 1 特徴量・左文脈特徴量で共有）
// 0=Other/None, 1=ASCII_AlphaNum, 2=Kanji, 3=Hiragana, 4=Katakana, 5=Punct/Symbol
inline uint8_t classifyUnicodeScript(uint32_t cp) noexcept {
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
        return 1;
    }
    if ((cp >= 0x4E00u && cp <= 0x9FFFu) || (cp >= 0x3400u && cp <= 0x4DBFu) || cp == 0x3005u) {
        return 2;
    }
    if (cp >= 0x3041u && cp <= 0x3096u) {
        return 3;
    }
    if ((cp >= 0x30A1u && cp <= 0x30FAu) || cp == 0x30FCu) {
        return 4;
    }
    if (cp >= 0x20u) {
        return 5;
    }
    return 0;
}

inline uint32_t decodeUtf8Cp(const char* s, size_t len, size_t& pos) noexcept {
    if (pos >= len) return 0;
    const unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if ((c0 & 0x80u) == 0u) {
        ++pos;
        return c0;
    }
    if ((c0 & 0xE0u) == 0xC0u && pos + 1 < len) {
        const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x1Fu) << 6) |
                            (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1])) & 0x3Fu);
        pos += 2;
        return cp;
    }
    if ((c0 & 0xF0u) == 0xE0u && pos + 2 < len) {
        const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x0Fu) << 12) |
                            ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1])) & 0x3Fu) << 6) |
                            (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2])) & 0x3Fu);
        pos += 3;
        return cp;
    }
    if ((c0 & 0xF8u) == 0xF0u && pos + 3 < len) {
        const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x07u) << 18) |
                            ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1])) & 0x3Fu) << 12) |
                            ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2])) & 0x3Fu) << 6) |
                            (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 3])) & 0x3Fu);
        pos += 4;
        return cp;
    }
    ++pos;
    return c0;
}

} // namespace hp_ime
