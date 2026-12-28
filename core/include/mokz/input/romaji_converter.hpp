#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace mokz {

namespace detail {

struct RomajiEntry {
    std::string_view romaji;
    std::string_view kana;
};

inline constexpr auto buildSortedRomajiTable() noexcept {
    auto entries = std::to_array<RomajiEntry>({
        // 基本母音・清音・濁音・半濁音
        {"a", "あ"}, {"i", "い"}, {"u", "う"}, {"e", "え"}, {"o", "お"},
        {"ka", "か"}, {"ki", "き"}, {"ku", "く"}, {"ke", "け"}, {"ko", "こ"},
        {"ga", "が"}, {"gi", "ぎ"}, {"gu", "ぐ"}, {"ge", "げ"}, {"go", "ご"},
        {"sa", "さ"}, {"si", "し"}, {"su", "す"}, {"se", "せ"}, {"so", "そ"},
        {"shi", "し"},
        {"za", "ざ"}, {"zi", "じ"}, {"zu", "ず"}, {"ze", "ぜ"}, {"zo", "ぞ"},
        {"ji", "じ"},
        {"ta", "た"}, {"ti", "ち"}, {"tu", "つ"}, {"te", "て"}, {"to", "と"},
        {"chi", "ち"}, {"tsu", "つ"},
        {"da", "だ"}, {"di", "ぢ"}, {"du", "づ"}, {"de", "で"}, {"do", "ど"},
        {"na", "な"}, {"ni", "に"}, {"nu", "ぬ"}, {"ne", "ね"}, {"no", "の"},
        {"nn", "ん"}, {"xn", "ん"},
        {"ha", "は"}, {"hi", "ひ"}, {"hu", "ふ"}, {"he", "へ"}, {"ho", "ほ"},
        {"fu", "ふ"},
        {"ba", "ば"}, {"bi", "び"}, {"bu", "ぶ"}, {"be", "べ"}, {"bo", "ぼ"},
        {"pa", "ぱ"}, {"pi", "ぴ"}, {"pu", "ぷ"}, {"pe", "ぺ"}, {"po", "ぽ"},
        {"ma", "ま"}, {"mi", "み"}, {"mu", "む"}, {"me", "め"}, {"mo", "も"},
        {"ya", "や"}, {"yu", "ゆ"}, {"yo", "よ"},
        {"ra", "ら"}, {"ri", "り"}, {"ru", "る"}, {"re", "れ"}, {"ro", "ろ"},
        {"wa", "わ"}, {"wi", "うぃ"}, {"we", "うぇ"}, {"wo", "を"},

        // 拗音・外来音
        {"kya", "きゃ"}, {"kyu", "きゅ"}, {"kyo", "きょ"},
        {"gya", "ぎゃ"}, {"gyu", "ぎゅ"}, {"gyo", "ぎょ"},
        {"sya", "しゃ"}, {"syu", "しゅ"}, {"syo", "しょ"},
        {"sha", "しゃ"}, {"shu", "しゅ"}, {"she", "しぇ"}, {"sho", "しょ"},
        {"zya", "じゃ"}, {"zyu", "じゅ"}, {"zyo", "じょ"},
        {"ja", "じゃ"}, {"ju", "じゅ"}, {"je", "じぇ"}, {"jo", "じょ"},
        {"tya", "ちゃ"}, {"tyu", "ちゅ"}, {"tyo", "ちょ"},
        {"cha", "ちゃ"}, {"chu", "ちゅ"}, {"che", "ちぇ"}, {"cho", "ちょ"},
        {"dya", "ぢゃ"}, {"dyu", "ぢゅ"}, {"dyo", "ぢょ"},
        {"nya", "にゃ"}, {"nyu", "にゅ"}, {"nyo", "にょ"},
        {"hya", "ひゃ"}, {"hyu", "ひゅ"}, {"hyo", "ひょ"},
        {"bya", "びゃ"}, {"byu", "びゅ"}, {"byo", "びょ"},
        {"pya", "ぴゃ"}, {"pyu", "ぴゅ"}, {"pyo", "ぴょ"},
        {"mya", "みゃ"}, {"myu", "みゅ"}, {"myo", "みょ"},
        {"rya", "りゃ"}, {"ryu", "りゅ"}, {"ryo", "りょ"},
        {"fa", "ふぁ"}, {"fi", "ふぃ"}, {"fe", "ふぇ"}, {"fo", "ふぉ"},
        {"va", "ゔぁ"}, {"vi", "ゔぃ"}, {"vu", "ゔ"}, {"ve", "ゔぇ"}, {"vo", "ゔぉ"},
        {"twu", "とぅ"}, {"dwu", "どぅ"},

        // 小書き文字
        {"xa", "ぁ"}, {"xi", "ぃ"}, {"xu", "ぅ"}, {"xe", "ぇ"}, {"xo", "ぉ"},
        {"la", "ぁ"}, {"li", "ぃ"}, {"lu", "ぅ"}, {"le", "ぇ"}, {"lo", "ぉ"},
        {"xka", "ヵ"}, {"lka", "ヵ"}, {"xke", "ヶ"}, {"lke", "ヶ"},
        {"xtsu", "っ"}, {"ltsu", "っ"}, {"xtu", "っ"}, {"ltu", "っ"},
        {"xya", "ゃ"}, {"xyu", "ゅ"}, {"xyo", "ょ"},
        {"lya", "ゃ"}, {"lyu", "ゅ"}, {"lyo", "ょ"},
        {"xwa", "ゎ"}, {"lwa", "ゎ"},
        {"n'", "ん"},

        // 標準拡張
        {"ye", "いぇ"},
        {"jya", "じゃ"}, {"jyi", "じぃ"}, {"jyu", "じゅ"}, {"jye", "じぇ"}, {"jyo", "じょ"},
        {"tsa", "つぁ"}, {"tsi", "つぃ"}, {"tse", "つぇ"}, {"tso", "つぉ"},
        {"fya", "ふゃ"}, {"fyu", "ふゅ"}, {"fyo", "ふょ"},
        {"tha", "てゃ"}, {"thi", "てぃ"}, {"thu", "てゅ"}, {"the", "てぇ"}, {"tho", "てょ"},
        {"dha", "でゃ"}, {"dhi", "でぃ"}, {"dhu", "でゅ"}, {"dhe", "でぇ"}, {"dho", "でょ"},
        {"qa", "くぁ"}, {"qi", "くぃ"}, {"qu", "く"}, {"qe", "くぇ"}, {"qo", "くぉ"},
        {"sye", "しぇ"}, {"zye", "じぇ"}, {"tye", "ちぇ"}, {"dye", "ぢぇ"},
        {"cya", "ちゃ"}, {"cyu", "ちゅ"}, {"cye", "ちぇ"}, {"cyo", "ちょ"},
        {"vya", "ゔゃ"}, {"vyu", "ゔゅ"}, {"vyo", "ゔょ"},
        {"wha", "うぁ"}, {"whi", "うぃ"}, {"whu", "う"}, {"whe", "うぇ"}, {"who", "うぉ"},
        {"gwa", "ぐぁ"}, {"gwi", "ぐぃ"}, {"gwu", "ぐ"}, {"gwe", "ぐぇ"}, {"gwo", "ぐぉ"},
        {"kwa", "くぁ"}, {"kwi", "くぃ"}, {"kwu", "く"}, {"kwe", "くぇ"}, {"kwo", "くぉ"},
        {"tcha", "っちゃ"}, {"tchi", "っち"}, {"tchu", "っちゅ"}, {"tche", "っちぇ"}, {"tcho", "っちょ"},

        // 記号
        {"-", "ー"}, {",", "、"}, {".", "。"},
        {"[", "「"}, {"]", "」"}, {"/", "・"},
        {"!", "！"}, {"?", "？"}, {"~", "〜"},
    });

    // コンパイル時に辞書順ソート（重複・空エントリは static_assert で検証）
    for (size_t i = 1; i < entries.size(); ++i) {
        const RomajiEntry key = entries[i];
        size_t j = i;
        while (j > 0 && key.romaji < entries[j - 1].romaji) {
            entries[j] = entries[j - 1];
            --j;
        }
        entries[j] = key;
    }
    return entries;
}

template <size_t N>
inline constexpr bool isStrictlySortedRomajiTable(const std::array<RomajiEntry, N>& tbl) noexcept {
    for (size_t i = 0; i < N; ++i) {
        if (tbl[i].romaji.empty() || tbl[i].kana.empty()) return false;
        if (i > 0 && !(tbl[i - 1].romaji < tbl[i].romaji)) return false;
    }
    return true;
}

inline constexpr auto kRomajiTable = buildSortedRomajiTable();
static_assert(isStrictlySortedRomajiTable(kRomajiTable),
              "kRomajiTable must be strictly sorted with no empty or duplicate entries");

// mozc プロファイル専用の代表 z 記号（msime では暴発防止のため無効化する）
inline constexpr auto buildSortedMozcZSymbolTable() noexcept {
    auto entries = std::to_array<RomajiEntry>({
        {"z-", "〜"},
        {"z,", "‥"},
        {"z.", "…"},
        {"z/", "・"},
        {"z[", "『"},
        {"z]", "』"},
        {"zh", "←"},
        {"zj", "↓"},
        {"zk", "↑"},
        {"zl", "→"},
    });
    for (size_t i = 1; i < entries.size(); ++i) {
        const RomajiEntry key = entries[i];
        size_t j = i;
        while (j > 0 && key.romaji < entries[j - 1].romaji) {
            entries[j] = entries[j - 1];
            --j;
        }
        entries[j] = key;
    }
    return entries;
}

inline constexpr auto kMozcZSymbolTable = buildSortedMozcZSymbolTable();
static_assert(isStrictlySortedRomajiTable(kMozcZSymbolTable),
              "kMozcZSymbolTable must be strictly sorted with no empty or duplicate entries");

} // namespace detail

class RomajiConverter {
public:
    struct ConvertResult {
        std::string committedKana;
        std::string pendingAscii;
    };

    struct EmittedUnit {
        std::string kana;
        std::string raw;
        bool        romajiBroken = false;
    };

    struct FeedUnitsResult {
        std::vector<EmittedUnit> units;
        std::string              pendingAscii;
        std::string              pendingRawAscii;
    };

    RomajiConverter() noexcept = default;

    // M-6: ゼロヒープ・固定長バッファで生 ASCII 列をローマ字→かな強制変換する（Issue #20 フォールバック用）。
    // 戻り値は outBuf へ書き込んだバイト数（outCap を超えず、マルチバイト UTF-8 を途中切断しない）。
    static size_t convertAsciiToKanaFixed(
        std::string_view rawAscii,
        char* outBuf,
        size_t outCap,
        bool* outTruncated = nullptr) noexcept
    {
        if (outTruncated != nullptr) *outTruncated = false;
        if (rawAscii.empty()) {
            return 0;
        }
        if (outBuf == nullptr || outCap == 0) {
            if (outTruncated != nullptr) *outTruncated = true;
            return 0;
        }
        size_t outLen     = 0;
        bool   overflowed = false;
        auto appendBytes = [&](std::string_view sv) noexcept -> bool {
            if (overflowed || sv.empty()) return !overflowed;
            // M-6: 残容量不足時にマルチバイト UTF-8 を途中切断せず安全に打ち切る
            if (sv.size() > outCap - outLen) {
                overflowed = true;
                return false;
            }
            std::memcpy(outBuf + outLen, sv.data(), sv.size());
            outLen += sv.size();
            return true;
        };

        char pend[16];
        size_t pendLen = 0;

        auto eraseFront = [&](size_t count) noexcept {
            if (count >= pendLen) {
                pendLen = 0;
                return;
            }
            std::memmove(pend, pend + count, pendLen - count);
            pendLen -= count;
        };

        for (char rawC : rawAscii) {
            if (overflowed) break;
            const unsigned char uc = static_cast<unsigned char>(rawC);
            const char lowerC = (uc >= 'A' && uc <= 'Z')
                                    ? static_cast<char>(uc - 'A' + 'a')
                                    : static_cast<char>(uc);
            if (pendLen >= sizeof(pend)) {
                if (!appendBytes(std::string_view(pend, 1))) break;
                eraseFront(1);
            }
            pend[pendLen++] = lowerC;

            while (pendLen > 0 && !overflowed) {
                const std::string_view pView(pend, pendLen);
                const std::string_view exact = lookupExactFixed(pView);
                if (!exact.empty()) {
                    (void)appendBytes(exact);
                    pendLen = 0;
                    break;
                }

                if (isDoubleConsonantAt(pView)) {
                    if (!appendBytes("っ")) break;
                    eraseFront(1);
                    continue;
                }

                if (isNBeforeNonVowelAt(pView)) {
                    if (!appendBytes("ん")) break;
                    eraseFront(pend[1] == '\'' ? 2u : 1u);
                    continue;
                }

                if (isStrictPrefixFixed(pView)) {
                    break;
                }

                bool hasResolvableSuffix = false;
                bool hasPrefixSuffix     = false;
                for (size_t i = 1; i < pendLen; ++i) {
                    const std::string_view sub(pend + i, pendLen - i);
                    if (!lookupExactFixed(sub).empty() ||
                        isDoubleConsonantAt(sub) ||
                        isNBeforeNonVowelAt(sub)) {
                        hasResolvableSuffix = true;
                        break;
                    }
                    if (isStrictPrefixFixed(sub)) {
                        hasPrefixSuffix = true;
                    }
                }
                if (!hasResolvableSuffix && hasPrefixSuffix) {
                    break;
                }

                if (!appendBytes(std::string_view(pend, 1))) break;
                eraseFront(1);
            }
        }

        // Flush remaining pending characters
        if (!overflowed && pendLen > 0) {
            const bool trailingN = (pend[pendLen - 1] == 'n');
            const size_t literalEnd = trailingN ? (pendLen - 1) : pendLen;
            for (size_t i = 0; i < literalEnd && !overflowed; ++i) {
                (void)appendBytes(std::string_view(pend + i, 1));
            }
            if (!overflowed && trailingN) {
                (void)appendBytes("ん");
            }
        }
        if (outTruncated != nullptr) *outTruncated = overflowed;
        return outLen;
    }

    FeedUnitsResult feedWithUnits(char c) {
        const char rawChar = c;
        const char lowerChar = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        pending_ += lowerChar;
        pendingRaw_ += rawChar;

        std::vector<EmittedUnit> units;

        // 連続子音（例: "ks", "shk"）入力時に先頭文字を即確定文字列へ押し出すと、
        // 直後に後続を削除して母音を足しても先頭がアルファベットのまま残る（Issue #5）。
        // 末尾側サフィックスが有効なローマ字プレフィックスであり、かつどのサフィックスも
        // まだかな確定（完全一致・促音・撥音）できない間は pending_ に保持する。
        while (!pending_.empty()) {
            const std::string_view exact = lookupExactFixed(pending_, mozcZSymbolsEnabled_);
            if (!exact.empty()) {
                units.push_back({std::string(exact), pendingRaw_, false});
                pending_.clear();
                pendingRaw_.clear();
                break;
            }

            if (isDoubleConsonantAt(pending_)) {
                units.push_back({"っ", pendingRaw_.substr(0, 1), false});
                pending_.erase(0, 1);
                pendingRaw_.erase(0, 1);
                continue;
            }

            if (isNBeforeNonVowelAt(pending_)) {
                if (pending_[1] == '\'') {
                    units.push_back({"ん", pendingRaw_.substr(0, 2), false});
                    pending_.erase(0, 2);
                    pendingRaw_.erase(0, 2);
                } else {
                    units.push_back({"ん", pendingRaw_.substr(0, 1), false});
                    pending_.erase(0, 1);
                    pendingRaw_.erase(0, 1);
                }
                continue;
            }

            if (isStrictPrefixFixed(pending_, mozcZSymbolsEnabled_)) {
                break;
            }

            bool hasResolvableSuffix = false;
            bool hasPrefixSuffix     = false;
            for (size_t i = 1; i < pending_.size(); ++i) {
                const std::string_view sub(pending_.data() + i, pending_.size() - i);
                if (!lookupExactFixed(sub, mozcZSymbolsEnabled_).empty() ||
                    isDoubleConsonantAt(sub) ||
                    isNBeforeNonVowelAt(sub)) {
                    hasResolvableSuffix = true;
                    break;
                }
                if (isStrictPrefixFixed(sub, mozcZSymbolsEnabled_)) {
                    hasPrefixSuffix = true;
                }
            }
            if (!hasResolvableSuffix && hasPrefixSuffix) {
                break;
            }

            const char emittedLower = pending_[0];
            const bool isBrokenLetter = (emittedLower >= 'a' && emittedLower <= 'z');
            units.push_back({pending_.substr(0, 1), pendingRaw_.substr(0, 1), isBrokenLetter});
            pending_.erase(0, 1);
            pendingRaw_.erase(0, 1);
        }

        return {std::move(units), pending_, pendingRaw_};
    }

    ConvertResult feed(char c) {
        auto res = feedWithUnits(c);
        std::string committed;
        for (const auto& u : res.units) {
            committed += u.kana;
        }
        return {std::move(committed), std::move(res.pendingAscii)};
    }

    bool backspace() {
        if (!pending_.empty()) {
            pending_.pop_back();
            if (!pendingRaw_.empty()) {
                pendingRaw_.pop_back();
            }
            return true;
        }
        return false;
    }

    std::string previewFlush() const {
        if (!pending_.empty() && pending_.back() == 'n') {
            return pending_.substr(0, pending_.size() - 1) + "ん";
        }
        return pending_;
    }

    std::vector<EmittedUnit> flushWithUnits() {
        std::vector<EmittedUnit> units;
        if (pending_.empty()) {
            return units;
        }
        const bool trailingN = (pending_.back() == 'n');
        const size_t literalEnd = trailingN ? (pending_.size() - 1) : pending_.size();
        for (size_t i = 0; i < literalEnd; ++i) {
            const char ch = pending_[i];
            const bool isBrokenLetter = (ch >= 'a' && ch <= 'z');
            units.push_back({pending_.substr(i, 1), pendingRaw_.substr(i, 1), isBrokenLetter});
        }
        if (trailingN) {
            units.push_back({"ん", pendingRaw_.substr(pending_.size() - 1, 1), false});
        }
        pending_.clear();
        pendingRaw_.clear();
        return units;
    }

    std::string flush() {
        const auto units = flushWithUnits();
        std::string res;
        for (const auto& u : units) {
            res += u.kana;
        }
        return res;
    }

    void setMozcZSymbolsEnabled(bool enabled) noexcept {
        mozcZSymbolsEnabled_ = enabled;
    }
    bool mozcZSymbolsEnabled() const noexcept {
        return mozcZSymbolsEnabled_;
    }

    bool isValidPendingPrefix(std::string_view s) const noexcept {
        return isStrictPrefixFixed(s, mozcZSymbolsEnabled_);
    }

    void setPending(std::string_view s) {
        pending_.assign(s.data(), s.size());
        pendingRaw_.assign(s.data(), s.size());
    }

    void setPending(std::string_view lower, std::string_view raw) {
        pending_.assign(lower.data(), lower.size());
        if (raw.size() == lower.size()) {
            pendingRaw_.assign(raw.data(), raw.size());
        } else {
            pendingRaw_.assign(lower.data(), lower.size());
        }
    }

    ConvertResult appendLiteral(char c) {
        std::string committed;
        if (pending_ == "n" && c >= 'A' && c <= 'Z') {
            committed = "ん";
            pending_.clear();
            pendingRaw_.clear();
        }
        pending_ += c;
        pendingRaw_ += c;
        return {committed, pending_};
    }

    const std::string& pending() const noexcept { return pending_; }
    const std::string& pendingRaw() const noexcept { return pendingRaw_; }

    bool hasDanglingConsonant() const noexcept {
        if (pending_.empty() || pending_ == "n") return false;
        for (size_t i = 0; i < pending_.size(); ++i) {
            const char c = pending_[i];
            const bool isTrailingN = (c == 'n' && i + 1 == pending_.size());
            if (!isTrailingN && c >= 'a' && c <= 'z' &&
                c != 'a' && c != 'i' && c != 'u' && c != 'e' && c != 'o') {
                return true;
            }
        }
        return false;
    }

    void clear() noexcept {
        pending_.clear();
        pendingRaw_.clear();
    }

    // 未確定ローマ字バッファ（例: "k", "sh"）から展開可能な最小かなプレフィックス集合を返す
    std::vector<std::string> expandPendingPrefixes() const {
        return expandPendingPrefixes(pending_);
    }

    std::vector<std::string> expandPendingPrefixes(std::string_view pending) const {
        if (pending.empty()) {
            return {""};
        }
        std::vector<std::string> raw;
        if (pending == "n") {
            raw.emplace_back("ん");
        }
        for (const auto& entry : detail::kRomajiTable) {
            if (entry.romaji.size() >= pending.size() &&
                entry.romaji.compare(0, pending.size(), pending) == 0) {
                raw.emplace_back(entry.kana);
            }
        }
        if (raw.empty()) {
            return {};
        }
        std::sort(raw.begin(), raw.end(), [](const std::string& a, const std::string& b) {
            if (a.size() != b.size()) return a.size() < b.size();
            return a < b;
        });
        raw.erase(std::unique(raw.begin(), raw.end()), raw.end());

        // 既により短いプレフィックスを接頭辞に持つ長い候補（例: "き" があるときの "きゃ"）を除外
        std::vector<std::string> minimal;
        if (pending == "n") {
            minimal.emplace_back("ん");
        }
        for (const auto& item : raw) {
            if (pending == "n" && item == "ん") continue;
            bool covered = false;
            for (const auto& shorter : minimal) {
                if (item.size() > shorter.size() && item.compare(0, shorter.size(), shorter) == 0) {
                    covered = true;
                    break;
                }
            }
            if (!covered) {
                minimal.push_back(item);
            }
        }
        return minimal;
    }

private:
    static constexpr size_t lowerBoundIndex(std::string_view sv) noexcept {
        size_t lo = 0;
        size_t hi = detail::kRomajiTable.size();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2u;
            if (detail::kRomajiTable[mid].romaji < sv) {
                lo = mid + 1u;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    static constexpr std::string_view lookupExactFixed(std::string_view sv,
                                                       bool enableMozcZ = false) noexcept {
        if (sv.empty()) return {};
        const size_t idx = lowerBoundIndex(sv);
        if (idx < detail::kRomajiTable.size() && detail::kRomajiTable[idx].romaji == sv) {
            return detail::kRomajiTable[idx].kana;
        }
        if (enableMozcZ) {
            for (const auto& e : detail::kMozcZSymbolTable) {
                if (e.romaji == sv) return e.kana;
            }
        }
        return {};
    }

    static constexpr bool isStrictPrefixFixed(std::string_view sv,
                                              bool enableMozcZ = false) noexcept {
        if (sv.empty()) return false;
        size_t idx = lowerBoundIndex(sv);
        if (idx < detail::kRomajiTable.size() && detail::kRomajiTable[idx].romaji == sv) {
            ++idx;
        }
        if (idx < detail::kRomajiTable.size() &&
            detail::kRomajiTable[idx].romaji.size() > sv.size() &&
            detail::kRomajiTable[idx].romaji.compare(0, sv.size(), sv) == 0) {
            return true;
        }
        if (enableMozcZ) {
            for (const auto& e : detail::kMozcZSymbolTable) {
                if (e.romaji.size() > sv.size() &&
                    e.romaji.compare(0, sv.size(), sv) == 0) {
                    return true;
                }
            }
        }
        return false;
    }

    std::string pending_;
    std::string pendingRaw_;
    bool        mozcZSymbolsEnabled_ = false;

    static constexpr bool isDoubleConsonantAt(std::string_view s) noexcept {
        return s.size() >= 2 && s[0] == s[1] &&
               s[0] >= 'a' && s[0] <= 'z' &&
               s[0] != 'n' && s[0] != 'a' && s[0] != 'i' &&
               s[0] != 'u' && s[0] != 'e' && s[0] != 'o';
    }

    static constexpr bool isNBeforeNonVowelAt(std::string_view s) noexcept {
        return s.size() >= 2 && s[0] == 'n' &&
               s[1] != 'a' && s[1] != 'i' && s[1] != 'u' &&
               s[1] != 'e' && s[1] != 'o' && s[1] != 'y' &&
               s[1] != 'n';
    }
};

} // namespace mokz
