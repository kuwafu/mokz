#pragma once

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/symbol_dict.hpp"
#include <cstdint>
#include <string>
#include <string_view>

namespace mokz {

// INPUTTING（状態 α）における非破壊の入力意図分類（局所英語プレビュー・記号保護に使用）
enum class InputIntent : uint8_t {
    LikelyJapanese   = 0, // 通常ひらがな表示・通常変換（途中子音残し・タイポも局所保持）
    Ambiguous        = 1, // Tier 2 英語語彙一致・破綻なし (node/sudo/make) や高優先度記号読み (arufa): ひらがな維持
    MixedEnJaPreview = 2, // 局所英語名詞（文頭・文中）＋前後日本語ひらがな混在プレビュー ("GitHubに" / "きょうLinux" 等)
    LikelyEnglish    = 3, // 全スパン Tier 1 英語名詞一致 / 英語派生形 / 単独識別子: 英語プレビュー（Space は必ず α -> β）
};

struct IntentEvaluation {
    InputIntent intent             = InputIntent::LikelyJapanese;
    bool        canImmediateCommit = false; // Issue #24: 状態 α の Space 即確定は完全廃止（常に false）
    std::string displayText;                // 非破壊プレエディット表示文字列（先行ひらがなを巻き戻さない）
    std::string commitSurface;              // 英語表記（Enter 確定・補助用途）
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

    static bool isPureAsciiAlpha(std::string_view s) noexcept {
        if (s.empty()) return false;
        for (char c : s) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return false;
        }
        return true;
    }

    static bool hasAsciiUpper(std::string_view s) noexcept {
        for (char c : s) {
            if (c >= 'A' && c <= 'Z') return true;
        }
        return false;
    }

    static bool startsWithJapaneseReturnKana(
        const EngineRuntime& runtime,
        std::string_view kanaFromNext,
        std::string_view tailRaw) noexcept
    {
        if (kanaFromNext.empty()) return false;
        if (runtime.enginesReady() && runtime.stage1().hasEnDict() &&
            !tailRaw.empty() && runtime.stage1().lookupEnDictExact(tailRaw).found) {
            return false;
        }
        size_t pos = 0;
        const uint32_t firstCp = KanaUtils::decodeUtf8(kanaFromNext, pos);
        if (pos == 0) return false;
        if (KanaUtils::isJapanesePunctuationOrSymbol(firstCp)) {
            return true;
        }
        // ひらがな（ー 含む）で始まり、先頭文字が日本語辞書前方一致すれば有効な日本語戻り目
        const bool isHira = (firstCp >= 0x3041u && firstCp <= 0x3096u) || firstCp == 0x30FCu;
        if (!isHira) return false;
        return !runtime.enginesReady() ||
               runtime.stage1().hasJapaneseDictPrefix(kanaFromNext.substr(0, pos));
    }

    static bool convertTailToJapanesePreview(
        const EngineRuntime& runtime,
        std::string_view tailRaw,
        std::string& outKana,
        std::string& outPending)
    {
        outKana.clear();
        outPending.clear();
        if (tailRaw.empty()) return false;
        if (runtime.enginesReady() && runtime.stage1().hasEnDict() &&
            runtime.stage1().lookupEnDictExact(tailRaw).found) {
            return false;
        }
        if (tailRaw == "n" || tailRaw == "w" || tailRaw == "sh") {
            outPending.assign(tailRaw.data(), tailRaw.size());
            return true;
        }
        char kanaBuf[128];
        size_t kanaLen = 0;
        if (!hp_ime::convertRomajiStrictToKanaFixed(tailRaw, kanaBuf, sizeof(kanaBuf), kanaLen, true) ||
            kanaLen == 0) {
            return false;
        }
        const std::string_view kanaView(kanaBuf, kanaLen);
        size_t firstEnd = 0;
        (void)KanaUtils::decodeUtf8(kanaView, firstEnd);
        if (firstEnd == 0) return false;
        if (runtime.enginesReady() &&
            !runtime.stage1().hasJapaneseDictPrefix(kanaView.substr(0, firstEnd))) {
            return false;
        }
        outKana.assign(kanaBuf, kanaLen);
        return true;
    }

    static IntentEvaluation evaluate(
        const EngineRuntime& runtime,
        const DualBufferView& dualView,
        const std::string& defaultDisplayText,
        int charPos,
        bool tempAsciiMode,
        bool lastCommitWasAsciiSpace)
    {
        (void)lastCommitWasAsciiSpace;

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

        std::string fullRaw;
        fullRaw.reserve(confirmedRaw.size() + pendingRaw.size());
        fullRaw.append(confirmedRaw);
        fullRaw.append(pendingRaw);

        const bool hasEnDict = runtime.enginesReady() && runtime.stage1().hasEnDict();
        const std::string_view pendingAsc = dualView.pendingAscii();
        bool pendingBroken = false;
        if (pendingAsc.size() >= 2) {
            static const RomajiConverter kStaticRomajiCheck;
            pendingBroken = !kStaticRomajiCheck.isValidPendingPrefix(pendingAsc);
        }

        // 先頭から生 ASCII 由来文字のみで、単独識別子（main.cpp / mokz_core / foo.bar 等）の場合は
        // 英語プレビューを表示する（先行に非 ASCII かなが既にある場合は巻き戻さない）。
        bool allFromRaw = (nChars > 0 || !pendingRaw.empty());
        for (size_t i = 0; i < nChars; ++i) {
            const auto& m = dualView.metaAt(i);
            if (m.raw_start == m.raw_end) {
                allFromRaw = false;
                break;
            }
        }
        const bool pureAsciiRaw    = isPureAsciiPrintable(fullRaw);
        const bool unenclosedPunct = pureAsciiRaw && hasUnenclosedAsciiPunct(fullRaw);
        const bool isIdent         = allFromRaw && pureAsciiRaw && !unenclosedPunct && isIdentifierLike(fullRaw);

        if (isIdent) {
            res.intent             = InputIntent::LikelyEnglish;
            res.displayText        = fullRaw;
            res.commitSurface      = fullRaw;
            res.canImmediateCommit = false;
            return res;
        }

        if (!hasEnDict) {
            return res;
        }

        // Issue #24: 全文ローマ字巻き戻しを完全廃止し、左から右へ局所英語名詞のみを非破壊置換する。
        // 途中の未確定子音やタイポ（例: きょうk / にっぽんx / てすとtr / きょうはgてすと）で
        // 先行のひらがなをローマ字へ巻き戻さず、英語名詞＋日本語戻り目（例: きょうLinux / Linuxを）を局所保持する。
        const std::string_view kanaText = dualView.kanaText();
        std::string localDisplay;
        localDisplay.reserve(defaultDisplayText.size() + 16);

        bool matchedAnyEnglish = false;
        bool wholeEnglish      = false;
        bool consumedToEnd     = false;

        size_t i           = 0;
        size_t curKanaByte = 0;
        while (i < nChars) {
            const auto& m = dualView.metaAt(i);
            const bool canStartEnglish =
                dualView.isValidBoundary(i) &&
                m.raw_end > m.raw_start &&
                (m.flags & FLAG_EXPLICIT_ASCII) == 0u &&
                m.raw_start < fullRaw.size();

            if (canStartEnglish) {
                const size_t rawStart = m.raw_start;
                const std::string_view subRaw = std::string_view(fullRaw).substr(rawStart);
                const char firstRaw = subRaw.empty() ? '\0' : subRaw[0];
                const bool startsAsciiAlpha =
                    (firstRaw >= 'a' && firstRaw <= 'z') || (firstRaw >= 'A' && firstRaw <= 'Z');

                if (startsAsciiAlpha && (i == 0 || subRaw.size() >= 4u)) {
                    const std::string_view kanaSub = kanaText.substr(curKanaByte);
                    const bool subHasBroken =
                        dualView.hasRomajiBrokenInRange(i, nChars) || pendingBroken;
                    const bool subHasUpper = hasAsciiUpper(subRaw);

                    // 1. 局所末尾までの en_dict 完全一致判定
                    const auto exact = runtime.stage1().lookupEnDictExact(subRaw);
                    if (exact.found) {
                        // Issue #23: 破綻なし・大文字なしの高優先度記号／ギリシア文字読み (arufa -> あるふぁ) は保護
                        const bool protectedSymbol =
                            !subHasBroken && !subHasUpper && pendingRaw.empty() &&
                            SymbolDict::lookupView(kanaSub).highPriority;
                        if (protectedSymbol) {
                            if (i == 0 && !matchedAnyEnglish) {
                                res.intent             = InputIntent::Ambiguous;
                                res.displayText        = defaultDisplayText;
                                res.canImmediateCommit = false;
                                return res;
                            }
                        } else if (exact.tier == hp_ime::kEnDictTier1Safe) {
                            const std::string_view canon =
                                exact.canonical.empty() ? subRaw : exact.canonical;
                            localDisplay.append(canon.data(), canon.size());
                            matchedAnyEnglish = true;
                            if (i == 0) {
                                wholeEnglish = true;
                            }
                            consumedToEnd = true;
                            break;
                        } else if (i == 0 && !matchedAnyEnglish && !subHasBroken && !subHasUpper) {
                            // Tier 2 曖昧語 (node / sudo / make): ひらがな維持・Ambiguous
                            res.intent             = InputIntent::Ambiguous;
                            res.displayText        = defaultDisplayText;
                            res.canImmediateCommit = false;
                            return res;
                        }
                    }

                    // 2. 最長 Tier 1 英語名詞＋日本語戻り目（または Trie 途切れ時の短い ASCII 語尾）
                    if (subRaw.size() >= 4u) {
                        const bool hasLongerEnPrefix = runtime.stage1().hasAllowedEnDictPrefix(subRaw);
                        const auto pref = runtime.stage1().lookupEnDictLongestPrefix(subRaw, /*tier1_only=*/true);
                        if (pref.found && pref.match_len >= 4u && pref.match_len < subRaw.size()) {
                            const std::string_view canon =
                                pref.canonical.empty() ? subRaw.substr(0, pref.match_len) : pref.canonical;
                            const size_t enEndRaw = rawStart + pref.match_len;
                            const std::string_view tailRaw = subRaw.substr(pref.match_len);

                            // 2-a. enEndRaw が後続のかな文字境界と綺麗に一致する場合（例: linuxwo -> Linux + を）:
                            //      複合語前方一致（linuxworld 等）の有無に関わらずモーラ途中分断が起きないため、
                            //      英語名詞のみ局所置換し後続の日本語ひらがな（およびさらなる英語名詞）を維持する。
                            size_t nextIdx  = nChars;
                            size_t nextByte = curKanaByte;
                            for (size_t k = i; k < nChars; ++k) {
                                if (k > i && dualView.isValidBoundary(k) &&
                                    dualView.metaAt(k).raw_start == enEndRaw) {
                                    nextIdx = k;
                                    break;
                                }
                                (void)KanaUtils::decodeUtf8(kanaText, nextByte);
                            }

                            if (nextIdx < nChars &&
                                startsWithJapaneseReturnKana(runtime, kanaText.substr(nextByte), tailRaw)) {
                                localDisplay.append(canon.data(), canon.size());
                                matchedAnyEnglish = true;
                                i                 = nextIdx;
                                curKanaByte       = nextByte;
                                continue;
                            }

                            // 2-b. enEndRaw が確定済み末尾（pendingRaw 境界: githubn / linuxw）に一致、
                            //      または Trie 前方一致が途切れた後のモーラ途中にある場合
                            const bool cleanPendingBoundary =
                                (enEndRaw == confirmedRaw.size()) &&
                                (tailRaw == "n" || tailRaw == "w" || tailRaw == "sh");
                            if (cleanPendingBoundary || !hasLongerEnPrefix) {
                                std::string tailKana;
                                std::string tailPending;
                                if (convertTailToJapanesePreview(runtime, tailRaw, tailKana, tailPending)) {
                                    localDisplay.append(canon.data(), canon.size());
                                    localDisplay += tailKana;
                                    localDisplay += tailPending;
                                    matchedAnyEnglish = true;
                                    consumedToEnd     = true;
                                    break;
                                }
                            }

                            // 2-c. Trie 途切れ後の英語名詞直後の短い純 ASCII 語尾（例: githubs の複数形 's' 等）は
                            //      当該英語トークン区間のみ生 ASCII 保持（先行ひらがなは巻き戻さない）
                            if (!hasLongerEnPrefix && isPureAsciiAlpha(tailRaw) && tailRaw.size() <= 3u) {
                                localDisplay.append(subRaw.data(), subRaw.size());
                                matchedAnyEnglish = true;
                                if (i == 0) {
                                    wholeEnglish = true;
                                }
                                consumedToEnd = true;
                                break;
                            }
                        }
                    }
                }
            }

            // 英語名詞に該当しないかな・未確定子音・記号はそのまま 1 文字ずつ保持
            const size_t charStart = curKanaByte;
            (void)KanaUtils::decodeUtf8(kanaText, curKanaByte);
            localDisplay.append(kanaText.data() + charStart, curKanaByte - charStart);
            ++i;
        }

        if (!consumedToEnd && !pendingAsc.empty()) {
            localDisplay.append(pendingAsc.data(), pendingAsc.size());
        }

        if (!matchedAnyEnglish) {
            return res;
        }

        res.displayText        = std::move(localDisplay);
        res.canImmediateCommit = false;
        if (wholeEnglish) {
            res.intent        = InputIntent::LikelyEnglish;
            res.commitSurface = res.displayText;
        } else {
            res.intent = InputIntent::MixedEnJaPreview;
        }
        return res;
    }
};

} // namespace mokz
