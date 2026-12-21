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
#include <fstream>
#include <limits>
#include <string>
#include <unordered_map>

namespace mokz::platform {

namespace {

std::unordered_map<std::filesystem::path::string_type, int>& lockDepthMap() noexcept {
    static thread_local std::unordered_map<std::filesystem::path::string_type, int> depths;
    return depths;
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
    return ::MoveFileExW(
        srcTemp.c_str(),
        dstTarget.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool writePrivateFileAtomically(const std::filesystem::path& dstTarget,
                                const void* data,
                                size_t size) noexcept {
    if (dstTarget.empty() || (size > 0 && data == nullptr)) return false;
    try {
        if (dstTarget.has_parent_path() && !ensurePrivateDirectory(dstTarget.parent_path())) {
            return false;
        }
        std::filesystem::path tmpPath = dstTarget;
        tmpPath += L".tmp";
        {
            std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
            if (!ofs) return false;
            if (size > 0) {
                ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
            }
            ofs.flush();
            if (!ofs.good()) return false;
        }
        if (!atomicReplaceFile(tmpPath, dstTarget)) {
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);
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
        std::ofstream ofs(targetPath, std::ios::binary | std::ios::app);
        if (!ofs) return false;
        if (size > 0) {
            ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        }
        ofs.flush();
        return ofs.good();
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
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        OVERLAPPED ov{};
        if (::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ov) != 0) {
            handle_          = h;
            acquired_        = true;
            counted_         = true;
            depths[lockKey_] = 1;
        } else {
            ::CloseHandle(h);
        }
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
