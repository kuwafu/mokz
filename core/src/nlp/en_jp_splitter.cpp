#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/input/romaji_converter.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <limits>
#include <vector>

namespace mokz {

namespace {

constexpr auto makeSortedCommonEnglishWords() {
    auto arr = std::to_array<std::string_view>({
        "able", "about", "above", "active", "adobe", "after", "age", "alive", "alone",
        "alpha", "already", "also", "amazon", "amd", "android", "angular", "another",
        "ansible", "apache", "api", "apple", "april", "area", "arm", "astro", "audio",
        "auto", "aws", "azure", "babel", "base", "before", "beta", "blender", "blue",
        "booth", "brave", "bundle", "byte", "cache", "came", "canon", "care", "case",
        "casio", "change", "chrome", "cinema", "circle", "claude", "close", "clojure",
        "cloudflare", "code", "come", "console", "continue", "core", "course", "create",
        "cuda", "cycle", "data", "date", "define", "delete", "delta", "demo", "device",
        "django", "docker", "done", "double", "drive", "echo", "edge", "else", "enable",
        "engine", "epson", "erlang", "example", "execute", "face", "false", "fanza",
        "fedora", "file", "fine", "firebase", "firefox", "firmware", "five", "flame",
        "flutter", "force", "frame", "free", "from", "fujitsu", "game", "gate", "gcp",
        "gemini", "github", "gitlab", "give", "gnome", "google", "grace", "grafana",
        "guide", "handle", "hardware", "hatena", "have", "hello", "here", "heroku",
        "hitachi", "home", "honda", "hope", "house", "huawei", "huge", "ibm", "icon",
        "idea", "image", "include", "info", "inline", "inside", "intel", "into",
        "iphone", "issue", "java", "javascript", "jira", "julia", "june", "kde",
        "kindle", "korg", "kyocera", "lambda", "large", "late", "lenovo", "lib",
        "libre", "life", "like", "line", "linear", "linux", "little", "live", "llama",
        "local", "locale", "love", "lua", "machine", "macos", "made", "make", "malware",
        "maybe", "maya", "mazda", "menu", "mercari", "merge", "message", "meta",
        "middle", "microsoft", "middleware", "mine", "mini", "mitsubishi", "mobile",
        "mode", "module", "mokz", "more", "mouse", "move", "mozilla", "name", "native",
        "nature", "nintendo", "nikon", "ninja", "nissan", "node", "nokia", "none",
        "note", "notion", "nvidia", "office", "once", "onedrive", "onenote", "oneplus",
        "online", "only", "onto", "openai", "opera", "oppo", "oracle", "outside",
        "package", "page", "panasonic", "parse", "paste", "pause", "paypay", "people",
        "phone", "pipe", "pixiv", "place", "plane", "please", "postgres", "power",
        "practice", "prettier", "price", "prime", "private", "profile", "promise",
        "proxmox", "pulse", "purple", "python", "qiita", "queue", "quote", "race",
        "rakuten", "range", "rare", "rate", "react", "readme", "realme", "release",
        "remote", "remove", "rename", "replace", "require", "reserve", "resolve",
        "response", "restore", "resume", "ricoh", "role", "route", "ruby", "rule",
        "runtime", "safe", "same", "sample", "samsung", "save", "scala", "scale",
        "scene", "scheme", "scope", "score", "secure", "sega", "seiko", "sense",
        "sentry", "service", "shape", "share", "sharp", "side", "simple", "since",
        "single", "site", "size", "skeb", "slack", "slice", "slide", "smoke", "snake",
        "software", "some", "sony", "source", "space", "spare", "square", "sqlite",
        "stable", "stage", "state", "static", "steam", "stone", "storage", "store",
        "stripe", "style", "subaru", "sublime", "supabase", "surface", "svelte",
        "table", "tailscale", "take", "teams", "tesla", "theme", "there", "these",
        "those", "three", "time", "title", "toggle", "toshiba", "toyota", "trace",
        "trade", "tree", "trello", "true", "tube", "tuple", "type", "typescript",
        "ubuntu", "unicode", "unique", "unity", "update", "upgrade", "usage", "use",
        "value", "variable", "vercel", "version", "video", "vim", "visible", "visual",
        "vite", "vivo", "vmware", "voice", "volume", "vscode", "vue", "ware", "wave",
        "welcome", "where", "while", "white", "whole", "whose", "wide", "wikipedia",
        "windows", "wine", "winui", "wire", "wordpress", "workspace", "write", "xcode",
        "xiaomi", "yahoo", "yamaha", "youtube", "zenn", "zero", "zone",
    });

    for (size_t i = 1; i < arr.size(); ++i) {
        std::string_view key = arr[i];
        size_t j = i;
        while (j > 0 && key < arr[j - 1]) {
            arr[j] = arr[j - 1];
            --j;
        }
        arr[j] = key;
    }
    return arr;
}

constexpr auto kCommonEnglishWords = makeSortedCommonEnglishWords();

bool isKnownEnglishWordLower(std::string_view lower) noexcept {
    auto it = std::lower_bound(kCommonEnglishWords.begin(), kCommonEnglishWords.end(), lower);
    return it != kCommonEnglishWords.end() && *it == lower;
}

std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool isVowel(char c) noexcept {
    switch (c) {
    case 'a': case 'i': case 'u': case 'e': case 'o':
    case 'A': case 'I': case 'U': case 'E': case 'O':
        return true;
    default:
        return false;
    }
}

bool isPureHiragana(std::string_view s) noexcept {
    if (s.empty()) return false;
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c0 = static_cast<unsigned char>(s[i]);
        if (c0 != 0xE3 || i + 2 >= s.size()) return false;
        const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
        const unsigned char c2 = static_cast<unsigned char>(s[i + 2]);
        const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x0Fu) << 12) |
                            ((static_cast<uint32_t>(c1) & 0x3Fu) << 6) |
                            (static_cast<uint32_t>(c2) & 0x3Fu);
        if (!(cp >= 0x3041u && cp <= 0x3096u)) {
            return false;
        }
        i += 3;
    }
    return true;
}

bool startsWithSmallKana(std::string_view kana) noexcept {
    if (kana.size() < 3) return false;
    size_t pos = 0;
    const uint32_t cp = KanaUtils::decodeUtf8(kana, pos);
    switch (cp) {
    case 0x3041: // ぁ
    case 0x3043: // ぃ
    case 0x3045: // ぅ
    case 0x3047: // ぇ
    case 0x3049: // ぉ
    case 0x3063: // っ
    case 0x3083: // ゃ
    case 0x3085: // ゅ
    case 0x3087: // ょ
    case 0x308E: // ゎ
    case 0x3093: // ん
        return true;
    default:
        return false;
    }
}

bool convertPureRomajiToKana(std::string_view romaji, std::string& outKana) {
    outKana.clear();
    if (romaji.empty()) return false;
    for (unsigned char c : romaji) {
        if (!(c >= 'a' && c <= 'z')) return false;
    }

    RomajiConverter conv;
    for (char c : romaji) {
        auto res = conv.feed(c);
        if (!res.committedKana.empty()) {
            outKana += res.committedKana;
        }
    }
    const std::string flushed = conv.flush();
    if (!flushed.empty()) {
        outKana += flushed;
    }
    if (outKana.empty() || !isPureHiragana(outKana) || startsWithSmallKana(outKana)) {
        outKana.clear();
        return false;
    }
    return true;
}

bool startsWithAny(std::string_view s, const std::initializer_list<std::string_view>& prefixes) noexcept {
    for (std::string_view p : prefixes) {
        if (s.size() >= p.size() && s.compare(0, p.size(), p) == 0) {
            return true;
        }
    }
    return false;
}

// 日本語の自然な境界（助詞・助動詞・機能語）から始まるか判定
enum class KanaBoundaryStrength : uint8_t {
    None        = 0,
    WeakSingle  = 1, // 1文字助詞 (は/が/に/で/の/と/へ/も/や/か)
    StrongMulti = 2, // 2文字以上の機能語 (です/ます/から/まで/とは/について/では/には 等) または "を"
};

KanaBoundaryStrength classifyKanaBoundary(std::string_view kana) noexcept {
    if (startsWithAny(kana, {
            "を",
            "について", "とは", "から", "まで", "より",
            "です", "ます", "した", "して", "する", "される", "できる",
            "では", "には", "への", "での", "との", "にも", "でも", "から",
            "など", "だけ", "ほど", "ながら", "ので", "のに", "って", "じゃ", "かも"})) {
        return KanaBoundaryStrength::StrongMulti;
    }
    if (startsWithAny(kana, {"は", "が", "に", "で", "の", "と", "へ", "も", "や", "か"})) {
        return KanaBoundaryStrength::WeakSingle;
    }
    return KanaBoundaryStrength::None;
}

// 英語語幹としての確からしさスコア（高いほど自然な英単語・固有名詞）
int scoreEnglishPrefix(std::string_view eng) noexcept {
    if (eng.empty()) return -1000;
    int score = 0;

    const std::string lower = toLowerAscii(eng);
    const bool knownWord    = isKnownEnglishWordLower(lower);
    if (knownWord) {
        score += 40;
    }

    // 内部大文字 (CamelCase: GitHub, MacOS, WinUI, PowerShell 等)、全大文字頭字語 (UI, AI, UX, OS, API 等)、
    // 数字混在 (Windows11, Win32 等) を評価
    bool hasInternalUpper = false;
    bool hasDigitOrSym    = false;
    bool hasNonRomajiPair = false;
    bool allUpperOrDigit  = (eng.size() >= 2);
    size_t upperCount     = 0;
    for (size_t i = 0; i < eng.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(eng[i]);
        const bool isUpper    = (c >= 'A' && c <= 'Z');
        const bool isDigit    = (c >= '0' && c <= '9');
        if (isUpper) ++upperCount;
        if (!(isUpper || isDigit)) allUpperOrDigit = false;
        if (i >= 1) {
            if (isUpper) hasInternalUpper = true;
            if (isDigit || c == '_' || c == '-' || c == '.' || c == '+' || c == '#') {
                hasDigitOrSym = true;
            }
            const char prev = static_cast<char>(std::tolower(static_cast<unsigned char>(eng[i - 1])));
            const char curr = static_cast<char>(std::tolower(c));
            if (!isVowel(prev) && !isVowel(curr) && prev != 'n' && prev != curr &&
                !(curr == 'y' || curr == 'h')) {
                hasNonRomajiPair = true;
            }
        }
    }

    if (hasInternalUpper) score += 25;
    if (allUpperOrDigit && upperCount >= 2) score += 25;
    if (hasDigitOrSym)    score += 25;
    if (hasNonRomajiPair) score += 15;

    // 英語固有の末尾子音 (b,c,d,f,g,h,j,k,l,m,p,q,r,s,t,v,w,x,z)
    const char last = static_cast<char>(std::tolower(static_cast<unsigned char>(eng.back())));
    if (!isVowel(last) && last != 'n' && last != 'y') {
        score += 20;
    } else if (last == 'n' && eng.size() >= 4) {
        score += 10;
    } else if (eng.size() >= 2 && (eng.ends_with("le") || eng.ends_with("me") ||
                                   eng.ends_with("ne") || eng.ends_with("re") ||
                                   eng.ends_with("se") || eng.ends_with("te") ||
                                   eng.ends_with("de") || eng.ends_with("ce") ||
                                   eng.ends_with("ge") || eng.ends_with("ke") ||
                                   eng.ends_with("ve"))) {
        score += 12;
    }

    if (eng.size() >= 3) score += 8;
    if (eng.size() <= 1) score -= 50;
    return score;
}

bool splitImpl(std::string_view token,
               const EngineRuntime* runtime,
               EngineWorkspace* ws,
               EnglishJapaneseSplitter::SplitResult& out,
               bool liveTypingMode)
{
    out = {};
    if (token.size() < 4) return false;

    // 起点は Shift+大文字 (A-Z) であること
    const unsigned char first = static_cast<unsigned char>(token[0]);
    if (!(first >= 'A' && first <= 'Z')) return false;

    // 全文字印字可能 ASCII かつ末尾がローマ字終端可能文字 (母音または 'n') であること
    for (unsigned char c : token) {
        if (c < 0x21u || c > 0x7Eu) return false;
    }
    const char tailCh = token.back();
    if (!(tailCh == 'a' || tailCh == 'i' || tailCh == 'u' || tailCh == 'e' || tailCh == 'o' || tailCh == 'n')) {
        return false;
    }

    // 全体が既知の単一英単語であれば絶対に分割しない
    if (isKnownEnglishWordLower(toLowerAscii(token))) {
        return false;
    }

    // 日本語部分は純粋な小文字 [a-z] 連続なので、最後の非小文字文字の直後以降から探索する
    size_t minSplit = 2;
    for (size_t i = token.size(); i > 0; --i) {
        const unsigned char c = static_cast<unsigned char>(token[i - 1]);
        if (!(c >= 'a' && c <= 'z')) {
            minSplit = std::max(minSplit, i);
            break;
        }
    }
    if (minSplit >= token.size() - 1) return false;

    int bestScore = std::numeric_limits<int>::min();
    EnglishJapaneseSplitter::SplitResult bestResult{};
    bool found = false;

    for (size_t k = minSplit; k + 2 <= token.size(); ++k) {
        const std::string_view engPart    = token.substr(0, k);
        const std::string_view romajiPart = token.substr(k);

        std::string kana;
        if (!convertPureRomajiToKana(romajiPart, kana)) {
            continue;
        }

        const size_t kanaChars = KanaUtils::countUtf8Chars(kana);
        const KanaBoundaryStrength boundary = classifyKanaBoundary(kana);
        const int engScore = scoreEnglishPrefix(engPart);

        if (engScore < 20) {
            continue;
        }

        if (liveTypingMode) {
            // 入力中の自動切替は誤爆防止のため、明確な日本語境界を要求する:
            // - "を" ("wo") 単独または "を..." (英語単語の末尾になり得ない)
            // - 2文字以上の機能語先頭 (です/ます/から/まで/について/とは 等)
            // - 1文字助詞 (の/で/に/は/が/と/へ/も) + 後続かな 1文字以上 (計 2かな以上)
            const bool strongSingleWo = (kana == "を" || kana.starts_with("を"));
            const bool strongMulti    = (boundary == KanaBoundaryStrength::StrongMulti && kanaChars >= 2);
            const bool particlePlus   = (boundary == KanaBoundaryStrength::WeakSingle && kanaChars >= 2);
            if (!(strongSingleWo || strongMulti || particlePlus)) {
                continue;
            }
            if (engPart.size() < 3 && engScore < 45) {
                continue;
            }
        } else {
            // 明示変換時: 助詞先頭 (1かな以上) または 3かな以上の自然な日本語
            if (boundary == KanaBoundaryStrength::None && kanaChars < 3) {
                continue;
            }
            if (kanaChars == 1 && boundary == KanaBoundaryStrength::None) {
                continue;
            }
        }

        int totalScore = engScore;
        if (boundary == KanaBoundaryStrength::StrongMulti) totalScore += 35;
        else if (boundary == KanaBoundaryStrength::WeakSingle) totalScore += 20;
        totalScore += static_cast<int>(std::min<size_t>(kanaChars, 6)) * 4;

        // 実辞書がある場合は Stage1 の 1 文字あたり変換コストで日本語らしさを検証・加点
        if (runtime != nullptr && ws != nullptr && runtime->enginesReady()) {
            std::vector<std::string> cands;
            std::vector<int32_t> costs;
            try {
                runtime->stage1().decodeTopN(ws->stage1(), kana, 4, cands, &costs, nullptr, nullptr);
            } catch (...) {}
            if (!costs.empty()) {
                const auto& scoringCfg = hp_ime::kDefaultNodeScoringConfig;
                const int32_t costPerChar = costs[0] / std::max<int32_t>(1, static_cast<int32_t>(kanaChars));
                // コストが異常に高い (OOV 連発) かな列は不自然な分割として減点・除外
                if (costPerChar > scoringCfg.splitter_oov_cost_per_char_max &&
                    boundary != KanaBoundaryStrength::StrongMulti) {
                    continue;
                }
                if (costPerChar < scoringCfg.splitter_good_cost_per_char_max) {
                    totalScore += 20;
                } else if (costPerChar < scoringCfg.splitter_fair_cost_per_char_max) {
                    totalScore += 10;
                }
            }
        }

        // より長く自然な英語語幹を優先
        totalScore += static_cast<int>(engPart.size()) * 2;

        if (!found || totalScore > bestScore) {
            bestScore                  = totalScore;
            bestResult.englishPart     = std::string(engPart);
            bestResult.kanaPart        = std::move(kana);
            bestResult.splitByteOffset = k;
            found                      = true;
        }
    }

    if (!found || bestScore < 45) {
        return false;
    }

    out = std::move(bestResult);
    return true;
}

} // namespace

bool EnglishJapaneseSplitter::splitMixedToken(std::string_view token,
                                              const EngineRuntime& runtime,
                                              EngineWorkspace& ws,
                                              SplitResult& out,
                                              bool liveTypingMode)
{
    return splitImpl(token, &runtime, &ws, out, liveTypingMode);
}

bool EnglishJapaneseSplitter::splitMixedTokenRuleOnly(std::string_view token,
                                                      SplitResult& out,
                                                      bool liveTypingMode)
{
    return splitImpl(token, nullptr, nullptr, out, liveTypingMode);
}

} // namespace mokz
