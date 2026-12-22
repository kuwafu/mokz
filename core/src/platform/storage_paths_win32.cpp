#include "mokz/platform/storage_paths.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <algorithm>
#include <atomic>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <unordered_map>

namespace mokz::platform {

namespace {

constexpr int kMaxAtomicReplaceRetries = 10;
constexpr int kMaxTempCreateAttempts   = 16;

std::atomic<uint64_t> gWinTempSeq{0};

std::unordered_map<std::filesystem::path::string_type, int>& lockDepthMap() noexcept {
    static thread_local std::unordered_map<std::filesystem::path::string_type, int> depths;
    return depths;
}

std::filesystem::path makeRandomTempSibling(const std::filesystem::path& dstTarget) {
    const uint64_t seq = gWinTempSeq.fetch_add(1u, std::memory_order_relaxed);
    uint64_t rnd = 0;
    try {
        std::random_device rd;
        rnd = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    } catch (...) {
        rnd = seq * 0x9e3779b97f4a7c15ULL;
    }
    std::wstring suffix = L".tmp." + std::to_wstring(::GetCurrentProcessId()) + L"." +
                          std::to_wstring(::GetTickCount64()) + L"." +
                          std::to_wstring(seq) + L"." + std::to_wstring(rnd);
    std::filesystem::path tmp = dstTarget;
    tmp += suffix;
    return tmp;
}

bool writeAllHandle(HANDLE h, const void* data, size_t size) noexcept {
    const auto* p = static_cast<const char*>(data);
    size_t writtenTotal = 0;
    while (writtenTotal < size) {
        const DWORD chunk = static_cast<DWORD>((std::min)(size - writtenTotal, size_t{64u * 1024u}));
        DWORD written = 0;
        if (!::WriteFile(h, p + writtenTotal, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        writtenTotal += static_cast<size_t>(written);
    }
    return true;
}

bool isReparseOrDirectory(const std::filesystem::path& p) noexcept {
    const DWORD attrs = ::GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0;
}

} // namespace

std::filesystem::path pathFromUtf8(std::string_view utf8Path) {
    if (utf8Path.empty() || utf8Path.data() == nullptr) return {};
    // M-4: MultiByteToWideChar の int 長さオーバーフロー（負値化）を防止
    if (utf8Path.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    const int srcLen  = static_cast<int>(utf8Path.size());
    const int wideLen = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8Path.data(), srcLen,
        nullptr, 0);
    if (wideLen <= 0) return {};
    std::wstring wide(static_cast<size_t>(wideLen), L'\0');
    const int written = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8Path.data(), srcLen,
        wide.data(), wideLen);
    if (written != wideLen) return {};
    return std::filesystem::path(std::move(wide));
}

std::filesystem::path defaultUserDataDir() {
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localAppData)) &&
        localAppData != nullptr) {
        std::filesystem::path result(localAppData);
        ::CoTaskMemFree(localAppData);
        return result / L"Mokz";
    }
    return {};
}

std::filesystem::path defaultConfigDir() {
    return defaultUserDataDir();
}

std::filesystem::path defaultConfigPath() {
    const auto dir = defaultConfigDir();
    if (dir.empty()) return {};
    return dir / L"config.ini";
}

std::filesystem::path defaultSystemDataDir() {
    std::wstring buf(32768, L'\0');
    const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) {
        return {};
    }
    buf.resize(len);
    std::filesystem::path exePath(std::move(buf));
    return exePath.parent_path() / L"data";
}

bool ensurePrivateDirectory(const std::filesystem::path& dir) noexcept {
    if (dir.empty()) return false;
    try {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return !ec && std::filesystem::is_directory(dir, ec);
    } catch (...) {
        return false;
    }
}

bool atomicReplaceFile(const std::filesystem::path& srcTemp,
                       const std::filesystem::path& dstTarget) noexcept {
    if (srcTemp.empty() || dstTarget.empty()) return false;
    if (isReparseOrDirectory(srcTemp) || isReparseOrDirectory(dstTarget)) {
        return false;
    }
    DWORD delayMs = 10;
    for (int attempt = 0; attempt < kMaxAtomicReplaceRetries; ++attempt) {
        if (::MoveFileExW(srcTemp.c_str(), dstTarget.c_str(),
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
            return true;
        }
        const DWORD err = ::GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) {
            return false;
        }
        ::Sleep(delayMs);
        if (delayMs < 50) delayMs += 10;
    }
    return false;
}

bool writePrivateFileAtomically(const std::filesystem::path& dstTarget,
                                const void* data,
                                size_t size) noexcept {
    if (dstTarget.empty() || (size > 0 && data == nullptr)) return false;
    try {
        if (dstTarget.has_parent_path() && !ensurePrivateDirectory(dstTarget.parent_path())) {
            return false;
        }
        if (isReparseOrDirectory(dstTarget)) {
            return false;
        }
        std::filesystem::path tmpPath;
        HANDLE h = INVALID_HANDLE_VALUE;
        for (int attempt = 0; attempt < kMaxTempCreateAttempts; ++attempt) {
            tmpPath = makeRandomTempSibling(dstTarget);
            h = ::CreateFileW(
                tmpPath.c_str(),
                GENERIC_WRITE,
                0,
                nullptr,
                CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr);
            if (h != INVALID_HANDLE_VALUE) break;
            if (::GetLastError() != ERROR_FILE_EXISTS) {
                return false;
            }
        }
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }
        const bool wroteOk = (size == 0) || writeAllHandle(h, data, size);
        const bool flushedOk = wroteOk && (::FlushFileBuffers(h) != 0);
        ::CloseHandle(h);
        if (!wroteOk || !flushedOk) {
            ::DeleteFileW(tmpPath.c_str());
            return false;
        }
        if (!atomicReplaceFile(tmpPath, dstTarget)) {
            ::DeleteFileW(tmpPath.c_str());
            return false;
        }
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
        HANDLE h = ::CreateFileW(
            targetPath.c_str(),
            FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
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
        const bool wroteOk = (size == 0) || writeAllHandle(h, data, size);
        ::CloseHandle(h);
        return wroteOk;
    } catch (...) {
        return false;
    }
}

ScopedFileLock::ScopedFileLock(const std::filesystem::path& lockPath)
    : handle_(nullptr), acquired_(false), counted_(false) {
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

    HANDLE h = ::CreateFileW(
        lockPath.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!::GetFileInformationByHandle(h, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
            ::CloseHandle(h);
            return;
        }
        OVERLAPPED ov{};
        DWORD delayMs = 5;
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                             0, MAXDWORD, MAXDWORD, &ov) != 0) {
                handle_          = h;
                acquired_        = true;
                counted_         = true;
                depths[lockKey_] = 1;
                return;
            }
            if (::GetLastError() != ERROR_LOCK_VIOLATION) {
                break;
            }
            ::Sleep(delayMs);
            if (delayMs < 25) delayMs += 5;
        }
        ::CloseHandle(h);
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
        if (acquired_ && remaining == 0 && handle_ != nullptr) {
            OVERLAPPED ov{};
            ::UnlockFileEx(static_cast<HANDLE>(handle_), 0, MAXDWORD, MAXDWORD, &ov);
            ::CloseHandle(static_cast<HANDLE>(handle_));
            handle_ = nullptr;
        }
    }
}

} // namespace mokz::platform
