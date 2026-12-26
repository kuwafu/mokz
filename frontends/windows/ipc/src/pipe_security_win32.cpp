#include "mokz/ipc/pipe_security.hpp"

#include <aclapi.h>
#include <sddl.h>

#include <cstring>
#include <exception>
#include <limits>
#include <utility>

namespace mokz::ipc {

static_assert(kIntegrityRidUntrusted == SECURITY_MANDATORY_UNTRUSTED_RID,
              "kIntegrityRidUntrusted must match SECURITY_MANDATORY_UNTRUSTED_RID");
static_assert(kIntegrityRidLow == SECURITY_MANDATORY_LOW_RID,
              "kIntegrityRidLow must match SECURITY_MANDATORY_LOW_RID");
static_assert(kIntegrityRidMedium == SECURITY_MANDATORY_MEDIUM_RID,
              "kIntegrityRidMedium must match SECURITY_MANDATORY_MEDIUM_RID");
static_assert(kIntegrityRidHigh == SECURITY_MANDATORY_HIGH_RID,
              "kIntegrityRidHigh must match SECURITY_MANDATORY_HIGH_RID");
static_assert(kIntegrityRidSystem == SECURITY_MANDATORY_SYSTEM_RID,
              "kIntegrityRidSystem must match SECURITY_MANDATORY_SYSTEM_RID");

// 設計仕様の権限マスク 0x0012019B が Win32 定数と完全一致し、
// FILE_CREATE_PIPE_INSTANCE (0x0004) が除外されていることをコンパイル時検証する。
static_assert(((FILE_GENERIC_READ | FILE_GENERIC_WRITE) & ~FILE_CREATE_PIPE_INSTANCE) ==
                  kPipeAppContainerAccessMask,
              "kPipeAppContainerAccessMask must equal (FILE_GENERIC_READ|FILE_GENERIC_WRITE) without FILE_CREATE_PIPE_INSTANCE");
static_assert((kPipeAppContainerAccessMask & FILE_CREATE_PIPE_INSTANCE) == 0,
              "FILE_CREATE_PIPE_INSTANCE must be excluded from AppContainer pipe mask");

namespace {

class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE h) noexcept : h_(h) {}
    ~UniqueHandle() noexcept { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    void reset(HANDLE h = nullptr) noexcept {
        if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h_);
        }
        h_ = h;
    }

    HANDLE get() const noexcept { return h_; }
    HANDLE* put() noexcept {
        reset();
        return &h_;
    }
    bool valid() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_ = nullptr;
};

class ImpersonationGuard {
public:
    explicit ImpersonationGuard(bool active) noexcept : active_(active) {}
    ~ImpersonationGuard() noexcept { revert(); }

    ImpersonationGuard(const ImpersonationGuard&) = delete;
    ImpersonationGuard& operator=(const ImpersonationGuard&) = delete;

    void revert() noexcept {
        if (active_) {
            active_ = false;
            // RevertToSelf 失敗はスレッドが別セキュリティコンテキストのまま実行を続ける致命状態のため即時停止
            if (!::RevertToSelf()) {
                std::terminate();
            }
        }
    }

private:
    bool active_ = false;
};

bool queryTokenBytes(HANDLE token, TOKEN_INFORMATION_CLASS infoClass,
                     std::vector<std::uint8_t>& outBuf, std::uint32_t* outWinError) {
    DWORD needed = 0;
    if (::GetTokenInformation(token, infoClass, nullptr, 0, &needed)) {
        outBuf.clear();
        return true;
    }
    const DWORD err = ::GetLastError();
    if (err != ERROR_INSUFFICIENT_BUFFER || needed == 0) {
        if (outWinError) *outWinError = err;
        return false;
    }
    outBuf.resize(needed);
    if (!::GetTokenInformation(token, infoClass, outBuf.data(), needed, &needed)) {
        if (outWinError) *outWinError = ::GetLastError();
        outBuf.clear();
        return false;
    }
    outBuf.resize(needed);
    return true;
}

class UniqueLocalMemory {
public:
    UniqueLocalMemory() noexcept = default;
    explicit UniqueLocalMemory(HLOCAL p) noexcept : ptr_(p) {}
    ~UniqueLocalMemory() noexcept { reset(); }

    UniqueLocalMemory(const UniqueLocalMemory&) = delete;
    UniqueLocalMemory& operator=(const UniqueLocalMemory&) = delete;

    void reset(HLOCAL p = nullptr) noexcept {
        if (ptr_ != nullptr) {
            ::LocalFree(ptr_);
        }
        ptr_ = p;
    }

    HLOCAL get() const noexcept { return ptr_; }

private:
    HLOCAL ptr_ = nullptr;
};

bool queryTokenDword(HANDLE token, TOKEN_INFORMATION_CLASS infoClass,
                     DWORD& outVal, std::uint32_t* outWinError) noexcept {
    outVal = 0;
    DWORD returned = 0;
    if (!::GetTokenInformation(token, infoClass, &outVal, sizeof(outVal), &returned) ||
        returned != sizeof(outVal)) {
        if (outWinError) *outWinError = ::GetLastError();
        return false;
    }
    return true;
}

bool extractUserSid(HANDLE token, std::vector<std::uint8_t>& sidBytes,
                    std::string& sidString, std::uint32_t* outWinError) {
    sidBytes.clear();
    sidString.clear();

    std::vector<std::uint8_t> buf;
    if (!queryTokenBytes(token, TokenUser, buf, outWinError)) return false;
    if (buf.size() < sizeof(TOKEN_USER)) {
        if (outWinError) *outWinError = ERROR_INVALID_DATA;
        return false;
    }

    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    if (tu->User.Sid == nullptr || !::IsValidSid(tu->User.Sid)) {
        if (outWinError) *outWinError = ERROR_INVALID_SID;
        return false;
    }

    const DWORD sidLen = ::GetLengthSid(tu->User.Sid);
    if (sidLen == 0) {
        if (outWinError) *outWinError = ERROR_INVALID_SID;
        return false;
    }

    sidBytes.resize(sidLen);
    if (!::CopySid(sidLen, sidBytes.data(), tu->User.Sid)) {
        if (outWinError) *outWinError = ::GetLastError();
        sidBytes.clear();
        return false;
    }

    LPSTR rawStr = nullptr;
    if (!::ConvertSidToStringSidA(tu->User.Sid, &rawStr) || rawStr == nullptr) {
        if (outWinError) *outWinError = ::GetLastError();
        sidBytes.clear();
        return false;
    }
    sidString.assign(rawStr);
    ::LocalFree(rawStr);

    if (!isValidSidString(sidString)) {
        if (outWinError) *outWinError = ERROR_INVALID_SID;
        sidBytes.clear();
        sidString.clear();
        return false;
    }
    return true;
}

std::uint32_t queryTokenIntegrityRid(HANDLE token) noexcept {
    // M-2: noexcept 関数内でヒープ確保を行わない（TOKEN_MANDATORY_LABEL + 最大 SID は 128B 未満）。
    constexpr std::size_t kIntegrityBufBytes = sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE + 64u;
    alignas(TOKEN_MANDATORY_LABEL) std::uint8_t buf[kIntegrityBufBytes] = {};
    DWORD needed = 0;
    if (!::GetTokenInformation(token, TokenIntegrityLevel, buf, static_cast<DWORD>(sizeof(buf)), &needed)) {
        return 0;
    }
    if (needed < sizeof(TOKEN_MANDATORY_LABEL)) return 0;
    const auto* tml = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf);
    if (tml->Label.Sid == nullptr || !::IsValidSid(tml->Label.Sid)) return 0;
    const PUCHAR countPtr = ::GetSidSubAuthorityCount(tml->Label.Sid);
    if (countPtr == nullptr || *countPtr == 0) return 0;
    const PDWORD ridPtr = ::GetSidSubAuthority(tml->Label.Sid, static_cast<DWORD>(*countPtr - 1));
    return ridPtr != nullptr ? static_cast<std::uint32_t>(*ridPtr) : 0u;
}

bool queryTokenIsAppContainer(HANDLE token) noexcept {
    DWORD val = 0;
    if (!queryTokenDword(token, TokenIsAppContainer, val, nullptr)) {
        return false;
    }
    return val != 0;
}

} // namespace

std::wstring utf8ToWide(std::string_view utf8) {
    if (utf8.empty() || utf8.data() == nullptr) return {};
    // M-4: MultiByteToWideChar の int 長さオーバーフロー（負値化による NUL 終端誤認）を防止
    if (utf8.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    const int srcLen = static_cast<int>(utf8.size());
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), srcLen,
        nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    const int written = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), srcLen,
        wide.data(), needed);
    if (written != needed) return {};
    return wide;
}

std::string wideToUtf8(std::wstring_view wide) {
    if (wide.empty() || wide.data() == nullptr) return {};
    // M-4: WideCharToMultiByte の int 長さオーバーフロー（負値化による NUL 終端誤認）を防止
    if (wide.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    const int srcLen = static_cast<int>(wide.size());
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS,
        wide.data(), srcLen,
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string utf8(static_cast<std::size_t>(needed), '\0');
    const int written = ::WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS,
        wide.data(), srcLen,
        utf8.data(), needed, nullptr, nullptr);
    if (written != needed) return {};
    return utf8;
}

std::wstring ProcessIdentity::pipeNameW() const {
    return utf8ToWide(formatPipeName(sessionId, userSidHash));
}

std::wstring ProcessIdentity::serverMutexNameW() const {
    return utf8ToWide(formatServerMutexName(userSidHash));
}

std::wstring ProcessIdentity::serverReadyEventNameW() const {
    return utf8ToWide(formatServerReadyEventName(userSidHash));
}

bool queryCurrentProcessIdentity(ProcessIdentity& out, std::uint32_t* outWinError) {
    out = ProcessIdentity{};
    if (outWinError) *outWinError = ERROR_SUCCESS;

    UniqueHandle token;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, token.put())) {
        if (outWinError) *outWinError = ::GetLastError();
        return false;
    }

    ProcessIdentity id;
    if (!extractUserSid(token.get(), id.userSidBytes, id.userSidString, outWinError)) {
        return false;
    }

    DWORD sessionId = 0;
    if (!queryTokenDword(token.get(), TokenSessionId, sessionId, outWinError)) {
        return false;
    }
    id.sessionId      = static_cast<std::uint32_t>(sessionId);
    id.userSidHash    = hashUserSid(id.userSidString);
    id.isAppContainer = queryTokenIsAppContainer(token.get());
    id.integrityRid   = queryTokenIntegrityRid(token.get());

    if (!isValidSidHash(id.userSidHash)) {
        if (outWinError) *outWinError = ERROR_INVALID_SID;
        return false;
    }

    out = std::move(id);
    return true;
}

PipeSecurityAttributes::~PipeSecurityAttributes() noexcept {
    reset();
}

PipeSecurityAttributes::PipeSecurityAttributes(PipeSecurityAttributes&& other) noexcept
    : sd_(std::exchange(other.sd_, nullptr)), sa_(other.sa_) {
    other.sa_ = SECURITY_ATTRIBUTES{};
    if (sd_ != nullptr) sa_.lpSecurityDescriptor = sd_;
}

PipeSecurityAttributes& PipeSecurityAttributes::operator=(PipeSecurityAttributes&& other) noexcept {
    if (this != &other) {
        reset();
        sd_       = std::exchange(other.sd_, nullptr);
        sa_       = other.sa_;
        other.sa_ = SECURITY_ATTRIBUTES{};
        if (sd_ != nullptr) sa_.lpSecurityDescriptor = sd_;
    }
    return *this;
}

void PipeSecurityAttributes::reset() noexcept {
    if (sd_ != nullptr) {
        ::LocalFree(sd_);
        sd_ = nullptr;
    }
    sa_ = SECURITY_ATTRIBUTES{};
}

bool PipeSecurityAttributes::initFromSddl(std::string_view sddl, std::uint32_t* outWinError) {
    reset();
    if (outWinError) *outWinError = ERROR_SUCCESS;
    if (sddl.empty()) {
        if (outWinError) *outWinError = ERROR_INVALID_PARAMETER;
        return false;
    }

    const std::wstring sddlW = utf8ToWide(sddl);
    if (sddlW.empty()) {
        if (outWinError) *outWinError = ERROR_INVALID_PARAMETER;
        return false;
    }

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddlW.c_str(), SDDL_REVISION_1, &sd, nullptr) || sd == nullptr) {
        if (outWinError) *outWinError = ::GetLastError();
        return false;
    }

    sd_                       = sd;
    sa_.nLength               = sizeof(SECURITY_ATTRIBUTES);
    sa_.lpSecurityDescriptor  = sd_;
    sa_.bInheritHandle        = FALSE;
    return true;
}

bool PipeSecurityAttributes::initForPipe(const ProcessIdentity& serverId, std::uint32_t* outWinError) {
    return initFromSddl(buildPipeSddl(serverId.userSidString), outWinError);
}

bool PipeSecurityAttributes::initForOwnerOnly(const ProcessIdentity& serverId, std::uint32_t* outWinError) {
    return initFromSddl(buildOwnerOnlySddl(serverId.userSidString), outWinError);
}

bool PipeSecurityAttributes::initForReadyEvent(const ProcessIdentity& serverId, std::uint32_t* outWinError) {
    return initFromSddl(buildReadyEventSddl(serverId.userSidString), outWinError);
}

bool verifyConnectedPipeClient(HANDLE pipeHandle,
                               const ProcessIdentity& expectedServerId,
                               VerifiedClientInfo* outInfo,
                               std::uint32_t* outWinError) {
    if (outInfo) *outInfo = VerifiedClientInfo{};
    if (outWinError) *outWinError = ERROR_SUCCESS;

    if (pipeHandle == nullptr || pipeHandle == INVALID_HANDLE_VALUE ||
        expectedServerId.userSidBytes.empty() ||
        !::IsValidSid(const_cast<std::uint8_t*>(expectedServerId.userSidBytes.data()))) {
        if (outWinError) *outWinError = ERROR_INVALID_PARAMETER;
        return false;
    }

    if (!::ImpersonateNamedPipeClient(pipeHandle)) {
        if (outWinError) *outWinError = ::GetLastError();
        return false;
    }

    UniqueHandle clientToken;
    DWORD openErr = ERROR_SUCCESS;
    {
        // 例外・早期リターン時でも必ず RevertToSelf されることを保証する
        ImpersonationGuard guard(true);
        // OpenAsSelf = TRUE: サーバー自身のトークンコンテキストでスレッドの
        // Identification トークンを開く（High IL / AppContainer 双方で ACCESS_DENIED を回避）
        if (!::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY, TRUE, clientToken.put())) {
            openErr = ::GetLastError();
        }
        guard.revert();
    }

    if (!clientToken.valid()) {
        if (outWinError) *outWinError = openErr != ERROR_SUCCESS ? openErr : ERROR_ACCESS_DENIED;
        return false;
    }

    std::vector<std::uint8_t> clientSidBytes;
    std::string               clientSidString;
    if (!extractUserSid(clientToken.get(), clientSidBytes, clientSidString, outWinError)) {
        return false;
    }

    if (!::EqualSid(clientSidBytes.data(),
                    const_cast<std::uint8_t*>(expectedServerId.userSidBytes.data()))) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    DWORD clientSessionId = 0;
    if (!queryTokenDword(clientToken.get(), TokenSessionId, clientSessionId, outWinError)) {
        return false;
    }
    if (static_cast<std::uint32_t>(clientSessionId) != expectedServerId.sessionId) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    if (outInfo) {
        ULONG pid = 0;
        if (::GetNamedPipeClientProcessId(pipeHandle, &pid)) {
            outInfo->clientPid = static_cast<std::uint32_t>(pid);
        }
        outInfo->sessionId      = static_cast<std::uint32_t>(clientSessionId);
        outInfo->userSidString  = std::move(clientSidString);
        outInfo->isAppContainer = queryTokenIsAppContainer(clientToken.get());
        outInfo->integrityRid   = queryTokenIntegrityRid(clientToken.get());
    }

    return true;
}

bool verifyKernelObjectOwnerAndIntegrity(HANDLE objectHandle,
                                         const ProcessIdentity& expectedIdentity,
                                         std::uint32_t minIntegrityRid,
                                         std::uint32_t* outIntegrityRid,
                                         std::uint32_t* outWinError) {
    if (outIntegrityRid) *outIntegrityRid = 0;
    if (outWinError) *outWinError = ERROR_SUCCESS;

    if (objectHandle == nullptr || objectHandle == INVALID_HANDLE_VALUE ||
        expectedIdentity.userSidBytes.empty() ||
        !::IsValidSid(const_cast<std::uint8_t*>(expectedIdentity.userSidBytes.data()))) {
        if (outWinError) *outWinError = ERROR_INVALID_PARAMETER;
        return false;
    }

    PSID                 ownerSid = nullptr;
    PACL                 sacl     = nullptr;
    PSECURITY_DESCRIPTOR rawSd    = nullptr;
    const DWORD secErr = ::GetSecurityInfo(
        objectHandle,
        SE_KERNEL_OBJECT,
        OWNER_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
        &ownerSid,
        nullptr,
        nullptr,
        &sacl,
        &rawSd);
    UniqueLocalMemory sdGuard(rawSd);

    if (secErr != ERROR_SUCCESS) {
        if (outWinError) *outWinError = secErr;
        return false;
    }

    // 1. 所有者 SID が同一ユーザーと完全一致すること
    if (ownerSid == nullptr || !::IsValidSid(ownerSid) ||
        !::EqualSid(ownerSid, const_cast<std::uint8_t*>(expectedIdentity.userSidBytes.data()))) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    // 2. 明示的 Mandatory Label ACE が存在し、要求 IL（既定 Medium IL）以上であること
    //    （SACL 欠如または Low IL ラベルの偽オブジェクトは確実に拒否する）
    if (sacl == nullptr) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    ACL_SIZE_INFORMATION aclInfo{};
    if (!::GetAclInformation(sacl, &aclInfo, sizeof(aclInfo), AclSizeInformation)) {
        if (outWinError) *outWinError = ::GetLastError();
        return false;
    }

    bool          foundLabel = false;
    std::uint32_t labelRid   = 0;
    for (DWORD i = 0; i < aclInfo.AceCount; ++i) {
        LPVOID acePtr = nullptr;
        if (!::GetAce(sacl, i, &acePtr) || acePtr == nullptr) {
            continue;
        }
        const auto* hdr = reinterpret_cast<const ACE_HEADER*>(acePtr);
        if (hdr->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) {
            continue;
        }
        const DWORD sidOffset = static_cast<DWORD>(FIELD_OFFSET(SYSTEM_MANDATORY_LABEL_ACE, SidStart));
        if (hdr->AceSize < sidOffset + ::GetSidLengthRequired(1)) {
            continue;
        }
        const auto* mlAce = reinterpret_cast<const SYSTEM_MANDATORY_LABEL_ACE*>(acePtr);
        PSID labelSid = const_cast<PSID>(reinterpret_cast<const void*>(&mlAce->SidStart));
        if (!::IsValidSid(labelSid)) {
            continue;
        }
        const DWORD sidLen = ::GetLengthSid(labelSid);
        if (sidLen == 0 || sidOffset + sidLen > hdr->AceSize) {
            continue;
        }
        const PUCHAR countPtr = ::GetSidSubAuthorityCount(labelSid);
        if (countPtr == nullptr || *countPtr == 0) {
            continue;
        }
        const PDWORD ridPtr = ::GetSidSubAuthority(labelSid, static_cast<DWORD>(*countPtr - 1));
        if (ridPtr == nullptr) {
            continue;
        }
        labelRid   = static_cast<std::uint32_t>(*ridPtr);
        foundLabel = true;
        break;
    }

    if (!foundLabel) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    if (outIntegrityRid) *outIntegrityRid = labelRid;
    if (labelRid < minIntegrityRid) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    return true;
}

bool verifyConnectedPipeServer(HANDLE pipeHandle,
                               const ProcessIdentity& clientIdentity,
                               VerifiedServerInfo* outInfo,
                               std::uint32_t* outWinError) {
    if (outInfo) *outInfo = VerifiedServerInfo{};
    if (outWinError) *outWinError = ERROR_SUCCESS;

    if (pipeHandle == nullptr || pipeHandle == INVALID_HANDLE_VALUE ||
        clientIdentity.userSidBytes.empty() ||
        !::IsValidSid(const_cast<std::uint8_t*>(clientIdentity.userSidBytes.data()))) {
        if (outWinError) *outWinError = ERROR_INVALID_PARAMETER;
        return false;
    }

    // ステップ 1（全クライアント必須: AppContainer / LPAC / Low IL / Medium+ IL 共通）:
    // パイプカーネルオブジェクト自体の Owner SID（同一ユーザー）と Mandatory Label（Medium IL 以上）を検証。
    // kPipeAppContainerAccessMask (0x0012019B) は READ_CONTROL を含むため AppContainer 内からも成功する。
    // Low IL / AppContainer は SeRelabelPrivilege を持たず Medium IL ラベルを偽装できないため、
    // Low IL による偽パイプを確実に排除しつつ AppContainer からの正規接続を維持できる。
    std::uint32_t objectIl = 0;
    std::uint32_t secErr   = ERROR_SUCCESS;
    if (!verifyKernelObjectOwnerAndIntegrity(
            pipeHandle, clientIdentity, SECURITY_MANDATORY_MEDIUM_RID, &objectIl, &secErr)) {
        if (outWinError) *outWinError = secErr != ERROR_SUCCESS ? secErr : ERROR_ACCESS_DENIED;
        return false;
    }

    VerifiedServerInfo info;
    info.objectIntegrity = objectIl;

    const bool clientIsLowOrAc = clientIdentity.isAppContainer ||
                                 clientIdentity.integrityRid < SECURITY_MANDATORY_MEDIUM_RID;

    // ステップ 2: サーバー PID の取得
    ULONG serverPid = 0;
    if (!::GetNamedPipeServerProcessId(pipeHandle, &serverPid)) {
        const DWORD pidErr = ::GetLastError();
        if (clientIsLowOrAc && pidErr == ERROR_ACCESS_DENIED) {
            if (outInfo) *outInfo = info;
            return true;
        }
        if (outWinError) *outWinError = pidErr != ERROR_SUCCESS ? pidErr : ERROR_ACCESS_DENIED;
        return false;
    }
    if (serverPid == 0) {
        if (outWinError) *outWinError = ERROR_INVALID_DATA;
        return false;
    }
    info.serverPid = static_cast<std::uint32_t>(serverPid);

    // ステップ 3（多層防御）: サーバープロセスのトークンを検証する。
    // AppContainer / Low IL から Medium+ IL サーバープロセスへの OpenProcess / OpenProcessToken は
    // ERROR_ACCESS_DENIED になり得るため、その場合のみステップ 1 のカーネル検証結果で許可する。
    UniqueHandle serverProc(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, serverPid));
    if (!serverProc.valid()) {
        const DWORD openErr = ::GetLastError();
        if (openErr == ERROR_ACCESS_DENIED && clientIsLowOrAc) {
            if (outInfo) *outInfo = info;
            return true;
        }
        if (outWinError) *outWinError = openErr != ERROR_SUCCESS ? openErr : ERROR_ACCESS_DENIED;
        return false;
    }

    UniqueHandle serverToken;
    if (!::OpenProcessToken(serverProc.get(), TOKEN_QUERY, serverToken.put())) {
        const DWORD tokErr = ::GetLastError();
        // ステップ 1 で同一ユーザー SID + Medium IL 以上は既に検証済み。
        // AppContainer / Low IL -> Medium+ IL、および Medium IL -> High IL 昇格サーバーでは
        // Windows 仕様により OpenProcessToken が ERROR_ACCESS_DENIED を返し得るため、
        // クライアント IL が High 未満（AppContainer / Low / Medium）の場合のみ許可する。
        const bool clientBelowHigh =
            clientIsLowOrAc || clientIdentity.integrityRid < SECURITY_MANDATORY_HIGH_RID;
        if (tokErr == ERROR_ACCESS_DENIED && clientBelowHigh) {
            if (outInfo) *outInfo = info;
            return true;
        }
        if (outWinError) *outWinError = tokErr != ERROR_SUCCESS ? tokErr : ERROR_ACCESS_DENIED;
        return false;
    }

    std::vector<std::uint8_t> serverSidBytes;
    std::string               serverSidString;
    if (!extractUserSid(serverToken.get(), serverSidBytes, serverSidString, outWinError)) {
        return false;
    }
    if (!::EqualSid(serverSidBytes.data(),
                    const_cast<std::uint8_t*>(clientIdentity.userSidBytes.data()))) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    DWORD serverSessionId = 0;
    if (!queryTokenDword(serverToken.get(), TokenSessionId, serverSessionId, outWinError)) {
        return false;
    }
    if (static_cast<std::uint32_t>(serverSessionId) != clientIdentity.sessionId) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    const bool          serverIsAc = queryTokenIsAppContainer(serverToken.get());
    const std::uint32_t serverIl   = queryTokenIntegrityRid(serverToken.get());
    if (serverIsAc || serverIl < SECURITY_MANDATORY_MEDIUM_RID) {
        if (outWinError) *outWinError = ERROR_ACCESS_DENIED;
        return false;
    }

    info.processVerified  = true;
    info.processIntegrity = serverIl;
    if (outInfo) *outInfo = info;
    return true;
}

} // namespace mokz::ipc
