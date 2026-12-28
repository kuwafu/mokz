#pragma once

#include "mokz/input/key_event.hpp"
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace mokz {

// I-4: 未確定・一時停止プレエディット文字列の上限（無制限メモリ増加防止）
inline constexpr size_t kMaxPreeditBytes       = 4096u;
inline constexpr size_t kMaxPreeditChars       = 2048u;
inline constexpr size_t kMaxPausedPreeditBytes = 4096u;
inline constexpr size_t kMaxPausedPreeditChars = 2048u;

class KanaUtils {
public:
    static constexpr uint32_t kReplacementChar = 0xFFFDu;

    static constexpr bool isValidUnicodeScalar(uint32_t cp) noexcept {
        return cp <= 0x10FFFFu && (cp < 0xD800u || cp > 0xDFFFu);
    }

    static constexpr bool isUtf8Continuation(unsigned char b) noexcept {
        return (b & 0xC0u) == 0x80u;
    }

    struct Utf8Step {
        uint32_t codepoint = kReplacementChar;
        size_t   bytes     = 0;
        bool     valid     = false;
    };

    // M-3: 単一の厳格ゼロヒープ UTF-8 ステッパ／デコーダ（RFC 3629 準拠）
    // - 継続バイト (b & 0xC0) == 0x80 を検証
    // - 冗長符号（overlong: C0/C1, E0 80..9F, F0 80..8F）を拒否
    // - UTF-16 サロゲート（U+D800..U+DFFF）を拒否
    // - U+10FFFF 超過（F4 90.., F5..FF）を拒否
    // - 不正バイトは常に 1 バイト進行し U+FFFD を返す
    static constexpr Utf8Step stepUtf8(std::string_view s, size_t pos) noexcept {
        if (pos >= s.size()) return {0u, 0u, false};

        const unsigned char c0 = static_cast<unsigned char>(s[pos]);
        if (c0 < 0x80u) {
            return {static_cast<uint32_t>(c0), 1u, true};
        }

        if (c0 >= 0xC2u && c0 <= 0xDFu) {
            if (pos + 1u < s.size()) {
                const unsigned char c1 = static_cast<unsigned char>(s[pos + 1u]);
                if (isUtf8Continuation(c1)) {
                    const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x1Fu) << 6) |
                                        (static_cast<uint32_t>(c1) & 0x3Fu);
                    return {cp, 2u, true};
                }
            }
            return {kReplacementChar, 1u, false};
        }

        if (c0 >= 0xE0u && c0 <= 0xEFu) {
            if (pos + 2u < s.size()) {
                const unsigned char c1 = static_cast<unsigned char>(s[pos + 1u]);
                const unsigned char c2 = static_cast<unsigned char>(s[pos + 2u]);
                if (isUtf8Continuation(c1) && isUtf8Continuation(c2)) {
                    const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x0Fu) << 12) |
                                        ((static_cast<uint32_t>(c1) & 0x3Fu) << 6) |
                                        (static_cast<uint32_t>(c2) & 0x3Fu);
                    if (cp >= 0x800u && (cp < 0xD800u || cp > 0xDFFFu)) {
                        return {cp, 3u, true};
                    }
                }
            }
            return {kReplacementChar, 1u, false};
        }

        if (c0 >= 0xF0u && c0 <= 0xF4u) {
            if (pos + 3u < s.size()) {
                const unsigned char c1 = static_cast<unsigned char>(s[pos + 1u]);
                const unsigned char c2 = static_cast<unsigned char>(s[pos + 2u]);
                const unsigned char c3 = static_cast<unsigned char>(s[pos + 3u]);
                if (isUtf8Continuation(c1) && isUtf8Continuation(c2) && isUtf8Continuation(c3)) {
                    const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x07u) << 18) |
                                        ((static_cast<uint32_t>(c1) & 0x3Fu) << 12) |
                                        ((static_cast<uint32_t>(c2) & 0x3Fu) << 6) |
                                        (static_cast<uint32_t>(c3) & 0x3Fu);
                    if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                        return {cp, 4u, true};
                    }
                }
            }
            return {kReplacementChar, 1u, false};
        }

        return {kReplacementChar, 1u, false};
    }

    static constexpr size_t nextUtf8Step(std::string_view s, size_t pos) noexcept {
        return stepUtf8(s, pos).bytes;
    }

    static constexpr bool isValidUtf8(std::string_view s) noexcept {
        for (size_t i = 0; i < s.size();) {
            const Utf8Step st = stepUtf8(s, i);
            if (!st.valid || st.bytes == 0u) return false;
            i += st.bytes;
        }
        return true;
    }

    static void popBackUtf8(std::string& s) {
        if (s.empty()) return;
        const std::string_view sv(s);
        // 末尾が有効な 2/3/4 バイト UTF-8 列であればその長さ分だけ削除し、そうでなければ 1 バイト削除する
        for (size_t k = 2u; k <= 4u; ++k) {
            if (sv.size() >= k) {
                const Utf8Step st = stepUtf8(sv, sv.size() - k);
                if (st.valid && st.bytes == k) {
                    s.resize(s.size() - k);
                    return;
                }
            }
        }
        s.pop_back();
    }

    static constexpr size_t countUtf8Chars(std::string_view s) noexcept {
        size_t count = 0;
        for (size_t i = 0; i < s.size();) {
            const size_t step = nextUtf8Step(s, i);
            if (step == 0u) break;
            i += step;
            ++count;
        }
        return count;
    }

    static constexpr size_t countUtf16CodeUnits(std::string_view s) noexcept {
        size_t units = 0;
        for (size_t i = 0; i < s.size();) {
            const unsigned char b = static_cast<unsigned char>(s[i]);
            const size_t step = nextUtf8Step(s, i);
            if (step == 0u) break;
            units += (step == 4u && (b & 0xF8u) == 0xF0u) ? 2u : 1u;
            i += step;
        }
        return units;
    }

    static std::string substrByUtf8Char(std::string_view str, int startChar, int charCount) {
        if (startChar < 0 || charCount <= 0 || str.empty()) return {};
        const size_t startIdx = static_cast<size_t>(startChar);
        const size_t count    = static_cast<size_t>(charCount);
        size_t byteStart      = str.size();
        size_t byteEnd        = str.size();
        size_t curChar        = 0;
        size_t copied         = 0;
        for (size_t i = 0; i < str.size();) {
            if (curChar == startIdx) {
                byteStart = i;
            }
            if (curChar >= startIdx) {
                if (copied == count) {
                    byteEnd = i;
                    break;
                }
                ++copied;
            }
            const size_t step = nextUtf8Step(str, i);
            if (step == 0u) break;
            i += step;
            ++curChar;
        }
        if (byteStart >= str.size()) return {};
        if (copied < count) byteEnd = str.size();
        return std::string(str.substr(byteStart, byteEnd - byteStart));
    }

    static constexpr size_t charIndexToByteOffset(std::string_view str, int charIndex) noexcept {
        if (charIndex <= 0 || str.empty()) return 0;
        const size_t target = static_cast<size_t>(charIndex);
        size_t curChar      = 0;
        size_t i            = 0;
        while (i < str.size() && curChar < target) {
            const size_t step = nextUtf8Step(str, i);
            if (step == 0u) break;
            i += step;
            ++curChar;
        }
        return i;
    }

    static std::string insertAtUtf8Char(std::string_view str, int charIndex, std::string_view ins) {
        if (ins.empty()) return std::string(str);
        const size_t bytePos = charIndexToByteOffset(str, charIndex);
        std::string out;
        out.reserve(str.size() + ins.size());
        out.append(str.substr(0, bytePos));
        out.append(ins);
        out.append(str.substr(bytePos));
        return out;
    }

    static bool eraseUtf8CharAt(std::string& str, int charIndex) {
        if (charIndex < 0 || str.empty()) return false;
        const size_t startByte = charIndexToByteOffset(str, charIndex);
        if (startByte >= str.size()) return false;
        const size_t step = nextUtf8Step(str, startByte);
        if (step == 0u) return false;
        str.erase(startByte, step);
        return true;
    }

    static uint32_t charAtUtf8Index(std::string_view str, int charIndex) noexcept {
        if (charIndex < 0 || str.empty()) return 0;
        size_t bytePos = charIndexToByteOffset(str, charIndex);
        if (bytePos >= str.size()) return 0;
        return decodeUtf8(str, bytePos);
    }

    static constexpr bool isJapanesePunctuationOrSymbol(uint32_t cp) noexcept {
        switch (cp) {
        case 0x3000: // 全角スペース
        case 0x3001: // 、
        case 0x3002: // 。
        case 0x3008: // 〈
        case 0x3009: // 〉
        case 0x300A: // 《
        case 0x300B: // 》
        case 0x300C: // 「
        case 0x300D: // 」
        case 0x300E: // 『
        case 0x300F: // 』
        case 0x3010: // 【
        case 0x3011: // 】
        case 0x3014: // 〔
        case 0x3015: // 〕
        case 0x301C: // 〜
        case 0x30FB: // ・
        case 0x2025: // ‥
        case 0x2026: // …
        case 0xFF01: // ！
        case 0xFF08: // （
        case 0xFF09: // ）
        case 0xFF0C: // ，
        case 0xFF0E: // ．
        case 0xFF1A: // ：
        case 0xFF1B: // ；
        case 0xFF1F: // ？
        case 0xFF3B: // ［
        case 0xFF3D: // ］
        case 0xFF5B: // ｛
        case 0xFF5D: // ｝
        case 0xFF5E: // ～
            return true;
        default:
            return false;
        }
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (!isValidUnicodeScalar(cp)) {
            cp = kReplacementChar;
        }
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    static constexpr uint32_t decodeUtf8(std::string_view s, size_t& pos) noexcept {
        const Utf8Step st = stepUtf8(s, pos);
        pos += st.bytes;
        return st.codepoint;
    }

    static uint32_t findHalfwidthBase(uint32_t cp) noexcept {
        static constexpr std::pair<uint32_t, uint32_t> baseMap[] = {
            {0x30A2, 0xFF71}, {0x30A4, 0xFF72}, {0x30A6, 0xFF73}, {0x30A8, 0xFF74}, {0x30AA, 0xFF75},
            {0x30AB, 0xFF76}, {0x30AD, 0xFF77}, {0x30AF, 0xFF78}, {0x30B1, 0xFF79}, {0x30B3, 0xFF7A},
            {0x30B5, 0xFF7B}, {0x30B7, 0xFF7C}, {0x30B9, 0xFF7D}, {0x30BB, 0xFF7E}, {0x30BD, 0xFF7F},
            {0x30BF, 0xFF80}, {0x30C1, 0xFF81}, {0x30C4, 0xFF82}, {0x30C6, 0xFF83}, {0x30C8, 0xFF84},
            {0x30CA, 0xFF85}, {0x30CB, 0xFF86}, {0x30CC, 0xFF87}, {0x30CD, 0xFF88}, {0x30CE, 0xFF89},
            {0x30CF, 0xFF8A}, {0x30D2, 0xFF8B}, {0x30D5, 0xFF8C}, {0x30D8, 0xFF8D}, {0x30DB, 0xFF8E},
            {0x30DE, 0xFF8F}, {0x30DF, 0xFF90}, {0x30E0, 0xFF91}, {0x30E1, 0xFF92}, {0x30E2, 0xFF93},
            {0x30E4, 0xFF94}, {0x30E6, 0xFF95}, {0x30E8, 0xFF96}, {0x30E9, 0xFF97}, {0x30EA, 0xFF98},
            {0x30EB, 0xFF99}, {0x30EC, 0xFF9A}, {0x30ED, 0xFF9B}, {0x30EF, 0xFF9C}, {0x30F2, 0xFF66},
            {0x30F3, 0xFF9D}
        };

        for (const auto& p : baseMap) {
            if (p.first == cp) return p.second;
        }
        return 0;
    }

    static uint32_t findHalfwidthSmall(uint32_t cp) noexcept {
        static constexpr std::pair<uint32_t, uint32_t> smallMap[] = {
            {0x30A1, 0xFF67}, {0x30A3, 0xFF68}, {0x30A5, 0xFF69}, {0x30A7, 0xFF6A}, {0x30A9, 0xFF6B},
            {0x30C3, 0xFF6F}, {0x30E3, 0xFF6C}, {0x30E5, 0xFF6D}, {0x30E7, 0xFF6E}
        };

        for (const auto& p : smallMap) {
            if (p.first == cp) return p.second;
        }
        return 0;
    }

    static uint32_t findHalfwidthPunct(uint32_t cp) noexcept {
        static constexpr std::pair<uint32_t, uint32_t> punctMap[] = {
            {0x3000, 0x0020},
            {0x3001, 0xFF64},
            {0x3002, 0xFF61},
            {0x300C, 0xFF62},
            {0x300D, 0xFF63},
            {0x30FB, 0xFF65},
            {0x30FC, 0xFF70},
            {0x309B, 0xFF9E},
            {0x309C, 0xFF9F},
            {0x3099, 0xFF9E},
            {0x309A, 0xFF9F}
        };

        for (const auto& p : punctMap) {
            if (p.first == cp) return p.second;
        }
        return 0;
    }

    static std::string toHalfWidthKana(std::string_view s) {
        std::string out;
        size_t pos = 0;

        while (pos < s.size()) {
            uint32_t cp = decodeUtf8(s, pos);

            if (cp >= 0x3041 && cp <= 0x3096) cp += 0x60;

            if (uint32_t half = findHalfwidthSmall(cp)) {
                appendUtf8(out, half);
                continue;
            }

            if (uint32_t half = findHalfwidthBase(cp)) {
                appendUtf8(out, half);
                continue;
            }

            if (cp == 0x30F4) {
                appendUtf8(out, 0xFF73);
                appendUtf8(out, 0xFF9E);
                continue;
            }

            if (cp >= 0x30AC && cp <= 0x30DD) {
                if (uint32_t base = findHalfwidthBase(cp - 1)) {
                    appendUtf8(out, base);
                    appendUtf8(out, 0xFF9E);
                    continue;
                }
                if (uint32_t base = findHalfwidthBase(cp - 2)) {
                    appendUtf8(out, base);
                    appendUtf8(out, 0xFF9F);
                    continue;
                }
            }

            if (uint32_t punct = findHalfwidthPunct(cp)) {
                appendUtf8(out, punct);
                continue;
            }

            appendUtf8(out, cp);
        }

        return out;
    }

    static std::string kanaToRomaji(std::string_view hira) {
        static constexpr std::pair<std::string_view, std::string_view> kTable[] = {
            {"きゃ","kya"},{"きゅ","kyu"},{"きょ","kyo"},
            {"ぎゃ","gya"},{"ぎゅ","gyu"},{"ぎょ","gyo"},
            {"しゃ","sha"},{"しゅ","shu"},{"しょ","sho"},{"しぇ","she"},
            {"じゃ","ja"}, {"じゅ","ju"}, {"じょ","jo"}, {"じぇ","je"},
            {"ちゃ","cha"},{"ちゅ","chu"},{"ちょ","cho"},{"ちぇ","che"},
            {"ぢゃ","dya"},{"ぢゅ","dyu"},{"ぢょ","dyo"},
            {"にゃ","nya"},{"にゅ","nyu"},{"にょ","nyo"},
            {"ひゃ","hya"},{"ひゅ","hyu"},{"ひょ","hyo"},
            {"びゃ","bya"},{"びゅ","byu"},{"びょ","byo"},
            {"ぴゃ","pya"},{"ぴゅ","pyu"},{"ぴょ","pyo"},
            {"みゃ","mya"},{"みゅ","myu"},{"みょ","myo"},
            {"りゃ","rya"},{"りゅ","ryu"},{"りょ","ryo"},
            {"ふぁ","fa"}, {"ふぃ","fi"}, {"ふぇ","fe"}, {"ふぉ","fo"},
            {"ゔぁ","va"}, {"ゔぃ","vi"}, {"ゔぇ","ve"}, {"ゔぉ","vo"},
            {"ゔゃ","vya"},{"ゔゅ","vyu"},{"ゔょ","vyo"},
            {"くぁ","qa"}, {"くぃ","qi"}, {"くぇ","qe"}, {"くぉ","qo"},
            {"ぐぁ","gwa"},{"ぐぃ","gwi"},{"ぐぇ","gwe"},{"ぐぉ","gwo"},
            {"つぁ","tsa"},{"つぃ","tsi"},{"つぇ","tse"},{"つぉ","tso"},
            {"てゃ","tha"},{"てぃ","thi"},{"てゅ","thu"},{"てぇ","the"},{"てょ","tho"},
            {"でゃ","dha"},{"でぃ","dhi"},{"でゅ","dhu"},{"でぇ","dhe"},{"でょ","dho"},
            {"とぅ","twu"},{"どぅ","dwu"},
            {"うぁ","wha"},{"うぃ","wi"}, {"うぇ","we"}, {"うぉ","who"},
            {"いぇ","ye"},
            {"あ","a"},{"い","i"},{"う","u"},{"え","e"},{"お","o"},{"ゔ","vu"},
            {"か","ka"},{"き","ki"},{"く","ku"},{"け","ke"},{"こ","ko"},
            {"が","ga"},{"ぎ","gi"},{"ぐ","gu"},{"げ","ge"},{"ご","go"},
            {"さ","sa"},{"し","shi"},{"す","su"},{"せ","se"},{"そ","so"},
            {"ざ","za"},{"じ","ji"},{"ず","zu"},{"ぜ","ze"},{"ぞ","zo"},
            {"た","ta"},{"ち","chi"},{"つ","tsu"},{"て","te"},{"と","to"},
            {"だ","da"},{"ぢ","di"},{"づ","du"},{"で","de"},{"ど","do"},
            {"な","na"},{"に","ni"},{"ぬ","nu"},{"ね","ne"},{"の","no"},
            {"は","ha"},{"ひ","hi"},{"ふ","fu"},{"へ","he"},{"ほ","ho"},
            {"ば","ba"},{"び","bi"},{"ぶ","bu"},{"べ","be"},{"ぼ","bo"},
            {"ぱ","pa"},{"ぴ","pi"},{"ぷ","pu"},{"ぺ","pe"},{"ぽ","po"},
            {"ま","ma"},{"み","mi"},{"む","mu"},{"め","me"},{"も","mo"},
            {"や","ya"},{"ゆ","yu"},{"よ","yo"},
            {"ら","ra"},{"り","ri"},{"る","ru"},{"れ","re"},{"ろ","ro"},
            {"わ","wa"},{"を","wo"},{"ん","n"},
            {"ぁ","xa"},{"ぃ","xi"},{"ぅ","xu"},{"ぇ","xe"},{"ぉ","xo"},
            {"ゃ","xya"},{"ゅ","xyu"},{"ょ","xyo"},{"ゎ","xwa"},{"ヵ","xka"},{"ヶ","xke"},
            {"ー","-"},{"、",","},{"。","."},{"・","/"},{"「","["},{"」","]"}
        };

        std::string out;
        size_t i = 0;
        bool sokuon = false;
        while (i < hira.size()) {
            const std::string_view rem = hira.substr(i);
            if (rem.rfind("っ", 0) == 0) {
                sokuon = true;
                i += 3;
                continue;
            }
            bool matched = false;
            for (const auto& [k, r] : kTable) {
                if (rem.rfind(k, 0) == 0) {
                    if (sokuon && !r.empty()) {
                        out.push_back(r[0]);
                        sokuon = false;
                    }
                    out += r;
                    i += k.size();
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                if (sokuon) {
                    out += "xtu";
                    sokuon = false;
                }
                out.push_back(hira[i]);
                ++i;
            }
        }
        if (sokuon) out += "xtu";
        return out;
    }

    static bool hasAsciiAlpha(std::string_view s) noexcept {
        for (unsigned char c : s) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
                return true;
            }
        }
        return false;
    }

    static bool hasJapaneseKana(std::string_view s) noexcept {
        size_t pos = 0;
        while (pos < s.size()) {
            const uint32_t cp = decodeUtf8(s, pos);
            if ((cp >= 0x3041u && cp <= 0x3096u) || (cp >= 0x30A1u && cp <= 0x30FAu)) {
                return true;
            }
        }
        return false;
    }

    // ゼロヒープ・固定長バッファで全角カタカナへ変換する
    static size_t toFullWidthKatakanaFixed(std::string_view hira,
                                           char* outBuf,
                                           size_t outCap,
                                           bool* outTruncated = nullptr) noexcept {
        if (outTruncated != nullptr) *outTruncated = false;
        if (hira.empty()) return 0;
        if (outBuf == nullptr || outCap == 0) {
            if (outTruncated != nullptr) *outTruncated = true;
            return 0;
        }
        size_t outLen = 0;
        auto appendCp = [&](uint32_t cp) noexcept -> bool {
            if (!isValidUnicodeScalar(cp)) cp = kReplacementChar;
            if (cp < 0x80u) {
                if (outCap - outLen < 1u) return false;
                outBuf[outLen++] = static_cast<char>(cp);
            } else if (cp < 0x800u) {
                if (outCap - outLen < 2u) return false;
                outBuf[outLen++] = static_cast<char>(0xC0u | (cp >> 6));
                outBuf[outLen++] = static_cast<char>(0x80u | (cp & 0x3Fu));
            } else if (cp < 0x10000u) {
                if (outCap - outLen < 3u) return false;
                outBuf[outLen++] = static_cast<char>(0xE0u | (cp >> 12));
                outBuf[outLen++] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
                outBuf[outLen++] = static_cast<char>(0x80u | (cp & 0x3Fu));
            } else {
                if (outCap - outLen < 4u) return false;
                outBuf[outLen++] = static_cast<char>(0xF0u | (cp >> 18));
                outBuf[outLen++] = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
                outBuf[outLen++] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
                outBuf[outLen++] = static_cast<char>(0x80u | (cp & 0x3Fu));
            }
            return true;
        };

        for (size_t i = 0; i < hira.size();) {
            const Utf8Step st = stepUtf8(hira, i);
            if (st.bytes == 0u) break;
            i += st.bytes;
            uint32_t cp = st.codepoint;
            if (cp >= 0x3041u && cp <= 0x3096u) cp += 0x60u;
            if (!appendCp(cp)) {
                if (outTruncated != nullptr) *outTruncated = true;
                break;
            }
        }
        return outLen;
    }

    // ゼロヒープ・固定長バッファで半角カタカナへ変換する
    static size_t toHalfWidthKanaFixed(std::string_view s,
                                       char* outBuf,
                                       size_t outCap,
                                       bool* outTruncated = nullptr) noexcept {
        if (outTruncated != nullptr) *outTruncated = false;
        if (s.empty()) return 0;
        if (outBuf == nullptr || outCap == 0) {
            if (outTruncated != nullptr) *outTruncated = true;
            return 0;
        }
        size_t outLen   = 0;
        bool   overflow = false;
        auto appendCp = [&](uint32_t cp) noexcept -> bool {
            if (overflow) return false;
            if (!isValidUnicodeScalar(cp)) cp = kReplacementChar;
            if (cp < 0x80u) {
                if (outCap - outLen < 1u) { overflow = true; return false; }
                outBuf[outLen++] = static_cast<char>(cp);
            } else if (cp < 0x800u) {
                if (outCap - outLen < 2u) { overflow = true; return false; }
                outBuf[outLen++] = static_cast<char>(0xC0u | (cp >> 6));
                outBuf[outLen++] = static_cast<char>(0x80u | (cp & 0x3Fu));
            } else if (cp < 0x10000u) {
                if (outCap - outLen < 3u) { overflow = true; return false; }
                outBuf[outLen++] = static_cast<char>(0xE0u | (cp >> 12));
                outBuf[outLen++] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
                outBuf[outLen++] = static_cast<char>(0x80u | (cp & 0x3Fu));
            } else {
                if (outCap - outLen < 4u) { overflow = true; return false; }
                outBuf[outLen++] = static_cast<char>(0xF0u | (cp >> 18));
                outBuf[outLen++] = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
                outBuf[outLen++] = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
                outBuf[outLen++] = static_cast<char>(0x80u | (cp & 0x3Fu));
            }
            return true;
        };

        size_t pos = 0;
        while (pos < s.size() && !overflow) {
            uint32_t cp = decodeUtf8(s, pos);
            if (cp >= 0x3041u && cp <= 0x3096u) cp += 0x60u;

            if (uint32_t half = findHalfwidthSmall(cp)) {
                appendCp(half);
                continue;
            }
            if (uint32_t half = findHalfwidthBase(cp)) {
                appendCp(half);
                continue;
            }
            if (cp == 0x30F4u) {
                if (outCap - outLen < 6u) {
                    overflow = true;
                    break;
                }
                appendCp(0xFF73u);
                appendCp(0xFF9Eu);
                continue;
            }
            if (cp >= 0x30ACu && cp <= 0x30DDu) {
                if (uint32_t base = findHalfwidthBase(cp - 1u)) {
                    if (outCap - outLen < 6u) {
                        overflow = true;
                        break;
                    }
                    appendCp(base);
                    appendCp(0xFF9Eu);
                    continue;
                }
                if (uint32_t base = findHalfwidthBase(cp - 2u)) {
                    if (outCap - outLen < 6u) {
                        overflow = true;
                        break;
                    }
                    appendCp(base);
                    appendCp(0xFF9Fu);
                    continue;
                }
            }
            if (uint32_t punct = findHalfwidthPunct(cp)) {
                appendCp(punct);
                continue;
            }
            appendCp(cp);
        }
        if (outTruncated != nullptr) *outTruncated = overflow;
        return outLen;
    }

    static std::string toFullWidthKatakana(std::string_view hira) {
        std::string out;
        out.reserve(hira.size());
        for (size_t i = 0; i < hira.size();) {
            const Utf8Step st = stepUtf8(hira, i);
            if (st.bytes == 0u) break;
            i += st.bytes;
            uint32_t cp = st.codepoint;
            if (cp >= 0x3041u && cp <= 0x3096u) cp += 0x60u;
            appendUtf8(out, cp);
        }
        return out;
    }

    // F9/F10 連打サイクル用モード:
    // - F9:  0=全角小 (Lower), 1=全角大 (Upper), 2=全角先頭大 (Title)
    // - F10: 0=生文字列 (Raw), 1=半角大 (Upper), 2=半角先頭大 (Title)
    enum class AlphaCaseCycle : uint8_t {
        Default = 0,
        Upper   = 1,
        Title   = 2,
    };

    static std::string applyFnConversion(const std::string& hira,
                                         const std::string& rawAscii,
                                         FnKey fn,
                                         AlphaCaseCycle caseMode = AlphaCaseCycle::Default) {
        if (fn == FnKey::F6) return hira;
        if (fn == FnKey::F8) return toHalfWidthKana(hira);
        if (fn == FnKey::F7) return toFullWidthKatakana(hira);
        if (fn == FnKey::F9 || fn == FnKey::F10) {
            const std::string& in = rawAscii.empty() ? hira : rawAscii;
            const bool fullWidth  = (fn == FnKey::F9);
            std::string out;
            out.reserve(fullWidth ? in.size() * 3u : in.size());
            size_t pos = 0;
            bool wordStart = true;

            while (pos < in.size()) {
                uint32_t cp = decodeUtf8(in, pos);
                if (cp >= 'A' && cp <= 'Z') {
                    if (caseMode == AlphaCaseCycle::Default) {
                        if (fullWidth) cp = static_cast<uint32_t>(cp - 'A' + 'a');
                    } else if (caseMode == AlphaCaseCycle::Title) {
                        if (!wordStart) cp = static_cast<uint32_t>(cp - 'A' + 'a');
                    }
                    wordStart = false;
                } else if (cp >= 'a' && cp <= 'z') {
                    if (caseMode == AlphaCaseCycle::Upper) {
                        cp = static_cast<uint32_t>(cp - 'a' + 'A');
                    } else if (caseMode == AlphaCaseCycle::Title && wordStart) {
                        cp = static_cast<uint32_t>(cp - 'a' + 'A');
                    }
                    wordStart = false;
                } else if (cp >= '0' && cp <= '9') {
                    wordStart = false;
                } else {
                    wordStart = true;
                }

                if (fullWidth) {
                    if (cp == 0x20u) {
                        appendUtf8(out, 0x3000u);
                    } else if (cp >= 0x21u && cp <= 0x7Eu) {
                        appendUtf8(out, cp + 0xFEE0u);
                    } else {
                        appendUtf8(out, cp);
                    }
                } else {
                    appendUtf8(out, cp);
                }
            }
            return out;
        }
        return hira;
    }
};

} // namespace mokz
