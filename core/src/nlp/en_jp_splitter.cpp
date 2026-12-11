#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/input/kana_utils.hpp"
#include <node_scoring_config.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <limits>
#include <vector>

namespace mokz {

namespace {

// 辞書未ロード時のフォールバック専用・名詞／技術用語テーブル（非名詞機能語は含めない）
constexpr auto makeSortedFallbackEnglishNouns() {
    auto arr = std::to_array<std::string_view>({
        "adobe", "age", "alpha", "amazon", "amd", "android", "angular", "ansible",
        "apache", "api", "apple", "april", "area", "arm", "astro", "audio", "auto",
        "aws", "azure", "babel", "base", "beta", "blender", "blue", "booth", "brave",
        "build", "bundle", "byte", "cache", "canon", "cargo", "case", "casio", "chrome",
        "cinema", "circle", "claude", "clojure", "cloudflare", "code", "console", "core",
        "course", "create", "cuda", "cycle", "data", "date", "debug", "delete", "delta",
        "demo", "deploy", "device", "django", "docker", "drive", "echo", "edge", "engine",
        "epson", "erlang", "example", "face", "fanza", "fedora", "file", "firebase",
        "firefox", "firmware", "flame", "flutter", "force", "frame", "fujitsu", "game",
        "gate", "gcp", "gemini", "github", "gitlab", "gnome", "google", "grace", "grafana",
        "guide", "handle", "hardware", "hatena", "hello", "heroku", "hitachi", "home",
        "honda", "hope", "house", "huawei", "ibm", "icon", "idea", "image", "info",
        "intel", "iphone", "issue", "java", "javascript", "jira", "julia", "june", "kde",
        "kindle", "korg", "kyocera", "lambda", "lenovo", "lib", "libre", "life", "line",
        "linear", "linux", "llama", "local", "locale", "lua", "machine", "macos", "make",
        "malware", "maya", "mazda", "menu", "mercari", "merge", "message", "meta",
        "microsoft", "middleware", "mini", "mitsubishi", "mobile", "mode", "module",
        "mokz", "mouse", "mozilla", "name", "nature", "nintendo", "nikon", "ninja",
        "nissan", "node", "nokia", "note", "notion", "nvidia", "office", "onedrive",
        "onenote", "oneplus", "openai", "opera", "oppo", "oracle", "package", "page",
        "panasonic", "parse", "paste", "pause", "paypay", "people", "phone", "piano",
        "pipe", "pixiv", "place", "plane", "postgres", "potato", "power", "practice",
        "prettier", "price", "prime", "profile", "promise", "proxmox", "pulse", "push",
        "python", "qiita", "queue", "quote", "race", "rakuten", "range", "rate", "react",
        "readme", "realme", "release", "remote", "rename", "replace", "response", "ricoh",
        "role", "route", "ruby", "rule", "runtime", "rust", "sample", "samsung", "scala",
        "scale", "scene", "scheme", "scope", "score", "sega", "seiko", "sense", "sentry",
        "server", "service", "shape", "share", "side", "site", "size", "skeb", "slack",
        "slice", "slide", "smoke", "snake", "software", "sony", "source", "space", "square",
        "sqlite", "stage", "state", "steam", "stone", "storage", "store", "stripe", "style",
        "subaru", "sublime", "sudo", "supabase", "surface", "svelte", "table", "tailscale",
        "teams", "tesla", "theme", "time", "title", "toggle", "tool", "toshiba", "toyota",
        "trace", "trade", "tree", "trello", "tube", "tuple", "type", "typescript", "ubuntu",
        "unicode", "unity", "update", "upgrade", "usage", "value", "variable", "vercel",
        "version", "video", "vim", "vite", "vivo", "vmware", "voice", "volume", "vscode",
        "vue", "ware", "wave", "wikipedia", "window", "windows", "wine", "winui", "wire",
        "wordpress", "workspace", "xcode", "xiaomi", "yahoo", "yamaha", "youtube", "zenn",
        "zero", "zone",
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

constexpr auto kFallbackEnglishNouns = makeSortedFallbackEnglishNouns();

bool isFallbackEnglishNounLower(std::string_view lower) noexcept {
    if (lower.empty() || hp_ime::isExcludedNonNounEnglishWord(lower)) {
        return false;
    }
    const auto it = std::lower_bound(kFallbackEnglishNouns.begin(), kFallbackEnglishNouns.end(), lower);
    return it != kFallbackEnglishNouns.end() && *it == lower;
}

bool hasFallbackEnglishNounPrefixLower(std::string_view lower) noexcept {
    if (lower.empty()) return false;
    const auto it = std::lower_bound(kFallbackEnglishNouns.begin(), kFallbackEnglishNouns.end(), lower);
    return it != kFallbackEnglishNouns.end() && it->size() >= lower.size() &&
           it->compare(0, lower.size(), lower) == 0;
}

bool splitRuleOnlyBacktrack(std::string_view token,
                            const EngineRuntime* runtime,
                            EngineWorkspace* ws,
                            EnglishJapaneseSplitter::SplitResult& out,
                            bool liveTypingMode)
{
    out = {};
    const size_t n = token.size();
    if (n < 4u || n > 64u) return false;

    char lowerBuf[64];
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(token[i]);
        if (c < 0x21u || c > 0x7Eu) return false;
        lowerBuf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    }
    const std::string_view lowerAll(lowerBuf, n);

    // 1. 全体が英語名詞と一致、またはライブ入力中で前方一致が途切れていない場合は分割しない
    if (isFallbackEnglishNounLower(lowerAll)) {
        return false;
    }
    if (liveTypingMode && hasFallbackEnglishNounPrefixLower(lowerAll)) {
        return false;
    }

    // 2. 左から前方一致が途切れる位置まで走査し、完全一致英語名詞の終端を記録
    size_t exactLens[16];
    size_t exactCnt = 0;
    size_t breakLen = n + 1u;

    // 2文字以上の全大文字頭字語プレフィックス（例: UIwo, AIwo, OSno, APIwo）を名詞終端として記録
    size_t upperRun = 0;
    while (upperRun < n && token[upperRun] >= 'A' && token[upperRun] <= 'Z') {
        ++upperRun;
    }
    if (upperRun >= hp_ime::kDefaultNodeScoringConfig.splitter_min_english_len &&
        upperRun < n && token[upperRun] >= 'a' && token[upperRun] <= 'z') {
        exactLens[exactCnt++] = upperRun;
    }

    for (size_t len = 1u; len <= n; ++len) {
        const std::string_view pref = lowerAll.substr(0, len);
        if (isFallbackEnglishNounLower(pref) && len < n) {
            bool dup = false;
            for (size_t ei = 0; ei < exactCnt; ++ei) {
                if (exactLens[ei] == len) { dup = true; break; }
            }
            if (!dup && exactCnt < 16u) exactLens[exactCnt++] = len;
            size_t digitEnd = len;
            while (digitEnd < n && token[digitEnd] >= '0' && token[digitEnd] <= '9') {
                ++digitEnd;
            }
            if (digitEnd > len && digitEnd < n && exactCnt < 16u) {
                exactLens[exactCnt++] = digitEnd;
            }
        }
        if (breakLen > n && !hasFallbackEnglishNounPrefixLower(pref)) {
            breakLen = len;
        }
    }
    if (exactCnt == 0u || breakLen > n) {
        return false;
    }

    // 3. 最長の完全一致英語名詞終端からバックトラックして残余の厳格ローマ字・日本語辞書成立を検証
    const bool hasJaDict = (runtime != nullptr && ws != nullptr && runtime->enginesReady());
    const auto& scoringCfg = hp_ime::kDefaultNodeScoringConfig;

    for (size_t ci = exactCnt; ci > 0u; --ci) {
        const size_t k = exactLens[ci - 1u];
        if (k >= n) continue;

        const std::string_view tailRaw = token.substr(k);
        bool allLower = !tailRaw.empty();
        for (char c : tailRaw) {
            if (!(c >= 'a' && c <= 'z')) {
                allLower = false;
                break;
            }
        }
        if (!allLower) continue;

        // 残余側も英語名詞（例: buildtool）なら分割しない
        if (isFallbackEnglishNounLower(tailRaw)) {
            return false;
        }

        char kanaBuf[192];
        size_t kanaLen = 0;
        const bool allowTrailingN = !liveTypingMode || (tailRaw.size() >= 3u);
        if (!hp_ime::convertRomajiStrictToKanaFixed(tailRaw, kanaBuf, sizeof(kanaBuf), kanaLen, allowTrailingN)) {
            continue;
        }
        const std::string_view kanaSv(kanaBuf, kanaLen);
        const int kanaChars = hp_ime::countUtf8Codepoints(kanaSv);
        if (kanaChars <= 0) continue;

        if (liveTypingMode && kanaChars == 1 && tailRaw.size() < 2u) {
            continue;
        }

        if (hasJaDict && runtime->stage1().hasJapaneseDictPrefix(ws->stage1(), kanaSv)) {
            std::vector<std::string> cands;
            std::vector<int32_t> costs;
            try {
                runtime->stage1().decodeTopN(ws->stage1(), kanaSv, 4, cands, &costs, nullptr, nullptr);
            } catch (...) {}
            if (!costs.empty()) {
                const int32_t costPerChar = costs[0] / std::max<int32_t>(1, static_cast<int32_t>(kanaChars));
                if (costPerChar > scoringCfg.splitter_oov_cost_per_char_max) {
                    continue;
                }
            }
        }

        out.englishPart     = std::string(token.substr(0, k));
        out.kanaPart        = std::string(kanaSv);
        out.splitByteOffset = k;
        return true;
    }

    return false;
}

} // namespace

bool EnglishJapaneseSplitter::splitMixedToken(std::string_view token,
                                              const EngineRuntime& runtime,
                                              EngineWorkspace& ws,
                                              SplitResult& out,
                                              bool liveTypingMode)
{
    out = {};
    if (runtime.enginesReady() && runtime.stage1().hasEnDict()) {
        char kanaBuf[192];
        const auto res = runtime.stage1().detectEnglishToJapaneseBoundary(
            ws.stage1(), token, kanaBuf, sizeof(kanaBuf), liveTypingMode);
        if (!res.found) {
            return false;
        }
        out.englishPart     = std::string(token.substr(0, res.split_raw_offset));
        out.kanaPart        = std::string(kanaBuf, res.kana_len);
        out.splitByteOffset = res.split_raw_offset;
        return true;
    }
    return splitRuleOnlyBacktrack(token, &runtime, &ws, out, liveTypingMode);
}

bool EnglishJapaneseSplitter::splitMixedTokenRuleOnly(std::string_view token,
                                                      SplitResult& out,
                                                      bool liveTypingMode)
{
    return splitRuleOnlyBacktrack(token, nullptr, nullptr, out, liveTypingMode);
}

} // namespace mokz
