#include "mokz/platform/storage_paths.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <knownfolders.h>
#include <objbase.h>
#include <sddl.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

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

std::wstring normalizeForCompare(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::path norm = std::filesystem::weakly_canonical(p, ec);
    if (ec || norm.empty()) {
        norm = p.lexically_normal();
    }
    std::wstring s = norm.wstring();
    while (s.size() > 3u && (s.back() == L'\\' || s.back() == L'/')) {
        s.pop_back();
    }
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
        else ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

bool equalsEnvDir(const std::wstring& normPath, const wchar_t* envName, const wchar_t* subDir = nullptr) {
    const DWORD needed = ::GetEnvironmentVariableW(envName, nullptr, 0);
    if (needed == 0 || needed > 32768) return false;
    std::wstring buf(needed, L'\0');
    const DWORD written = ::GetEnvironmentVariableW(envName, buf.data(), needed);
    if (written == 0 || written >= needed) return false;
    buf.resize(written);
    std::filesystem::path envPath(std::move(buf));
    if (subDir != nullptr && *subDir != L'\0') {
        envPath /= subDir;
    }
    return normalizeForCompare(envPath) == normPath;
}

// 既存のシステム・プロファイル共有ルート自体の ACL を誤って書き換えないための保護判定
bool isSystemOrProfileRootDir(const std::filesystem::path& cleanDir) {
    if (cleanDir == cleanDir.root_path()) {
        return true;
    }
    const std::wstring norm = normalizeForCompare(cleanDir);
    if (norm.size() <= 3u) {
        return true;
    }
    static constexpr const wchar_t* kProtectedEnvVars[] = {
        L"SystemRoot",
        L"ProgramFiles",
        L"ProgramFiles(x86)",
        L"ProgramData",
        L"PUBLIC",
        L"USERPROFILE",
        L"LOCALAPPDATA",
        L"APPDATA",
        L"TEMP",
        L"TMP",
    };
    for (const wchar_t* var : kProtectedEnvVars) {
        if (equalsEnvDir(norm, var)) {
            return true;
        }
    }
    if (equalsEnvDir(norm, L"SystemRoot", L"Temp")) {
        return true;
    }
    return false;
}

bool queryCurrentUserSid(std::wstring& outSidString, std::vector<BYTE>& outSidBytes) noexcept {
    outSidString.clear();
    outSidBytes.clear();

    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return false;
    }

    DWORD needed = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed < sizeof(TOKEN_USER)) {
        ::CloseHandle(token);
        return false;
    }

    try {
        std::vector<BYTE> buf(needed, 0);
        if (!::GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
            ::CloseHandle(token);
            token = nullptr;
            return false;
        }
        ::CloseHandle(token);
        token = nullptr;

        const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
        if (tu->User.Sid == nullptr || !::IsValidSid(tu->User.Sid)) {
            return false;
        }
        const DWORD sidLen = ::GetLengthSid(tu->User.Sid);
        if (sidLen == 0) return false;
        outSidBytes.resize(sidLen);
        if (!::CopySid(sidLen, outSidBytes.data(), tu->User.Sid)) {
            outSidBytes.clear();
            return false;
        }

        LPWSTR rawSid = nullptr;
        if (!::ConvertSidToStringSidW(tu->User.Sid, &rawSid) || rawSid == nullptr) {
            outSidBytes.clear();
            return false;
        }
        struct LocalFreeGuard {
            HLOCAL p;
            ~LocalFreeGuard() noexcept {
                if (p != nullptr) ::LocalFree(p);
            }
        } sidGuard{rawSid};
        outSidString.assign(rawSid);
        return !outSidString.empty();
    } catch (...) {
        if (token != nullptr) {
            ::CloseHandle(token);
        }
        outSidString.clear();
        outSidBytes.clear();
        return false;
    }
}

struct PrivateDirSd {
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES  sa{};
    PACL                 dacl = nullptr;
    std::vector<BYTE>    userSidBytes;

    ~PrivateDirSd() noexcept {
        if (sd != nullptr) {
            ::LocalFree(sd);
            sd = nullptr;
        }
    }

    bool init() noexcept {
        std::wstring userSidW;
        if (!queryCurrentUserSid(userSidW, userSidBytes)) {
            return false;
        }
        try {
            // 3-3: 親継承を遮断した保護 DACL (SYSTEM / Administrators / 現ユーザー SID のみ Full Access)
            const std::wstring sddl =
                L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + userSidW + L")";
            if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) || sd == nullptr) {
                sd = nullptr;
                return false;
            }
            BOOL daclPresent   = FALSE;
            BOOL daclDefaulted = FALSE;
            if (!::GetSecurityDescriptorDacl(sd, &daclPresent, &dacl, &daclDefaulted) ||
                !daclPresent || dacl == nullptr) {
                ::LocalFree(sd);
                sd   = nullptr;
                dacl = nullptr;
                return false;
            }
            sa.nLength              = sizeof(SECURITY_ATTRIBUTES);
            sa.lpSecurityDescriptor = sd;
            sa.bInheritHandle       = FALSE;
            return true;
        } catch (...) {
            if (sd != nullptr) {
                ::LocalFree(sd);
                sd = nullptr;
            }
            dacl = nullptr;
            return false;
        }
    }
};

bool isDaclAlreadyRestrictedToOwner(PSECURITY_DESCRIPTOR existingSd,
                                    PACL existingDacl,
                                    PSID userSid) noexcept {
    if (existingSd == nullptr || existingDacl == nullptr || userSid == nullptr || !::IsValidSid(userSid)) {
        return false;
    }
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!::GetSecurityDescriptorControl(existingSd, &control, &revision) ||
        (control & SE_DACL_PROTECTED) == 0) {
        return false;
    }

    BYTE sysSidBuf[SECURITY_MAX_SID_SIZE] = {};
    DWORD sysSidLen = sizeof(sysSidBuf);
    BYTE adminSidBuf[SECURITY_MAX_SID_SIZE] = {};
    DWORD adminSidLen = sizeof(adminSidBuf);
    if (!::CreateWellKnownSid(WinLocalSystemSid, nullptr, sysSidBuf, &sysSidLen) ||
        !::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adminSidBuf, &adminSidLen)) {
        return false;
    }

    ACL_SIZE_INFORMATION aclInfo{};
    if (!::GetAclInformation(existingDacl, &aclInfo, sizeof(aclInfo), AclSizeInformation) ||
        aclInfo.AceCount == 0) {
        return false;
    }

    bool hasUserAllow = false;
    for (DWORD i = 0; i < aclInfo.AceCount; ++i) {
        LPVOID acePtr = nullptr;
        if (!::GetAce(existingDacl, i, &acePtr) || acePtr == nullptr) {
            return false;
        }
        const auto* hdr = reinterpret_cast<const ACE_HEADER*>(acePtr);
        if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            return false;
        }
        const auto* allowAce = reinterpret_cast<const ACCESS_ALLOWED_ACE*>(acePtr);
        PSID aceSid = const_cast<PSID>(reinterpret_cast<const void*>(&allowAce->SidStart));
        if (!::IsValidSid(aceSid)) {
            return false;
        }
        if (::EqualSid(aceSid, userSid)) {
            hasUserAllow = true;
            continue;
        }
        if (::EqualSid(aceSid, sysSidBuf) || ::EqualSid(aceSid, adminSidBuf)) {
            continue;
        }
        // 他ユーザー・Users・Everyone・Authenticated Users 等が含まれている
        return false;
    }
    return hasUserAllow;
}

bool hardenExistingDirectoryAcl(const std::filesystem::path& cleanDir,
                                const PrivateDirSd& targetSd) noexcept {
    if (targetSd.dacl == nullptr || targetSd.userSidBytes.empty()) {
        return true;
    }
    try {
        if (isSystemOrProfileRootDir(cleanDir)) {
            return true;
        }
    } catch (...) {
        return false;
    }

    HANDLE hDir = ::CreateFileW(
        cleanDir.c_str(),
        READ_CONTROL | WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (hDir == INVALID_HANDLE_VALUE) {
        // WRITE_DAC を持たない非所有ディレクトリ・FAT32 等では既存の動作を壊さない（リパースポイントのみ拒否）
        const DWORD attrs = ::GetFileAttributesW(cleanDir.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES &&
               (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
               (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    const bool validDir =
        ::GetFileInformationByHandle(hDir, &info) &&
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    if (!validDir) {
        ::CloseHandle(hDir);
        return false;
    }

    PACL                 existingDacl = nullptr;
    PSECURITY_DESCRIPTOR existingSd   = nullptr;
    const DWORD getErr = ::GetSecurityInfo(
        hDir,
        SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        &existingDacl,
        nullptr,
        &existingSd);

    bool alreadyPrivate = false;
    if (getErr == ERROR_SUCCESS && existingSd != nullptr) {
        alreadyPrivate = isDaclAlreadyRestrictedToOwner(
            existingSd,
            existingDacl,
            const_cast<BYTE*>(targetSd.userSidBytes.data()));
        ::LocalFree(existingSd);
    }

    if (!alreadyPrivate) {
        (void)::SetSecurityInfo(
            hDir,
            SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
            nullptr,
            nullptr,
            targetSd.dacl,
            nullptr);
    }

    ::CloseHandle(hDir);
    return true;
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
        std::filesystem::path cleanDir = dir.lexically_normal();
        if (cleanDir.filename().empty() && cleanDir.has_parent_path() && cleanDir != cleanDir.root_path()) {
            cleanDir = cleanDir.parent_path();
        }
        if (cleanDir.empty()) return false;

        PrivateDirSd targetSd;
        const bool hasSd = targetSd.init();

        const DWORD existingAttrs = ::GetFileAttributesW(cleanDir.c_str());
        if (existingAttrs != INVALID_FILE_ATTRIBUTES) {
            if ((existingAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
                (existingAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                return false;
            }
            return hasSd ? hardenExistingDirectoryAcl(cleanDir, targetSd) : true;
        }

        std::error_code ec;
        if (cleanDir.has_parent_path() && !cleanDir.parent_path().empty() && cleanDir.parent_path() != cleanDir) {
            std::filesystem::create_directories(cleanDir.parent_path(), ec);
        }

        if (::CreateDirectoryW(cleanDir.c_str(), hasSd ? &targetSd.sa : nullptr) != 0) {
            return true;
        }
        if (::GetLastError() == ERROR_ALREADY_EXISTS) {
            const DWORD raceAttrs = ::GetFileAttributesW(cleanDir.c_str());
            if (raceAttrs == INVALID_FILE_ATTRIBUTES ||
                (raceAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
                (raceAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                return false;
            }
            return hasSd ? hardenExistingDirectoryAcl(cleanDir, targetSd) : true;
        }
        return false;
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
        if (outOsError != nullptr) *outOsError = static_cast<std::uint32_t>(err);
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return allowMissing ? BoundedReadStatus::Ok : BoundedReadStatus::Missing;
        }
        outExists = true;
        return BoundedReadStatus::OpenFailed;
    }

    struct HandleGuard {
        HANDLE h;
        ~HandleGuard() noexcept {
            if (h != INVALID_HANDLE_VALUE && h != nullptr) ::CloseHandle(h);
        }
    } guard{h};

    outExists = true;
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileType(h) != FILE_TYPE_DISK ||
        !::GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        return BoundedReadStatus::NotRegularFile;
    }

    LARGE_INTEGER fileSize{};
    if (::GetFileSizeEx(h, &fileSize) && fileSize.QuadPart > 0 &&
        static_cast<uint64_t>(fileSize.QuadPart) > static_cast<uint64_t>(maxBytes)) {
        return BoundedReadStatus::TooLarge;
    }

    try {
        char buf[4096];
        while (true) {
            DWORD readBytes = 0;
            if (!::ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &readBytes, nullptr)) {
                const DWORD err = ::GetLastError();
                if (outOsError != nullptr) *outOsError = static_cast<std::uint32_t>(err);
                outBytes.clear();
                return BoundedReadStatus::ReadFailed;
            }
            if (readBytes == 0u) break;
            if (static_cast<size_t>(readBytes) > maxBytes - outBytes.size()) {
                outBytes.clear();
                return BoundedReadStatus::TooLarge;
            }
            outBytes.append(buf, static_cast<size_t>(readBytes));
        }
        return BoundedReadStatus::Ok;
    } catch (...) {
        outBytes.clear();
        return BoundedReadStatus::ReadFailed;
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
