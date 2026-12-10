#pragma once

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/romaji_converter.hpp"
#include <cstdint>
#include <string>
#include <string_view>

namespace mokz {

// INPUTTING 状態における非破壊の入力意図分類（表示切替・Space 即確定・記号保護に使用）
enum class InputIntent : uint8_t {
    LikelyJapanese   = 0, // 通常ひらがな表示・通常変換
    Ambiguous        = 1, // Tier 2 英語語彙一致・破綻なし (take/sudo/make/note): ひらがな維持・Space はラティス変換
    MixedEnJaPreview = 2, // 先頭 [0, k) が en_dict Tier 1 一致 + 残り [k, N) が破綻なし助詞/かな: "GitHubに" プレビュー
    LikelyEnglish    = 3, // ローマ字破綻 / 大文字 / Tier 1 完全一致 / 連続英文中 / 識別子記号: 英語プレビュー
};

struct IntentEvaluation {
    InputIntent intent             = InputIntent::LikelyJapanese;
    bool        canImmediateCommit = false; // Space 押下時に変換窓を出さず commitSurface + " " で即確定できるか
    std::string displayText;                // 非破壊プレエディット表示文字列
    std::string commitSurface;              // Space 即確定時の英語表記
};

class InputIntentEvaluator {
public:
    static bool isPureAsciiPrintable(std::string_view s) noexcept {
        if (s.empty()) return false;
        for (unsigned char c : s) {
            if (c < 0x21u || c > 0x7Eu) return false;
        }
        return true;
    }

    static bool isAsciiAlphaNum(char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    }

    // Issue #17: '.' または ',' が「直前と直後の両方が英数字で挟まれる」条件を満たさない位置に
    // 1 つでも出現するか判定する（文末の "github." / "githubni." / "Python," や日本語混在長文を検出）。
    static bool hasUnenclosedAsciiPunct(std::string_view raw) noexcept {
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '.' || raw[i] == ',') {
                const bool enclosed =
                    (i > 0 && i + 1 < raw.size() &&
                     isAsciiAlphaNum(raw[i - 1]) && isAsciiAlphaNum(raw[i + 1]));
                if (!enclosed) {
                    return true;
                }
            }
        }
        return false;
    }

    static bool isIdentifierLike(std::string_view raw) noexcept {
        if (raw.size() < 2) return false;
        bool hasAlpha = false;
        bool hasUnderscore = false;
        bool hasInternalDotOrSlash = false;
        for (size_t i = 0; i < raw.size(); ++i) {
            const char c = raw[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
                hasAlpha = true;
            } else if (c == '_') {
                hasUnderscore = true;
            } else if ((c == '.' || c == '/' || c == ':') && i > 0 && i + 1 < raw.size()) {
                // 例: main.cpp, dir/file, std::vec のように前後が識別子文字で挟まれた記号
                const char prev = raw[i - 1];
                const char next = raw[i + 1];
                const bool prevOk = (prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') ||
                                    (prev >= '0' && prev <= '9') || prev == '_';
                const bool nextOk = (next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') ||
                                    (next >= '0' && next <= '9') || next == '_';
                if (prevOk && nextOk) hasInternalDotOrSlash = true;
            }
        }
        return hasAlpha && (hasUnderscore || hasInternalDotOrSlash);
    }

    // 末尾に日本語助詞・機能語（ni/no/de/wo/wa/ha/ga/to/mo/he/kara/made/desu/suru/shita/shite/da）の
    // 分割余地があるかを判定（例: my_funcwo -> true, mokz_core -> false, main.cpp -> false）
    static bool hasTrailingJapaneseParticleRoom(std::string_view raw) noexcept {
        if (raw.size() < 5) return false;
        static constexpr std::string_view kSuffixes[] = {
            "shita", "shite", "desu", "suru", "kara", "made", "yori", "dake",
            "ni", "no", "de", "wo", "wa", "ha", "ga", "to", "mo", "he", "da",
        };
        auto endsWithLower = [&](std::string_view suf) noexcept {
            if (raw.size() <= suf.size() + 2) return false;
            const size_t off = raw.size() - suf.size();
            for (size_t i = 0; i < suf.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(raw[off + i]);
                const char lo = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
                if (lo != suf[i]) return false;
            }
            return true;
        };
        for (const auto suf : kSuffixes) {
            if (endsWithLower(suf)) return true;
        }
        return false;
    }

    static bool startsWithJapaneseFunctionalKana(std::string_view kana) noexcept {
        static constexpr std::string_view kPrefixes[] = {
            "に", "の", "で", "を", "は", "が", "と", "へ", "も", "か", "や", "よ", "ね", "な",
            "だ", "です", "から", "まで", "より", "だけ", "など", "する", "し", "さ", "せ",
            "。", "、",
        };
        for (const auto p : kPrefixes) {
            if (kana.size() >= p.size() && kana.compare(0, p.size(), p) == 0) {
                return true;
            }
        }
        return false;
    }

    static IntentEvaluation evaluate(
        const EngineRuntime& runtime,
        const DualBufferView& dualView,
        const std::string& defaultDisplayText,
        int charPos,
        bool tempAsciiMode,
        bool lastCommitWasAsciiSpace)
    {
        IntentEvaluation res{};
        res.intent             = InputIntent::LikelyJapanese;
        res.canImmediateCommit = false;
        res.displayText        = defaultDisplayText;

        if (tempAsciiMode) {
            return res;
        }

        const size_t nChars = dualView.kanaCharCount();
        // カーソルが末尾以外にある途中編集時は通常かな表示を維持
        if (charPos != static_cast<int>(nChars)) {
            return res;
        }

        const std::string_view confirmedRaw = dualView.rawAscii();
        const std::string_view pendingRaw   = dualView.pendingRawAscii();
        if (confirmedRaw.empty() && pendingRaw.empty()) {
            return res;
        }

        // 先頭に日本語（raw_start == raw_end の非 ASCII 変換済み文字）が含まれる場合は通常日本語扱い
        for (size_t i = 0; i < nChars; ++i) {
            const auto& m = dualView.metaAt(i);
            if (m.raw_start == m.raw_end) {
                return res;
            }
        }

        std::string fullRaw;
        fullRaw.reserve(confirmedRaw.size() + pendingRaw.size());
        fullRaw.append(confirmedRaw);
        fullRaw.append(pendingRaw);
        if (!isPureAsciiPrintable(fullRaw)) {
            return res;
        }

        const bool hasEnDict = runtime.enginesReady() && runtime.stage1().hasEnDict();
        const std::string_view pendingAsc = dualView.pendingAscii();
        bool pendingBroken = false;
        if (pendingAsc.size() >= 2) {
            static const RomajiConverter kStaticRomajiCheck;
            pendingBroken = !kStaticRomajiCheck.isValidPendingPrefix(pendingAsc);
        }
        const bool hasBroken = dualView.hasRomajiBrokenInRange(0, nChars) || pendingBroken;
        bool hasUpper = false;
        for (char c : fullRaw) {
            if (c >= 'A' && c <= 'Z') { hasUpper = true; break; }
        }
        const bool unenclosedPunct = hasUnenclosedAsciiPunct(fullRaw);
        const bool isIdent = !unenclosedPunct && isIdentifierLike(fullRaw);

        // en_dict 未ロードかつ英文連続入力でも識別子でもない場合は v1 完全互換（LikelyJapanese）
        if (!hasEnDict && !lastCommitWasAsciiSpace && !isIdent) {
            return res;
        }

        // 1. en_dict 完全一致判定
        if (hasEnDict) {
            const auto exact = runtime.stage1().lookupEnDictExact(fullRaw);
            if (exact.found) {
                const std::string canon = exact.canonical.empty()
                                              ? fullRaw
                                              : std::string(exact.canonical);
                if (exact.tier == hp_ime::kEnDictTier1Safe) {
                    res.intent             = InputIntent::LikelyEnglish;
                    res.displayText        = canon;
                    res.commitSurface      = canon;
                    res.canImmediateCommit = true;
                    return res;
                }
                // Tier 2 語 (take, sudo, make, note, piano, potato, NAT 等)
                if (hasUpper || lastCommitWasAsciiSpace) {
                    res.intent             = InputIntent::LikelyEnglish;
                    res.displayText        = canon;
                    res.commitSurface      = canon;
                    res.canImmediateCommit = true;
                    return res;
                }
                // ローマ字破綻なし・大文字なしの Tier 2 -> Ambiguous（ひらがな維持・Space はラティス競合）
                if (!hasBroken) {
                    res.intent             = InputIntent::Ambiguous;
                    res.displayText        = defaultDisplayText;
                    res.canImmediateCommit = false;
                    return res;
                }
            }
        }

        // 2. MixedEnJaPreview: 先頭 [0, k) が en_dict Tier 1 一致 + 残りが破綻ゼロの助詞/かな
        if (hasEnDict) {
            const auto pref = runtime.stage1().lookupEnDictLongestPrefix(fullRaw, /*tier1_only=*/true);
            if (pref.found && pref.match_len >= 4 && pref.match_len < fullRaw.size()) {
                const std::string_view tailRaw = std::string_view(fullRaw).substr(pref.match_len);
                // tailRaw を単体 RomajiConverter で非破壊変換し、破綻ゼロの助詞系か判定
                RomajiConverter tailConv;
                std::string tailKana;
                bool tailBroken = false;
                for (char c : tailRaw) {
                    auto r = tailConv.feedWithUnits(c);
                    for (const auto& u : r.units) {
                        if (u.romajiBroken) { tailBroken = true; break; }
                        tailKana += u.kana;
                    }
                    if (tailBroken) break;
                }
                if (!tailBroken) {
                    const std::string& tailPending = tailConv.pending();
                    const bool validPendingOnly =
                        tailKana.empty() && (tailPending == "n" || tailPending == "w" || tailPending == "sh");
                    const bool validKanaPrefix =
                        !tailKana.empty() && startsWithJapaneseFunctionalKana(tailKana);
                    if (validPendingOnly || validKanaPrefix) {
                        std::string preview;
                        if (!pref.canonical.empty()) {
                            preview.assign(pref.canonical.data(), pref.canonical.size());
                        } else {
                            preview.assign(fullRaw.data(), pref.match_len);
                        }
                        preview += tailKana;
                        preview += tailPending;

                        res.intent             = InputIntent::MixedEnJaPreview;
                        res.displayText        = std::move(preview);
                        res.canImmediateCommit = false;
                        return res;
                    }
                }
            }
        }

        // 3. 連続英文入力中（直前確定が半角英字＋スペース: "I use mokz " 等）
        if (lastCommitWasAsciiSpace && !unenclosedPunct) {
            res.intent             = InputIntent::LikelyEnglish;
            res.displayText        = fullRaw;
            res.commitSurface      = fullRaw;
            res.canImmediateCommit = true;
            return res;
        }

        // 4. 明示的識別子（_ や内部 . / : を含む: main.cpp, mokz_core, my_funcwo 等）
        if (isIdent) {
            res.intent        = InputIntent::LikelyEnglish;
            res.displayText   = fullRaw;
            res.commitSurface = fullRaw;
            // 末尾に助詞分割余地（例: my_funcwo）がある場合は即コミットせず Stage1 + BIO Tagger へ流す
            res.canImmediateCommit = !hasTrailingJapaneseParticleRoom(fullRaw);
            return res;
        }

        // 5. ローマ字破綻あり（en_dict ロード時のみ有効）または大文字混入
        if (!unenclosedPunct && ((hasEnDict && hasBroken) || hasUpper)) {
            res.intent             = InputIntent::LikelyEnglish;
            res.displayText        = fullRaw;
            res.commitSurface      = fullRaw;
            // en_dict 未一致の通常小文字破綻語（githubs / mokzni / arclightde / タイポ等）は
            // Space でラティス競合・BIO Tagger 変換へ流す（即コミットしない）
            res.canImmediateCommit = false;
            return res;
        }

        return res;
    }
};

} // namespace mokz
