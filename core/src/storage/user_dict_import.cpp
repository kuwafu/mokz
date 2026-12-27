#include "mokz/storage/user_dict_import.hpp"
#include "mokz/config/mokz_config.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/platform/storage_paths.hpp"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <unordered_set>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <iconv.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mokz {

namespace {

constexpr std::string_view kDefaultPosLabel = "名詞";

std::string_view trimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool isWhitespaceOnlyAscii(std::string_view sv) noexcept {
    for (char c : sv) {
        if (c != ' ' && c != '\t' && c != '\r') return false;
    }
    return true;
}

std::string_view stripUtf8Bom(std::string_view sv) noexcept {
    if (sv.size() >= 3u &&
        static_cast<unsigned char>(sv[0]) == 0xEFu &&
        static_cast<unsigned char>(sv[1]) == 0xBBu &&
        static_cast<unsigned char>(sv[2]) == 0xBFu) {
        sv.remove_prefix(3u);
    }
    return sv;
}

std::string normalizeLineEndings(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '\r') {
            out.push_back('\n');
            if (i + 1u < sv.size() && sv[i + 1u] == '\n') {
                ++i;
            }
        } else {
            out.push_back(sv[i]);
        }
    }
    return out;
}

bool decodeCp932ToUtf8(std::string_view raw, std::string& outUtf8) {
    outUtf8.clear();
    if (raw.empty()) return true;

#if defined(_WIN32)
    if (raw.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    const int srcLen = static_cast<int>(raw.size());
    const int wideLen = ::MultiByteToWideChar(
        932, MB_ERR_INVALID_CHARS, raw.data(), srcLen, nullptr, 0);
    if (wideLen <= 0) return false;

    std::wstring wide(static_cast<size_t>(wideLen), L'\0');
    const int wideWritten = ::MultiByteToWideChar(
        932, MB_ERR_INVALID_CHARS, raw.data(), srcLen, wide.data(), wideLen);
    if (wideWritten <= 0) return false;

    const int u8Len = ::WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wideWritten, nullptr, 0, nullptr, nullptr);
    if (u8Len <= 0) return false;

    outUtf8.resize(static_cast<size_t>(u8Len), '\0');
    const int u8Written = ::WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), wideWritten, outUtf8.data(), u8Len, nullptr, nullptr);
    if (u8Written <= 0) {
        outUtf8.clear();
        return false;
    }
    outUtf8.resize(static_cast<size_t>(u8Written));
    return true;
#else
    constexpr size_t kMaxOutputBytes = 32u * 1024u * 1024u; // 32 MiB 上限
    if (raw.size() > kMaxOutputBytes) {
        return false;
    }

    iconv_t cd = ::iconv_open("UTF-8", "CP932");
    if (cd == reinterpret_cast<iconv_t>(-1)) {
        return false;
    }

    char*  inPtr  = const_cast<char*>(raw.data());
    size_t inLeft = raw.size();
    const size_t initCap = (raw.size() > kMaxOutputBytes / 2u)
                               ? kMaxOutputBytes
                               : std::max<size_t>(64u, raw.size() * 2u);
    outUtf8.resize(initCap);
    size_t outPos = 0u;

    auto growBuffer = [&]() -> bool {
        if (outUtf8.size() >= kMaxOutputBytes) {
            return false;
        }
        const size_t nextSize = (outUtf8.size() > kMaxOutputBytes / 2u)
                                    ? kMaxOutputBytes
                                    : (outUtf8.size() * 2u);
        if (nextSize <= outUtf8.size() || nextSize - outPos < 16u) {
            return false;
        }
        outUtf8.resize(nextSize);
        return true;
    };

    bool ok = true;
    while (inLeft > 0u) {
        if (outUtf8.size() - outPos < 16u && !growBuffer()) {
            ok = false;
            break;
        }
        char*  outPtr  = outUtf8.data() + outPos;
        size_t outLeft = outUtf8.size() - outPos;
        const size_t rc = ::iconv(cd, &inPtr, &inLeft, &outPtr, &outLeft);
        outPos = static_cast<size_t>(outPtr - outUtf8.data());
        if (rc == static_cast<size_t>(-1)) {
            if (errno == E2BIG) {
                if (!growBuffer()) {
                    ok = false;
                    break;
                }
                continue;
            }
            ok = false;
            break;
        }
    }
    if (ok) {
        while (true) {
            if (outUtf8.size() - outPos < 16u && !growBuffer()) {
                ok = false;
                break;
            }
            char*  outPtr  = outUtf8.data() + outPos;
            size_t outLeft = outUtf8.size() - outPos;
            const size_t rc = ::iconv(cd, nullptr, nullptr, &outPtr, &outLeft);
            outPos = static_cast<size_t>(outPtr - outUtf8.data());
            if (rc == static_cast<size_t>(-1)) {
                if (errno == E2BIG) {
                    if (!growBuffer()) {
                        ok = false;
                        break;
                    }
                    continue;
                }
                ok = false;
            }
            break;
        }
    }

    ::iconv_close(cd);
    if (!ok) {
        outUtf8.clear();
        return false;
    }
    outUtf8.resize(outPos);
    return true;
#endif
}

bool validateImportField(std::string_view sv,
                         size_t maxChars,
                         bool& outInvalidOrCtrl,
                         bool& outTooLong) noexcept {
    outInvalidOrCtrl = false;
    outTooLong       = false;
    if (sv.empty() || isWhitespaceOnlyAscii(sv)) {
        return false;
    }
    size_t chars = 0u;
    for (size_t i = 0; i < sv.size();) {
        const KanaUtils::Utf8Step st = KanaUtils::stepUtf8(sv, i);
        if (!st.valid || st.bytes == 0u) {
            outInvalidOrCtrl = true;
            return false;
        }
        const uint32_t cp = st.codepoint;
        if (cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp <= 0x9Fu)) {
            outInvalidOrCtrl = true;
            return false;
        }
        ++chars;
        if (chars > maxChars) {
            outTooLong = true;
            return false;
        }
        i += st.bytes;
    }
    return true;
}

bool readRegularFileBounded(const std::filesystem::path& path,
                            size_t maxBytes,
                            bool allowMissing,
                            std::string& outBytes,
                            bool& outExists,
                            std::string& outError) {
    outBytes.clear();
    outExists = false;
    outError.clear();

#if defined(_WIN32)
    HANDLE h = ::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (allowMissing && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
            return true;
        }
        outExists = true;
        outError = "ファイルを開けませんでした（Win32 error " + std::to_string(err) + "）。";
        return false;
    }

    outExists = true;
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileType(h) != FILE_TYPE_DISK ||
        !::GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        ::CloseHandle(h);
        outError = "通常ファイルではないため読み込めません。";
        return false;
    }

    LARGE_INTEGER fileSize{};
    if (::GetFileSizeEx(h, &fileSize) && fileSize.QuadPart > static_cast<LONGLONG>(maxBytes)) {
        ::CloseHandle(h);
        outError = "ファイルサイズが上限（" + std::to_string(maxBytes / (1024u * 1024u)) +
                   " MiB）を超えています。";
        return false;
    }

    char buf[4096];
    while (true) {
        DWORD readBytes = 0;
        if (!::ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &readBytes, nullptr)) {
            const DWORD err = ::GetLastError();
            ::CloseHandle(h);
            outBytes.clear();
            outError = "ファイルの読み込みに失敗しました（Win32 error " + std::to_string(err) + "）。";
            return false;
        }
        if (readBytes == 0u) break;
        if (outBytes.size() + static_cast<size_t>(readBytes) > maxBytes) {
            ::CloseHandle(h);
            outBytes.clear();
            outError = "ファイルサイズが上限（" + std::to_string(maxBytes / (1024u * 1024u)) +
                       " MiB）を超えています。";
            return false;
        }
        outBytes.append(buf, static_cast<size_t>(readBytes));
    }
    ::CloseHandle(h);
    return true;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        const int err = errno;
        if (allowMissing && err == ENOENT) {
            return true;
        }
        outExists = true;
        outError = (err == ELOOP)
                       ? "シンボリックリンクは読み込めません。"
                       : ("ファイルを開けませんでした（errno " + std::to_string(err) + "）。");
        return false;
    }

    outExists = true;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        outError = "通常ファイルではないため読み込めません。";
        return false;
    }
    if (st.st_size > 0 && static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(maxBytes)) {
        ::close(fd);
        outError = "ファイルサイズが上限（" + std::to_string(maxBytes / (1024u * 1024u)) +
                   " MiB）を超えています。";
        return false;
    }

    char buf[4096];
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err = errno;
            ::close(fd);
            outBytes.clear();
            outError = "ファイルの読み込みに失敗しました（errno " + std::to_string(err) + "）。";
            return false;
        }
        if (n == 0) break;
        if (outBytes.size() + static_cast<size_t>(n) > maxBytes) {
            ::close(fd);
            outBytes.clear();
            outError = "ファイルサイズが上限（" + std::to_string(maxBytes / (1024u * 1024u)) +
                       " MiB）を超えています。";
            return false;
        }
        outBytes.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return true;
#endif
}

struct PairHash {
    size_t operator()(const std::pair<std::string_view, std::string_view>& p) const noexcept {
        const size_t h1 = std::hash<std::string_view>{}(p.first);
        const size_t h2 = std::hash<std::string_view>{}(p.second);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

using KeySet = std::unordered_set<std::pair<std::string_view, std::string_view>, PairHash>;

void collectExistingKeys(std::string_view normalized, KeySet& seen) {
    size_t pos = 0u;
    while (pos < normalized.size()) {
        const size_t nl = normalized.find('\n', pos);
        const std::string_view line = (nl == std::string_view::npos)
                                          ? normalized.substr(pos)
                                          : normalized.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? normalized.size() : (nl + 1u);

        if (isWhitespaceOnlyAscii(line)) continue;
        size_t first = 0u;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) {
            ++first;
        }
        if (first < line.size() && (line[first] == '#' || line[first] == '!')) continue;

        const size_t tab1 = line.find('\t');
        if (tab1 == std::string_view::npos) continue;
        const size_t tab2 = line.find('\t', tab1 + 1u);
        const std::string_view yomi = line.substr(0u, tab1);
        const std::string_view surface =
            (tab2 == std::string_view::npos)
                ? line.substr(tab1 + 1u)
                : line.substr(tab1 + 1u, tab2 - (tab1 + 1u));
        if (!yomi.empty() && !surface.empty()) {
            seen.emplace(yomi, surface);
        }
    }
}

} // namespace

std::optional<uint16_t> mapUserDictPosCategoryToId(std::string_view category) noexcept {
    const std::string_view c = trimAscii(category);
    if (c.empty()) return uint16_t{1851u};

    // リポジトリ内（node_scoring_config.hpp / stage1_engine.hpp）で検証済みの Mozc id.def ID のみ固定マッピングする。
    // 未検証のカテゴリ（副詞・感動詞・組織 等）は推測 ID を使わず nullopt を返す。
    if (c == "名詞" || c == "一般名詞" || c == "名詞,一般") return uint16_t{1851u};
    if (c == "サ変名詞" || c == "サ変" || c == "名詞,サ変接続") return uint16_t{1841u};
    if (c == "固有名詞" || c == "名詞,固有名詞,一般") return uint16_t{1920u};
    if (c == "人名" || c == "名詞,固有名詞,人名,一般") return uint16_t{1921u};
    if (c == "名" || c == "名詞,固有名詞,人名,名") return uint16_t{1922u};
    if (c == "姓" || c == "名詞,固有名詞,人名,姓") return uint16_t{1923u};
    if (c == "地名" || c == "地域" || c == "名詞,固有名詞,地域,一般") return uint16_t{1924u};
    if (c == "接尾人名" || c == "名詞,接尾,人名") return uint16_t{1999u};
    if (c == "数" || c == "数詞" || c == "名詞,数") return uint16_t{2044u};
    return std::nullopt;
}

UserDictParseResult parseUserDictImportBytes(std::string_view rawBytes) {
    UserDictParseResult res;

    if (rawBytes.size() > kUserDictImportMaxFileBytes) {
        res.errorReason = "ファイルサイズが上限（10 MiB）を超えています。";
        return res;
    }

    const size_t probeLen = std::min(rawBytes.size(), kUserDictImportBinaryProbe);
    if (rawBytes.substr(0u, probeLen).find('\0') != std::string_view::npos) {
        res.errorReason = "バイナリファイルの可能性があるため読み込めません（NULLバイト検出）。";
        return res;
    }

    std::string decodedBuf;
    std::string_view decodedView;
    const std::string_view utf8Candidate = stripUtf8Bom(rawBytes);
    if (KanaUtils::isValidUtf8(utf8Candidate)) {
        decodedView = utf8Candidate;
    } else if (decodeCp932ToUtf8(rawBytes, decodedBuf) && KanaUtils::isValidUtf8(decodedBuf)) {
        decodedView = decodedBuf;
    } else {
        res.errorReason = "文字コードを判定できませんでした（UTF-8 / Shift_JIS 以外は非対応）。";
        return res;
    }

    const std::string normalized = normalizeLineEndings(decodedView);
    auto recordInvalid = [&](size_t lineNo, std::string reason) {
        ++res.invalidCount;
        if (res.invalidSamples.size() < kUserDictImportMaxSamples) {
            res.invalidSamples.push_back(ImportErrorSample{lineNo, std::move(reason)});
        }
    };

    size_t lineStart = 0u;
    size_t lineNo    = 0u;
    while (lineStart < normalized.size()) {
        ++lineNo;
        const size_t nl = normalized.find('\n', lineStart);
        const std::string_view line = (nl == std::string_view::npos)
                                          ? std::string_view(normalized).substr(lineStart)
                                          : std::string_view(normalized).substr(lineStart, nl - lineStart);
        lineStart = (nl == std::string_view::npos) ? normalized.size() : (nl + 1u);

        if (isWhitespaceOnlyAscii(line)) {
            continue;
        }
        size_t first = 0u;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) {
            ++first;
        }
        if (first < line.size() && (line[first] == '#' || line[first] == '!')) {
            continue;
        }

        const size_t tab1 = line.find('\t');
        if (tab1 == std::string_view::npos) {
            recordInvalid(lineNo, "タブ区切りがありません");
            continue;
        }
        const size_t tab2 = line.find('\t', tab1 + 1u);
        const size_t tab3 = (tab2 == std::string_view::npos) ? std::string_view::npos : line.find('\t', tab2 + 1u);

        const std::string_view yomi = line.substr(0u, tab1);
        const std::string_view surface =
            (tab2 == std::string_view::npos)
                ? line.substr(tab1 + 1u)
                : line.substr(tab1 + 1u, tab2 - (tab1 + 1u));
        const std::string_view posCol =
            (tab2 == std::string_view::npos)
                ? std::string_view{}
                : trimAscii((tab3 == std::string_view::npos)
                                ? line.substr(tab2 + 1u)
                                : line.substr(tab2 + 1u, tab3 - (tab2 + 1u)));

        bool yomiInvalid = false, yomiTooLong = false;
        const bool yomiOk = validateImportField(yomi, kUserDictImportMaxFieldChars, yomiInvalid, yomiTooLong);
        bool surfInvalid = false, surfTooLong = false;
        const bool surfOk = validateImportField(surface, kUserDictImportMaxFieldChars, surfInvalid, surfTooLong);

        if (!yomiOk || !surfOk) {
            if (yomiInvalid || surfInvalid) {
                recordInvalid(lineNo, "読みまたは表記に制御文字が含まれています");
            } else if (yomiTooLong || surfTooLong) {
                recordInvalid(lineNo, "読みまたは表記が 128 文字を超えています");
            } else {
                recordInvalid(lineNo, "読みまたは表記が空です");
            }
            continue;
        }

        const bool validPos = !posCol.empty() && mapUserDictPosCategoryToId(posCol).has_value();
        res.entries.push_back(ParsedUserDictEntry{
            std::string(yomi),
            std::string(surface),
            validPos ? std::string(posCol) : std::string(kDefaultPosLabel),
        });
    }

    const size_t totalTargetRows = res.entries.size() + res.invalidCount;
    if (res.entries.empty()) {
        res.errorReason = "有効な辞書エントリが 0 件のため取り込みを中止しました。";
        return res;
    }
    if (totalTargetRows >= 10u && res.invalidCount * 10u > totalTargetRows * 9u) {
        res.errorReason = "不正な行の割合が 90% を超えたため取り込みを中止しました。";
        return res;
    }

    res.ok = true;
    return res;
}

UserDictImportResult importUserDictFile(const std::filesystem::path& sourcePath,
                                        const std::filesystem::path& targetDictPath) {
    UserDictImportResult res;

    if (sourcePath.empty()) {
        res.errorReason = "取り込み元ファイルが指定されていません。";
        return res;
    }
    if (targetDictPath.empty()) {
        res.errorReason = "保存先 user_dict.tsv のパスが指定されていません。";
        return res;
    }

    std::string rawSource;
    bool sourceExists = false;
    std::string readErr;
    if (!readRegularFileBounded(sourcePath, kUserDictImportMaxFileBytes, false,
                                rawSource, sourceExists, readErr)) {
        res.errorReason = std::move(readErr);
        return res;
    }

    UserDictParseResult parsed = parseUserDictImportBytes(rawSource);
    res.invalidCount   = parsed.invalidCount;
    res.invalidSamples = std::move(parsed.invalidSamples);
    if (!parsed.ok) {
        res.errorReason = std::move(parsed.errorReason);
        return res;
    }

    const std::filesystem::path lockPath = targetDictPath.parent_path() / "user_dict.lock";
    platform::ScopedFileLock fileLock(lockPath);
    if (!fileLock.isLocked()) {
        res.errorReason = "user_dict.tsv のロックを取得できませんでした。";
        return res;
    }

    std::string existingRaw;
    bool existingExists = false;
    std::string existingErr;
    if (!readRegularFileBounded(targetDictPath, kUserDictMaxFileBytes, true,
                                existingRaw, existingExists, existingErr)) {
        res.errorReason = "既存の user_dict.tsv を読み込めませんでした（" + existingErr + "）。";
        return res;
    }

    const std::string existingScan =
        existingExists ? normalizeLineEndings(stripUtf8Bom(existingRaw)) : std::string{};
    KeySet seen;
    seen.reserve(parsed.entries.size() + 64u);
    if (!existingScan.empty()) {
        collectExistingKeys(existingScan, seen);
    }

    std::string toAppend;
    for (const ParsedUserDictEntry& entry : parsed.entries) {
        if (seen.count({entry.yomi, entry.surface}) > 0u) {
            ++res.duplicateCount;
            continue;
        }
        seen.emplace(entry.yomi, entry.surface);
        ++res.addedCount;
        toAppend.append(entry.yomi);
        toAppend.push_back('\t');
        toAppend.append(entry.surface);
        toAppend.push_back('\t');
        toAppend.append(entry.pos);
        toAppend.push_back('\n');
    }

    if (res.addedCount > 0u) {
        const size_t sepBytes = (!existingRaw.empty() && existingRaw.back() != '\n') ? 1u : 0u;
        if (toAppend.size() > kUserDictMaxFileBytes ||
            existingRaw.size() + sepBytes > kUserDictMaxFileBytes - toAppend.size()) {
            res.addedCount = 0u;
            res.errorReason = "取り込み後の user_dict.tsv が上限（2 MiB）を超えるため中止しました。";
            return res;
        }

        std::string merged;
        merged.reserve(existingRaw.size() + sepBytes + toAppend.size());
        merged.append(existingRaw);
        if (sepBytes > 0u) {
            merged.push_back('\n');
        }
        merged.append(toAppend);

        std::string writeErr;
        if (!writeTextFileAtomically(targetDictPath, merged, &writeErr)) {
            res.addedCount = 0u;
            res.errorReason = "user_dict.tsv の更新に失敗しました（" + writeErr + "）。";
            return res;
        }
    }

    res.ok = true;
    return res;
}

UserDictExportResult exportUserDictFile(const std::filesystem::path& sourceDictPath,
                                        const std::filesystem::path& destPath) {
    UserDictExportResult res;

    if (sourceDictPath.empty()) {
        res.errorReason = "エクスポート元の user_dict.tsv パスが指定されていません。";
        return res;
    }
    if (destPath.empty()) {
        res.errorReason = "出力先パスが指定されていません。";
        return res;
    }

    std::error_code dstEc;
    const auto dstStatus = std::filesystem::symlink_status(destPath, dstEc);
    if (!dstEc && std::filesystem::is_directory(dstStatus)) {
        res.errorReason = "出力先にディレクトリが指定されています。ファイルパスを指定してください。";
        return res;
    }

    const std::filesystem::path lockPath = sourceDictPath.parent_path() / "user_dict.lock";
    platform::ScopedFileLock fileLock(lockPath);
    if (!fileLock.isLocked()) {
        res.errorReason = "user_dict.tsv のロックを取得できませんでした。";
        return res;
    }

    std::string raw;
    bool exists = false;
    std::string readErr;
    if (!readRegularFileBounded(sourceDictPath, kUserDictMaxFileBytes, false,
                                raw, exists, readErr)) {
        res.errorReason = "user_dict.tsv を読み込めませんでした（" + readErr + "）。";
        return res;
    }

    const std::string_view body = stripUtf8Bom(raw);
    if (!KanaUtils::isValidUtf8(body)) {
        res.errorReason = "user_dict.tsv に不正な UTF-8 バイト列が含まれているためエクスポートできません。";
        return res;
    }

    // 有効エントリ行数（空行・コメント行除く）をカウント
    const std::string normalized = normalizeLineEndings(body);
    size_t count = 0u;
    size_t pos   = 0u;
    while (pos < normalized.size()) {
        const size_t nl = normalized.find('\n', pos);
        const std::string_view line = (nl == std::string_view::npos)
                                          ? std::string_view(normalized).substr(pos)
                                          : std::string_view(normalized).substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? normalized.size() : (nl + 1u);
        if (isWhitespaceOnlyAscii(line)) continue;
        size_t first = 0u;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        if (first < line.size() && line[first] == '#') continue;
        ++count;
    }

    std::string writeErr;
    if (!writeTextFileAtomically(destPath,
                                 body,
                                 &writeErr,
                                 AtomicWriteParentPolicy::PreserveExistingParent)) {
        res.errorReason = "出力先への書き込みに失敗しました（" + writeErr + "）。";
        return res;
    }

    res.ok         = true;
    res.entryCount = count;
    return res;
}

} // namespace mokz
