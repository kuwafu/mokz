#pragma once

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mokz {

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

    RomajiConverter() {
        initTable();
    }

    // ゼロヒープ・固定長バッファで生 ASCII 列をローマ字→かな強制変換する（Issue #20 フォールバック用）。
    // 戻り値は outBuf へ書き込んだバイト数（outCap を超えない）。
    static size_t convertAsciiToKanaFixed(
        std::string_view rawAscii,
        char* outBuf,
        size_t outCap) noexcept
    {
        if (rawAscii.empty() || outBuf == nullptr || outCap == 0) {
            return 0;
        }
        const RomajiConverter& shared = sharedInstance();
        size_t outLen = 0;
        auto appendBytes = [&](std::string_view sv) noexcept {
            if (sv.empty() || outLen >= outCap) return;
            const size_t n = std::min(sv.size(), outCap - outLen);
            std::memcpy(outBuf + outLen, sv.data(), n);
            outLen += n;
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

        auto lookupExact = [&](std::string_view sv) noexcept -> std::string_view {
            for (const auto& entry : shared.sortedTable_) {
                if (entry.first == sv) return entry.second;
            }
            return {};
        };

        auto isPrefixView = [&](std::string_view sv) noexcept -> bool {
            if (sv.empty()) return false;
            for (const auto& entry : shared.sortedTable_) {
                if (entry.first.size() > sv.size() &&
                    entry.first.compare(0, sv.size(), sv) == 0) {
                    return true;
                }
            }
            return false;
        };

        for (char rawC : rawAscii) {
            const unsigned char uc = static_cast<unsigned char>(rawC);
            const char lowerC = (uc >= 'A' && uc <= 'Z')
                                    ? static_cast<char>(uc - 'A' + 'a')
                                    : static_cast<char>(uc);
            if (pendLen >= sizeof(pend)) {
                appendBytes(std::string_view(pend, 1));
                eraseFront(1);
            }
            pend[pendLen++] = lowerC;

            while (pendLen > 0) {
                const std::string_view pView(pend, pendLen);
                const std::string_view exact = lookupExact(pView);
                if (!exact.empty()) {
                    appendBytes(exact);
                    pendLen = 0;
                    break;
                }

                if (isDoubleConsonantAt(pView)) {
                    appendBytes("っ");
                    eraseFront(1);
                    continue;
                }

                if (isNBeforeNonVowelAt(pView)) {
                    appendBytes("ん");
                    eraseFront(pend[1] == '\'' ? 2u : 1u);
                    continue;
                }

                if (isPrefixView(pView)) {
                    break;
                }

                bool hasResolvableSuffix = false;
                bool hasPrefixSuffix     = false;
                for (size_t i = 1; i < pendLen; ++i) {
                    const std::string_view sub(pend + i, pendLen - i);
                    if (!lookupExact(sub).empty() ||
                        isDoubleConsonantAt(sub) ||
                        isNBeforeNonVowelAt(sub)) {
                        hasResolvableSuffix = true;
                        break;
                    }
                    if (isPrefixView(sub)) {
                        hasPrefixSuffix = true;
                    }
                }
                if (!hasResolvableSuffix && hasPrefixSuffix) {
                    break;
                }

                appendBytes(std::string_view(pend, 1));
                eraseFront(1);
            }
        }

        // Flush remaining pending characters
        if (pendLen > 0) {
            const bool trailingN = (pend[pendLen - 1] == 'n');
            const size_t literalEnd = trailingN ? (pendLen - 1) : pendLen;
            if (literalEnd > 0) {
                appendBytes(std::string_view(pend, literalEnd));
            }
            if (trailingN) {
                appendBytes("ん");
            }
        }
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
            if (auto it = table_.find(pending_); it != table_.end()) {
                units.push_back({it->second, pendingRaw_, false});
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

            if (isPrefix(pending_)) {
                break;
            }

            bool hasResolvableSuffix = false;
            bool hasPrefixSuffix     = false;
            for (size_t i = 1; i < pending_.size(); ++i) {
                const std::string sub = pending_.substr(i);
                if (table_.find(sub) != table_.end() ||
                    isDoubleConsonantAt(sub) ||
                    isNBeforeNonVowelAt(sub)) {
                    hasResolvableSuffix = true;
                    break;
                }
                if (isPrefix(sub)) {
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

    bool isValidPendingPrefix(std::string_view s) const {
        if (s.empty()) return false;
        for (const auto& [key, val] : table_) {
            (void)val;
            if (key.size() > s.size() && key.compare(0, s.size(), s) == 0) {
                return true;
            }
        }
        return false;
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
        for (const auto& [key, val] : table_) {
            if (key.size() >= pending.size() && key.compare(0, pending.size(), pending) == 0) {
                raw.push_back(val);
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
    static const RomajiConverter& sharedInstance() {
        static const RomajiConverter instance;
        return instance;
    }

    std::string pending_;
    std::string pendingRaw_;
    std::unordered_map<std::string, std::string> table_;
    std::vector<std::pair<std::string_view, std::string_view>> sortedTable_;

    static bool isDoubleConsonantAt(std::string_view s) noexcept {
        return s.size() >= 2 && s[0] == s[1] &&
               s[0] >= 'a' && s[0] <= 'z' &&
               s[0] != 'n' && s[0] != 'a' && s[0] != 'i' &&
               s[0] != 'u' && s[0] != 'e' && s[0] != 'o';
    }

    static bool isNBeforeNonVowelAt(std::string_view s) noexcept {
        return s.size() >= 2 && s[0] == 'n' &&
               s[1] != 'a' && s[1] != 'i' && s[1] != 'u' &&
               s[1] != 'e' && s[1] != 'o' && s[1] != 'y' &&
               s[1] != 'n';
    }

    bool isPrefix(const std::string& s) const {
        for (const auto& [key, val] : table_) {
            (void)val;
            if (key.size() > s.size() && key.rfind(s, 0) == 0) {
                return true;
            }
        }
        return false;
    }

    void initTable() {
        table_["a"] = "あ"; table_["i"] = "い"; table_["u"] = "う"; table_["e"] = "え"; table_["o"] = "お";
        table_["ka"] = "か"; table_["ki"] = "き"; table_["ku"] = "く"; table_["ke"] = "け"; table_["ko"] = "こ";
        table_["ga"] = "が"; table_["gi"] = "ぎ"; table_["gu"] = "ぐ"; table_["ge"] = "げ"; table_["go"] = "ご";
        table_["sa"] = "さ"; table_["si"] = "し"; table_["su"] = "す"; table_["se"] = "せ"; table_["so"] = "そ";
        table_["shi"] = "し";
        table_["za"] = "ざ"; table_["zi"] = "じ"; table_["zu"] = "ず"; table_["ze"] = "ぜ"; table_["zo"] = "ぞ";
        table_["ji"] = "じ";
        table_["ta"] = "た"; table_["ti"] = "ち"; table_["tu"] = "つ"; table_["te"] = "て"; table_["to"] = "と";
        table_["chi"] = "ち"; table_["tsu"] = "つ";
        table_["da"] = "だ"; table_["di"] = "ぢ"; table_["du"] = "づ"; table_["de"] = "で"; table_["do"] = "ど";
        table_["na"] = "な"; table_["ni"] = "に"; table_["nu"] = "ぬ"; table_["ne"] = "ね"; table_["no"] = "の";
        table_["nn"] = "ん"; table_["xn"] = "ん";
        table_["ha"] = "は"; table_["hi"] = "ひ"; table_["hu"] = "ふ"; table_["he"] = "へ"; table_["ho"] = "ほ";
        table_["fu"] = "ふ";
        table_["ba"] = "ば"; table_["bi"] = "び"; table_["bu"] = "ぶ"; table_["be"] = "べ"; table_["bo"] = "ぼ";
        table_["pa"] = "ぱ"; table_["pi"] = "ぴ"; table_["pu"] = "ぷ"; table_["pe"] = "ぺ"; table_["po"] = "ぽ";
        table_["ma"] = "ま"; table_["mi"] = "み"; table_["mu"] = "む"; table_["me"] = "め"; table_["mo"] = "も";
        table_["ya"] = "や"; table_["yu"] = "ゆ"; table_["yo"] = "よ";
        table_["ra"] = "ら"; table_["ri"] = "り"; table_["ru"] = "る"; table_["re"] = "れ"; table_["ro"] = "ろ";
        table_["wa"] = "わ"; table_["wi"] = "うぃ"; table_["we"] = "うぇ"; table_["wo"] = "を";

        // 拗音・外来音
        table_["kya"] = "きゃ"; table_["kyu"] = "きゅ"; table_["kyo"] = "きょ";
        table_["gya"] = "ぎゃ"; table_["gyu"] = "ぎゅ"; table_["gyo"] = "ぎょ";
        table_["sya"] = "しゃ"; table_["syu"] = "しゅ"; table_["syo"] = "しょ";
        table_["sha"] = "しゃ"; table_["shu"] = "しゅ"; table_["she"] = "しぇ"; table_["sho"] = "しょ";
        table_["zya"] = "じゃ"; table_["zyu"] = "じゅ"; table_["zyo"] = "じょ";
        table_["ja"] = "じゃ"; table_["ju"] = "じゅ"; table_["je"] = "じぇ"; table_["jo"] = "じょ";
        table_["tya"] = "ちゃ"; table_["tyu"] = "ちゅ"; table_["tyo"] = "ちょ";
        table_["cha"] = "ちゃ"; table_["chu"] = "ちゅ"; table_["che"] = "ちぇ"; table_["cho"] = "ちょ";
        table_["dya"] = "ぢゃ"; table_["dyu"] = "ぢゅ"; table_["dyo"] = "ぢょ";
        table_["nya"] = "にゃ"; table_["nyu"] = "にゅ"; table_["nyo"] = "にょ";
        table_["hya"] = "ひゃ"; table_["hyu"] = "ひゅ"; table_["hyo"] = "ひょ";
        table_["bya"] = "びゃ"; table_["byu"] = "びゅ"; table_["byo"] = "びょ";
        table_["pya"] = "ぴゃ"; table_["pyu"] = "ぴゅ"; table_["pyo"] = "ぴょ";
        table_["mya"] = "みゃ"; table_["myu"] = "みゅ"; table_["myo"] = "みょ";
        table_["rya"] = "りゃ"; table_["ryu"] = "りゅ"; table_["ryo"] = "りょ";
        table_["fa"] = "ふぁ"; table_["fi"] = "ふぃ"; table_["fe"] = "ふぇ"; table_["fo"] = "ふぉ";
        table_["va"] = "ゔぁ"; table_["vi"] = "ゔぃ"; table_["vu"] = "ゔ"; table_["ve"] = "ゔぇ"; table_["vo"] = "ゔぉ";
        table_["thi"] = "てぃ"; table_["dhi"] = "でぃ"; table_["twu"] = "とぅ"; table_["dwu"] = "どぅ";

        // 小書き文字
        table_["xa"] = "ぁ"; table_["xi"] = "ぃ"; table_["xu"] = "ぅ"; table_["xe"] = "ぇ"; table_["xo"] = "ぉ";
        table_["la"] = "ぁ"; table_["li"] = "ぃ"; table_["lu"] = "ぅ"; table_["le"] = "ぇ"; table_["lo"] = "ぉ";
        table_["xtsu"] = "っ"; table_["ltsu"] = "っ"; table_["xtu"] = "っ"; table_["ltu"] = "っ";
        table_["xya"] = "ゃ"; table_["xyu"] = "ゅ"; table_["xyo"] = "ょ";
        table_["lya"] = "ゃ"; table_["lyu"] = "ゅ"; table_["lyo"] = "ょ";
        table_["xwa"] = "ゎ"; table_["lwa"] = "ゎ";
        table_["n'"] = "ん";

        // 標準拡張
        table_["jya"] = "じゃ"; table_["jyi"] = "じぃ"; table_["jyu"] = "じゅ"; table_["jye"] = "じぇ"; table_["jyo"] = "じょ";
        table_["tsa"] = "つぁ"; table_["tsi"] = "つぃ"; table_["tse"] = "つぇ"; table_["tso"] = "つぉ";
        table_["fya"] = "ふゃ"; table_["fyu"] = "ふゅ"; table_["fyo"] = "ふょ";
        table_["tha"] = "てゃ"; table_["thi"] = "てぃ"; table_["thu"] = "てゅ"; table_["the"] = "てぇ"; table_["tho"] = "てょ";
        table_["dha"] = "でゃ"; table_["dhi"] = "でぃ"; table_["dhu"] = "でゅ"; table_["dhe"] = "でぇ"; table_["dho"] = "でょ";
        table_["qa"] = "くぁ"; table_["qi"] = "くぃ"; table_["qu"] = "く"; table_["qe"] = "くぇ"; table_["qo"] = "くぉ";
        table_["sye"] = "しぇ"; table_["zye"] = "じぇ"; table_["tye"] = "ちぇ"; table_["dye"] = "ぢぇ";
        table_["cya"] = "ちゃ"; table_["cyu"] = "ちゅ"; table_["cye"] = "ちぇ"; table_["cyo"] = "ちょ";
        table_["vya"] = "ゔゃ"; table_["vyu"] = "ゔゅ"; table_["vyo"] = "ゔょ";
        table_["wha"] = "うぁ"; table_["whi"] = "うぃ"; table_["whu"] = "う"; table_["whe"] = "うぇ"; table_["who"] = "うぉ";
        table_["gwa"] = "ぐぁ"; table_["gwi"] = "ぐぃ"; table_["gwu"] = "ぐ"; table_["gwe"] = "ぐぇ"; table_["gwo"] = "ぐぉ";
        table_["kwa"] = "くぁ"; table_["kwi"] = "くぃ"; table_["kwu"] = "く"; table_["kwe"] = "くぇ"; table_["kwo"] = "くぉ";
        table_["tcha"] = "っちゃ"; table_["tchi"] = "っち"; table_["tchu"] = "っちゅ"; table_["tche"] = "っちぇ"; table_["tcho"] = "っちょ";

        // 記号
        table_["-"] = "ー"; table_[","] = "、"; table_["."] = "。";
        table_["["] = "「"; table_["]"] = "」"; table_["/"] = "・";
        table_["!"] = "！"; table_["?"] = "？"; table_["~"] = "〜";

        sortedTable_.reserve(table_.size());
        for (const auto& kv : table_) {
            sortedTable_.emplace_back(kv.first, kv.second);
        }
    }
};

} // namespace mokz
