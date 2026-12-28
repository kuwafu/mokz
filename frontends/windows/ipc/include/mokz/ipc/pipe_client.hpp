#pragma once

// Windows Named Pipe クライアント:
// - FILE_FLAG_OVERLAPPED + WaitForSingleObject による厳格タイムアウト（既定: 接続 100ms / RPC 150ms）
// - タイムアウト時は CancelIoEx + GetOverlappedResult(..., TRUE) で未完了 I/O を安全回収後に即切断
// - サーキットブレーカー（連続失敗時に即時失敗でホスト UI スレッドを凍結させない）
// - TokenIsAppContainer + Integrity Level 判定付きの Medium IL 限定サーバー自動起動＆指数バックオフ
// - AppContainer (0x0012019B) 互換のアクセス要求マスク＋SECURITY_IDENTIFICATION 接続

#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/pipe_security.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)

namespace mokz::ipc {

enum class ClientState : std::uint8_t {
    Disconnected = 0,
    Connected    = 1,
    CircuitOpen  = 2,
};

enum class RpcError : std::uint8_t {
    Ok = 0,
    IdentityError,
    NotConnected,
    PipeNotFound,
    AccessDenied,
    Timeout,
    Disconnected,
    ProtocolError,
    CircuitOpen,
    EncodeError,
    TransportError,
    Busy,
    Cancelled,
};

std::string_view rpcErrorName(RpcError err) noexcept;

template <class T>
struct RpcResult {
    RpcError      error    = RpcError::Ok;
    std::uint32_t winError = 0;
    T             value{};

    bool ok() const noexcept { return error == RpcError::Ok; }
};

struct PipeClientConfig {
    std::uint32_t connectTimeoutMs = 100;
    std::uint32_t rpcTimeoutMs     = 150;

    // サーキットブレーカー
    std::uint32_t cbFailureThreshold = 3;
    std::uint32_t cbBaseBackoffMs    = 500;
    std::uint32_t cbMaxBackoffMs     = 15000;

    // Medium IL 限定自動起動
    bool          enableAutoStart        = true;
    bool          allowElevatedAutoStart = false; // テスト用。本番 TSF DLL は必ず false（Medium IL 限定）
    std::uint32_t autoStartBaseBackoffMs = 1000;
    std::uint32_t autoStartMaxBackoffMs  = 30000;
    std::uint32_t autoStartReadyWaitMs   = 100; // UI スレッドを止めない上限（CLI は任意に延長可）

    // オプション上書き（空の場合は ProcessIdentity / HKLM\SOFTWARE\Mokz\ServerPath を使用）
    std::wstring pipeNameOverride;
    std::wstring serverExePathOverride;
};

class PipeClient {
public:
    explicit PipeClient(PipeClientConfig config = {});
    ~PipeClient() noexcept;

    PipeClient(const PipeClient&) = delete;
    PipeClient& operator=(const PipeClient&) = delete;

    // 接続確立（切断中であれば接続を試み、必要に応じ Medium IL 自動起動も実行）
    RpcError connect(std::uint32_t* outWinError = nullptr);

    // UI スレッド向けノンブロッキング接続試行（バックグラウンド ping 等で mutex_ 保持中は即 Busy）
    RpcError tryConnect(std::uint32_t* outWinError = nullptr);

    // 接続を安全に閉じる（DISCONNECTED 遷移）
    void disconnect() noexcept;

    // サーキットブレーカー・自動起動バックオフをリセットする
    void resetCircuitBreaker() noexcept;

    ClientState state() const noexcept;
    bool isConnected() const noexcept { return state() == ClientState::Connected; }

    // 現在のプロセス認証情報（初回 connect / initIdentity 後に有効）
    bool ensureIdentity(std::uint32_t* outWinError = nullptr);
    const ProcessIdentity& identity() const noexcept { return identity_; }
    const PipeClientConfig& config() const noexcept { return config_; }

    // --- 型付き RPC（未接続時は自動的に connect を試みる） ---
    // stopEvent (任意・手動リセット HANDLE) がシグナル化されると自動起動待機・接続・I/O を即時中断し Cancelled を返す
    RpcResult<PongResponse>         ping(std::uint64_t token, HANDLE stopEvent = nullptr);
    RpcResult<SessionStateResponse> createSession(const CreateSessionRequest& req);
    // UI スレッド向けノンブロッキング createSession（mutex_ 保持中は待機せず即 RpcError::Busy）
    RpcResult<SessionStateResponse> tryCreateSession(const CreateSessionRequest& req);
    RpcResult<SessionStateResponse> destroySession(std::uint64_t sessionId);
    RpcResult<SessionStateResponse> testKeyEvent(std::uint64_t sessionId, const KeyEvent& key);
    RpcResult<SessionStateResponse> keyEvent(std::uint64_t sessionId, const KeyEvent& key);
    RpcResult<SessionStateResponse> selectCandidate(std::uint64_t sessionId, std::uint32_t index);
    RpcResult<SessionStateResponse> commitAction(std::uint64_t sessionId, CommitActionKind action);
    RpcResult<SessionStateResponse> shutdownServer();

    // --- 低レベル送受信（CLI 不正フレーム耐性テスト用） ---
    RpcError sendRawBytes(const std::uint8_t* data, std::size_t size,
                          std::uint32_t timeoutMs = 150,
                          std::uint32_t* outWinError = nullptr);
    RpcError receiveRawFrame(FrameHeader& outHeader,
                             std::vector<std::uint8_t>& outPayload,
                             HeaderError* outHeaderError = nullptr,
                             std::uint32_t timeoutMs = 150,
                             std::uint32_t* outWinError = nullptr);

private:
    using SteadyClock = std::chrono::steady_clock;

    enum class AutoStartResult : std::uint8_t {
        NotAttempted = 0,
        Ready,
        TimedOut,
        EventUntrusted,
        Cancelled,
    };

    bool     ensureIdentityLocked(std::uint32_t* outWinError);
    void     closePipeLocked() noexcept;
    RpcError connectLocked(std::uint32_t* outWinError, HANDLE stopEvent = nullptr);
    RpcError openPipeOnceLocked(const std::wstring& pipeName,
                                SteadyClock::time_point deadline,
                                std::uint32_t* outWinError,
                                HANDLE stopEvent = nullptr);
    bool            canAutoStartLocked() const noexcept;
    AutoStartResult waitForServerReadyEventLocked(bool requireExisting,
                                                  SteadyClock::time_point waitEnd,
                                                  HANDLE stopEvent) const;
    AutoStartResult tryAutoStartServerLocked(const std::wstring& pipeName,
                                             std::uint32_t* outWinError,
                                             RpcError* outPollError,
                                             HANDLE stopEvent);
    std::wstring resolveTrustedServerExePathLocked() const;
    void     recordSuccessLocked() noexcept;
    void     recordFailureLocked() noexcept;

    template <class Req, class Resp>
    RpcResult<Resp> callRpcLocked(MsgType reqType, const Req& req, HANDLE stopEvent = nullptr);

    PipeClientConfig        config_;
    mutable std::mutex      mutex_;
    bool                    identityReady_ = false;
    ProcessIdentity         identity_;

    HANDLE                   pipe_    = INVALID_HANDLE_VALUE;
    HANDLE                   ioEvent_ = nullptr;
    std::atomic<ClientState> state_{ClientState::Disconnected};
    std::uint64_t            nextRequestId_ = 1;

    // サーキットブレーカー状態
    std::uint32_t           consecutiveFailures_ = 0;
    SteadyClock::time_point circuitRetryAt_{};

    // 自動起動指数バックオフ状態
    std::uint32_t           autoStartAttempts_ = 0;
    SteadyClock::time_point nextAutoStartAt_{};
};

} // namespace mokz::ipc

#endif // defined(_WIN32)
