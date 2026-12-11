#pragma once

#include "en_dict_format.hpp"
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace hp_ime {

// Issue #21: 変換エンジン全層（Stage1Engine / ViterbiEngine / EnJpSplitter / CandidateBuilder）で
// 共有する統一ノードスコア調整テーブル。
// コスト単位は Stage 1 Viterbi コスト（正の値 = コスト加算／下方修正、負の値 = ボーナス）。
// 推論パスの動的ヒープ確保ゼロ・constexpr 評価可能・スタック消費最小を保証する。
struct NodeScoringConfig {
    // -------------------------------------------------------------------------
    // 1. 単体漢字ノード下方修正（通常変換パス用。明示的「単漢字...」展開は除外）
    // -------------------------------------------------------------------------
    int32_t single_kanji_base_penalty          = 900;   // UTF-8 1コードポイント CJK 統合漢字の統一減点
    int32_t single_kanji_one_char_yomi_extra   = 700;   // 1文字読み単体漢字（細切れ単漢字化）への追加減点

    // -------------------------------------------------------------------------
    // 2. 単語ノード下方修正（英単語ノード ＆ 文節分断を起こす 1〜2 文字短単語）
    // -------------------------------------------------------------------------
    int32_t english_dict_base_penalty          = 600;   // en_dict 由来英単語ノードの統一減点
    int32_t english_tier2_ambiguous_penalty    = 2200;  // ローマ字破綻なし・小文字 Tier 2 曖昧英単語の追加減点
    int32_t english_full_span_safe_bonus       = -1500; // Tier 1 / ローマ字破綻・大文字あり全スパン一致の非分割ボーナス
    int32_t bio_oov_base_cost                  = 3200;  // BIO Tagger OOV 英語ノード基本コスト
    int32_t bio_oov_node_penalty               = 600;   // BIO Tagger OOV 英語ノードへの統一減点

    int32_t short_word_1char_penalty           = 600;   // 非機能語 1 文字短単語の文節分断抑止ペナルティ
    int32_t short_word_2char_penalty           = 300;   // 非機能語 2 文字短単語の文節分断抑止ペナルティ
    int32_t protected_hiragana_max_cost        = 3500;  // 機能語・基本平仮名語とみなすコスト上限
    int32_t short_katakana_base_penalty        = 600;   // 短カタカナ（1〜4文字）基本ペナルティ
    int32_t short_katakana_mid_cost_threshold  = 6500;
    int32_t short_katakana_mid_penalty         = 2800;
    int32_t short_katakana_high_cost_threshold = 8500;
    int32_t short_katakana_high_penalty        = 4500;
    int32_t short_high_cost_threshold          = 8000;  // 非カタカナ短単語（1〜4文字）高コスト閾値
    int32_t short_high_cost_penalty            = 2500;
    int32_t unk_short_token_penalty            = 2000;  // 4-gram UNK かつ短カタカナ／高コスト語への追加ペナルティ
    int32_t unk_high_cost_threshold            = 7000;

    // -------------------------------------------------------------------------
    // 3. アラビア数字ノード下方修正（日本語読み由来の半角・全角アラビア数字）
    //    ※ 直接入力された連続数字や「100円」「2026年」等の助数詞結合は対象外
    // -------------------------------------------------------------------------
    int32_t arabic_numeral_from_kana_penalty   = 4200;  // 日本語読み（「いち」「に」「し」等）からの半角・全角数字減点
    int32_t typed_digit_base_cost              = 3500;  // 直接入力数字列（POS 2044）の動的注入基本コスト
    int32_t typed_digit_per_char_cost          = 200;   // 直接入力数字列の文字数加算コスト

    // -------------------------------------------------------------------------
    // 4. 探索・OOV・予測・ハイブリッド 4-gram LM 定数（旧マジックナンバーの集約）
    // -------------------------------------------------------------------------
    int32_t oov_fallback_cost                  = 18000;
    int32_t pos_oob_fallback_cost              = 3000;
    int32_t second_parent_margin               = 1200;
    int32_t predictive_len_penalty_per_byte    = 220;

    float   lm_4gram_weight                    = -380.0f;
    int32_t lm_4gram_bonus                     = -450;
    float   lm_3gram_weight                    = -340.0f;
    int32_t lm_3gram_bonus                     = -200;
    float   lm_2gram_weight                    = -300.0f;
    int32_t lm_2gram_backoff_penalty           = 120;
    float   lm_1gram_weight                    = -250.0f;
    int32_t lm_1gram_backoff_deep_penalty      = 450;
    int32_t lm_1gram_backoff_shallow_penalty   = 200;
    float   lm_unk_log_prob                    = -6.5f;
    int32_t lm_unk_deep_penalty                = 850;
    int32_t lm_unk_shallow_penalty             = 400;

    // -------------------------------------------------------------------------
    // 5. Stage 2 リランカ統合定数 ＆ 英日スプリッタ検証閾値
    // -------------------------------------------------------------------------
    float   gru_v1_lm_weight                   = 600.0f;
    float   reranker_v2_penalty_scale          = 0.0012f; // Stage1 コスト単位 -> RerankerV2 ロジット単位の統一換算係数

    int32_t splitter_oov_cost_per_char_max     = 12000;
    int32_t splitter_good_cost_per_char_max    = 5500;
    int32_t splitter_fair_cost_per_char_max    = 8500;
};

inline constexpr NodeScoringConfig kDefaultNodeScoringConfig{};

// 経路ごとに適用するペナルティ項目の制御（明示的な「単漢字...」展開でのみ単体漢字減点を無効化する）
struct NodePenaltyOptions {
    bool penalize_single_kanji   = true;
    bool penalize_short_word     = true;
    bool penalize_arabic_numeral = true;
};

inline constexpr NodePenaltyOptions kNormalNodePenaltyOptions{true, true, true};
inline constexpr NodePenaltyOptions kSingleKanjiExpansionPenaltyOptions{false, false, false};

// -----------------------------------------------------------------------------
// ゼロヒープ・constexpr UTF-8 文字種判定ヘルパー群
// -----------------------------------------------------------------------------

inline constexpr uint32_t decodeUtf8Codepoint(std::string_view s, size_t& pos) noexcept {
    if (pos >= s.size()) return 0u;
    const unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if ((c0 & 0x80u) == 0u) {
        ++pos;
        return c0;
    }
    if ((c0 & 0xE0u) == 0xC0u && pos + 1u < s.size()) {
        const uint32_t cp =
            ((static_cast<uint32_t>(c0) & 0x1Fu) << 6) |
            (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1u])) & 0x3Fu);
        pos += 2u;
        return cp;
    }
    if ((c0 & 0xF0u) == 0xE0u && pos + 2u < s.size()) {
        const uint32_t cp =
            ((static_cast<uint32_t>(c0) & 0x0Fu) << 12) |
            ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1u])) & 0x3Fu) << 6) |
            (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2u])) & 0x3Fu);
        pos += 3u;
        return cp;
    }
    if ((c0 & 0xF8u) == 0xF0u && pos + 3u < s.size()) {
        const uint32_t cp =
            ((static_cast<uint32_t>(c0) & 0x07u) << 18) |
            ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1u])) & 0x3Fu) << 12) |
            ((static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2u])) & 0x3Fu) << 6) |
            (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 3u])) & 0x3Fu);
        pos += 4u;
        return cp;
    }
    ++pos;
    return c0;
}

inline constexpr int countUtf8Codepoints(std::string_view s) noexcept {
    int count = 0;
    for (size_t i = 0; i < s.size();) {
        (void)decodeUtf8Codepoint(s, i);
        ++count;
    }
    return count;
}

// CJK 統合漢字（BMP 基本 + 拡張 A + 互換漢字 + 拡張 B..I）
inline constexpr bool isCjkUnifiedIdeograph(uint32_t cp) noexcept {
    return (cp >= 0x4E00u && cp <= 0x9FFFu) ||
           (cp >= 0x3400u && cp <= 0x4DBFu) ||
           (cp >= 0xF900u && cp <= 0xFAFFu) ||
           (cp >= 0x20000u && cp <= 0x323AFu);
}

// UTF-8 1コードポイントの CJK 統合漢字か判定
inline constexpr bool isSingleCjkKanji(std::string_view s) noexcept {
    if (s.empty()) return false;
    size_t pos = 0;
    const uint32_t cp = decodeUtf8Codepoint(s, pos);
    return pos == s.size() && isCjkUnifiedIdeograph(cp);
}

// 半角 '0'..'9' または全角 '０'..'９'
inline constexpr bool isArabicDigitCodepoint(uint32_t cp) noexcept {
    return (cp >= '0' && cp <= '9') || (cp >= 0xFF10u && cp <= 0xFF19u);
}

// 1 文字の半角／全角アラビア数字か判定
inline constexpr bool isSingleArabicDigitChar(std::string_view s) noexcept {
    if (s.empty()) return false;
    size_t pos = 0;
    const uint32_t cp = decodeUtf8Codepoint(s, pos);
    return pos == s.size() && isArabicDigitCodepoint(cp);
}

// 全体が半角／全角アラビア数字のみで構成されているか判定
inline constexpr bool isPureArabicDigits(std::string_view s) noexcept {
    if (s.empty()) return false;
    size_t pos = 0;
    while (pos < s.size()) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (!isArabicDigitCodepoint(cp)) return false;
    }
    return true;
}

// 全体が全角カタカナ（・, ー 含む）のみで構成されているか判定
inline constexpr bool isPureKatakana(std::string_view s) noexcept {
    if (s.empty()) return false;
    size_t pos = 0;
    while (pos < s.size()) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (!((cp >= 0x30A1u && cp <= 0x30F6u) || cp == 0x30FBu || cp == 0x30FCu)) {
            return false;
        }
    }
    return true;
}

// 全体がひらがな（ー 含む）のみで構成されているか判定
inline constexpr bool isPureHiragana(std::string_view s) noexcept {
    if (s.empty()) return false;
    size_t pos = 0;
    while (pos < s.size()) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (!((cp >= 0x3041u && cp <= 0x3096u) || cp == 0x30FCu)) {
            return false;
        }
    }
    return true;
}

inline constexpr bool isJapanesePunctuationPos(uint16_t left_pos_id) noexcept {
    return left_pos_id >= 2643u && left_pos_id <= 2658u;
}

// 助詞（「に」「は」「が」「を」等）・助動詞（「て」「た」「です」「ます」「ない」等）・
// サ変活用（「し」「する」等）・高頻度平仮名機能語を保護対象として判定する。
inline constexpr bool isProtectedHiraganaFunctionToken(
    std::string_view surface,
    uint16_t left_pos_id,
    int16_t tok_cost,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    if (!isPureHiragana(surface)) return false;
    // Mozc id.def: 助動詞(29..267), 助詞(268..433), サ変スル(617..638),
    // 特殊平仮名助詞/終助詞系(1146=よ, 1371=く, 1381=か, 2592=は)
    if ((left_pos_id >= 29u && left_pos_id <= 433u) ||
        (left_pos_id >= 617u && left_pos_id <= 638u) ||
        left_pos_id == 1146u || left_pos_id == 1371u ||
        left_pos_id == 1381u || left_pos_id == 2592u) {
        return true;
    }
    // テスト用小規模合成辞書 (POS 2=助詞, 4=助動詞; POS 1=名詞は保護しない)
    if (left_pos_id < 29u) {
        return left_pos_id == 2u || left_pos_id == 4u;
    }
    return tok_cost < cfg.protected_hiragana_max_cost;
}

// -----------------------------------------------------------------------------
// 統一ノードペナルティ算出関数群（Stage 1 コスト単位・ゼロヒープ・constexpr）
// -----------------------------------------------------------------------------

// 日本語辞書トークンに対する統一ペナルティ（単体漢字 / 短単語 / 日本語読み由来アラビア数字）
inline constexpr int32_t computeJapaneseNodePenalty(
    std::string_view surface,
    std::string_view yomi,
    int yomi_char_len,
    uint16_t left_pos_id,
    int16_t tok_cost,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig,
    NodePenaltyOptions opts = kNormalNodePenaltyOptions
) noexcept {
    if (surface.empty() || isJapanesePunctuationPos(left_pos_id)) {
        return 0;
    }

    // 3. アラビア数字ノード（日本語読み由来の半角・全角アラビア数字のみ下方修正）
    //    入力読み自体が算用数字（「100円」「2026年」「1わ」等）の場合はペナルティ 0 で維持する。
    const bool is_arabic_surf = isPureArabicDigits(surface);
    if (is_arabic_surf) {
        if (opts.penalize_arabic_numeral && !isPureArabicDigits(yomi)) {
            return cfg.arabic_numeral_from_kana_penalty;
        }
        return 0;
    }

    int32_t penalty = 0;

    // 1. 単体漢字ノード（UTF-8 1コードポイントの CJK 統合漢字）
    const bool is_single_kanji = isSingleCjkKanji(surface);
    if (opts.penalize_single_kanji && is_single_kanji) {
        penalty += cfg.single_kanji_base_penalty;
        if (yomi_char_len == 1) {
            penalty += cfg.single_kanji_one_char_yomi_extra;
        }
    }

    // 2. 短単語ノード（文節を過度に細分化する 1〜2 文字短単語、および短カタカナ／高コスト短語）
    if (opts.penalize_short_word && yomi_char_len >= 1 && yomi_char_len <= 4) {
        if (isPureKatakana(surface)) {
            if (tok_cost >= cfg.short_katakana_high_cost_threshold) {
                penalty += cfg.short_katakana_high_penalty;
            } else if (tok_cost >= cfg.short_katakana_mid_cost_threshold) {
                penalty += cfg.short_katakana_mid_penalty;
            } else {
                penalty += cfg.short_katakana_base_penalty;
            }
            if (yomi_char_len == 1) {
                penalty += cfg.short_word_1char_penalty;
            }
        } else {
            if (tok_cost >= cfg.short_high_cost_threshold) {
                penalty += cfg.short_high_cost_penalty;
            }
            if (!is_single_kanji &&
                !isProtectedHiraganaFunctionToken(surface, left_pos_id, tok_cost, cfg)) {
                if (yomi_char_len == 1) {
                    penalty += cfg.short_word_1char_penalty;
                } else if (yomi_char_len == 2) {
                    penalty += cfg.short_word_2char_penalty;
                }
            }
        }
    }

    return penalty;
}

// 英語辞書 (en_dict.bin) 由来ノードに対する統一スコア調整（正 = ペナルティ、負 = 非分割ボーナス）
inline constexpr int32_t computeEnglishDictNodeAdjustment(
    uint8_t tier,
    bool is_full_span,
    bool has_romaji_broken,
    bool has_uppercase,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    int32_t adj = cfg.english_dict_base_penalty;
    const bool is_ambiguous_t2 =
        (tier == kEnDictTier2Ambiguous) && !has_romaji_broken && !has_uppercase;
    if (is_ambiguous_t2) {
        adj += cfg.english_tier2_ambiguous_penalty;
    } else if (is_full_span) {
        adj += cfg.english_full_span_safe_bonus;
    }
    return adj;
}

// BIO Tagger OOV 由来英単語ノードの統一コスト
inline constexpr int32_t computeBioOovNodeCost(
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    return cfg.bio_oov_base_cost + cfg.bio_oov_node_penalty;
}

// 直接入力された連続算用数字ノード（POS 2044）の統一コスト
inline constexpr int32_t computeTypedDigitNodeCost(
    int digit_char_len,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    return cfg.typed_digit_base_cost + digit_char_len * cfg.typed_digit_per_char_cost;
}

} // namespace hp_ime
