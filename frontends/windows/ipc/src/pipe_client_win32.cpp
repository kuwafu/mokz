#include "mokz/ipc/pipe_client.hpp"
#include "pipe_io_win32.hpp"

#include <algorithm>
#include <cwctype>

namespace mokz::ipc {

namespace {

constexpr wchar_t kServerRegistrySubkey[]    = L"SOFTWARE\\Mokz";
constexpr wchar_t kServerRegistryValueName[] = L"ServerPath";
constexpr wchar_t kExpectedServerExeName[]   = L"mokz_server.exe";

bool endsWithCaseInsensitive(std::wstring_view s, std::wstring_view suffix) noexcept {
    if (s.size() < suffix.size()) return false;
    const std::size_t off = s.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        if (std::towlower(s[off + i]) != std::towlower(suffix[i])) return false;
    }
    return true;
}

bool isValidTrustedServerPath(std::wstring_view path) noexcept {
    // 絶対ドライブパス（例: C:\Program Files\Mokz\mokz_server.exe）のみ許可
    if (path.size() < 18) return false; // 最短 "C:\mokz_server.exe" (18 文字)
    const wchar_t drive = path[0];
    const bool isDriveLetter = (drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z');
    if (!isDriveLetter || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) {
        return false;
    }
    // パストラバーサル・制御文字・引用符を拒否
    if (path.find(L"..") != std::wstring_view::npos) return false;
    for (wchar_t ch : path) {
        if (ch < 0x20 || ch == L'"') return false;
    }
    // ファイル名が mokz_server.exe で終わること（直前が区切り文字）
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) return false;
    const std::wstring_view fileName = path.substr(slash + 1);
    if (fileName.size() != std::wstring_view(kExpectedServerExeName).size() ||
        !endsWithCaseInsensitive(fileName, kExpectedServerExeName)) {
        return false;
    }

    const std::wstring nullTerm(path);
    const DWORD attrs = ::GetFileAttributesW(nullTerm.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring readRegistryServerPath() {
    HKEY hKey = nullptr;
    // KEY_WOW64_64KEY: x86 WOW64 プロセスからも 64bit HKLM\SOFTWARE\Mokz を直接参照する
    const LONG openRes = ::RegOpenKeyExW(
        HKEY_LOCAL_MACHINE,
        kServerRegistrySubkey,
        0,
        KEY_READ | KEY_WOW64_64KEY,
        &hKey);
    if (openRes != ERROR_SUCCESS || hKey == nullptr) {
        return {};
    }

    DWORD type  = 0;
    DWORD bytes = 0;
    LONG qRes = ::RegQueryValueExW(hKey, kServerRegistryValueName, nullptr, &type, nullptr, &bytes);
    if (qRes != ERROR_SUCCESS || type != REG_SZ || bytes < sizeof(wchar_t) || bytes > 65536) {
        ::RegCloseKey(hKey);
        return {};
    }

    std::wstring buf(bytes / sizeof(wchar_t) + 1, L'\0');
    qRes = ::RegQueryValueExW(
        hKey, kServerRegistryValueName, nullptr, &type,
        reinterpret_cast<LPBYTE>(buf.data()), &bytes);
    ::RegCloseKey(hKey);
    if (qRes != ERROR_SUCCESS || type != REG_SZ) {
        return {};
    }

    const std::size_t nulPos = buf.find(L'\0');
    if (nulPos != std::wstring::npos) {
        buf.resize(nulPos);
    }
    return buf;
}

std::uint32_t computeExpBackoffMs(std::uint32_t baseMs, std::uint32_t maxMs, std::uint32_t exponent) noexcept {
    if (baseMs == 0) return 0;
    const std::uint32_t shift = (std::min)(exponent, 16u);
    const std::uint64_t val   = static_cast<std::uint64_t>(baseMs) << shift;
    return static_cast<std::uint32_t>((std::min<std::uint64_t>)(val, maxMs));
}

RpcError mapIoStatus(detail::PipeIoStatus st) noexcept {
    switch (st) {
    case detail::PipeIoStatus::Ok:            return RpcError::Ok;
    case detail::PipeIoStatus::Disconnected:  return RpcError::Disconnected;
    case detail::PipeIoStatus::Timeout:       return RpcError::Timeout;
    case detail::PipeIoStatus::Cancelled:     return RpcError::Disconnected;
    case detail::PipeIoStatus::ProtocolError: return RpcError::ProtocolError;
    case detail::PipeIoStatus::Error:         return RpcError::TransportError;
    }
    return RpcError::TransportError;
}

bool isStopSignaled(HANDLE stopEvent) noexcept {
    return stopEvent != nullptr && ::WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0;
}

DWORD waitForSingleOrStop(HANDLE hWait, DWORD timeoutMs, HANDLE stopEvent) noexcept {
    if (stopEvent == nullptr) {
        return ::WaitForSingleObject(hWait, timeoutMs);
    }
    HANDLE handles[2] = {hWait, stopEvent};
    return ::WaitForMultipleObjects(2, handles, FALSE, timeoutMs);
}

// キャンセル時は true を返す
bool sleepCancelable(DWORD ms, HANDLE stopEvent) noexcept {
    if (stopEvent == nullptr) {
        ::Sleep(ms);
        return false;
    }
    return ::WaitForSingleObject(stopEvent, ms) == WAIT_OBJECT_0;
}

} // namespace

std::string_view rpcErrorName(RpcError err) noexcept {
    switch (err) {
    case RpcError::Ok:             return "OK";
    case RpcError::IdentityError:  return "IDENTITY_ERROR";
    case RpcError::NotConnected:   return "NOT_CONNECTED";
    case RpcError::PipeNotFound:   return "PIPE_NOT_FOUND";
    case RpcError::AccessDenied:   return "ACCESS_DENIED";
    case RpcError::Timeout:        return "TIMEOUT";
    case RpcError::Disconnected:   return "DISCONNECTED";
    case RpcError::ProtocolError:  return "PROTOCOL_ERROR";
    case RpcError::CircuitOpen:    return "CIRCUIT_OPEN";
    case RpcError::EncodeError:    return "ENCODE_ERROR";
    case RpcError::TransportError: return "TRANSPORT_ERROR";
    case RpcError::Busy:           return "BUSY";
    case RpcError::Cancelled:      return "CANCELLED";
    }
    return "UNKNOWN";
}

PipeClient::PipeClient(PipeClientConfig config)
    : config_(std::move(config)) {
    ioEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

PipeClient::~PipeClient() noexcept {
    disconnect();
    if (ioEvent_ != nullptr) {
        ::CloseHandle(ioEvent_);
        ioEvent_ = nullptr;
    }
}

ClientState PipeClient::state() const noexcept {
    return state_.load(std::memory_order_acquire);
}

bool PipeClient::ensureIdentity(std::uint32_t* outWinError) {
    std::lock_guard lock(mutex_);
    return ensureIdentityLocked(outWinError);
}

bool PipeClient::ensureIdentityLocked(std::uint32_t* outWinError) {
    if (identityReady_) {
        if (outWinError) *outWinError = ERROR_SUCCESS;
        return true;
    }
    if (!queryCurrentProcessIdentity(identity_, outWinError)) {
        return false;
    }
    identityReady_ = true;
    return true;
}

void PipeClient::closePipeLocked() noexcept {
    if (pipe_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
    if (state_.load(std::memory_order_acquire) == ClientState::Connected) {
        state_.store(ClientState::Disconnected, std::memory_order_release);
    }
}

void PipeClient::disconnect() noexcept {
    std::lock_guard lock(mutex_);
    closePipeLocked();
}

void PipeClient::resetCircuitBreaker() noexcept {
    std::lock_guard lock(mutex_);
    consecutiveFailures_ = 0;
    circuitRetryAt_      = SteadyClock::time_point{};
    autoStartAttempts_   = 0;
    nextAutoStartAt_     = SteadyClock::time_point{};
    if (state_.load(std::memory_order_acquire) == ClientState::CircuitOpen) {
        state_.store(ClientState::Disconnected, std::memory_order_release);
    }
}

void PipeClient::recordSuccessLocked() noexcept {
    consecutiveFailures_ = 0;
    circuitRetryAt_      = SteadyClock::time_point{};
    autoStartAttempts_   = 0;
    nextAutoStartAt_     = SteadyClock::time_point{};
    state_.store(ClientState::Connected, std::memory_order_release);
}

void PipeClient::recordFailureLocked() noexcept {
    closePipeLocked();
    ++consecutiveFailures_;
    if (config_.cbFailureThreshold > 0 && consecutiveFailures_ >= config_.cbFailureThreshold) {
        const std::uint32_t exp       = consecutiveFailures_ - config_.cbFailureThreshold;
        const std::uint32_t backoffMs = computeExpBackoffMs(config_.cbBaseBackoffMs, config_.cbMaxBackoffMs, exp);
        circuitRetryAt_               = SteadyClock::now() + std::chrono::milliseconds(backoffMs);
        state_.store(ClientState::CircuitOpen, std::memory_order_release);
    } else {
        state_.store(ClientState::Disconnected, std::memory_order_release);
    }
}

bool PipeClient::canAutoStartLocked() const noexcept {
    if (!config_.enableAutoStart || !identityReady_) return false;
    // AppContainer 内では絶対に CreateProcessW を行わない（再接続のみ）
    if (identity_.isAppContainer) return false;
    if (config_.allowElevatedAutoStart) {
        return identity_.isMediumOrHigherNonAppContainer();
    }
    // 既定: Medium IL 限定
    return identity_.isStrictMediumIL();
}

std::wstring PipeClient::resolveTrustedServerExePathLocked() const {
    if (!config_.serverExePathOverride.empty()) {
        return isValidTrustedServerPath(config_.serverExePathOverride)
                   ? config_.serverExePathOverride
                   : std::wstring{};
    }
    std::wstring regPath = readRegistryServerPath();
    if (!regPath.empty() && isValidTrustedServerPath(regPath)) {
        return regPath;
    }
    return {};
}

PipeClient::AutoStartResult PipeClient::waitForServerReadyEventLocked(
    bool requireExisting, SteadyClock::time_point waitEnd, HANDLE stopEvent) const {
    if (config_.autoStartReadyWaitMs == 0) {
        return AutoStartResult::NotAttempted;
    }
    const std::wstring readyName = identity_.serverReadyEventNameW();
    if (readyName.empty()) {
        return AutoStartResult::NotAttempted;
    }

    for (;;) {
        if (isStopSignaled(stopEvent)) {
            return AutoStartResult::Cancelled;
        }
        HANDLE hReady = ::OpenEventW(READ_CONTROL | SYNCHRONIZE, FALSE, readyName.c_str());
        if (hReady != nullptr) {
            std::uint32_t evIl  = 0;
            std::uint32_t evErr = ERROR_SUCCESS;
            if (!verifyKernelObjectOwnerAndIntegrity(
                    hReady, identity_, SECURITY_MANDATORY_MEDIUM_RID, &evIl, &evErr)) {
                ::CloseHandle(hReady);
                // 2-1: Low IL による readyEvent スクワッティング時はこのイベントを待機・信用せず、
                // 起動／パイプ接続へフォールバックし、実接続先認証は verifyConnectedPipeServer() に委ねる。
                return AutoStartResult::EventUntrusted;
            }
            const DWORD rem = detail::remainingTimeoutMs(waitEnd);
            const DWORD res = waitForSingleOrStop(hReady, rem, stopEvent);
            ::CloseHandle(hReady);
            if (isStopSignaled(stopEvent) || (stopEvent != nullptr && res == WAIT_OBJECT_0 + 1)) {
                return AutoStartResult::Cancelled;
            }
            return (res == WAIT_OBJECT_0) ? AutoStartResult::Ready : AutoStartResult::TimedOut;
        }
        const DWORD openErr = ::GetLastError();
        if (openErr == ERROR_ACCESS_DENIED) {
            // 排他 DACL による readyEvent スクワッティング時も待機・中断せずパイプ接続側へフォールバックする
            return AutoStartResult::EventUntrusted;
        }
        if (requireExisting) {
            return AutoStartResult::NotAttempted;
        }
        const DWORD rem = detail::remainingTimeoutMs(waitEnd);
        if (rem == 0) {
            return AutoStartResult::TimedOut;
        }
        if (sleepCancelable((std::min<DWORD>)(rem, 10), stopEvent)) {
            return AutoStartResult::Cancelled;
        }
    }
}

PipeClient::AutoStartResult PipeClient::tryAutoStartServerLocked(const std::wstring& pipeName,
                                                                 std::uint32_t* outWinError,
                                                                 RpcError* outPollError,
                                                                 HANDLE stopEvent) {
    if (outPollError) *outPollError = RpcError::PipeNotFound;
    if (isStopSignaled(stopEvent)) {
        return AutoStartResult::Cancelled;
    }
    if (!identityReady_ || identity_.isAppContainer) {
        return AutoStartResult::NotAttempted;
    }

    const auto waitEnd = SteadyClock::now() + std::chrono::milliseconds(config_.autoStartReadyWaitMs);

    // 既に Task Scheduler / Run や別プロセス／先行ウォームアップがサーバーを起動中で
    // 検証済みの Ready Event が存在する場合は、重複起動せず完了待機のみ行う（High IL でも安全）。
    // イベントが未信頼（EventUntrusted）の場合は待機・中断せず起動／パイプ接続へフォールバックする。
    if (config_.autoStartReadyWaitMs > 0 && identity_.isMediumOrHigherNonAppContainer()) {
        const AutoStartResult existing = waitForServerReadyEventLocked(true, waitEnd, stopEvent);
        if (existing == AutoStartResult::Ready ||
            existing == AutoStartResult::TimedOut ||
            existing == AutoStartResult::Cancelled) {
            return existing;
        }
    }

    if (isStopSignaled(stopEvent)) {
        return AutoStartResult::Cancelled;
    }
    if (!canAutoStartLocked()) return AutoStartResult::NotAttempted;

    const auto now = SteadyClock::now();
    if (now < nextAutoStartAt_) return AutoStartResult::NotAttempted;

    const std::wstring exePath = resolveTrustedServerExePathLocked();
    if (exePath.empty()) return AutoStartResult::NotAttempted;

    const std::uint32_t backoffMs = computeExpBackoffMs(
        config_.autoStartBaseBackoffMs, config_.autoStartMaxBackoffMs, autoStartAttempts_);
    ++autoStartAttempts_;
    nextAutoStartAt_ = now + std::chrono::milliseconds(backoffMs);

    const std::size_t slash   = exePath.find_last_of(L"\\/");
    const std::wstring exeDir = (slash != std::wstring::npos) ? exePath.substr(0, slash) : std::wstring{};

    std::wstring cmdLine = L"\"" + exePath + L"\"";
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    const BOOL launched = ::CreateProcessW(
        exePath.c_str(),
        cmdBuf.data(),
        nullptr,
        nullptr,
        FALSE,
        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW,
        nullptr,
        exeDir.empty() ? nullptr : exeDir.c_str(),
        &si,
        &pi);
    if (!launched) {
        return AutoStartResult::NotAttempted;
    }
    if (pi.hThread != nullptr) ::CloseHandle(pi.hThread);
    if (pi.hProcess != nullptr) ::CloseHandle(pi.hProcess);

    // 起動完了イベントを上限 autoStartReadyWaitMs の範囲内だけ待機する
    if (config_.autoStartReadyWaitMs == 0) {
        return AutoStartResult::Ready;
    }
    if (isStopSignaled(stopEvent)) {
        return AutoStartResult::Cancelled;
    }
    const auto postLaunchEnd = SteadyClock::now() + std::chrono::milliseconds(config_.autoStartReadyWaitMs);
    const AutoStartResult waitRes = waitForServerReadyEventLocked(false, postLaunchEnd, stopEvent);
    if (waitRes != AutoStartResult::EventUntrusted) {
        return waitRes;
    }

    // 2-1: readyEvent がスクワッティング等で検証失敗した場合はイベントを信用せず、
    // 実パイプの出現を上限 postLaunchEnd までポーリングして verifyConnectedPipeServer() で認証する。
    for (;;) {
        if (isStopSignaled(stopEvent)) {
            return AutoStartResult::Cancelled;
        }
        const RpcError pollErr = openPipeOnceLocked(pipeName, postLaunchEnd, outWinError, stopEvent);
        if (pollErr == RpcError::Ok) {
            return AutoStartResult::Ready;
        }
        if (pollErr == RpcError::Cancelled) {
            return AutoStartResult::Cancelled;
        }
        if (pollErr != RpcError::PipeNotFound) {
            if (outPollError) *outPollError = pollErr;
            return (pollErr == RpcError::Timeout) ? AutoStartResult::TimedOut : AutoStartResult::Ready;
        }
        const DWORD rem = detail::remainingTimeoutMs(postLaunchEnd);
        if (rem == 0) {
            return AutoStartResult::TimedOut;
        }
        if (sleepCancelable((std::min<DWORD>)(rem, 25), stopEvent)) {
            return AutoStartResult::Cancelled;
        }
    }
}

RpcError PipeClient::openPipeOnceLocked(const std::wstring& pipeName,
                                        SteadyClock::time_point deadline,
                                        std::uint32_t* outWinError,
                                        HANDLE stopEvent) {
    if (outWinError) *outWinError = ERROR_SUCCESS;

    for (;;) {
        if (isStopSignaled(stopEvent)) {
            if (outWinError) *outWinError = ERROR_OPERATION_ABORTED;
            return RpcError::Cancelled;
        }
        // 重要: AppContainer DACL (0x0012019B) は FILE_CREATE_PIPE_INSTANCE (0x0004) を除外しているため、
        // GENERIC_WRITE を含む指定は AppContainer 側で ACCESS_DENIED になる。
        // 必ず kPipeAppContainerAccessMask (0x0012019B) + SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION を使う。
        HANDLE h = ::CreateFileW(
            pipeName.c_str(),
            kPipeAppContainerAccessMask,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            // I-1: 接続直後・一切の送受信を行う前にサーバー側パイプオブジェクトおよびプロセスを検証する。
            // AppContainer / LPAC からの正規 Medium IL サーバー接続を維持しつつ、Low IL 偽パイプを即切断する。
            VerifiedServerInfo serverInfo;
            std::uint32_t      verifyErr = ERROR_SUCCESS;
            if (!verifyConnectedPipeServer(h, identity_, &serverInfo, &verifyErr)) {
                ::CloseHandle(h);
                if (outWinError) *outWinError = verifyErr != ERROR_SUCCESS ? verifyErr : ERROR_ACCESS_DENIED;
                return RpcError::AccessDenied;
            }
            if (isStopSignaled(stopEvent)) {
                ::CloseHandle(h);
                if (outWinError) *outWinError = ERROR_OPERATION_ABORTED;
                return RpcError::Cancelled;
            }
            pipe_ = h;
            return RpcError::Ok;
        }

        const DWORD err = ::GetLastError();
        if (outWinError) *outWinError = err;

        if (err == ERROR_FILE_NOT_FOUND) {
            return RpcError::PipeNotFound;
        }
        if (err == ERROR_ACCESS_DENIED) {
            return RpcError::AccessDenied;
        }
        if (err == ERROR_PIPE_BUSY) {
            const DWORD rem = detail::remainingTimeoutMs(deadline);
            if (rem == 0) {
                if (outWinError) *outWinError = ERROR_TIMEOUT;
                return RpcError::Timeout;
            }
            if (stopEvent != nullptr) {
                // WaitNamedPipeW は外部 stopEvent で中断できないため短周期スリープで再試行する
                if (sleepCancelable((std::min<DWORD>)(rem, 25), stopEvent)) {
                    if (outWinError) *outWinError = ERROR_OPERATION_ABORTED;
                    return RpcError::Cancelled;
                }
                continue;
            }
            if (!::WaitNamedPipeW(pipeName.c_str(), rem)) {
                const DWORD waitErr = ::GetLastError();
                if (waitErr == ERROR_SEM_TIMEOUT) {
                    if (outWinError) *outWinError = ERROR_TIMEOUT;
                    return RpcError::Timeout;
                }
                if (waitErr == ERROR_FILE_NOT_FOUND) {
                    if (outWinError) *outWinError = waitErr;
                    return RpcError::PipeNotFound;
                }
                if (detail::remainingTimeoutMs(deadline) == 0) {
                    if (outWinError) *outWinError = ERROR_TIMEOUT;
                    return RpcError::Timeout;
                }
            }
            continue;
        }
        return RpcError::TransportError;
    }
}

RpcError PipeClient::connect(std::uint32_t* outWinError) {
    std::lock_guard lock(mutex_);
    return connectLocked(outWinError, nullptr);
}

RpcError PipeClient::tryConnect(std::uint32_t* outWinError) {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        if (outWinError) *outWinError = ERROR_BUSY;
        return RpcError::Busy;
    }
    return connectLocked(outWinError, nullptr);
}

RpcError PipeClient::connectLocked(std::uint32_t* outWinError, HANDLE stopEvent) {
    if (outWinError) *outWinError = ERROR_SUCCESS;

    if (isStopSignaled(stopEvent)) {
        if (outWinError) *outWinError = ERROR_OPERATION_ABORTED;
        return RpcError::Cancelled;
    }
    if (pipe_ != INVALID_HANDLE_VALUE && state_.load(std::memory_order_acquire) == ClientState::Connected) {
        return RpcError::Ok;
    }
    if (ioEvent_ == nullptr) {
        if (outWinError) *outWinError = ERROR_OUTOFMEMORY;
        return RpcError::TransportError;
    }

    if (state_.load(std::memory_order_acquire) == ClientState::CircuitOpen &&
        SteadyClock::now() < circuitRetryAt_) {
        return RpcError::CircuitOpen;
    }

    if (!ensureIdentityLocked(outWinError)) {
        recordFailureLocked();
        return RpcError::IdentityError;
    }

    const std::wstring pipeName = !config_.pipeNameOverride.empty()
                                      ? config_.pipeNameOverride
                                      : identity_.pipeNameW();
    if (pipeName.empty()) {
        recordFailureLocked();
        return RpcError::IdentityError;
    }

    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(config_.connectTimeoutMs);
    RpcError err = openPipeOnceLocked(pipeName, deadline, outWinError, stopEvent);

    if (err == RpcError::PipeNotFound) {
        RpcError pollErr = RpcError::PipeNotFound;
        const AutoStartResult startRes = tryAutoStartServerLocked(pipeName, outWinError, &pollErr, stopEvent);
        if (startRes == AutoStartResult::Cancelled) {
            closePipeLocked();
            if (outWinError) *outWinError = ERROR_OPERATION_ABORTED;
            return RpcError::Cancelled;
        }
        if (pipe_ != INVALID_HANDLE_VALUE) {
            err = RpcError::Ok;
        } else if (pollErr != RpcError::PipeNotFound) {
            // 偽パイプ検知 (AccessDenied) や TransportError / Timeout 等は再試行で上書きせず即返却する
            err = pollErr;
        } else if (startRes == AutoStartResult::Ready || startRes == AutoStartResult::TimedOut) {
            const auto retryDeadline = SteadyClock::now() + std::chrono::milliseconds(config_.connectTimeoutMs);
            err = openPipeOnceLocked(pipeName, retryDeadline, outWinError, stopEvent);
            if (err == RpcError::PipeNotFound && startRes == AutoStartResult::TimedOut) {
                err = RpcError::Timeout;
                if (outWinError) *outWinError = ERROR_TIMEOUT;
            }
        }
    }

    if (err == RpcError::Cancelled) {
        // Deactivate キャンセル時はサーキットブレーカーを汚染せず切断のみ行う
        closePipeLocked();
        return RpcError::Cancelled;
    }
    if (err == RpcError::Ok) {
        recordSuccessLocked();
        return RpcError::Ok;
    }

    recordFailureLocked();
    return err;
}

template <class Req, class Resp>
RpcResult<Resp> PipeClient::callRpcLocked(MsgType reqType, const Req& req, HANDLE stopEvent) {
    RpcResult<Resp> result;

    std::uint32_t winErr = 0;
    const RpcError connErr = connectLocked(&winErr, stopEvent);
    if (connErr != RpcError::Ok) {
        result.error    = connErr;
        result.winError = winErr;
        return result;
    }
    if (isStopSignaled(stopEvent)) {
        closePipeLocked();
        result.error    = RpcError::Cancelled;
        result.winError = ERROR_OPERATION_ABORTED;
        return result;
    }

    const std::uint64_t reqId = nextRequestId_++;
    const std::vector<std::uint8_t> frame = buildMessageFrame(reqType, kFlagNone, reqId, req);
    if (frame.empty()) {
        result.error = RpcError::EncodeError;
        return result;
    }

    const auto rpcDeadline = SteadyClock::now() + std::chrono::milliseconds(config_.rpcTimeoutMs);
    const DWORD writeMs    = detail::remainingTimeoutMs(rpcDeadline);
    DWORD ioWinErr         = 0;

    const detail::PipeIoStatus wSt = detail::overlappedWriteAll(
        pipe_, ioEvent_, stopEvent, frame.data(), frame.size(), writeMs, &ioWinErr);
    if (wSt != detail::PipeIoStatus::Ok) {
        if (wSt == detail::PipeIoStatus::Cancelled && stopEvent != nullptr) {
            closePipeLocked();
            result.error    = RpcError::Cancelled;
            result.winError = ERROR_OPERATION_ABORTED;
            return result;
        }
        recordFailureLocked();
        result.error    = mapIoStatus(wSt);
        result.winError = ioWinErr;
        return result;
    }

    const DWORD readMs = detail::remainingTimeoutMs(rpcDeadline);
    if (readMs == 0) {
        recordFailureLocked();
        result.error    = RpcError::Timeout;
        result.winError = ERROR_TIMEOUT;
        return result;
    }

    FrameHeader               respHdr;
    std::vector<std::uint8_t> respPayload;
    HeaderError               hdrErr = HeaderError::None;

    const detail::PipeIoStatus rSt = detail::readFrame(
        pipe_, ioEvent_, stopEvent, readMs, readMs, respHdr, respPayload, &hdrErr, &ioWinErr);
    if (rSt != detail::PipeIoStatus::Ok) {
        if (rSt == detail::PipeIoStatus::Cancelled && stopEvent != nullptr) {
            closePipeLocked();
            result.error    = RpcError::Cancelled;
            result.winError = ERROR_OPERATION_ABORTED;
            return result;
        }
        recordFailureLocked();
        result.error    = mapIoStatus(rSt);
        result.winError = ioWinErr;
        return result;
    }

    if (!respHdr.isResponse() ||
        respHdr.requestId != reqId ||
        respHdr.type() != expectedResponseType(reqType)) {
        recordFailureLocked();
        result.error = RpcError::ProtocolError;
        return result;
    }

    Resp decoded;
    if (!decodePayload(respPayload, decoded)) {
        recordFailureLocked();
        result.error = RpcError::ProtocolError;
        return result;
    }

    recordSuccessLocked();
    result.error = RpcError::Ok;
    result.value = std::move(decoded);
    return result;
}

RpcResult<PongResponse> PipeClient::ping(std::uint64_t token, HANDLE stopEvent) {
    std::lock_guard lock(mutex_);
    return callRpcLocked<PingRequest, PongResponse>(MsgType::Ping, PingRequest{token}, stopEvent);
}

RpcResult<SessionStateResponse> PipeClient::createSession(const CreateSessionRequest& req) {
    std::lock_guard lock(mutex_);
    return callRpcLocked<CreateSessionRequest, SessionStateResponse>(MsgType::CreateSession, req, nullptr);
}

RpcResult<SessionStateResponse> PipeClient::tryCreateSession(const CreateSessionRequest& req) {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        RpcResult<SessionStateResponse> res;
        res.error    = RpcError::Busy;
        res.winError = ERROR_BUSY;
        return res;
    }
    return callRpcLocked<CreateSessionRequest, SessionStateResponse>(MsgType::CreateSession, req, nullptr);
}

RpcResult<SessionStateResponse> PipeClient::destroySession(std::uint64_t sessionId) {
    std::lock_guard lock(mutex_);
    return callRpcLocked<DestroySessionRequest, SessionStateResponse>(
        MsgType::DestroySession, DestroySessionRequest{sessionId});
}

RpcResult<SessionStateResponse> PipeClient::testKeyEvent(std::uint64_t sessionId, const KeyEvent& key) {
    std::lock_guard lock(mutex_);
    return callRpcLocked<KeyEventRequest, SessionStateResponse>(
        MsgType::TestKeyEvent, KeyEventRequest{sessionId, key});
}

RpcResult<SessionStateResponse> PipeClient::keyEvent(std::uint64_t sessionId, const KeyEvent& key) {
    std::lock_guard lock(mutex_);
    return callRpcLocked<KeyEventRequest, SessionStateResponse>(
        MsgType::KeyEvent, KeyEventRequest{sessionId, key});
}

RpcResult<SessionStateResponse> PipeClient::selectCandidate(std::uint64_t sessionId, std::uint32_t index) {
    std::lock_guard lock(mutex_);
    return callRpcLocked<SelectCandidateRequest, SessionStateResponse>(
        MsgType::SelectCandidate, SelectCandidateRequest{sessionId, index});
}

RpcResult<SessionStateResponse> PipeClient::commitAction(std::uint64_t sessionId, CommitActionKind action) {
    std::lock_guard lock(mutex_);
    return callRpcLocked<CommitActionRequest, SessionStateResponse>(
        MsgType::CommitAction, CommitActionRequest{sessionId, action});
}

RpcResult<SessionStateResponse> PipeClient::shutdownServer() {
    std::lock_guard lock(mutex_);
    return callRpcLocked<ShutdownServerRequest, SessionStateResponse>(
        MsgType::ShutdownServer, ShutdownServerRequest{});
}

RpcError PipeClient::sendRawBytes(const std::uint8_t* data, std::size_t size,
                                  std::uint32_t timeoutMs, std::uint32_t* outWinError) {
    std::lock_guard lock(mutex_);
    if (pipe_ == INVALID_HANDLE_VALUE || state_.load(std::memory_order_acquire) != ClientState::Connected) {
        return RpcError::NotConnected;
    }
    DWORD winErr = 0;
    const detail::PipeIoStatus st = detail::overlappedWriteAll(
        pipe_, ioEvent_, nullptr, data, size, timeoutMs, &winErr);
    if (outWinError) *outWinError = winErr;
    if (st != detail::PipeIoStatus::Ok) {
        closePipeLocked();
        return mapIoStatus(st);
    }
    return RpcError::Ok;
}

RpcError PipeClient::receiveRawFrame(FrameHeader& outHeader,
                                     std::vector<std::uint8_t>& outPayload,
                                     HeaderError* outHeaderError,
                                     std::uint32_t timeoutMs,
                                     std::uint32_t* outWinError) {
    std::lock_guard lock(mutex_);
    if (pipe_ == INVALID_HANDLE_VALUE || state_.load(std::memory_order_acquire) != ClientState::Connected) {
        return RpcError::NotConnected;
    }
    DWORD winErr = 0;
    const detail::PipeIoStatus st = detail::readFrame(
        pipe_, ioEvent_, nullptr, timeoutMs, timeoutMs, outHeader, outPayload, outHeaderError, &winErr);
    if (outWinError) *outWinError = winErr;
    if (st != detail::PipeIoStatus::Ok) {
        closePipeLocked();
        return mapIoStatus(st);
    }
    return RpcError::Ok;
}

} // namespace mokz::ipc
