#include "mokz/platform/storage_paths.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <random>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace mokz::platform {

namespace {

constexpr mode_t kPrivateDirMode       = 0700;
constexpr mode_t kPrivateFileMode      = 0600;
constexpr int    kMaxTempCreateAttempts = 16;

std::atomic<uint64_t> gPosixTempSeq{0};

std::filesystem::path makeRandomTempSibling(const std::filesystem::path& dstTarget) {
    const uint64_t seq = gPosixTempSeq.fetch_add(1u, std::memory_order_relaxed);
    uint64_t rnd = 0u;
    try {
        std::random_device rd;
        rnd = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    } catch (...) {
        rnd = seq * 0x9e3779b97f4a7c15ULL;
    }
    const std::string suffix = ".tmp." + std::to_string(static_cast<unsigned long>(::getpid())) +
                               "." + std::to_string(seq) + "." + std::to_string(rnd);
    std::filesystem::path tmp = dstTarget;
    tmp += suffix;
    return tmp;
}

std::unordered_map<std::filesystem::path::string_type, int>& lockDepthMap() noexcept {
    static thread_local std::unordered_map<std::filesystem::path::string_type, int> depths;
    return depths;
}

bool writeAllFd(int fd, const void* data, size_t size) noexcept {
    const auto* p = static_cast<const char*>(data);
    size_t writtenTotal = 0;
    while (writtenTotal < size) {
        const ssize_t n = ::write(fd, p + writtenTotal, size - writtenTotal);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        writtenTotal += static_cast<size_t>(n);
    }
    return true;
}

void fsyncDirectoryNoexcept(const std::filesystem::path& dir) noexcept {
    const std::filesystem::path target = dir.empty() ? std::filesystem::path(".") : dir;
    const int dirFd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        while (::fsync(dirFd) != 0 && errno == EINTR) {}
        ::close(dirFd);
    }
}

} // namespace

std::filesystem::path pathFromUtf8(std::string_view utf8Path) {
    if (utf8Path.empty() || utf8Path.data() == nullptr) return {};
    // M-4: Win32 と同じ INT_MAX 超過長ガード（異常長 string_view の巨大確保・境界外読出しを防止）
    if (utf8Path.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    return std::filesystem::path(std::string(utf8Path));
}

std::filesystem::path defaultUserDataDir() {
    if (const char* envUserDir = std::getenv("MOKZ_USER_DATA_DIR");
        envUserDir && *envUserDir) {
        return std::filesystem::path(envUserDir);
    }

    const char* home = std::getenv("HOME");
    const std::filesystem::path legacyDir =
        (home && *home)
            ? (std::filesystem::path(home) / ".local" / "share" / "fcitx5" / "mokz")
            : std::filesystem::path{};

    if (const char* xdgData = std::getenv("XDG_DATA_HOME"); xdgData && *xdgData) {
        const std::filesystem::path base(xdgData);
        if (base.is_absolute()) {
            const std::filesystem::path xdgDir = base / "fcitx5" / "mokz";
            if (xdgDir == legacyDir) {
                return xdgDir;
            }
            std::error_code ec;
            const bool xdgExists = std::filesystem::exists(xdgDir, ec) && !ec;
            ec.clear();
            const bool legacyExists = !legacyDir.empty() &&
                                      std::filesystem::exists(legacyDir, ec) && !ec;
            // 既存ユーザーの ~/.local/share/fcitx5/mokz を壊さないため、
            // XDG_DATA_HOME 側が未作成かつ既存パスがある場合は既存パスを維持する。
            if (!xdgExists && legacyExists) {
                return legacyDir;
            }
            return xdgDir;
        }
    }

    return legacyDir;
}

std::filesystem::path defaultConfigDir() {
    if (const char* xdgConfig = std::getenv("XDG_CONFIG_HOME"); xdgConfig && *xdgConfig) {
        const std::filesystem::path base(xdgConfig);
        if (base.is_absolute()) {
            return base / "mokz";
        }
    }
    const char* home = std::getenv("HOME");
    if (!home || !*home) return {};
    return std::filesystem::path(home) / ".config" / "mokz";
}

std::filesystem::path defaultConfigPath() {
    const auto dir = defaultConfigDir();
    if (dir.empty()) return {};
    return dir / "config.ini";
}

std::filesystem::path defaultSystemDataDir() {
    return std::filesystem::path("/usr/share/fcitx5/mokz");
}

bool ensurePrivateDirectory(const std::filesystem::path& dir) noexcept {
    if (dir.empty()) return false;
    try {
        std::filesystem::path cleanDir = dir.lexically_normal();
        if (cleanDir.filename().empty() && cleanDir.has_parent_path() && cleanDir != cleanDir.root_path()) {
            cleanDir = cleanDir.parent_path();
        }
        std::error_code ec;
        if (cleanDir.has_parent_path() && !cleanDir.parent_path().empty() && cleanDir.parent_path() != cleanDir) {
            std::filesystem::create_directories(cleanDir.parent_path(), ec);
        }
        if (::mkdir(cleanDir.c_str(), kPrivateDirMode) != 0 && errno != EEXIST) {
            return false;
        }
        const int dfd = ::open(cleanDir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dfd < 0) {
            return false;
        }
        const bool chmodOk = (::fchmod(dfd, kPrivateDirMode) == 0);
        ::close(dfd);
        return chmodOk;
    } catch (...) {
        return false;
    }
}

bool atomicReplaceFile(const std::filesystem::path& srcTemp,
                       const std::filesystem::path& dstTarget) noexcept {
    if (srcTemp.empty() || dstTarget.empty()) return false;
    const int fd = ::open(srcTemp.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st {};
    const bool isReg = (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode));
    if (!isReg) {
        ::close(fd);
        return false;
    }
    int syncRes = 0;
    do {
        syncRes = ::fsync(fd);
    } while (syncRes != 0 && errno == EINTR);
    ::close(fd);
    if (syncRes != 0) return false;

    if (::rename(srcTemp.c_str(), dstTarget.c_str()) != 0) {
        return false;
    }
    fsyncDirectoryNoexcept(dstTarget.parent_path());
    return true;
}

bool writePrivateFileAtomically(const std::filesystem::path& dstTarget,
                                const void* data,
                                size_t size) noexcept {
    if (dstTarget.empty() || (size > 0 && data == nullptr)) return false;
    try {
        if (dstTarget.has_parent_path() && !ensurePrivateDirectory(dstTarget.parent_path())) {
            return false;
        }
        std::filesystem::path tmpPath;
        int fd = -1;
        for (int attempt = 0; attempt < kMaxTempCreateAttempts; ++attempt) {
            tmpPath = makeRandomTempSibling(dstTarget);
            fd = ::open(tmpPath.c_str(),
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        kPrivateFileMode);
            if (fd >= 0) break;
            if (errno != EEXIST) {
                return false;
            }
        }
        if (fd < 0) return false;

        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || ::fchmod(fd, kPrivateFileMode) != 0) {
            ::close(fd);
            ::unlink(tmpPath.c_str());
            return false;
        }

        const bool wroteOk = (size == 0) || writeAllFd(fd, data, size);
        int syncRes = 0;
        if (wroteOk) {
            do {
                syncRes = ::fsync(fd);
            } while (syncRes != 0 && errno == EINTR);
        }
        const int closeRes = ::close(fd);
        if (!wroteOk || syncRes != 0 || closeRes != 0) {
            ::unlink(tmpPath.c_str());
            return false;
        }

        if (::rename(tmpPath.c_str(), dstTarget.c_str()) != 0) {
            ::unlink(tmpPath.c_str());
            return false;
        }
        fsyncDirectoryNoexcept(dstTarget.parent_path());
        return true;
    } catch (...) {
        return false;
    }
}

bool appendPrivateFile(const std::filesystem::path& targetPath,
                       const void* data,
                       size_t size) noexcept {
    if (targetPath.empty() || (size > 0 && data == nullptr)) return false;
    try {
        if (targetPath.has_parent_path() && !ensurePrivateDirectory(targetPath.parent_path())) {
            return false;
        }
        const int fd = ::open(targetPath.c_str(),
                              O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
                              kPrivateFileMode);
        if (fd < 0) return false;

        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || ::fchmod(fd, kPrivateFileMode) != 0) {
            ::close(fd);
            return false;
        }

        const bool wroteOk = (size == 0) || writeAllFd(fd, data, size);
        const int closeRes = ::close(fd);
        return wroteOk && closeRes == 0;
    } catch (...) {
        return false;
    }
}

BoundedReadStatus readRegularFileBounded(const std::filesystem::path& path,
                                         size_t maxBytes,
                                         bool allowMissing,
                                         std::string& outBytes,
                                         bool& outExists,
                                         std::uint32_t* outOsError) noexcept {
    outBytes.clear();
    outExists = false;
    if (outOsError != nullptr) *outOsError = 0u;
    if (path.empty()) {
        return allowMissing ? BoundedReadStatus::Ok : BoundedReadStatus::Missing;
    }

    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        const int err = errno;
        if (outOsError != nullptr) *outOsError = static_cast<std::uint32_t>(err);
        if (err == ENOENT) {
            return allowMissing ? BoundedReadStatus::Ok : BoundedReadStatus::Missing;
        }
        outExists = true;
        return (err == ELOOP) ? BoundedReadStatus::NotRegularFile : BoundedReadStatus::OpenFailed;
    }

    struct FdGuard {
        int fd;
        ~FdGuard() noexcept {
            if (fd >= 0) ::close(fd);
        }
    } guard{fd};

    outExists = true;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        return BoundedReadStatus::NotRegularFile;
    }
    if (st.st_size > 0 && static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(maxBytes)) {
        return BoundedReadStatus::TooLarge;
    }

    try {
        char buf[4096];
        while (true) {
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                const int err = errno;
                if (outOsError != nullptr) *outOsError = static_cast<std::uint32_t>(err);
                outBytes.clear();
                return BoundedReadStatus::ReadFailed;
            }
            if (n == 0) break;
            if (static_cast<size_t>(n) > maxBytes - outBytes.size()) {
                outBytes.clear();
                return BoundedReadStatus::TooLarge;
            }
            outBytes.append(buf, static_cast<size_t>(n));
        }
        return BoundedReadStatus::Ok;
    } catch (...) {
        outBytes.clear();
        return BoundedReadStatus::ReadFailed;
    }
}

ScopedFileLock::ScopedFileLock(const std::filesystem::path& lockPath)
    : fd_(-1), acquired_(false), counted_(false) {
    if (lockPath.empty()) return;

    try {
        if (lockPath.has_parent_path() && !ensurePrivateDirectory(lockPath.parent_path())) {
            return;
        }
        lockKey_ = lockPath.lexically_normal().native();
    } catch (...) {
        return;
    }

    auto& depths = lockDepthMap();
    auto it = depths.find(lockKey_);
    if (it != depths.end() && it->second > 0) {
        ++it->second;
        counted_ = true;
        return;
    }

    fd_ = ::open(lockPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, kPrivateFileMode);
    if (fd_ < 0) return;

    struct stat st {};
    if (::fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode) || ::fchmod(fd_, kPrivateFileMode) != 0) {
        ::close(fd_);
        fd_ = -1;
        return;
    }

    int flockRes = 0;
    do {
        flockRes = ::flock(fd_, LOCK_EX);
    } while (flockRes != 0 && errno == EINTR);

    if (flockRes == 0) {
        acquired_        = true;
        counted_         = true;
        depths[lockKey_] = 1;
    } else {
        ::close(fd_);
        fd_ = -1;
    }
}

ScopedFileLock::~ScopedFileLock() {
    if (counted_) {
        auto& depths = lockDepthMap();
        auto it = depths.find(lockKey_);
        int remaining = 0;
        if (it != depths.end()) {
            if (it->second > 0) --it->second;
            remaining = it->second;
            if (remaining == 0) {
                depths.erase(it);
            }
        }
        if (acquired_ && remaining == 0 && fd_ >= 0) {
            ::flock(fd_, LOCK_UN);
            ::close(fd_);
            fd_ = -1;
        }
    }
}

} // namespace mokz::platform
