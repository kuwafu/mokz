#include "mokz/server/structured_logger.hpp"
#include "mokz/platform/storage_paths.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>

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
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mokz::server {

namespace {

std::uint32_t currentProcessId() noexcept {
#if defined(_WIN32)
    return static_cast<std::uint32_t>(::GetCurrentProcessId());
#else
    return static_cast<std::uint32_t>(::getpid());
#endif
}

std::string formatUtcTimestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms  = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t tt = system_clock::to_time_t(now);

    std::tm utcTm{};
#if defined(_WIN32)
    ::gmtime_s(&utcTm, &tt);
#else
    ::gmtime_r(&tt, &utcTm);
#endif

    char buf[64];
    std::snprintf(
        buf, sizeof(buf),
        "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
        utcTm.tm_year + 1900,
        utcTm.tm_mon + 1,
        utcTm.tm_mday,
        utcTm.tm_hour,
        utcTm.tm_min,
        utcTm.tm_sec,
        static_cast<int>(ms.count() < 0 ? 0 : ms.count()));
    return std::string(buf);
}

} // namespace

std::string_view StructuredLogger::levelName(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info:  return "INFO";
    case LogLevel::Warn:  return "WARN";
    case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}

std::string StructuredLogger::escapeJson(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char hex[8];
                std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned>(c));
                out += hex;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

StructuredLogger::~StructuredLogger() noexcept {
    std::lock_guard lock(mutex_);
    closeLogHandleLocked();
}

void StructuredLogger::closeLogHandleLocked() noexcept {
#if defined(_WIN32)
    if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(static_cast<HANDLE>(handle_));
    }
    handle_ = nullptr;
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

bool StructuredLogger::openLogHandleLocked() noexcept {
    closeLogHandleLocked();
    if (filePath_.empty()) return false;
#if defined(_WIN32)
    HANDLE h = ::CreateFileW(
        filePath_.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        ::CloseHandle(h);
        return false;
    }
    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        currentFileBytes_ = 0;
    } else {
        currentFileBytes_ = static_cast<std::uint64_t>(sz.QuadPart);
    }
    handle_ = h;
    return true;
#else
    const int fd = ::open(filePath_.c_str(),
                          O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
                          0600);
    if (fd < 0) return false;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    currentFileBytes_ = (st.st_size > 0) ? static_cast<std::uint64_t>(st.st_size) : 0u;
    fd_ = fd;
    return true;
#endif
}

void StructuredLogger::writeLineLocked(std::string_view line) noexcept {
    if (line.empty()) return;
#if defined(_WIN32)
    if (handle_ == nullptr || handle_ == INVALID_HANDLE_VALUE) return;
    std::size_t off = 0;
    while (off < line.size()) {
        const DWORD chunk = static_cast<DWORD>((std::min)(line.size() - off, std::size_t{64u * 1024u}));
        DWORD written = 0;
        if (!::WriteFile(static_cast<HANDLE>(handle_), line.data() + off, chunk, &written, nullptr) ||
            written == 0) {
            return;
        }
        off += static_cast<std::size_t>(written);
        currentFileBytes_ += static_cast<std::uint64_t>(written);
    }
#else
    if (fd_ < 0) return;
    std::size_t off = 0;
    while (off < line.size()) {
        const ssize_t n = ::write(fd_, line.data() + off, line.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (n == 0) return;
        off += static_cast<std::size_t>(n);
        currentFileBytes_ += static_cast<std::uint64_t>(n);
    }
#endif
}

bool StructuredLogger::init(const std::filesystem::path& filePath,
                            LogLevel minLevel,
                            std::uint64_t maxFileBytes) noexcept {
    std::lock_guard lock(mutex_);
    closeLogHandleLocked();
    filePath_.clear();
    enabled_                     = false;
    rotationFailed_              = false;
    droppedWhileRotationBlocked_ = 0;
    nextRotationRetryAt_         = {};
    currentFileBytes_            = 0;
    rateLimits_.clear();
    minLevel_                    = minLevel;
    maxFileBytes_                = maxFileBytes > 0 ? maxFileBytes : kDefaultMaxFileBytes;
    pid_                         = currentProcessId();

    if (filePath.empty()) return false;

    try {
        if (filePath.has_parent_path()) {
#if defined(_WIN32)
            (void)mokz::platform::ensurePrivateDirectory(filePath.parent_path());
#else
            std::error_code ec;
            std::filesystem::create_directories(filePath.parent_path(), ec);
#endif
        }
        filePath_ = filePath;
        if (!openLogHandleLocked()) {
            filePath_.clear();
            return false;
        }
        enabled_ = true;
        return true;
    } catch (...) {
        closeLogHandleLocked();
        filePath_.clear();
        return false;
    }
}

void StructuredLogger::setMinLevel(LogLevel level) noexcept {
    std::lock_guard lock(mutex_);
    minLevel_ = level;
}

bool StructuredLogger::rotateIfNeededLocked(std::uint64_t incomingBytes) noexcept {
    try {
        if (currentFileBytes_ + incomingBytes <= maxFileBytes_) {
            return true;
        }
        const auto now = SteadyClock::now();
        if (rotationFailed_ && now < nextRotationRetryAt_) {
            ++droppedWhileRotationBlocked_;
            return false;
        }

        closeLogHandleLocked();
        std::filesystem::path backup = filePath_;
        backup += ".1";

        std::error_code rmEc;
        std::filesystem::remove(backup, rmEc);
        const bool backupClear = !rmEc || !std::filesystem::exists(backup, rmEc);

        std::error_code rnEc;
        bool rotated = false;
        if (backupClear) {
            std::filesystem::rename(filePath_, backup, rnEc);
            rotated = !rnEc;
        }

        if (!rotated) {
            rotationFailed_ = true;
            nextRotationRetryAt_ = now + kRotationRetryInterval;
            ++droppedWhileRotationBlocked_;
            // ハンドルは戻さない／上限超過中の無制限追記を止める
            return false;
        }

        const std::uint64_t dropped = droppedWhileRotationBlocked_;
        rotationFailed_ = false;
        droppedWhileRotationBlocked_ = 0;
        nextRotationRetryAt_ = {};

        if (!openLogHandleLocked()) {
            rotationFailed_ = true;
            nextRotationRetryAt_ = now + kRotationRetryInterval;
            return false;
        }
        if (dropped > 0) {
            std::string note = "{\"ts\":\"" + formatUtcTimestamp() +
                               "\",\"level\":\"WARN\",\"pid\":" + std::to_string(pid_) +
                               ",\"event\":\"log_rotation_recovered\",\"suppressed_count\":\"" +
                               std::to_string(dropped) + "\"}\n";
            writeLineLocked(note);
        }
        return true;
    } catch (...) {
        rotationFailed_ = true;
        nextRotationRetryAt_ = SteadyClock::now() + kRotationRetryInterval;
        ++droppedWhileRotationBlocked_;
        return false;
    }
}

void StructuredLogger::emitFormattedLocked(LogLevel level,
                                           std::string_view event,
                                           std::initializer_list<LogField> fields,
                                           std::uint64_t suppressedCount) noexcept {
    std::string line;
    line.reserve(160);
    line += "{\"ts\":\"";
    line += formatUtcTimestamp();
    line += "\",\"level\":\"";
    line += levelName(level);
    line += "\",\"pid\":";
    line += std::to_string(pid_);
    line += ",\"event\":\"";
    line += escapeJson(event);
    line += "\"";

    for (const auto& f : fields) {
        line += ",\"";
        line += escapeJson(f.key);
        line += "\":\"";
        line += escapeJson(f.value);
        line += "\"";
    }
    if (suppressedCount > 0) {
        line += ",\"suppressed_count\":\"";
        line += std::to_string(suppressedCount);
        line += "\"";
    }
    line += "}\n";

    if (!rotateIfNeededLocked(static_cast<std::uint64_t>(line.size()))) {
        return;
    }
#if defined(_WIN32)
    if (handle_ == nullptr || handle_ == INVALID_HANDLE_VALUE) {
        if (!openLogHandleLocked()) return;
    }
#else
    if (fd_ < 0) {
        if (!openLogHandleLocked()) return;
    }
#endif
    writeLineLocked(line);
}

void StructuredLogger::log(LogLevel level,
                           std::string_view event,
                           std::initializer_list<LogField> fields) noexcept {
    try {
        std::lock_guard lock(mutex_);
        if (!enabled_ || static_cast<int>(level) < static_cast<int>(minLevel_)) return;
        emitFormattedLocked(level, event, fields, 0);
    } catch (...) {}
}

void StructuredLogger::logSimple(LogLevel level, std::string_view event, std::string_view detail) noexcept {
    log(level, event, {{"detail", std::string(detail)}});
}

void StructuredLogger::logRateLimited(LogLevel level,
                                      std::string_view event,
                                      std::chrono::milliseconds window,
                                      std::initializer_list<LogField> fields) noexcept {
    try {
        std::lock_guard lock(mutex_);
        if (!enabled_ || static_cast<int>(level) < static_cast<int>(minLevel_)) return;
        if (window.count() <= 0) {
            emitFormattedLocked(level, event, fields, 0);
            return;
        }

        const auto now = SteadyClock::now();
        const std::string key(event);
        auto it = rateLimits_.find(key);
        if (it == rateLimits_.end()) {
            if (rateLimits_.size() >= kMaxRateLimitKeys) {
                auto oldest = rateLimits_.begin();
                for (auto cur = rateLimits_.begin(); cur != rateLimits_.end(); ++cur) {
                    if (cur->second.lastLogged < oldest->second.lastLogged) {
                        oldest = cur;
                    }
                }
                rateLimits_.erase(oldest);
            }
            rateLimits_.emplace(key, RateLimitState{now, 0});
            emitFormattedLocked(level, event, fields, 0);
            return;
        }

        if ((now - it->second.lastLogged) < window) {
            ++it->second.suppressed;
            return;
        }

        const std::uint64_t suppressed = it->second.suppressed;
        it->second.lastLogged = now;
        it->second.suppressed = 0;
        emitFormattedLocked(level, event, fields, suppressed);
    } catch (...) {}
}

void StructuredLogger::logSimpleRateLimited(LogLevel level,
                                            std::string_view event,
                                            std::string_view detail,
                                            std::chrono::milliseconds window) noexcept {
    logRateLimited(level, event, window, {{"detail", std::string(detail)}});
}

} // namespace mokz::server
