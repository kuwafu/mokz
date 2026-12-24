#pragma once

#include "en_dict_format.hpp"
#include <array>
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
    int32_t short_katakana_mid_cost_threshold  = 7500; // v2.3.1: ラグ(7229)救済とタナカ(7793)等ノイズ抑止の最適境界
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
    size_t  func_token_max_parents             = 4u;    // Issue #38: 高頻度付属語（助詞・助動詞等）展開時の上位親保持数
    size_t  normal_token_max_parents           = 2u;    // 通常自立語展開時の上位親保持数
    int32_t func_token_deep_parent_margin      = 4500;  // Issue #38: depth>=2 の付属語接続時の親採用マージン（3/4-gram 評価前脱落防止）
    uint32_t normal_token_parent_accepted_limit  = 3u;  // 通常語スライス内で複数親を許可する上位トークン数
    uint32_t func_token_parent_accepted_limit    = 4u;  // 付属語スライス内で複数親を許可する上位トークン数
    uint32_t counter_token_parent_accepted_limit = 8u;  // 助数詞スライス内で複数親を許可する上位トークン数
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
    float   lm_unk_log_prob                    = -6.0f; // Issue #38: 1-gram 下限と整合する UNK log-prob (-250*-6.0=+1500)
    int32_t lm_unk_deep_penalty                = 450;   // Issue #38: 1-gram 換算項加算後の深部 UNK バックオフペナルティ (計 +1950)
    int32_t lm_unk_shallow_penalty             = 200;   // Issue #38: 1-gram 換算項加算後の浅部 UNK バックオフペナルティ (計 +1700)
    float   kenlm_pure_logprob_weight          = -300.0f; // 正規 KenLM QuantTrieModel 既定重み（backoff 重み内包のため二重罰則なし）

    // -------------------------------------------------------------------------
    // 5. Stage 2 リランカ統合定数 ＆ 英日スプリッタ検証閾値
    // -------------------------------------------------------------------------
    float   gru_v1_lm_weight                   = 600.0f;
    float   unified_rescore_cost_scale         = 0.0012f; // Stage1/GruV1 コスト単位 -> 統一対数オッズ単位の換算係数
    float   reranker_v2_penalty_scale          = 0.0012f; // v2.3.1: 短文単発ガード用換算係数（4文字以上は二重罰則回避のため 0.0f）
    int     reranker_v2_guard_max_yomi_chars   = 3;       // v2.3.1: 後段ガードペナルティを適用する最大読み文字数

    int32_t splitter_oov_cost_per_char_max     = 12000;
    int32_t splitter_good_cost_per_char_max    = 5500;
    int32_t splitter_fair_cost_per_char_max    = 8500;

    // -------------------------------------------------------------------------
    // 6. Issue #22: 英語名詞限定・Trie 途切れバックトラック・最長英語優先定数
    // -------------------------------------------------------------------------
    int32_t english_subspan_split_penalty      = 3600;  // 最長英語名詞スパンが存在する位置での途中分割ペナルティ (car+ご vs cargo 等)
    int32_t english_after_non_particle_penalty = 450;   // 英語名詞戻り目直後の非助詞日本語（版・書く等）への接続調整
    int32_t english_compound_chain_penalty     = 300;   // 連続英語名詞結合（build + tool -> buildtool 等）の接続調整
    float   bio_tagger_min_confidence          = 0.75f; // BIO Tagger OOV 境界採用の最小信頼度閾値
    size_t  splitter_min_english_len           = 2u;    // 大文字略語含む最小英語名詞長
    size_t  splitter_min_lowercase_english_len = 3u;    // 小文字英語名詞の最小長
    size_t  trie_prefix_probe_limit            = 8u;    // MARISA-trie predictive_search で有効名詞を確認する最大件数
    int32_t splitter_head_match_char_bonus     = 350;   // 戻り目検証時の日本語先頭一致文字長ボーナス
    int32_t splitter_en_length_bonus_per_char  = 180;   // 戻り目検証時の最長英語名詞優先ボーナス（1文字あたり）

    // -------------------------------------------------------------------------
    // 7. Issue #25: 状態 γ 別区切り候補探索・上位浮上定数（マジックナンバー禁止）
    // -------------------------------------------------------------------------
    int     alt_seg_shrink_max_chars           = 2;     // seg[i].end_char から短縮探索する最大文字数 (-2)
    int     alt_seg_extend_max_chars           = 4;     // seg[i].end_char から伸長探索する最大文字数 (+4)
    int32_t alt_seg_max_cost_delta             = 3200;  // デフォルト 1 位パスとの Stage1 コスト差許容上限
    size_t  alt_seg_top_n_probe                = 6u;    // 代替区切りパス探索時の Stage1 decodeTopN 候補数
    size_t  alt_seg_promote_start_rank         = 1u;    // 上位浮上開始位置（0-indexed: 1 = 2 位）
    size_t  alt_seg_promote_max_count          = 3u;    // 上位浮上最大件数（2〜4 位の最大 3 件）
    int     alt_seg_min_orig_len_for_single_char_shrink = 4; // Issue #38: 単一文節で 1 文字短縮を許可する最小元文字数
    size_t  cand_prefix_clone_max_consecutive  = 2u;    // Issue #38: 同一プレフィックス末尾差し替えクローンの連続上位上限
    int     cand_tail_clone_max_diff_chars     = 2;     // Issue #38: 末尾差し替えクローンとみなす末尾差分文字数上限

    // -------------------------------------------------------------------------
    // 8. Issue #26 / #27: 名字（人名・姓）過剰優先抑止 ＆ 人名文脈回復定数
    // -------------------------------------------------------------------------
    uint16_t mozc_pos_proper_noun_general      = 1920u; // Mozc id.def: 名詞,固有名詞,一般
    uint16_t mozc_pos_person_general           = 1921u; // Mozc id.def: 名詞,固有名詞,人名,一般
    uint16_t mozc_pos_person_given             = 1922u; // Mozc id.def: 名詞,固有名詞,人名,名
    uint16_t mozc_pos_person_surname           = 1923u; // Mozc id.def: 名詞,固有名詞,人名,姓
    uint16_t mozc_pos_region_general           = 1924u; // Mozc id.def: 名詞,固有名詞,地域,一般
    uint16_t mozc_pos_person_suffix_core       = 1999u; // Mozc id.def: 名詞,接尾,人名 (さん/くん/ちゃん/さま 等)
    uint16_t mozc_pos_person_suffix_ext_start  = 2040u; // Mozc id.def: 名詞,接尾可能,人名 (氏/殿/女史 等)
    uint16_t mozc_pos_person_suffix_ext_end    = 2041u;

    int32_t surname_base_penalty               = 2400;  // 通常文脈における名字ノード (POS 1923) の下方修正量
    int32_t surname_high_cost_threshold        = 7500;  // 低頻度・希少名字への追加ペナルティ閾値
    int32_t surname_high_cost_extra_penalty    = 1400;  // 低頻度・希少名字への追加下方修正量
    int32_t surname_person_context_recovery    = 2400;  // 人名接尾辞 (さん/くん/氏) や下の名 (1922) 後続時の回復量

    // -------------------------------------------------------------------------
    // 9. Issue #38: 数詞＋助数詞単漢字ペナルティ回復定数 (Mozc id.def 実測範囲)
    // -------------------------------------------------------------------------
    uint16_t mozc_pos_numeral_start            = 2044u; // Mozc id.def: 名詞,数 (2044=算用数字, 2046=漢数字, 2047=万, 2051..2058=十/千/百 等)
    uint16_t mozc_pos_numeral_end              = 2058u;
    uint16_t mozc_pos_counter_start            = 2004u; // Mozc id.def: 名詞,接尾,助数詞 (2004=分, 2011=個/円/年/話/人/本/枚/日/秒/件/番/度/冊/匹/歳/点, 2014=回, 2015=時, 2017=次)
    uint16_t mozc_pos_counter_end              = 2017u;
    uint16_t mozc_pos_aux_start                = 29u;   // Mozc id.def: 助動詞
    uint16_t mozc_pos_aux_end                  = 267u;
    uint16_t mozc_pos_particle_start           = 268u;  // Mozc id.def: 助詞
    uint16_t mozc_pos_particle_end             = 433u;
};

inline constexpr NodeScoringConfig kDefaultNodeScoringConfig{};

// 経路ごとに適用するペナルティ項目の制御（明示的な「単漢字...」展開でのみ単体漢字減点を無効化する）
struct NodePenaltyOptions {
    bool penalize_single_kanji   = true;
    bool penalize_short_word     = true;
    bool penalize_arabic_numeral = true;
    bool penalize_surname        = true;
};

inline constexpr NodePenaltyOptions kNormalNodePenaltyOptions{true, true, true, true};
inline constexpr NodePenaltyOptions kSingleKanjiExpansionPenaltyOptions{false, false, false, false};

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

// Issue #23: ギリシア文字（大文字 U+0391..U+03A9 (U+03A2 除く) / 小文字 U+03B1..U+03C9 (語末シグマ ς U+03C2 含む)）
inline constexpr bool isGreekLetterCodepoint(uint32_t cp) noexcept {
    return (cp >= 0x0391u && cp <= 0x03A9u && cp != 0x03A2u) ||
           (cp >= 0x03B1u && cp <= 0x03C9u);
}

// UTF-8 1コードポイントのギリシア文字か判定
inline constexpr bool isSingleGreekLetter(std::string_view s) noexcept {
    if (s.empty()) return false;
    size_t pos = 0;
    const uint32_t cp = decodeUtf8Codepoint(s, pos);
    return pos == s.size() && isGreekLetterCodepoint(cp);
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

// Issue #26: 入力読み（yomi）に含まれていない中黒「・」や装飾・区切り記号を語中へ勝手に混入する
// 辞書トークン（例: "なんなんだ"->"なん・なんだ", "あいましょう"->"愛・魔性"）をゼロヒープで検出する。
// - 記号単体／記号列のみで構成されるトークン（"・", "・・・", "「」", "☆", "α" 等）および
//   句読点 POS (2643..2658) は明示的記号変換として許可する。
// - 長音符 'ー' (U+30FC) や踊り字 '々' (U+3005)・'ゝ'/'ゞ'/'ヽ'/'ヾ' は日本語表記として許可する。
inline constexpr bool isUnrequestedEmbeddedSymbolCp(uint32_t cp) noexcept {
    switch (cp) {
    case 0x30FBu: // ・ (全角中黒)
    case 0xFF65u: // ･ (半角中黒)
    case 0x3001u: // 、
    case 0x3002u: // 。
    case 0xFF01u: // ！
    case 0xFF1Fu: // ？
    case '!':
    case '?':
    case 0x300Cu: // 「
    case 0x300Du: // 」
    case 0x300Eu: // 『
    case 0x300Fu: // 』
    case 0x3010u: // 【
    case 0x3011u: // 】
    case 0x3014u: // 〔
    case 0x3015u: // 〕
    case 0xFF08u: // （
    case 0xFF09u: // ）
    case 0x2025u: // ‥
    case 0x2026u: // …
    case 0x301Cu: // 〜
    case 0xFF5Eu: // ～
    case 0x2605u: // ★
    case 0x2606u: // ☆
    case 0x266Au: // ♪
    case 0xFF0Fu: // ／
    case '/':
        return true;
    default:
        return false;
    }
}

inline constexpr bool containsUtf8Codepoint(std::string_view s, uint32_t target_cp) noexcept {
    for (size_t pos = 0; pos < s.size();) {
        if (decodeUtf8Codepoint(s, pos) == target_cp) {
            return true;
        }
    }
    return false;
}

inline constexpr bool hasUnrequestedEmbeddedSymbol(
    std::string_view surface,
    std::string_view yomi,
    uint16_t left_pos_id
) noexcept {
    if (surface.empty() || isJapanesePunctuationPos(left_pos_id)) {
        return false;
    }
    bool has_non_symbol = false;
    bool has_unrequested_symbol = false;
    for (size_t pos = 0; pos < surface.size();) {
        const uint32_t cp = decodeUtf8Codepoint(surface, pos);
        if (isUnrequestedEmbeddedSymbolCp(cp)) {
            if (!containsUtf8Codepoint(yomi, cp)) {
                has_unrequested_symbol = true;
            }
        } else {
            has_non_symbol = true;
        }
    }
    return has_non_symbol && has_unrequested_symbol;
}

// Issue #27: Mozc 名字 (POS 1923) および人名後続文脈 (接尾人名 1999/2040-2041, 下の名 1922) 判定
inline constexpr bool isMozcPersonSurnamePos(
    uint16_t left_pos_id,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    return left_pos_id == cfg.mozc_pos_person_surname;
}

inline constexpr bool isMozcPersonNameFollower(
    std::string_view surface,
    uint16_t left_pos_id,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    if (left_pos_id == cfg.mozc_pos_person_suffix_core ||
        (left_pos_id >= cfg.mozc_pos_person_suffix_ext_start &&
         left_pos_id <= cfg.mozc_pos_person_suffix_ext_end)) {
        return true;
    }
    // 下の名 (POS 1922) は漢字・カタカナ表記のみ人名連結回復の対象とする
    // （平仮名の「はな」(POS 1922) 等による「植えた花」->「植田はな」誤回復を防止）
    return left_pos_id == cfg.mozc_pos_person_given && !isPureHiragana(surface);
}

inline constexpr int32_t computeSurnameNodePenalty(
    uint16_t left_pos_id,
    int16_t tok_cost,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig,
    bool is_secondary_surname_alias = false
) noexcept {
    if (!isMozcPersonSurnamePos(left_pos_id, cfg) && !is_secondary_surname_alias) {
        return 0;
    }
    int32_t pen = cfg.surname_base_penalty;
    if (tok_cost >= cfg.surname_high_cost_threshold) {
        pen += cfg.surname_high_cost_extra_penalty;
    }
    return pen;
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
    if (surface.empty() || isJapanesePunctuationPos(left_pos_id) || isSingleGreekLetter(surface)) {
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

    // 4. Issue #27: 名字ノード（POS 1923: 名詞,固有名詞,人名,姓）の過剰優先抑止
    //    ※ 人名接尾辞（さん/くん/氏）や下の名（POS 1922）が後続する人名文脈では Stage1 遷移側で回復する
    if (opts.penalize_surname && isMozcPersonSurnamePos(left_pos_id, cfg)) {
        penalty += computeSurnameNodePenalty(left_pos_id, tok_cost, cfg);
    }

    return penalty;
}

// Issue #38: 数詞 (POS 2044..2058) および助数詞接尾 (POS 2004..2017) 判定・単漢字ペナルティ回復
inline constexpr bool isMozcNumeralPos(
    uint16_t right_pos_id,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    return right_pos_id >= cfg.mozc_pos_numeral_start && right_pos_id <= cfg.mozc_pos_numeral_end;
}

inline constexpr bool isMozcCounterPos(
    uint16_t left_pos_id,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    return left_pos_id >= cfg.mozc_pos_counter_start && left_pos_id <= cfg.mozc_pos_counter_end;
}

inline constexpr int32_t computeSingleKanjiNodePenalty(
    std::string_view surface,
    int yomi_char_len,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    if (!isSingleCjkKanji(surface)) return 0;
    int32_t pen = cfg.single_kanji_base_penalty;
    if (yomi_char_len == 1) {
        pen += cfg.single_kanji_one_char_yomi_extra;
    }
    return pen;
}

// 数詞直後に接続する助数詞単漢字（例: 2個, 100円, 3話, 2026年, 4回, 2時）の単体漢字ペナルティ回復量
inline constexpr int32_t computeCounterSingleKanjiRecovery(
    uint16_t prev_right_pos_id,
    std::string_view surface,
    int yomi_char_len,
    uint16_t left_pos_id,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig
) noexcept {
    if (!isMozcNumeralPos(prev_right_pos_id, cfg) || !isMozcCounterPos(left_pos_id, cfg)) {
        return 0;
    }
    return computeSingleKanjiNodePenalty(surface, yomi_char_len, cfg);
}

// Issue #38: RerankerV2 向け後段ガードペナルティ算出。
// Stage 1 特徴量 (S1F_STAGE1_TOTAL_COST / S1F_WORD_COST_SUM / S1F_SHORT_PENALTY_COUNT) に既に反映済みの
// 通常語短単語ペナルティ (short_word_1char/2char, short_high_cost) および数詞直後の助数詞単漢字は
// 二重減算せず、学習後に追加した構造ガード（かな由来算用数字・非助数詞単漢字・短カタカナ・名字）のみ返す。
inline constexpr int32_t computeRerankerV2JapaneseGuardPenalty(
    uint16_t prev_right_pos_id,
    std::string_view surface,
    std::string_view yomi,
    int yomi_char_len,
    uint16_t left_pos_id,
    int16_t tok_cost,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig,
    bool is_secondary_surname_alias = false
) noexcept {
    if (surface.empty() || isJapanesePunctuationPos(left_pos_id) || isSingleGreekLetter(surface)) {
        return 0;
    }

    if (isPureArabicDigits(surface)) {
        return !isPureArabicDigits(yomi) ? cfg.arabic_numeral_from_kana_penalty : 0;
    }

    int32_t guard_pen = 0;

    // 非助数詞の単体漢字ガード（数詞直後の助数詞単漢字は完全免除）
    if (isSingleCjkKanji(surface) &&
        !(isMozcNumeralPos(prev_right_pos_id, cfg) && isMozcCounterPos(left_pos_id, cfg))) {
        guard_pen += computeSingleKanjiNodePenalty(surface, yomi_char_len, cfg);
    }

    // 短カタカナノイズガード（例: シテ, キルカ）
    if (yomi_char_len >= 1 && yomi_char_len <= 4 && isPureKatakana(surface)) {
        if (tok_cost >= cfg.short_katakana_high_cost_threshold) {
            guard_pen += cfg.short_katakana_high_penalty;
        } else if (tok_cost >= cfg.short_katakana_mid_cost_threshold) {
            guard_pen += cfg.short_katakana_mid_penalty;
        } else {
            guard_pen += cfg.short_katakana_base_penalty;
        }
        if (yomi_char_len == 1) {
            guard_pen += cfg.short_word_1char_penalty;
        }
    }

    // 名字ガード（人名文脈回復は呼び出し側で後続ノードにより相殺）
    guard_pen += computeSurnameNodePenalty(left_pos_id, tok_cost, cfg, is_secondary_surname_alias);

    return guard_pen;
}

// 英語辞書 (en_dict.bin) 由来ノードに対する統一スコア調整（正 = ペナルティ、負 = 非分割ボーナス）
inline constexpr int32_t computeEnglishDictNodeAdjustment(
    uint8_t tier,
    bool is_full_span,
    bool has_romaji_broken,
    bool has_uppercase,
    const NodeScoringConfig& cfg = kDefaultNodeScoringConfig,
    bool is_strict_subspan_of_longer_en = false
) noexcept {
    int32_t adj = cfg.english_dict_base_penalty;
    const bool is_ambiguous_t2 =
        (tier == kEnDictTier2Ambiguous) && !has_romaji_broken && !has_uppercase;
    if (is_ambiguous_t2) {
        adj += cfg.english_tier2_ambiguous_penalty;
    } else if (is_full_span) {
        adj += cfg.english_full_span_safe_bonus;
    }
    if (is_strict_subspan_of_longer_en) {
        adj += cfg.english_subspan_split_penalty;
    }
    return adj;
}

// -----------------------------------------------------------------------------
// Issue #22: 英語候補の名詞限定フィルタ（ゼロヒープ・constexpr 二分探索）
// 前置詞・冠詞・代名詞・接続詞・助動詞・一般動詞（非名詞）・機能副詞・日本語短文節衝突語を除外する。
// -----------------------------------------------------------------------------
namespace detail {

template <size_t N>
constexpr bool isStrictlySortedViews(const std::array<std::string_view, N>& arr) noexcept {
    for (size_t i = 1; i < N; ++i) {
        if (!(arr[i - 1] < arr[i])) return false;
    }
    return true;
}

inline constexpr auto kExcludedNonNounEnglishWords = std::to_array<std::string_view>({
    "a", "able", "about", "above", "across", "actually", "after", "again", "against",
    "alive", "all", "almost", "alone", "along", "already", "also", "although", "always",
    "am", "amid", "among", "amongst", "an", "and", "angry", "another", "any", "anybody",
    "anymore", "anyone", "anything", "anyway", "anywhere", "apparently", "approximately",
    "are", "arent", "around", "as", "asked", "asking", "at", "aware", "away",
    "badly", "barely", "basically", "be", "became", "because", "become", "becoming",
    "been", "before", "began", "begin", "beginning", "begun", "behind", "being", "believe",
    "believed", "believing", "below", "beneath", "beside", "besides", "better", "between",
    "beyond", "both", "bought", "bring", "bringing", "brought", "but", "by",
    "called", "calling", "came", "cannot", "cant", "caught", "certain", "certainly",
    "chose", "chosen", "clearly", "come", "comes", "coming", "completely", "could",
    "couldnt",
    "dake", "dame", "dare", "decided", "definitely", "demo", "describe", "described",
    "despite", "did", "didnt", "directly", "do", "does", "doesnt", "doing", "doko",
    "done", "dont", "drank", "drawn", "drew", "driven", "drove", "during",
    "each", "easily", "eaten", "either", "else", "empty", "enough", "entire", "entirely",
    "especially", "even", "eventually", "ever", "every", "everybody", "everyone",
    "everything", "everywhere", "exact", "exactly", "except", "expect", "expected",
    "explain", "explained",
    "fallen", "feel", "feeling", "feels", "fell", "felt", "few", "finally", "flew",
    "flown", "for", "forgave", "forget", "forgetting", "forgot", "forgotten",
    "fortunately", "found", "frequently", "from", "frozen", "further", "furthermore",
    "gave", "generally", "gets", "getting", "give", "given", "gives", "giving", "glad",
    "goes", "going", "gone", "gotten", "grew", "grown",
    "had", "hadnt", "happen", "happened", "happening", "happy", "hardly", "has", "hasnt",
    "have", "havent", "having", "he", "hear", "heard", "hearing", "heavy", "hence",
    "her", "here", "hers", "herself", "hidden", "highly", "him", "himself", "his", "hodo",
    "hoka", "how", "however", "hung",
    "i", "immediately", "in", "indeed", "inside", "instead", "into", "is", "isnt", "it",
    "its", "itself", "itsu",
    "just",
    "kana", "kara", "kare", "kedo", "keep", "keeping", "keeps", "kept", "knew", "know",
    "knowing", "known", "knows", "koko", "kono", "kore", "koto",
    "laid", "lain", "large", "largely", "late", "later", "leave", "leaves", "leaving",
    "left", "less", "liked", "likely", "little", "live", "lived", "lives", "living",
    "looked", "looking", "looks", "lose", "loses", "losing", "lost", "lucky",
    "made", "makes", "making", "mama", "many", "maybe", "me", "meant", "meanwhile",
    "meet", "meets", "merely", "met", "might", "mine", "mono", "more", "moreover",
    "most", "mostly", "moto", "moved", "much", "must", "my", "myself",
    "naka", "nani", "nara", "naze", "near", "nearly", "necessarily", "needed", "neither",
    "never", "nevertheless", "nice", "nobody", "none", "nonetheless", "nor", "normally",
    "nothing", "now", "nowhere",
    "obviously", "of", "off", "often", "older", "oldest", "on", "once", "only", "onto",
    "or", "originally", "other", "others", "otherwise", "ought", "our", "ours",
    "ourselves", "out", "outside", "over",
    "paid", "particularly", "perhaps", "played", "please", "poor", "possibly", "prefer",
    "preferred", "pretty", "previously", "probably", "proud", "provide", "provided",
    "providing", "purely", "putting",
    "quick", "quickly", "quiet", "quietly", "quite",
    "rapid", "rapidly", "rare", "rarely", "rather", "reach", "reached", "ready",
    "realize", "realized", "really", "receive", "received", "recent", "recently",
    "remain", "remained", "remember", "remembered", "require", "required", "ridden",
    "risen", "rode", "rose", "roughly",
    "sadly", "said", "sang", "sank", "sara", "saying", "says", "scared", "see", "seeing",
    "seem", "seemed", "seems", "seen", "sees", "seldom", "sent", "serious", "seriously",
    "several", "shaken", "shall", "she", "shone", "shot", "should", "shouldnt", "showed",
    "shown", "silly", "similar", "similarly", "simple", "simply", "since", "slept",
    "slid", "slightly", "slowly", "so", "soko", "sold", "some", "somebody", "someone",
    "something", "somewhere", "soon", "sore", "sorry", "sought", "speak", "speaking",
    "specifically", "spent", "spoke", "spoken", "stay", "stayed", "still", "stole",
    "stolen", "stood", "strange", "strict", "strictly", "strong", "strongly", "struck",
    "stupid", "such", "sudden", "suddenly", "suggest", "suggested", "suki", "sung",
    "sunk", "suppose", "supposed", "sure", "surely", "swore", "sworn",
    "take", "taken", "takes", "taking", "talked", "tall", "tame", "tara", "taught",
    "tell", "telling", "tells", "terrible", "than", "that", "the", "thee", "their",
    "theirs", "them", "themselves", "then", "there", "therefore", "these", "they",
    "thick", "thin", "think", "thinking", "thinks", "this", "those", "thou", "though",
    "thought", "threw", "through", "throughout", "thrown", "thus", "thy", "tight", "tiny",
    "tired", "to", "together", "toki", "told", "too", "took", "tore", "torn", "tough",
    "toward", "towards", "tried", "truly", "trying", "twice", "typically",
    "ugly", "unable", "under", "underneath", "understand", "understanding", "understood",
    "unfair", "unfortunately", "unless", "unlikely", "until", "unto", "unusual", "up",
    "upon", "us", "used", "useful", "using", "usual", "usually",
    "vague", "various", "vast", "versus", "very", "via",
    "want", "wanted", "wanting", "wants", "was", "wasnt", "we", "weak", "wear", "wearing",
    "weird", "well", "went", "were", "werent", "what", "whatever", "when", "whenever",
    "where", "whereas", "wherever", "whether", "which", "whichever", "while", "who",
    "whoever", "whole", "whom", "whose", "why", "wide", "widely", "wild", "will",
    "willing", "wise", "with", "within", "without", "woke", "woken", "wont", "wore",
    "worked", "worn", "worse", "worst", "worth", "would", "wouldnt", "written", "wrong",
    "wrote",
    "yet", "yori", "you", "young", "your", "yours", "yourself", "yourselves",
});
static_assert(isStrictlySortedViews(kExcludedNonNounEnglishWords),
              "kExcludedNonNounEnglishWords must be strictly sorted in ASCII ascending order");

struct RomajiMoraEntry {
    std::string_view romaji;
    std::string_view kana;
};

template <size_t N>
constexpr bool isStrictlySortedMoras(const std::array<RomajiMoraEntry, N>& arr) noexcept {
    for (size_t i = 1; i < N; ++i) {
        if (!(arr[i - 1].romaji < arr[i].romaji)) return false;
    }
    return true;
}

inline constexpr auto kStrictRomajiTable = std::to_array<RomajiMoraEntry>({
    {"-",   "\xE3\x83\xBC"}, // ー
    {"a",   "\xE3\x81\x82"}, // あ
    {"ba",  "\xE3\x81\xB0"}, // ば
    {"be",  "\xE3\x81\xB9"}, // べ
    {"bi",  "\xE3\x81\xB3"}, // び
    {"bo",  "\xE3\x81\xBC"}, // ぼ
    {"bu",  "\xE3\x81\xB6"}, // ぶ
    {"bya", "\xE3\x81\xB3\xE3\x82\x83"}, // びゃ
    {"byo", "\xE3\x81\xB3\xE3\x82\x87"}, // びょ
    {"byu", "\xE3\x81\xB3\xE3\x82\x85"}, // びゅ
    {"cha", "\xE3\x81\xA1\xE3\x82\x83"}, // ちゃ
    {"che", "\xE3\x81\xA1\xE3\x81\x87"}, // ちぇ
    {"chi", "\xE3\x81\xA1"},             // ち
    {"cho", "\xE3\x81\xA1\xE3\x82\x87"}, // ちょ
    {"chu", "\xE3\x81\xA1\xE3\x82\x85"}, // ちゅ
    {"da",  "\xE3\x81\xA0"}, // だ
    {"de",  "\xE3\x81\xA7"}, // で
    {"dhi", "\xE3\x81\xA7\xE3\x81\x83"}, // でぃ
    {"di",  "\xE3\x81\xA2"}, // ぢ
    {"do",  "\xE3\x81\xA9"}, // ど
    {"du",  "\xE3\x81\xA5"}, // づ
    {"dya", "\xE3\x81\xA2\xE3\x82\x83"}, // ぢゃ
    {"dyo", "\xE3\x81\xA2\xE3\x82\x87"}, // ぢょ
    {"dyu", "\xE3\x81\xA2\xE3\x82\x85"}, // ぢゅ
    {"e",   "\xE3\x81\x88"}, // え
    {"fa",  "\xE3\x81\xB5\xE3\x81\x81"}, // ふぁ
    {"fe",  "\xE3\x81\xB5\xE3\x81\x87"}, // ふぇ
    {"fi",  "\xE3\x81\xB5\xE3\x81\x83"}, // ふぃ
    {"fo",  "\xE3\x81\xB5\xE3\x81\x89"}, // ふぉ
    {"fu",  "\xE3\x81\xB5"}, // ふ
    {"ga",  "\xE3\x81\x8C"}, // が
    {"ge",  "\xE3\x81\x92"}, // げ
    {"gi",  "\xE3\x81\x8E"}, // ぎ
    {"go",  "\xE3\x81\x94"}, // ご
    {"gu",  "\xE3\x81\x90"}, // ぐ
    {"gya", "\xE3\x81\x8E\xE3\x82\x83"}, // ぎゃ
    {"gyo", "\xE3\x81\x8E\xE3\x82\x87"}, // ぎょ
    {"gyu", "\xE3\x81\x8E\xE3\x82\x85"}, // ぎゅ
    {"ha",  "\xE3\x81\xAF"}, // は
    {"he",  "\xE3\x81\xB8"}, // へ
    {"hi",  "\xE3\x81\xB2"}, // ひ
    {"ho",  "\xE3\x81\xBB"}, // ほ
    {"hu",  "\xE3\x81\xB5"}, // ふ
    {"hya", "\xE3\x81\xB2\xE3\x82\x83"}, // ひゃ
    {"hyo", "\xE3\x81\xB2\xE3\x82\x87"}, // ひょ
    {"hyu", "\xE3\x81\xB2\xE3\x82\x85"}, // ひゅ
    {"i",   "\xE3\x81\x84"}, // い
    {"ja",  "\xE3\x81\x98\xE3\x82\x83"}, // じゃ
    {"je",  "\xE3\x81\x98\xE3\x81\x87"}, // じぇ
    {"ji",  "\xE3\x81\x98"},             // じ
    {"jo",  "\xE3\x81\x98\xE3\x82\x87"}, // じょ
    {"ju",  "\xE3\x81\x98\xE3\x82\x85"}, // じゅ
    {"jya", "\xE3\x81\x98\xE3\x82\x83"}, // じゃ
    {"jyo", "\xE3\x81\x98\xE3\x82\x87"}, // じょ
    {"jyu", "\xE3\x81\x98\xE3\x82\x85"}, // じゅ
    {"ka",  "\xE3\x81\x8B"}, // か
    {"ke",  "\xE3\x81\x91"}, // け
    {"ki",  "\xE3\x81\x8D"}, // き
    {"ko",  "\xE3\x81\x93"}, // こ
    {"ku",  "\xE3\x81\x8F"}, // く
    {"kya", "\xE3\x81\x8D\xE3\x82\x83"}, // きゃ
    {"kyo", "\xE3\x81\x8D\xE3\x82\x87"}, // きょ
    {"kyu", "\xE3\x81\x8D\xE3\x82\x85"}, // きゅ
    {"ma",  "\xE3\x81\xBE"}, // ま
    {"me",  "\xE3\x82\x81"}, // め
    {"mi",  "\xE3\x81\xBF"}, // み
    {"mo",  "\xE3\x82\x82"}, // も
    {"mu",  "\xE3\x82\x80"}, // む
    {"mya", "\xE3\x81\xBF\xE3\x82\x83"}, // みゃ
    {"myo", "\xE3\x81\xBF\xE3\x82\x87"}, // みょ
    {"myu", "\xE3\x81\xBF\xE3\x82\x85"}, // みゅ
    {"na",  "\xE3\x81\xAA"}, // な
    {"ne",  "\xE3\x81\xAD"}, // ね
    {"ni",  "\xE3\x81\xAB"}, // に
    {"nn",  "\xE3\x82\x93"}, // ん
    {"no",  "\xE3\x81\xAE"}, // の
    {"nu",  "\xE3\x81\xAC"}, // ぬ
    {"nya", "\xE3\x81\xAB\xE3\x82\x83"}, // にゃ
    {"nyo", "\xE3\x81\xAB\xE3\x82\x87"}, // にょ
    {"nyu", "\xE3\x81\xAB\xE3\x82\x85"}, // にゅ
    {"o",   "\xE3\x81\x8A"}, // お
    {"pa",  "\xE3\x81\xB1"}, // ぱ
    {"pe",  "\xE3\x81\xBA"}, // ぺ
    {"pi",  "\xE3\x81\xB4"}, // ぴ
    {"po",  "\xE3\x81\xBD"}, // ぽ
    {"pu",  "\xE3\x81\xB7"}, // ぷ
    {"pya", "\xE3\x81\xB4\xE3\x82\x83"}, // ぴゃ
    {"pyo", "\xE3\x81\xB4\xE3\x82\x87"}, // ぴょ
    {"pyu", "\xE3\x81\xB4\xE3\x82\x85"}, // ぴゅ
    {"ra",  "\xE3\x82\x89"}, // ら
    {"re",  "\xE3\x82\x8C"}, // れ
    {"ri",  "\xE3\x82\x8A"}, // り
    {"ro",  "\xE3\x82\x8D"}, // ろ
    {"ru",  "\xE3\x82\x8B"}, // る
    {"rya", "\xE3\x82\x8A\xE3\x82\x83"}, // りゃ
    {"ryo", "\xE3\x82\x8A\xE3\x82\x87"}, // りょ
    {"ryu", "\xE3\x82\x8A\xE3\x82\x85"}, // りゅ
    {"sa",  "\xE3\x81\x95"}, // さ
    {"se",  "\xE3\x81\x9B"}, // せ
    {"sha", "\xE3\x81\x97\xE3\x82\x83"}, // しゃ
    {"she", "\xE3\x81\x97\xE3\x81\x87"}, // しぇ
    {"shi", "\xE3\x81\x97"},             // し
    {"sho", "\xE3\x81\x97\xE3\x82\x87"}, // しょ
    {"shu", "\xE3\x81\x97\xE3\x82\x85"}, // しゅ
    {"si",  "\xE3\x81\x97"}, // し
    {"so",  "\xE3\x81\x9D"}, // そ
    {"su",  "\xE3\x81\x99"}, // す
    {"sya", "\xE3\x81\x97\xE3\x82\x83"}, // しゃ
    {"syo", "\xE3\x81\x97\xE3\x82\x87"}, // しょ
    {"syu", "\xE3\x81\x97\xE3\x82\x85"}, // しゅ
    {"ta",  "\xE3\x81\x9F"}, // た
    {"te",  "\xE3\x81\xA6"}, // て
    {"thi", "\xE3\x81\xA6\xE3\x81\x83"}, // てぃ
    {"ti",  "\xE3\x81\xA1"}, // ち
    {"to",  "\xE3\x81\xA8"}, // と
    {"tsa", "\xE3\x81\xA4\xE3\x81\x81"}, // つぁ
    {"tse", "\xE3\x81\xA4\xE3\x81\x87"}, // つぇ
    {"tsi", "\xE3\x81\xA4\xE3\x81\x83"}, // つぃ
    {"tso", "\xE3\x81\xA4\xE3\x81\x89"}, // つぉ
    {"tsu", "\xE3\x81\xA4"},             // つ
    {"tu",  "\xE3\x81\xA4"}, // つ
    {"tya", "\xE3\x81\xA1\xE3\x82\x83"}, // ちゃ
    {"tyo", "\xE3\x81\xA1\xE3\x82\x87"}, // ちょ
    {"tyu", "\xE3\x81\xA1\xE3\x82\x85"}, // ちゅ
    {"u",   "\xE3\x81\x86"}, // う
    {"wa",  "\xE3\x82\x8F"}, // わ
    {"we",  "\xE3\x81\x86\xE3\x81\x87"}, // うぇ
    {"wi",  "\xE3\x81\x86\xE3\x81\x83"}, // うぃ
    {"wo",  "\xE3\x82\x92"}, // を
    {"ya",  "\xE3\x82\x84"}, // や
    {"yo",  "\xE3\x82\x88"}, // よ
    {"yu",  "\xE3\x82\x86"}, // ゆ
    {"za",  "\xE3\x81\x96"}, // ざ
    {"ze",  "\xE3\x81\x9C"}, // ぜ
    {"zi",  "\xE3\x81\x98"}, // じ
    {"zo",  "\xE3\x81\x9E"}, // ぞ
    {"zu",  "\xE3\x81\x9A"}, // ず
    {"zya", "\xE3\x81\x98\xE3\x82\x83"}, // じゃ
    {"zyo", "\xE3\x81\x98\xE3\x82\x87"}, // じょ
    {"zyu", "\xE3\x81\x98\xE3\x82\x85"}, // じゅ
});
static_assert(isStrictlySortedMoras(kStrictRomajiTable),
              "kStrictRomajiTable must be strictly sorted in ASCII ascending order");

inline constexpr std::string_view lookupStrictRomajiMora(std::string_view key) noexcept {
    size_t lo = 0;
    size_t hi = kStrictRomajiTable.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const std::string_view cur = kStrictRomajiTable[mid].romaji;
        if (cur == key) return kStrictRomajiTable[mid].kana;
        if (cur < key) lo = mid + 1u;
        else hi = mid;
    }
    return {};
}

inline constexpr bool isRomajiVowelLower(char c) noexcept {
    return c == 'a' || c == 'i' || c == 'u' || c == 'e' || c == 'o';
}

inline constexpr bool isRomajiGeminateLower(char c) noexcept {
    return c == 'k' || c == 's' || c == 't' || c == 'p' || c == 'c' ||
           c == 'g' || c == 'z' || c == 'd' || c == 'b' || c == 'j' ||
           c == 'h' || c == 'm' || c == 'f' || c == 'r';
}

inline constexpr bool isInvalidLeadingKanaCp(uint32_t cp) noexcept {
    return cp == 0x3041u || cp == 0x3043u || cp == 0x3045u || cp == 0x3047u ||
           cp == 0x3049u || cp == 0x3063u || cp == 0x3083u || cp == 0x3085u ||
           cp == 0x3087u || cp == 0x308Eu || cp == 0x3093u || cp == 0x30FCu;
}

} // namespace detail

// 非名詞（冠詞・前置詞・代名詞・接続詞・助動詞・一般動詞・機能副詞・日本語短文節衝突語）かを O(log N) ゼロヒープ判定
inline constexpr bool isExcludedNonNounEnglishWord(std::string_view lower_key) noexcept {
    if (lower_key.empty()) return true;
    size_t lo = 0;
    size_t hi = detail::kExcludedNonNounEnglishWords.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const std::string_view cur = detail::kExcludedNonNounEnglishWords[mid];
        if (cur == lower_key) return true;
        if (cur < lower_key) lo = mid + 1u;
        else hi = mid;
    }
    return false;
}

// 英語辞書 / BIO Tagger 共通の名詞限定フィルタ（大文字略語 kEnFlagCaseSensitiveOnly は許可）
inline constexpr bool isAllowedEnglishNounCandidate(
    std::string_view lower_key,
    uint8_t en_flags,
    bool has_uppercase
) noexcept {
    if (lower_key.empty()) return false;
    if ((en_flags & kEnFlagCaseSensitiveOnly) != 0u) {
        return has_uppercase;
    }
    if (lower_key.size() <= 2u) {
        return false;
    }
    return !isExcludedNonNounEnglishWord(lower_key);
}

// ゼロヒープ・厳格ローマ字→ひらがな変換（1 文字でも破綻すれば false を返し、先頭の っ/ん/小文字/ー も拒否する）
inline constexpr bool convertRomajiStrictToKanaFixed(
    std::string_view romaji,
    char* out_buf,
    size_t out_cap,
    size_t& out_len,
    bool allow_trailing_n = true
) noexcept {
    out_len = 0;
    if (romaji.empty() || out_buf == nullptr || out_cap == 0u) {
        return false;
    }

    auto appendSv = [&](std::string_view sv) noexcept -> bool {
        if (out_len + sv.size() > out_cap) return false;
        for (size_t k = 0; k < sv.size(); ++k) {
            out_buf[out_len + k] = sv[k];
        }
        out_len += sv.size();
        return true;
    };

    size_t i = 0;
    while (i < romaji.size()) {
        const unsigned char uc = static_cast<unsigned char>(romaji[i]);
        if (!((uc >= 'a' && uc <= 'z') || uc == '-' || uc == '\'')) {
            out_len = 0;
            return false;
        }
        const char c = static_cast<char>(uc);

        // 1. 3文字 -> 2文字 -> 1文字の最長モーラ一致
        bool matched = false;
        for (size_t mlen = 3u; mlen >= 1u; --mlen) {
            if (i + mlen > romaji.size()) continue;
            const std::string_view kana = detail::lookupStrictRomajiMora(romaji.substr(i, mlen));
            if (!kana.empty()) {
                if (!appendSv(kana)) {
                    out_len = 0;
                    return false;
                }
                i += mlen;
                matched = true;
                break;
            }
        }
        if (matched) continue;

        // 2. 撥音 'n'（直後が母音/y/n 以外の文字、または n'、または末尾 n）
        if (c == 'n') {
            if (i + 1u == romaji.size()) {
                if (!allow_trailing_n || !appendSv("\xE3\x82\x93")) {
                    out_len = 0;
                    return false;
                }
                ++i;
                continue;
            }
            const char nxt = romaji[i + 1u];
            if (nxt == '\'') {
                if (!appendSv("\xE3\x82\x93")) {
                    out_len = 0;
                    return false;
                }
                i += 2u;
                continue;
            }
            if (!detail::isRomajiVowelLower(nxt) && nxt != 'y' && nxt != 'n') {
                if (!appendSv("\xE3\x82\x93")) {
                    out_len = 0;
                    return false;
                }
                ++i;
                continue;
            }
        }

        // 3. 促音（同一子音連続: kk/ss/tt/pp 等、直後に有効モーラが続く場合）
        if (i + 1u < romaji.size() && c == romaji[i + 1u] && detail::isRomajiGeminateLower(c)) {
            if (!appendSv("\xE3\x81\xA3")) {
                out_len = 0;
                return false;
            }
            ++i;
            continue;
        }

        out_len = 0;
        return false;
    }

    if (out_len == 0u) return false;
    size_t pos = 0;
    const uint32_t first_cp = decodeUtf8Codepoint(std::string_view(out_buf, out_len), pos);
    if (detail::isInvalidLeadingKanaCp(first_cp)) {
        out_len = 0;
        return false;
    }
    return true;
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
