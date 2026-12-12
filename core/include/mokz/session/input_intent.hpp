#pragma once

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/symbol_dict.hpp"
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

    // 識別子（my_funcwo 等）の末尾に日本語ローマ字戻り目の余地があるか構造判定（ハードコード助詞不使用）
    static bool hasTrailingJapaneseRomajiRoom(
        const EngineRuntime& runtime,
        std::string_view raw) noexcept
    {
        if (raw.size() < 5) return false;
        // 最後の識別子記号（_ / . / / / :）以降を取り出し、英語名詞そのものでなければ末尾ローマ字成立を確認
        size_t segStart = 0;
        for (size_t i = raw.size(); i > 0; --i) {
            const char c = raw[i - 1];
            if (c == '_' || c == '.' || c == '/' || c == ':') {
                segStart = i;
                break;
            }
        }
        const std::string_view tailSeg = raw.substr(segStart);
        if (tailSeg.size() < 3) return false;
        if (runtime.enginesReady() && runtime.stage1().hasEnDict() &&
            runtime.stage1().lookupEnDictExact(tailSeg).found) {
            return false;
        }
        // 末尾 2..6 文字が厳格ローマ字変換可能かつ日本語辞書に成立するか（例: my_funcwo -> "wo" -> "を"）
        const size_t maxProbe = std::min<size_t>(tailSeg.size() - 1u, 6u);
        for (size_t len = 2u; len <= maxProbe; ++len) {
            const std::string_view suf = tailSeg.substr(tailSeg.size() - len);
            char kanaBuf[32];
            size_t kanaLen = 0;
            if (!hp_ime::convertRomajiStrictToKanaFixed(suf, kanaBuf, sizeof(kanaBuf), kanaLen, false)) {
                continue;
            }
            if (!runtime.enginesReady() ||
                runtime.stage1().hasJapaneseDictPrefix(std::string_view(kanaBuf, kanaLen))) {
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
                // Issue #23: ローマ字破綻なし・大文字なし・非連続英文で、変換後のかなが
                // 高優先度記号／ギリシア文字読み（例: "arufa" -> "あるふぁ" -> α/Α）に一致する場合は
                // 英語即確定にせず Ambiguous としてかな表示・日本語ラティス変換へ流す
                if (!hasBroken && !hasUpper && !lastCommitWasAsciiSpace && pendingRaw.empty() &&
                    SymbolDict::lookupView(defaultDisplayText).highPriority) {
                    res.intent             = InputIntent::Ambiguous;
                    res.displayText        = defaultDisplayText;
                    res.canImmediateCommit = false;
                    return res;
                }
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

        // 2. MixedEnJaPreview: 先頭 [0, k) が en_dict Tier 1 名詞一致（Trie 前方一致途切れ後）+
        //    残余が英語名詞ではなく破綻ゼロの日本語辞書一致かな（ハードコード助詞不使用）
        if (hasEnDict && !runtime.stage1().hasAllowedEnDictPrefix(fullRaw)) {
            const auto pref = runtime.stage1().lookupEnDictLongestPrefix(fullRaw, /*tier1_only=*/true);
            if (pref.found && pref.match_len >= 4 && pref.match_len < fullRaw.size()) {
                const std::string_view tailRaw = std::string_view(fullRaw).substr(pref.match_len);
                const bool tailIsEnNoun = runtime.stage1().lookupEnDictExact(tailRaw).found;
                if (!tailIsEnNoun) {
                    // tailRaw を単体 RomajiConverter で非破壊変換し、破綻ゼロかつ日本語辞書に成立するか判定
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
                            !tailKana.empty() && runtime.stage1().hasJapaneseDictPrefix(tailKana);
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
            // 末尾に日本語戻り目の分割余地（例: my_funcwo）がある場合は即コミットせず Stage1 + BIO Tagger へ流す
            res.canImmediateCommit = !hasTrailingJapaneseRomajiRoom(runtime, fullRaw);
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
