#include "mokz/storage/user_dict.hpp"
#include "mokz/storage/user_dict_import.hpp"
#include "mokz/input/kana_utils.hpp"
#include <stage1_engine.hpp>

#include <algorithm>
#include <fstream>
#include <limits>
#include <unordered_set>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mokz {

namespace {

void addDictWarning(std::vector<std::string>& warnings,
                    size_t& suppressedCount,
                    std::string message) {
    if (warnings.size() < UserDict::kMaxWarnings) {
        warnings.push_back(std::move(message));
    } else {
        ++suppressedCount;
    }
}

void finalizeDictWarnings(std::vector<std::string>& warnings, size_t suppressedCount) {
    if (suppressedCount > 0u) {
        warnings.push_back("user_dict.tsv: ... and " + std::to_string(suppressedCount) +
                           " more warning(s) suppressed");
    }
}

using NativeStr = std::filesystem::path::string_type;

NativeStr toNativeAscii(std::string_view ascii) {
    return NativeStr(ascii.begin(), ascii.end());
}

uint64_t currentProcessId() noexcept {
#if defined(_WIN32)
    return static_cast<uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

bool isPidDefinitelyDead(uint64_t pid) noexcept {
    if (pid == 0u) return false;
#if defined(_WIN32)
    if (pid > static_cast<uint64_t>((std::numeric_limits<DWORD>::max)())) {
        return false;
    }
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) {
        return ::GetLastError() == ERROR_INVALID_PARAMETER;
    }
    DWORD exitCode = 0u;
    const BOOL ok = ::GetExitCodeProcess(h, &exitCode);
    ::CloseHandle(h);
    return ok != 0 && exitCode != STILL_ACTIVE;
#else
    if (pid > static_cast<uint64_t>((std::numeric_limits<pid_t>::max)())) {
        return false;
    }
    if (::kill(static_cast<pid_t>(pid), 0) == 0) {
        return false;
    }
    return errno == ESRCH;
#endif
}

// <stem>.g<gen>.bin または <stem>.g<gen>.p<pid>.bin をネイティブ文字列で厳密解析する
// （Windows の非 ASCII ユーザー名で .string() 変換・例外を起こさない）
bool parseGenBinFilename(const NativeStr& filename,
                         const NativeStr& stemNative,
                         uint64_t& outGen,
                         uint64_t& outPid) noexcept {
    outGen = 0u;
    outPid = 0u;
    if (stemNative.empty()) return false;
    const NativeStr prefix = stemNative + toNativeAscii(".g");
    const NativeStr suffix = toNativeAscii(".bin");
    if (filename.size() <= prefix.size() + suffix.size()) return false;
    if (filename.compare(0u, prefix.size(), prefix) != 0) return false;
    if (filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) != 0) return false;

    const size_t bodyStart = prefix.size();
    const size_t bodyEnd   = filename.size() - suffix.size();
    size_t pos = bodyStart;
    uint64_t gen = 0u;
    while (pos < bodyEnd &&
           filename[pos] >= static_cast<NativeStr::value_type>('0') &&
           filename[pos] <= static_cast<NativeStr::value_type>('9')) {
        const uint64_t d = static_cast<uint64_t>(filename[pos] - static_cast<NativeStr::value_type>('0'));
        if (pos == bodyStart && d == 0u) return false;
        if (gen > (std::numeric_limits<uint64_t>::max)() / 10u) return false;
        gen = gen * 10u + d;
        ++pos;
    }
    if (pos == bodyStart || gen == 0u) return false;

    uint64_t pid = 0u;
    if (pos < bodyEnd) {
        if (filename[pos] != static_cast<NativeStr::value_type>('.') ||
            pos + 2u >= bodyEnd ||
            filename[pos + 1u] != static_cast<NativeStr::value_type>('p')) {
            return false;
        }
        pos += 2u;
        const size_t pidStart = pos;
        while (pos < bodyEnd &&
               filename[pos] >= static_cast<NativeStr::value_type>('0') &&
               filename[pos] <= static_cast<NativeStr::value_type>('9')) {
            const uint64_t d = static_cast<uint64_t>(filename[pos] - static_cast<NativeStr::value_type>('0'));
            if (pid > (std::numeric_limits<uint64_t>::max)() / 10u) return false;
            pid = pid * 10u + d;
            ++pos;
        }
        if (pos == pidStart || pos != bodyEnd) return false;
    }

    outGen = gen;
    outPid = pid;
    return true;
}

uint64_t findMaxExistingGeneration(const std::filesystem::path& parentDir,
                                   const NativeStr& stemNative) noexcept {
    uint64_t maxGen = 0u;
    try {
        std::error_code ec;
        const std::filesystem::path scanDir = parentDir.empty() ? std::filesystem::path(".") : parentDir;
        for (const auto& ent : std::filesystem::directory_iterator(scanDir, ec)) {
            if (ec) break;
            std::error_code stEc;
            if (!ent.is_regular_file(stEc) || stEc) continue;
            uint64_t gen = 0u;
            uint64_t pid = 0u;
            if (parseGenBinFilename(ent.path().filename().native(), stemNative, gen, pid)) {
                if (gen > maxGen) maxGen = gen;
            }
        }
    } catch (...) {}
    return maxGen;
}

bool hasAsciiControlChar(std::string_view sv) noexcept {
    for (char c : sv) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc == 0x7Fu) {
            return true;
        }
    }
    return false;
}

bool readUserDictBounded(const std::filesystem::path& path,
                         size_t maxBytes,
                         std::string& outContent,
                         bool& outExists,
                         std::string& outWarning) {
    outContent.clear();
    outExists = false;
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
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return true;
        }
        outExists = true;
        outWarning = "user_dict.tsv: failed to open file (win32 error " + std::to_string(err) + ")";
        return false;
    }

    outExists = true;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        ::CloseHandle(h);
        outWarning = "user_dict.tsv: skipped non-regular file or reparse point";
        return false;
    }

    char buf[4096];
    while (true) {
        DWORD readBytes = 0;
        if (!::ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &readBytes, nullptr)) {
            const DWORD err = ::GetLastError();
            ::CloseHandle(h);
            outWarning = "user_dict.tsv: failed to read file contents (win32 error " + std::to_string(err) + ")";
            return false;
        }
        if (readBytes == 0) break;
        if (outContent.size() + static_cast<size_t>(readBytes) > maxBytes) {
            ::CloseHandle(h);
            outWarning = "user_dict.tsv: file exceeds max size limit (2 MiB), skipped";
            return false;
        }
        outContent.append(buf, static_cast<size_t>(readBytes));
    }
    ::CloseHandle(h);
    return true;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) {
            return true;
        }
        outExists = true;
        outWarning = "user_dict.tsv: failed to open file (errno " + std::to_string(errno) + ")";
        return false;
    }

    outExists = true;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        outWarning = "user_dict.tsv: skipped non-regular file or symlink";
        return false;
    }

    char buf[4096];
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err = errno;
            ::close(fd);
            outWarning = "user_dict.tsv: failed to read file contents (errno " + std::to_string(err) + ")";
            return false;
        }
        if (n == 0) break;
        if (outContent.size() + static_cast<size_t>(n) > maxBytes) {
            ::close(fd);
            outWarning = "user_dict.tsv: file exceeds max size limit (2 MiB), skipped";
            return false;
        }
        outContent.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return true;
#endif
}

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

struct PairHash {
    size_t operator()(const std::pair<std::string_view, std::string_view>& p) const noexcept {
        const size_t h1 = std::hash<std::string_view>{}(p.first);
        const size_t h2 = std::hash<std::string_view>{}(p.second);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

size_t userDictMatchPrefixes(const void* ctx,
                             std::string_view yomiTail,
                             uint32_t* outIdx,
                             size_t* outYomiBytes,
                             size_t maxOut) noexcept {
    if (ctx == nullptr || outIdx == nullptr || outYomiBytes == nullptr || maxOut == 0u ||
        yomiTail.empty()) {
        return 0u;
    }
    const auto* snap = static_cast<const UserDictSnapshot*>(ctx);
    if (snap->entries.empty() || snap->maxYomiBytes == 0u) return 0u;

    size_t count = 0u;
    const size_t limitBytes = std::min(yomiTail.size(), snap->maxYomiBytes);
    size_t pos = 0u;
    while (pos < limitBytes && count < maxOut) {
        const size_t step = KanaUtils::nextUtf8Step(yomiTail, pos);
        if (step == 0u) break;
        pos += step;
        if (pos > limitBytes) break;

        const std::string_view pref = yomiTail.substr(0u, pos);
        const auto it = snap->exactRange.find(pref);
        if (it == snap->exactRange.end()) continue;
        for (size_t idx = it->second.first; idx < it->second.second && count < maxOut; ++idx) {
            outIdx[count]       = static_cast<uint32_t>(idx);
            outYomiBytes[count] = pos;
            ++count;
        }
    }
    return count;
}

hp_ime::UserDictNode userDictGetNode(const void* ctx, uint32_t idx) noexcept {
    const auto* snap = static_cast<const UserDictSnapshot*>(ctx);
    if (snap == nullptr || static_cast<size_t>(idx) >= snap->entries.size()) {
        return {};
    }
    const UserDictEntry& e = snap->entries[static_cast<size_t>(idx)];
    return hp_ime::UserDictNode{e.surface, e.leftPosId, e.rightPosId, e.cost};
}

} // namespace

std::vector<std::string> UserDictSnapshot::getExact(std::string_view yomi) const {
    std::vector<std::string> out;
    const auto it = exactRange.find(yomi);
    if (it == exactRange.end()) return out;
    out.reserve(it->second.second - it->second.first);
    for (size_t i = it->second.first; i < it->second.second; ++i) {
        out.push_back(entries[i].surface);
    }
    return out;
}

std::vector<std::string> UserDictSnapshot::getPrefix(std::string_view prefix,
                                                     size_t maxResults) const {
    std::vector<std::string> out;
    if (prefix.empty() || maxResults == 0u || entries.empty()) return out;

    auto it = std::lower_bound(
        entries.begin(), entries.end(), prefix,
        [](const UserDictEntry& e, std::string_view p) {
            return e.yomi < p;
        });
    for (; it != entries.end() && out.size() < maxResults; ++it) {
        if (it->yomi.size() < prefix.size() ||
            it->yomi.compare(0u, prefix.size(), prefix) != 0) {
            break;
        }
        out.push_back(it->surface);
    }
    return out;
}

hp_ime::UserDictView UserDictSnapshot::makeStage1View() const noexcept {
    if (entries.empty()) return {};
    return hp_ime::UserDictView{this, &userDictMatchPrefixes, &userDictGetNode};
}

std::optional<uint16_t> UserDict::mapPosCategoryToId(std::string_view category) noexcept {
    return mapUserDictPosCategoryToId(category);
}

void UserDict::setEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool prev = enabled_;
    enabled_ = enabled;
    if (!enabled_) {
        activeSnapshot_.reset();
        mappedDict_.reset();
    } else if (!prev && !configuredPath_.empty()) {
        (void)loadFromFileLocked(configuredPath_);
    }
}

void UserDict::setEnabledNoLoad(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = enabled;
    if (!enabled_) {
        activeSnapshot_.reset();
        mappedDict_.reset();
    }
}

bool UserDict::isEnabled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_;
}

void UserDict::setPath(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    configuredPath_ = path;
    activeSnapshot_.reset();
    mappedDict_.reset();
    if (enabled_ && !configuredPath_.empty()) {
        (void)loadFromFileLocked(configuredPath_);
    }
}

void UserDict::setPathNoLoad(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    configuredPath_ = path;
    activeSnapshot_.reset();
    mappedDict_.reset();
}

const std::filesystem::path& UserDict::configuredPath() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return configuredPath_;
}

std::vector<std::string> UserDict::loadFromFile(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    configuredPath_ = path;
    if (!enabled_) {
        activeSnapshot_.reset();
        mappedDict_.reset();
        lastLoadSucceeded_ = true;
        return {};
    }
    return loadFromFileLocked(path);
}

bool UserDict::lastLoadSucceeded() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastLoadSucceeded_;
}

void UserDict::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    activeSnapshot_.reset();
    mappedDict_.reset();
}

std::shared_ptr<const UserDictSnapshot> UserDict::snapshot() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return activeSnapshot_;
}

std::shared_ptr<const MappedUserDict> UserDict::mappedSnapshot() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return mappedDict_;
}

uint64_t UserDict::mappedGeneration() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return mappedDict_ ? mappedDict_->generation() : 0u;
}

std::filesystem::path UserDict::mappedBinPath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return currentBinPath_;
}

std::vector<std::string> UserDict::getExact(std::string_view yomi) const {
    const auto snap = snapshot();
    if (!snap) return {};
    return snap->getExact(yomi);
}

std::vector<std::string> UserDict::getPrefix(std::string_view prefix, size_t maxResults) const {
    const auto snap = snapshot();
    if (!snap) return {};
    return snap->getPrefix(prefix, maxResults);
}

size_t UserDict::size() const noexcept {
    const auto snap = snapshot();
    return snap ? snap->size() : 0u;
}

std::vector<std::string> UserDict::loadFromFileLocked(const std::filesystem::path& path) {
    std::vector<std::string> warnings;
    size_t suppressedWarnings = 0u;
    if (path.empty()) {
        activeSnapshot_.reset();
        mappedDict_.reset();
        lastLoadSucceeded_ = true;
        return warnings;
    }

    std::string content;
    bool exists = false;
    std::string readWarn;
    if (!readUserDictBounded(path, kMaxFileBytes, content, exists, readWarn)) {
        // 読込失敗時は直前の有効スナップショットを維持する
        lastLoadSucceeded_ = false;
        if (!readWarn.empty()) {
            warnings.push_back(std::move(readWarn));
        }
        return warnings;
    }
    if (!exists) {
        activeSnapshot_.reset();
        mappedDict_.reset();
        lastLoadSucceeded_ = true;
        return warnings;
    }

    std::string_view view(content);
    if (view.size() >= 3u &&
        static_cast<unsigned char>(view[0]) == 0xEFu &&
        static_cast<unsigned char>(view[1]) == 0xBBu &&
        static_cast<unsigned char>(view[2]) == 0xBFu) {
        view.remove_prefix(3u);
    }

    auto snap = std::make_shared<UserDictSnapshot>();
    std::unordered_set<std::pair<std::string_view, std::string_view>, PairHash> seenPairs;

    size_t lineStart = 0u;
    size_t lineNo    = 0u;
    while (lineStart <= view.size()) {
        if (lineStart == view.size()) break;
        ++lineNo;
        const size_t nl = view.find('\n', lineStart);
        std::string_view line = (nl == std::string_view::npos)
                                    ? view.substr(lineStart)
                                    : view.substr(lineStart, nl - lineStart);
        lineStart = (nl == std::string_view::npos) ? view.size() : (nl + 1u);

        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1u);
        }
        if (line.find('\0') != std::string_view::npos) {
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: line " + std::to_string(lineNo) +
                           " contains NUL byte, skipped");
            continue;
        }
        if (isWhitespaceOnlyAscii(line)) {
            continue;
        }
        {
            size_t firstNonSpace = 0u;
            while (firstNonSpace < line.size() &&
                   (line[firstNonSpace] == ' ' || line[firstNonSpace] == '\t')) {
                ++firstNonSpace;
            }
            if (firstNonSpace < line.size() && line[firstNonSpace] == '#') {
                continue;
            }
        }
        if (!KanaUtils::isValidUtf8(line)) {
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: line " + std::to_string(lineNo) +
                           " contains invalid UTF-8, skipped");
            continue;
        }

        const size_t tab1 = line.find('\t');
        if (tab1 == std::string_view::npos) {
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: line " + std::to_string(lineNo) +
                           " missing tab delimiter, skipped");
            continue;
        }
        const size_t tab2 = line.find('\t', tab1 + 1u);
        if (tab2 != std::string_view::npos && line.find('\t', tab2 + 1u) != std::string_view::npos) {
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: line " + std::to_string(lineNo) +
                           " has more than 3 columns, skipped");
            continue;
        }

        const std::string_view yomi = line.substr(0u, tab1);
        const std::string_view surface =
            (tab2 == std::string_view::npos)
                ? line.substr(tab1 + 1u)
                : line.substr(tab1 + 1u, tab2 - (tab1 + 1u));
        const std::string_view posCol =
            (tab2 == std::string_view::npos) ? std::string_view{} : trimAscii(line.substr(tab2 + 1u));

        if (yomi.empty() || isWhitespaceOnlyAscii(yomi) ||
            surface.empty() || isWhitespaceOnlyAscii(surface)) {
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: line " + std::to_string(lineNo) +
                           " has empty reading or surface, skipped");
            continue;
        }
        if (hasAsciiControlChar(yomi) || hasAsciiControlChar(surface) || hasAsciiControlChar(posCol)) {
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: line " + std::to_string(lineNo) +
                           " contains ASCII control character, skipped");
            continue;
        }

        if (seenPairs.count({yomi, surface}) > 0u) {
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: line " + std::to_string(lineNo) +
                           " duplicate entry skipped");
            continue;
        }
        if (snap->entries.size() >= kMaxEntries) {
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: entry limit reached (20000), truncating");
            break;
        }

        uint16_t posId = kDefaultPosId;
        if (!posCol.empty()) {
            const auto mapped = mapPosCategoryToId(posCol);
            if (mapped.has_value()) {
                posId = *mapped;
            } else {
                addDictWarning(warnings, suppressedWarnings,
                               "user_dict.tsv: line " + std::to_string(lineNo) +
                               " unknown POS category, fallback to 1851");
                posId = kDefaultPosId;
            }
        }

        seenPairs.emplace(yomi, surface);
        if (yomi.size() > snap->maxYomiBytes) {
            snap->maxYomiBytes = yomi.size();
        }
        snap->entries.push_back(UserDictEntry{
            std::string(yomi), std::string(surface), posId, posId, kDefaultCost
        });
    }

    std::stable_sort(
        snap->entries.begin(), snap->entries.end(),
        [](const UserDictEntry& a, const UserDictEntry& b) {
            return a.yomi < b.yomi;
        });

    snap->exactRange.reserve(snap->entries.size());
    for (size_t i = 0u; i < snap->entries.size();) {
        size_t j = i + 1u;
        while (j < snap->entries.size() && snap->entries[j].yomi == snap->entries[i].yomi) {
            ++j;
        }
        snap->exactRange.emplace(snap->entries[i].yomi, std::make_pair(i, j));
        i = j;
    }

    auto isRetiredInUse = [&](const std::filesystem::path& p) {
        for (const auto& r : retiredBins_) {
            if (r.path == p && !r.ref.expired()) {
                return true;
            }
        }
        return false;
    };

    auto pruneRetiredAndSweep = [&](const std::filesystem::path& parentDir,
                                    const NativeStr& stemNative,
                                    const std::filesystem::path& activePath,
                                    uint64_t activeGen,
                                    uint64_t myPid) {
        retiredBins_.erase(
            std::remove_if(retiredBins_.begin(), retiredBins_.end(),
                [&](const RetiredBin& r) {
                    if (!r.ref.expired()) return false;
                    if (!r.path.empty() && r.path != activePath) {
                        std::error_code rmEc;
                        std::filesystem::remove(r.path, rmEc);
                    }
                    return true;
                }),
            retiredBins_.end());

        try {
            std::error_code ec;
            const std::filesystem::path scanDir = parentDir.empty() ? std::filesystem::path(".") : parentDir;
            for (const auto& ent : std::filesystem::directory_iterator(scanDir, ec)) {
                if (ec) break;
                std::error_code stEc;
                if (!ent.is_regular_file(stEc) || stEc) continue;
                const std::filesystem::path candPath = ent.path();
                if (!activePath.empty() && candPath == activePath) continue;
                if (isRetiredInUse(candPath)) continue;

                uint64_t candGen = 0u;
                uint64_t candPid = 0u;
                if (!parseGenBinFilename(candPath.filename().native(), stemNative, candGen, candPid)) {
                    continue;
                }
                if (activeGen > 0u && candGen >= activeGen && candPid == myPid) {
                    continue;
                }
                const bool safeToRemove =
                    (candPid == myPid) ||
                    (candPid == 0u && (activeGen == 0u || candGen < activeGen)) ||
                    isPidDefinitelyDead(candPid);
                if (safeToRemove) {
                    std::error_code rmEc;
                    std::filesystem::remove(candPath, rmEc);
                }
            }
        } catch (...) {}
    };

    // 世代付き RO mmap ファイル (<stem>.g<gen>.p<pid>.bin) をコンパイルして差し替える。
    // Windows NTFS では MapViewOfFile 中の同一ファイル名への上書き置換が拒否されるため、
    // OS 差異ゼロ・レースゼロで旧 shared_ptr を壊さずに切り替えられる世代ファイル方式を採用。
    const std::filesystem::path parentDir = path.parent_path();
    const std::filesystem::path stemPath  = path.stem();
    const NativeStr stemNative            = stemPath.native();
    const uint64_t myPid                  = currentProcessId();

    if (!snap->entries.empty()) {
        const uint64_t maxExisting = findMaxExistingGeneration(parentDir, stemNative);
        if (maxExisting >= nextGeneration_) {
            nextGeneration_ = maxExisting + 1u;
        }
        const uint64_t gen = nextGeneration_++;
        std::filesystem::path genPath = parentDir;
        genPath /= stemPath;
        genPath += toNativeAscii(".g" + std::to_string(gen) + ".p" + std::to_string(myPid) + ".bin");

        std::string compileErr;
        if (MappedUserDict::compileToFileAtomically(genPath, snap->entries, gen, &compileErr)) {
            if (auto mapped = MappedUserDict::open(genPath)) {
                if (mappedDict_ && !currentBinPath_.empty()) {
                    retiredBins_.push_back(RetiredBin{currentBinPath_, mappedDict_});
                }
                mappedDict_ = std::move(mapped);
                currentBinPath_ = genPath;
                pruneRetiredAndSweep(parentDir, stemNative, genPath, gen, myPid);
            } else {
                std::error_code rmEc;
                std::filesystem::remove(genPath, rmEc);
                if (mappedDict_ && !currentBinPath_.empty()) {
                    retiredBins_.push_back(RetiredBin{currentBinPath_, mappedDict_});
                }
                mappedDict_.reset();
                currentBinPath_.clear();
                addDictWarning(warnings, suppressedWarnings,
                               "user_dict.tsv: failed to open compiled binary cache (generation " +
                               std::to_string(gen) + "), using in-memory snapshot");
            }
        } else {
            if (mappedDict_ && !currentBinPath_.empty()) {
                retiredBins_.push_back(RetiredBin{currentBinPath_, mappedDict_});
            }
            mappedDict_.reset();
            currentBinPath_.clear();
            if (compileErr.empty()) {
                compileErr = "unknown compile error";
            }
            addDictWarning(warnings, suppressedWarnings,
                           "user_dict.tsv: failed to compile binary cache (" + compileErr +
                           "), using in-memory snapshot");
        }
    } else {
        if (mappedDict_ && !currentBinPath_.empty()) {
            retiredBins_.push_back(RetiredBin{currentBinPath_, mappedDict_});
        }
        mappedDict_.reset();
        currentBinPath_.clear();
        pruneRetiredAndSweep(parentDir, stemNative, {}, 0u, myPid);
    }

    finalizeDictWarnings(warnings, suppressedWarnings);

    activeSnapshot_ = std::move(snap);
    lastLoadSucceeded_ = true;
    return warnings;
}

} // namespace mokz
