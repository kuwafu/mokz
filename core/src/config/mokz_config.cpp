#include "mokz/config/mokz_config.hpp"
#include "mokz/platform/storage_paths.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mokz {

namespace {

constexpr std::size_t kMaxConfigFileBytes   = 1024u * 1024u; // 1 MiB ガード
constexpr std::size_t kMaxConfigWarnings    = 64u;
constexpr int         kMaxAtomicRetryCount  = 10;
constexpr int         kMaxTempCreateTries   = 16;

std::atomic<std::uint64_t> gTempCounter{0};

void addBoundedWarning(std::vector<std::string>& warnings,
                       std::size_t& suppressedCount,
                       std::string message) {
    if (warnings.size() < kMaxConfigWarnings) {
        warnings.push_back(std::move(message));
    } else {
        ++suppressedCount;
    }
}

void finalizeWarnings(std::vector<std::string>& warnings, std::size_t suppressedCount) {
    if (suppressedCount > 0u) {
        warnings.push_back("config.ini: ... and " + std::to_string(suppressedCount) +
                           " more warning(s) suppressed");
    }
}

bool isValidUtf8Strict(std::string_view s) noexcept {
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c0 = static_cast<unsigned char>(s[i]);
        if (c0 < 0x80u) {
            ++i;
            continue;
        }
        if (c0 >= 0xC2u && c0 <= 0xDFu) {
            if (i + 1u >= s.size()) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1u]);
            if ((c1 & 0xC0u) != 0x80u) return false;
            i += 2u;
            continue;
        }
        if (c0 >= 0xE0u && c0 <= 0xEFu) {
            if (i + 2u >= s.size()) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1u]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2u]);
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u) return false;
            const std::uint32_t cp = ((static_cast<std::uint32_t>(c0) & 0x0Fu) << 12) |
                                     ((static_cast<std::uint32_t>(c1) & 0x3Fu) << 6) |
                                     (static_cast<std::uint32_t>(c2) & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
            i += 3u;
            continue;
        }
        if (c0 >= 0xF0u && c0 <= 0xF4u) {
            if (i + 3u >= s.size()) return false;
            const unsigned char c1 = static_cast<unsigned char>(s[i + 1u]);
            const unsigned char c2 = static_cast<unsigned char>(s[i + 2u]);
            const unsigned char c3 = static_cast<unsigned char>(s[i + 3u]);
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u) return false;
            const std::uint32_t cp = ((static_cast<std::uint32_t>(c0) & 0x07u) << 18) |
                                     ((static_cast<std::uint32_t>(c1) & 0x3Fu) << 12) |
                                     ((static_cast<std::uint32_t>(c2) & 0x3Fu) << 6) |
                                     (static_cast<std::uint32_t>(c3) & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) return false;
            i += 4u;
            continue;
        }
        return false;
    }
    return true;
}

bool hasDisallowedControlChars(std::string_view s) noexcept {
    for (char c : s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if ((uc < 0x20u && uc != '\t') || uc == 0x7Fu) {
            return true;
        }
    }
    return false;
}

std::string_view trimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string toLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        const unsigned char uc = static_cast<unsigned char>(c);
        out.push_back(static_cast<char>(uc >= 'A' && uc <= 'Z' ? (uc - 'A' + 'a') : uc));
    }
    return out;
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

std::size_t findCommentStart(std::string_view line) noexcept {
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '#' || line[i] == ';') {
            return i;
        }
    }
    return std::string_view::npos;
}

std::string_view stripComment(std::string_view line) noexcept {
    const std::size_t pos = findCommentStart(line);
    if (pos == std::string_view::npos) {
        return line;
    }
    return line.substr(0, pos);
}

std::vector<std::string> splitLines(std::string_view text, bool& outHasCrlf) {
    std::vector<std::string> lines;
    outHasCrlf = false;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? text.substr(pos)
                                    : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            outHasCrlf = true;
            line.remove_suffix(1);
        }
        lines.emplace_back(line);
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return lines;
}

void setError(std::string* outError, std::string message) noexcept {
    if (!outError) return;
    try {
        *outError = std::move(message);
    } catch (...) {}
}

std::filesystem::path makeTempSiblingPath(const std::filesystem::path& targetPath) {
    const std::uint64_t seq = gTempCounter.fetch_add(1u, std::memory_order_relaxed);
    std::uint64_t rnd = 0;
    try {
        std::random_device rd;
        rnd = (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    } catch (...) {
        rnd = seq * 0x9e3779b97f4a7c15ULL;
    }
#if defined(_WIN32)
    const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
    const unsigned long long tick = static_cast<unsigned long long>(::GetTickCount64());
    std::wstring suffix = L".tmp." + std::to_wstring(pid) + L"." + std::to_wstring(tick) +
                          L"." + std::to_wstring(seq) + L"." + std::to_wstring(rnd);
    std::filesystem::path tmp = targetPath;
    tmp += suffix;
    return tmp;
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
    std::string suffix = ".tmp." + std::to_string(pid) + "." + std::to_string(seq) +
                         "." + std::to_string(rnd);
    std::filesystem::path tmp = targetPath;
    tmp += suffix;
    return tmp;
#endif
}

class LocalConfigFileLock {
public:
    explicit LocalConfigFileLock(const std::filesystem::path& lockPath) noexcept {
        if (lockPath.empty()) return;
#if defined(_WIN32)
        HANDLE h = ::CreateFileW(
            lockPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        BY_HANDLE_FILE_INFORMATION info{};
        if (!::GetFileInformationByHandle(h, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
            ::CloseHandle(h);
            return;
        }
        OVERLAPPED ov{};
        DWORD delayMs = 10;
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                             0, MAXDWORD, MAXDWORD, &ov) != 0) {
                handle_ = h;
                locked_ = true;
                return;
            }
            const DWORD err = ::GetLastError();
            if (err != ERROR_LOCK_VIOLATION) {
                break;
            }
            ::Sleep(delayMs);
            if (delayMs < 50) delayMs += 10;
        }
        ::CloseHandle(h);
#else
        const int fd = ::open(lockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return;
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return;
        }
        int res = 0;
        do {
            res = ::flock(fd, LOCK_EX);
        } while (res != 0 && errno == EINTR);
        if (res == 0) {
            fd_ = fd;
            locked_ = true;
        } else {
            ::close(fd);
        }
#endif
    }

    ~LocalConfigFileLock() noexcept {
        if (!locked_) return;
#if defined(_WIN32)
        if (handle_ != nullptr) {
            OVERLAPPED ov{};
            ::UnlockFileEx(static_cast<HANDLE>(handle_), 0, MAXDWORD, MAXDWORD, &ov);
            ::CloseHandle(static_cast<HANDLE>(handle_));
            handle_ = nullptr;
        }
#else
        if (fd_ >= 0) {
            ::flock(fd_, LOCK_UN);
            ::close(fd_);
            fd_ = -1;
        }
#endif
    }

    LocalConfigFileLock(const LocalConfigFileLock&) = delete;
    LocalConfigFileLock& operator=(const LocalConfigFileLock&) = delete;

    bool isLocked() const noexcept { return locked_; }

private:
#if defined(_WIN32)
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
    bool locked_ = false;
};

#if defined(_WIN32)
bool writeAllHandle(HANDLE h, const char* data, std::size_t size) noexcept {
    std::size_t writtenTotal = 0;
    while (writtenTotal < size) {
        const std::size_t remaining = size - writtenTotal;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 64u * 1024u));
        DWORD written = 0;
        if (!::WriteFile(h, data + writtenTotal, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        writtenTotal += static_cast<std::size_t>(written);
    }
    return true;
}

bool readBoundedFileWin32(const std::filesystem::path& path,
                          std::size_t maxBytes,
                          std::string& outContent,
                          bool& outExists,
                          std::string& outWarning) {
    outContent.clear();
    outExists = false;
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
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return true;
        }
        outExists = true;
        outWarning = "config.ini: failed to open for reading (win32 error " + std::to_string(err) + ")";
        return false;
    }

    outExists = true;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        ::CloseHandle(h);
        outWarning = "config.ini: target path is a reparse point or not a regular file";
        return false;
    }

    char buf[4096];
    while (true) {
        DWORD readBytes = 0;
        if (!::ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &readBytes, nullptr)) {
            const DWORD err = ::GetLastError();
            ::CloseHandle(h);
            outWarning = "config.ini: failed to read content (win32 error " + std::to_string(err) + ")";
            return false;
        }
        if (readBytes == 0) break;
        if (outContent.size() + static_cast<std::size_t>(readBytes) > maxBytes) {
            ::CloseHandle(h);
            outWarning = "config.ini: file size exceeds limit (1 MiB)";
            return false;
        }
        outContent.append(buf, static_cast<std::size_t>(readBytes));
    }
    ::CloseHandle(h);
    return true;
}
#else
bool readBoundedFilePosix(const std::filesystem::path& path,
                          std::size_t maxBytes,
                          std::string& outContent,
                          bool& outExists,
                          std::string& outWarning) {
    outContent.clear();
    outExists = false;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) {
            return true;
        }
        outExists = true;
        outWarning = "config.ini: failed to open for reading (errno " + std::to_string(errno) + ")";
        return false;
    }

    outExists = true;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        outWarning = "config.ini: target path is not a regular file";
        return false;
    }

    char buf[4096];
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err = errno;
            ::close(fd);
            outWarning = "config.ini: failed to read content (errno " + std::to_string(err) + ")";
            return false;
        }
        if (n == 0) break;
        if (outContent.size() + static_cast<std::size_t>(n) > maxBytes) {
            ::close(fd);
            outWarning = "config.ini: file size exceeds limit (1 MiB)";
            return false;
        }
        outContent.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return true;
}
#endif

#if !defined(_WIN32)
bool writeAllFd(int fd, const char* data, std::size_t size) noexcept {
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = ::write(fd, data + written, size - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        written += static_cast<std::size_t>(n);
    }
    return true;
}

void fsyncDirNoexcept(const std::filesystem::path& dir) noexcept {
    const std::filesystem::path target = dir.empty() ? std::filesystem::path(".") : dir;
    const int dirFd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        while (::fsync(dirFd) != 0 && errno == EINTR) {}
        ::close(dirFd);
    }
}
#endif

std::string formatKeyLine(std::string_view key, std::string_view value) {
    std::string line;
    line.reserve(key.size() + 3u + value.size());
    line.append(key);
    line.append(" = ");
    line.append(value);
    return line;
}

// 既存行のインラインコメント・末尾空白を極力保ちつつ値だけ置換する
std::string replaceValuePreservingComment(std::string_view origLine,
                                          std::string_view newValue) {
    const std::size_t commentPos = findCommentStart(origLine);
    const std::string_view body =
        (commentPos == std::string_view::npos) ? origLine : origLine.substr(0, commentPos);
    const std::string_view comment =
        (commentPos == std::string_view::npos) ? std::string_view{} : origLine.substr(commentPos);

    const std::size_t eqPos = body.find('=');
    if (eqPos == std::string_view::npos) {
        return std::string(origLine);
    }

    const std::string_view left = body.substr(0, eqPos + 1u);
    const std::string_view afterEq = body.substr(eqPos + 1u);

    std::size_t trailingStart = afterEq.size();
    while (trailingStart > 0 &&
           std::isspace(static_cast<unsigned char>(afterEq[trailingStart - 1u]))) {
        --trailingStart;
    }
    const std::string_view trailingWs = afterEq.substr(trailingStart);

    std::string out;
    out.reserve(left.size() + 1u + newValue.size() + trailingWs.size() + comment.size());
    out.append(left);
    out.push_back(' ');
    out.append(newValue);
    out.append(trailingWs);
    out.append(comment);
    return out;
}

} // namespace

std::string_view toString(KeymapProfile profile) noexcept {
    switch (profile) {
    case KeymapProfile::Mozc:  return "mozc";
    case KeymapProfile::MsIme: return "msime";
    }
    return "mozc";
}

std::string_view toBoolString(bool value) noexcept {
    return value ? "true" : "false";
}

std::optional<KeymapProfile> parseProfileValue(std::string_view raw) noexcept {
    const std::string norm = toLowerAscii(trimAscii(raw));
    if (norm == "mozc")  return KeymapProfile::Mozc;
    if (norm == "msime") return KeymapProfile::MsIme;
    return std::nullopt;
}

std::optional<bool> parseIniBoolValue(std::string_view raw) noexcept {
    const std::string norm = toLowerAscii(trimAscii(raw));
    if (norm == "true")  return true;
    if (norm == "false") return false;
    return std::nullopt;
}

std::optional<bool> parseCliToggleValue(std::string_view raw) noexcept {
    const std::string norm = toLowerAscii(trimAscii(raw));
    if (norm == "on")  return true;
    if (norm == "off") return false;
    return std::nullopt;
}

std::filesystem::path resolveDefaultConfigPath() {
#if defined(_WIN32)
    if (const wchar_t* overridePath = ::_wgetenv(L"MOKZ_CONFIG_PATH");
        overridePath && *overridePath) {
        return std::filesystem::path(overridePath);
    }
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localAppData)) &&
        localAppData != nullptr) {
        std::filesystem::path result(localAppData);
        ::CoTaskMemFree(localAppData);
        return result / L"Mokz" / L"config.ini";
    }
    if (const wchar_t* envLocal = ::_wgetenv(L"LOCALAPPDATA"); envLocal && *envLocal) {
        return std::filesystem::path(envLocal) / L"Mokz" / L"config.ini";
    }
    return {};
#else
    if (const char* overridePath = std::getenv("MOKZ_CONFIG_PATH");
        overridePath && *overridePath) {
        return std::filesystem::path(overridePath);
    }
    if (const char* xdgConfig = std::getenv("XDG_CONFIG_HOME"); xdgConfig && *xdgConfig) {
        const std::filesystem::path base(xdgConfig);
        if (base.is_absolute()) {
            return base / "mokz" / "config.ini";
        }
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config" / "mokz" / "config.ini";
    }
    return {};
#endif
}

std::string formatDefaultConfigFile(const MokzConfig& config) {
    std::string out;
    out.reserve(384);
    out += "# UI 公開項目（3項目固定）\n";
    out += "profile = ";
    out += toString(config.profile);
    out += "\n";
    out += "user_dict = ";
    out += toBoolString(config.userDict);
    out += "\n";
    out += "learning = ";
    out += toBoolString(config.learning);
    out += "\n\n";
    out += "# 上級者向け非公開項目（UI には表示しない）\n";
    out += "# パターンB: → で先頭文節を Δ 部分確定して進む\n";
    out += "commit_on_segment_move = ";
    out += toBoolString(config.commitOnSegmentMove);
    out += "\n";
    out += "# Stage 2 後段の対数オッズ再算出（親トグル false 時は無効）\n";
    out += "user_dict_rescore = ";
    out += toBoolString(config.userDictRescore);
    out += "\n";
    out += "learning_rescore = ";
    out += toBoolString(config.learningRescore);
    out += "\n";
    return out;
}

ConfigLoadResult parseConfigText(std::string_view text,
                                 const std::filesystem::path& sourcePath) {
    ConfigLoadResult result;
    result.path       = sourcePath;
    result.fileExists = true;

    const std::string_view cleanText = stripUtf8Bom(text);
    bool hasCrlf = false;
    const auto lines = splitLines(cleanText, hasCrlf);
    (void)hasCrlf;

    std::size_t suppressedWarnings = 0u;
    const MokzConfig defaults{};
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::size_t lineNo = i + 1u;
        if (lines[i].find('\0') != std::string::npos) {
            addBoundedWarning(result.warnings, suppressedWarnings,
                              "config.ini line " + std::to_string(lineNo) +
                              ": contains NUL byte (ignored)");
            continue;
        }
        if (!isValidUtf8Strict(lines[i])) {
            addBoundedWarning(result.warnings, suppressedWarnings,
                              "config.ini line " + std::to_string(lineNo) +
                              ": contains invalid UTF-8 (ignored)");
            continue;
        }
        if (hasDisallowedControlChars(lines[i])) {
            addBoundedWarning(result.warnings, suppressedWarnings,
                              "config.ini line " + std::to_string(lineNo) +
                              ": contains control character (ignored)");
            continue;
        }

        const std::string_view body = trimAscii(stripComment(lines[i]));
        if (body.empty()) continue;

        const std::size_t eqPos = body.find('=');
        if (eqPos == std::string_view::npos) {
            addBoundedWarning(result.warnings, suppressedWarnings,
                              "config.ini line " + std::to_string(lineNo) +
                              ": missing '=' (ignored)");
            continue;
        }

        const std::string key = toLowerAscii(trimAscii(body.substr(0, eqPos)));
        const std::string val = toLowerAscii(trimAscii(body.substr(eqPos + 1u)));

        if (key == "profile") {
            const auto parsed = parseProfileValue(val);
            if (parsed.has_value()) {
                result.config.profile = *parsed;
            } else {
                result.config.profile = defaults.profile;
                addBoundedWarning(result.warnings, suppressedWarnings,
                                  "config.ini line " + std::to_string(lineNo) +
                                  ": invalid profile '" + val + "', falling back to '" +
                                  std::string(toString(defaults.profile)) + "'");
            }
        } else if (key == "user_dict") {
            const auto parsed = parseIniBoolValue(val);
            if (parsed.has_value()) {
                result.config.userDict = *parsed;
            } else {
                result.config.userDict = defaults.userDict;
                addBoundedWarning(result.warnings, suppressedWarnings,
                                  "config.ini line " + std::to_string(lineNo) +
                                  ": invalid user_dict '" + val + "', falling back to '" +
                                  std::string(toBoolString(defaults.userDict)) + "'");
            }
        } else if (key == "learning") {
            const auto parsed = parseIniBoolValue(val);
            if (parsed.has_value()) {
                result.config.learning = *parsed;
            } else {
                result.config.learning = defaults.learning;
                addBoundedWarning(result.warnings, suppressedWarnings,
                                  "config.ini line " + std::to_string(lineNo) +
                                  ": invalid learning '" + val + "', falling back to '" +
                                  std::string(toBoolString(defaults.learning)) + "'");
            }
        } else if (key == "commit_on_segment_move") {
            const auto parsed = parseIniBoolValue(val);
            if (parsed.has_value()) {
                result.config.commitOnSegmentMove = *parsed;
            } else {
                result.config.commitOnSegmentMove = defaults.commitOnSegmentMove;
                addBoundedWarning(result.warnings, suppressedWarnings,
                                  "config.ini line " + std::to_string(lineNo) +
                                  ": invalid commit_on_segment_move '" + val + "', falling back to '" +
                                  std::string(toBoolString(defaults.commitOnSegmentMove)) + "'");
            }
        } else if (key == "user_dict_rescore") {
            const auto parsed = parseIniBoolValue(val);
            if (parsed.has_value()) {
                result.config.userDictRescore = *parsed;
            } else {
                result.config.userDictRescore = defaults.userDictRescore;
                addBoundedWarning(result.warnings, suppressedWarnings,
                                  "config.ini line " + std::to_string(lineNo) +
                                  ": invalid user_dict_rescore '" + val + "', falling back to '" +
                                  std::string(toBoolString(defaults.userDictRescore)) + "'");
            }
        } else if (key == "learning_rescore") {
            const auto parsed = parseIniBoolValue(val);
            if (parsed.has_value()) {
                result.config.learningRescore = *parsed;
            } else {
                result.config.learningRescore = defaults.learningRescore;
                addBoundedWarning(result.warnings, suppressedWarnings,
                                  "config.ini line " + std::to_string(lineNo) +
                                  ": invalid learning_rescore '" + val + "', falling back to '" +
                                  std::string(toBoolString(defaults.learningRescore)) + "'");
            }
        } else if (key.empty()) {
            addBoundedWarning(result.warnings, suppressedWarnings,
                              "config.ini line " + std::to_string(lineNo) +
                              ": empty key name (ignored)");
        } else {
            addBoundedWarning(result.warnings, suppressedWarnings,
                              "config.ini line " + std::to_string(lineNo) +
                              ": unknown key '" + key + "' (ignored)");
        }
    }
    finalizeWarnings(result.warnings, suppressedWarnings);

    return result;
}

ConfigLoadResult loadConfigFile(const std::filesystem::path& path) {
    ConfigLoadResult result;
    result.path = path;

    if (path.empty()) {
        return result;
    }

    std::string content;
    bool exists = false;
    std::string warnMsg;
#if defined(_WIN32)
    const bool ok = readBoundedFileWin32(path, kMaxConfigFileBytes, content, exists, warnMsg);
#else
    const bool ok = readBoundedFilePosix(path, kMaxConfigFileBytes, content, exists, warnMsg);
#endif
    result.fileExists = exists;
    if (!ok) {
        result.readFailed = true;
        if (!warnMsg.empty()) {
            result.warnings.push_back(std::move(warnMsg));
        }
        return result;
    }
    if (!exists) {
        return result;
    }

    return parseConfigText(content, path);
}

bool writeTextFileAtomically(const std::filesystem::path& targetPath,
                             std::string_view content,
                             std::string* outError,
                             AtomicWriteParentPolicy parentPolicy) noexcept {
    if (targetPath.empty()) {
        setError(outError, "target file path is empty");
        return false;
    }

    try {
        const std::filesystem::path parent = targetPath.parent_path();
        if (!parent.empty()) {
            if (parentPolicy == AtomicWriteParentPolicy::EnsurePrivateDirectory) {
#if defined(_WIN32)
                if (!platform::ensurePrivateDirectory(parent)) {
                    setError(outError, "failed to create private config directory");
                    return false;
                }
#else
                std::error_code ec;
                std::filesystem::create_directories(parent, ec);
                if (ec) {
                    setError(outError, "failed to create config directory: " + ec.message());
                    return false;
                }
#endif
            } else {
                // ユーザー指定の任意出力先では既存親ディレクトリの DACL / 権限を一切変更しない
                std::error_code ec;
                const bool parentExists = std::filesystem::exists(parent, ec);
                if (ec) {
                    setError(outError, "failed to inspect destination parent directory: " + ec.message());
                    return false;
                }
                if (parentExists) {
                    if (!std::filesystem::is_directory(parent, ec) || ec) {
                        setError(outError, "destination parent path is not a directory");
                        return false;
                    }
                } else {
                    std::filesystem::create_directories(parent, ec);
                    if (ec) {
                        setError(outError, "failed to create destination directory: " + ec.message());
                        return false;
                    }
                }
            }
        }

#if defined(_WIN32)
        const DWORD targetAttrs = ::GetFileAttributesW(targetPath.c_str());
        if (targetAttrs != INVALID_FILE_ATTRIBUTES &&
            (targetAttrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
            setError(outError, "target config path is a reparse point or directory");
            return false;
        }

        std::filesystem::path tmpPath;
        HANDLE h = INVALID_HANDLE_VALUE;
        for (int attempt = 0; attempt < kMaxTempCreateTries; ++attempt) {
            tmpPath = makeTempSiblingPath(targetPath);
            h = ::CreateFileW(tmpPath.c_str(),
                              GENERIC_WRITE,
                              0,
                              nullptr,
                              CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
            if (h != INVALID_HANDLE_VALUE) break;
            if (::GetLastError() != ERROR_FILE_EXISTS) {
                setError(outError, "failed to create temporary config file (win32 error " +
                                       std::to_string(::GetLastError()) + ")");
                return false;
            }
        }
        if (h == INVALID_HANDLE_VALUE) {
            setError(outError, "failed to allocate unique temporary config file");
            return false;
        }

        const bool wroteOk = content.empty() || writeAllHandle(h, content.data(), content.size());
        const bool flushedOk = wroteOk && (::FlushFileBuffers(h) != 0);
        ::CloseHandle(h);
        if (!wroteOk || !flushedOk) {
            ::DeleteFileW(tmpPath.c_str());
            setError(outError, "failed to write or flush temporary config file");
            return false;
        }

        DWORD lastErr = ERROR_SUCCESS;
        DWORD delayMs = 10;
        for (int attempt = 0; attempt < kMaxAtomicRetryCount; ++attempt) {
            if (::MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                              MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
                return true;
            }
            lastErr = ::GetLastError();
            if (lastErr != ERROR_SHARING_VIOLATION && lastErr != ERROR_ACCESS_DENIED) {
                break;
            }
            ::Sleep(delayMs);
            if (delayMs < 50) delayMs += 10;
        }
        ::DeleteFileW(tmpPath.c_str());
        setError(outError, "atomic rename failed (win32 error " + std::to_string(lastErr) + ")");
        return false;
#else
        std::filesystem::path tmpPath;
        int fd = -1;
        for (int attempt = 0; attempt < kMaxTempCreateTries; ++attempt) {
            tmpPath = makeTempSiblingPath(targetPath);
            fd = ::open(tmpPath.c_str(),
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        0600);
            if (fd >= 0) break;
            if (errno != EEXIST) {
                setError(outError, "failed to open temporary config file for write");
                return false;
            }
        }
        if (fd < 0) {
            setError(outError, "failed to allocate unique temporary config file");
            return false;
        }
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            ::unlink(tmpPath.c_str());
            setError(outError, "temporary config file is not a regular file");
            return false;
        }
        const bool wroteOk = content.empty() || writeAllFd(fd, content.data(), content.size());
        int syncRes = 0;
        if (wroteOk) {
            do {
                syncRes = ::fsync(fd);
            } while (syncRes != 0 && errno == EINTR);
        }
        const int closeRes = ::close(fd);
        if (!wroteOk || syncRes != 0 || closeRes != 0) {
            ::unlink(tmpPath.c_str());
            setError(outError, "failed to write/sync temporary config file");
            return false;
        }
        if (::rename(tmpPath.c_str(), targetPath.c_str()) != 0) {
            const int err = errno;
            ::unlink(tmpPath.c_str());
            setError(outError, "atomic rename failed (errno " + std::to_string(err) + ")");
            return false;
        }
        fsyncDirNoexcept(targetPath.parent_path());
        return true;
#endif
    } catch (const std::exception& e) {
        setError(outError, e.what());
        return false;
    } catch (...) {
        setError(outError, "unknown error while writing config file");
        return false;
    }
}

bool writeConfigFileAtomically(const std::filesystem::path& targetPath,
                               const MokzConfig& config,
                               std::string* outError) noexcept {
    try {
        const std::string text = formatDefaultConfigFile(config);
        return writeTextFileAtomically(targetPath, text, outError);
    } catch (const std::exception& e) {
        setError(outError, e.what());
        return false;
    } catch (...) {
        setError(outError, "unknown error while formatting config file");
        return false;
    }
}

bool updateConfigFileAtomically(const std::filesystem::path& targetPath,
                                const ConfigPatch& patch,
                                std::string* outError) noexcept {
    if (targetPath.empty()) {
        setError(outError, "config path is empty");
        return false;
    }

    try {
        if (targetPath.has_parent_path() && !targetPath.parent_path().empty()) {
#if defined(_WIN32)
            if (!platform::ensurePrivateDirectory(targetPath.parent_path())) {
                setError(outError, "failed to create private config directory");
                return false;
            }
#else
            std::error_code ec;
            std::filesystem::create_directories(targetPath.parent_path(), ec);
            if (ec) {
                setError(outError, "failed to create config directory: " + ec.message());
                return false;
            }
#endif
        }

        std::filesystem::path lockPath = targetPath;
        lockPath += ".lock";
        LocalConfigFileLock fileLock(lockPath);
        if (!fileLock.isLocked()) {
            setError(outError, "failed to acquire config file lock");
            return false;
        }

        std::string raw;
        bool exists = false;
        std::string readWarn;
#if defined(_WIN32)
        const bool readOk = readBoundedFileWin32(targetPath, kMaxConfigFileBytes, raw, exists, readWarn);
#else
        const bool readOk = readBoundedFilePosix(targetPath, kMaxConfigFileBytes, raw, exists, readWarn);
#endif
        if (!readOk) {
            setError(outError, readWarn.empty() ? "failed to read existing config file" : readWarn);
            return false;
        }

        if (!exists) {
            MokzConfig cfg;
            if (patch.profile.has_value())             cfg.profile             = *patch.profile;
            if (patch.userDict.has_value())            cfg.userDict            = *patch.userDict;
            if (patch.learning.has_value())            cfg.learning            = *patch.learning;
            if (patch.commitOnSegmentMove.has_value()) cfg.commitOnSegmentMove = *patch.commitOnSegmentMove;
            if (patch.userDictRescore.has_value())     cfg.userDictRescore     = *patch.userDictRescore;
            if (patch.learningRescore.has_value())     cfg.learningRescore     = *patch.learningRescore;
            return writeConfigFileAtomically(targetPath, cfg, outError);
        }

        const bool hadBom = (raw.size() >= 3u &&
                             static_cast<unsigned char>(raw[0]) == 0xEFu &&
                             static_cast<unsigned char>(raw[1]) == 0xBBu &&
                             static_cast<unsigned char>(raw[2]) == 0xBFu);
        const std::string_view cleanText = stripUtf8Bom(raw);
        bool hasCrlf = false;
        std::vector<std::string> lines = splitLines(cleanText, hasCrlf);

        bool updatedProfile = false;
        bool updatedUserDict = false;
        bool updatedLearning = false;
        bool updatedCommitOnMove = false;
        bool updatedUserDictRescore = false;
        bool updatedLearningRescore = false;

        for (std::string& line : lines) {
            const std::string_view body = trimAscii(stripComment(line));
            if (body.empty()) continue;
            const std::size_t eqPos = body.find('=');
            if (eqPos == std::string_view::npos) continue;

            const std::string key = toLowerAscii(trimAscii(body.substr(0, eqPos)));
            if (key == "profile" && patch.profile.has_value()) {
                line = replaceValuePreservingComment(line, toString(*patch.profile));
                updatedProfile = true;
            } else if (key == "user_dict" && patch.userDict.has_value()) {
                line = replaceValuePreservingComment(line, toBoolString(*patch.userDict));
                updatedUserDict = true;
            } else if (key == "learning" && patch.learning.has_value()) {
                line = replaceValuePreservingComment(line, toBoolString(*patch.learning));
                updatedLearning = true;
            } else if (key == "commit_on_segment_move" && patch.commitOnSegmentMove.has_value()) {
                line = replaceValuePreservingComment(line, toBoolString(*patch.commitOnSegmentMove));
                updatedCommitOnMove = true;
            } else if (key == "user_dict_rescore" && patch.userDictRescore.has_value()) {
                line = replaceValuePreservingComment(line, toBoolString(*patch.userDictRescore));
                updatedUserDictRescore = true;
            } else if (key == "learning_rescore" && patch.learningRescore.has_value()) {
                line = replaceValuePreservingComment(line, toBoolString(*patch.learningRescore));
                updatedLearningRescore = true;
            }
        }

        if (patch.profile.has_value() && !updatedProfile) {
            lines.push_back(formatKeyLine("profile", toString(*patch.profile)));
        }
        if (patch.userDict.has_value() && !updatedUserDict) {
            lines.push_back(formatKeyLine("user_dict", toBoolString(*patch.userDict)));
        }
        if (patch.learning.has_value() && !updatedLearning) {
            lines.push_back(formatKeyLine("learning", toBoolString(*patch.learning)));
        }
        if (patch.commitOnSegmentMove.has_value() && !updatedCommitOnMove) {
            lines.push_back(formatKeyLine("commit_on_segment_move", toBoolString(*patch.commitOnSegmentMove)));
        }
        if (patch.userDictRescore.has_value() && !updatedUserDictRescore) {
            lines.push_back(formatKeyLine("user_dict_rescore", toBoolString(*patch.userDictRescore)));
        }
        if (patch.learningRescore.has_value() && !updatedLearningRescore) {
            lines.push_back(formatKeyLine("learning_rescore", toBoolString(*patch.learningRescore)));
        }

        const std::string_view eol = hasCrlf ? "\r\n" : "\n";
        std::string output;
        output.reserve(raw.size() + 128u);
        if (hadBom) {
            output.append("\xEF\xBB\xBF", 3u);
        }
        for (const std::string& line : lines) {
            output.append(line);
            output.append(eol);
        }

        return writeTextFileAtomically(targetPath, output, outError);
    } catch (const std::exception& e) {
        setError(outError, e.what());
        return false;
    } catch (...) {
        setError(outError, "unknown error while updating config file");
        return false;
    }
}

} // namespace mokz
