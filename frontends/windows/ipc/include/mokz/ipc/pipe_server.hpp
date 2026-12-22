#pragma once

// Windows Named Pipe マルチインスタンスサーバー:
// - 初回パイプ作成時に FILE_FLAG_FIRST_PIPE_INSTANCE を必須検証（パイプハイジャック防止）
// - 全インスタンスに PIPE_REJECT_REMOTE_CLIENTS / FILE_FLAG_OVERLAPPED / Protected DACL + Medium IL SACL を適用
// - 初回 24 byte ヘッダ読取直後に ImpersonateNamedPipeClient + OpenThreadToken による二段認証を実行
// - PID 別接続上限・AppContainer/Low IL クォータ・セッション未保持接続のアイドルタイムアウトにより DoS を防止
// - 接続ごとのワーカースレッドで並列処理し、切断時に即座に onConnectionClosed を通知

#include "mokz/ipc/pipe_security.hpp"
#include "mokz/ipc/protocol.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mokz::ipc {

// I-3: PipeServer 既定上限・タイムアウト定数（マジックナンバー禁止）
inline constexpr std::uint32_t kDefaultMaxConnections             = 64u;
inline constexpr std::uint32_t kDefaultMaxConnectionsPerPid       = 16u;
inline constexpr std::uint32_t kDefaultMaxUnprivilegedConnections = 32u;
inline constexpr std::uint32_t kDefaultMaxPendingConnections      = 16u;
inline constexpr std::uint32_t kDefaultMaxUnknownPidConnections   = 4u;
inline constexpr std::uint32_t kDefaultInitialAuthTimeoutMs       = 5000u;
inline constexpr std::uint32_t kDefaultFrameTimeoutMs             = 2000u;
inline constexpr std::uint32_t kDefaultSessionlessIdleTimeoutMs   = 30000u;
inline constexpr std::uint32_t kDefaultActiveSessionPollMs        = 60000u;
inline constexpr std::uint32_t kDefaultPipeBufferSize             = 64u * 1024u;
inline constexpr std::uint32_t kDefaultPipeWaitTimeoutMs          = 100u;
inline constexpr std::uint32_t kDefaultAcceptErrorBackoffMs       = 50u;

enum class AdmissionResult : std::uint8_t {
    Allowed = 0,
    TotalLimitExceeded,
    PerPidLimitExceeded,
    UnprivilegedQuotaExceeded,
    PendingLimitExceeded,
};

inline constexpr std::string_view admissionResultName(AdmissionResult r) noexcept {
    switch (r) {
    case AdmissionResult::Allowed:                   return "allowed";
    case AdmissionResult::TotalLimitExceeded:        return "total_limit_exceeded";
    case AdmissionResult::PerPidLimitExceeded:       return "per_pid_limit_exceeded";
    case AdmissionResult::UnprivilegedQuotaExceeded: return "unprivileged_quota_exceeded";
    case AdmissionResult::PendingLimitExceeded:      return "pending_limit_exceeded";
    }
    return "unknown";
}

struct ConnectionAdmissionLimits {
    std::uint32_t maxConnections             = kDefaultMaxConnections;
    std::uint32_t maxConnectionsPerPid       = kDefaultMaxConnectionsPerPid;
    std::uint32_t maxUnprivilegedConnections = kDefaultMaxUnprivilegedConnections;
    std::uint32_t maxPendingConnections      = kDefaultMaxPendingConnections;
    std::uint32_t maxUnknownPidConnections   = kDefaultMaxUnknownPidConnections;
};

// 接続総数・PID 別上限・AppContainer/Low IL クォータを原子的かつ OS 非依存に管理する。
// Linux 単体テストからも直接検証可能。
class ConnectionAdmissionTracker {
public:
    explicit ConnectionAdmissionTracker(ConnectionAdmissionLimits limits = {})
        : limits_(limits) {}

    void reset(ConnectionAdmissionLimits limits) {
        std::lock_guard lock(mutex_);
        limits_            = limits;
        connections_.clear();
        pidCounts_.clear();
        unprivilegedCount_ = 0;
        pendingCount_      = 0;
        unknownPidCount_   = 0;
        totalConnections_.store(0, std::memory_order_release);
    }

    // 受付直後（ワーカースレッド生成前）の接続スロット確保（総数 + pending 上限 + PID 上限）
    AdmissionResult tryAcquireOnAccept(std::uint64_t connectionId, std::uint32_t clientPid) {
        std::lock_guard lock(mutex_);
        if (connections_.size() >= limits_.maxConnections) {
            return AdmissionResult::TotalLimitExceeded;
        }
        if (limits_.maxPendingConnections == 0 || pendingCount_ >= limits_.maxPendingConnections) {
            return AdmissionResult::PendingLimitExceeded;
        }
        if (clientPid != 0) {
            const auto pit = pidCounts_.find(clientPid);
            const std::uint32_t currentPidCount = (pit != pidCounts_.end()) ? pit->second : 0u;
            if (limits_.maxConnectionsPerPid == 0 || currentPidCount >= limits_.maxConnectionsPerPid) {
                return AdmissionResult::PerPidLimitExceeded;
            }
        } else {
            // L11: PID 未取得接続を無制限に許可しない（最小バケットで制限）
            if (limits_.maxUnknownPidConnections == 0 ||
                unknownPidCount_ >= limits_.maxUnknownPidConnections) {
                return AdmissionResult::PerPidLimitExceeded;
            }
        }

        connections_.emplace(connectionId, ConnectionRecord{clientPid, false, false});
        if (clientPid != 0) {
            ++pidCounts_[clientPid];
        } else {
            ++unknownPidCount_;
        }
        ++pendingCount_;
        totalConnections_.store(static_cast<std::uint32_t>(connections_.size()), std::memory_order_release);
        return AdmissionResult::Allowed;
    }

    // 二段認証完了後の昇格（未特権クォータ検証および未取得だった PID の補完検証）
    AdmissionResult tryPromoteAuthenticated(std::uint64_t connectionId, const VerifiedClientInfo& client) {
        std::lock_guard lock(mutex_);
        auto it = connections_.find(connectionId);
        if (it == connections_.end()) {
            return AdmissionResult::TotalLimitExceeded;
        }
        ConnectionRecord& rec = it->second;

        // accept 時に PID を取得できなかった場合、認証後 PID で上限を適用する
        const bool needPidAssign = (rec.clientPid == 0 && client.clientPid != 0);
        if (needPidAssign) {
            const auto pit = pidCounts_.find(client.clientPid);
            const std::uint32_t currentPidCount = (pit != pidCounts_.end()) ? pit->second : 0u;
            if (limits_.maxConnectionsPerPid == 0 || currentPidCount >= limits_.maxConnectionsPerPid) {
                return AdmissionResult::PerPidLimitExceeded;
            }
        }

        const bool unprivileged = client.isUnprivileged();
        if (unprivileged && !rec.isUnprivileged) {
            if (limits_.maxUnprivilegedConnections == 0 ||
                unprivilegedCount_ >= limits_.maxUnprivilegedConnections) {
                return AdmissionResult::UnprivilegedQuotaExceeded;
            }
        }

        if (needPidAssign) {
            if (unknownPidCount_ > 0) --unknownPidCount_;
            rec.clientPid = client.clientPid;
            ++pidCounts_[client.clientPid];
        }
        if (unprivileged && !rec.isUnprivileged) {
            rec.isUnprivileged = true;
            ++unprivilegedCount_;
        }
        if (!rec.isAuthenticated) {
            rec.isAuthenticated = true;
            if (pendingCount_ > 0) --pendingCount_;
        }
        return AdmissionResult::Allowed;
    }

    // 切断・拒否時の確実なスロット解放（冪等）
    void release(std::uint64_t connectionId) noexcept {
        std::lock_guard lock(mutex_);
        auto it = connections_.find(connectionId);
        if (it == connections_.end()) {
            return;
        }
        const ConnectionRecord rec = it->second;
        connections_.erase(it);

        if (rec.clientPid != 0) {
            auto pit = pidCounts_.find(rec.clientPid);
            if (pit != pidCounts_.end()) {
                if (pit->second <= 1u) {
                    pidCounts_.erase(pit);
                } else {
                    --pit->second;
                }
            }
        } else if (unknownPidCount_ > 0) {
            --unknownPidCount_;
        }
        if (rec.isUnprivileged && unprivilegedCount_ > 0) {
            --unprivilegedCount_;
        }
        if (!rec.isAuthenticated && pendingCount_ > 0) {
            --pendingCount_;
        }
        totalConnections_.store(static_cast<std::uint32_t>(connections_.size()), std::memory_order_release);
    }

    std::uint32_t totalConnections() const noexcept {
        return totalConnections_.load(std::memory_order_acquire);
    }

    std::uint32_t pidConnectionCount(std::uint32_t pid) const {
        std::lock_guard lock(mutex_);
        if (pid == 0) return unknownPidCount_;
        auto it = pidCounts_.find(pid);
        return it != pidCounts_.end() ? it->second : 0u;
    }

    std::uint32_t unprivilegedConnections() const {
        std::lock_guard lock(mutex_);
        return unprivilegedCount_;
    }

    std::uint32_t pendingConnections() const {
        std::lock_guard lock(mutex_);
        return pendingCount_;
    }

private:
    struct ConnectionRecord {
        std::uint32_t clientPid       = 0;
        bool          isUnprivileged  = false;
        bool          isAuthenticated = false;
    };

    mutable std::mutex                               mutex_;
    ConnectionAdmissionLimits                        limits_;
    std::unordered_map<std::uint64_t, ConnectionRecord> connections_;
    std::unordered_map<std::uint32_t, std::uint32_t> pidCounts_;
    std::uint32_t                                    unprivilegedCount_ = 0;
    std::uint32_t                                    pendingCount_      = 0;
    std::uint32_t                                    unknownPidCount_   = 0;
    std::atomic<std::uint32_t>                       totalConnections_{0};
};

} // namespace mokz::ipc

#if defined(_WIN32)

namespace mokz::ipc {

// PipeServer と上位サーバーロジック（mokz_server）を疎結合にするハンドラ境界。
// mokz_ipc 自体は mokz_core に一切依存しない。
class IPipeRequestHandler {
public:
    virtual ~IPipeRequestHandler() = default;

    virtual void onConnectionOpened(std::uint64_t connectionId, const VerifiedClientInfo& client) {
        (void)connectionId;
        (void)client;
    }

    // パイプ切断・認証後の異常終了・サーバー停止時に必ず 1 回呼ばれる（セッション即時破棄トリガ）
    virtual void onConnectionClosed(std::uint64_t connectionId) = 0;

    // この接続が 1 つ以上のアクティブなセッションを保持しているか。
    // false の場合、PipeServer は sessionlessIdleTimeoutMs 経過後にアイドル切断する。
    virtual bool hasActiveSession(std::uint64_t connectionId) const {
        (void)connectionId;
        return false;
    }

    // 1 フレームを処理し、返信フレームのバイナリ列を返す。
    // 空ベクタを返した場合は即座に接続を切断する。
    // outRequestShutdown を true にすると、応答送信後にサーバー停止コールバックを起動する。
    virtual std::vector<std::uint8_t> handleMessage(std::uint64_t connectionId,
                                                    const FrameHeader& header,
                                                    const std::vector<std::uint8_t>& payload,
                                                    bool& outRequestShutdown) = 0;
};

struct PipeServerConfig {
    std::uint32_t maxConnections             = kDefaultMaxConnections;
    std::uint32_t maxConnectionsPerPid       = kDefaultMaxConnectionsPerPid;
    std::uint32_t maxUnprivilegedConnections = kDefaultMaxUnprivilegedConnections;
    std::uint32_t maxPendingConnections      = kDefaultMaxPendingConnections;
    std::uint32_t maxUnknownPidConnections   = kDefaultMaxUnknownPidConnections;
    std::uint32_t initialAuthTimeoutMs       = kDefaultInitialAuthTimeoutMs;
    std::uint32_t frameTimeoutMs             = kDefaultFrameTimeoutMs;
    std::uint32_t sessionlessIdleTimeoutMs   = kDefaultSessionlessIdleTimeoutMs;
    std::uint32_t pipeBufferSize             = kDefaultPipeBufferSize;
    std::wstring  pipeNameOverride; // 空なら ProcessIdentity::pipeNameW() を使用

    std::function<void()> onShutdownRequested;
    // level: 0=DEBUG, 1=INFO, 2=WARN, 3=ERROR
    std::function<void(int level, std::string_view event, std::string_view detail)> logCallback;
};

class PipeServer {
public:
    explicit PipeServer(PipeServerConfig config = {});
    ~PipeServer() noexcept;

    PipeServer(const PipeServer&) = delete;
    PipeServer& operator=(const PipeServer&) = delete;

    // 認証コンテキスト取得 + SDDL 構築 + FILE_FLAG_FIRST_PIPE_INSTANCE 初回作成まで同期検証し、
    // 成功時に受付スレッドを起動する。呼び出し元はこの戻り値 true の直後に Ready Event を SetEvent できる。
    bool start(IPipeRequestHandler& handler, std::uint32_t* outWinError = nullptr);

    // 受付スレッドおよび全クライアントワーカースレッドを安全に停止・join する（冪等）
    void stop() noexcept;

    bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    std::uint32_t activeConnections() const noexcept {
        return admission_.totalConnections();
    }
    const ProcessIdentity& serverIdentity() const noexcept { return serverIdentity_; }
    const std::wstring& pipeName() const noexcept { return pipeNameW_; }

private:
    HANDLE createPipeInstance(bool isFirstInstance, DWORD* outWinError) noexcept;
    void   acceptLoop(HANDLE firstPipe);
    void   workerLoop(std::uint64_t connectionId, HANDLE pipeHandle);
    void   reapFinishedWorkers();
    void   log(int level, std::string_view event, std::string_view detail) const noexcept;

    PipeServerConfig       config_;
    IPipeRequestHandler*   handler_ = nullptr;
    ProcessIdentity        serverIdentity_;
    PipeSecurityAttributes pipeSecAttr_;
    std::wstring           pipeNameW_;

    HANDLE                     stopEvent_ = nullptr;
    std::atomic<bool>          running_{false};
    std::atomic<bool>          stopping_{false};
    ConnectionAdmissionTracker admission_;
    std::atomic<std::uint64_t> nextConnectionId_{1};

    std::thread acceptThread_;

    std::mutex                                     workersMutex_;
    std::unordered_map<std::uint64_t, std::thread> workers_;
    std::vector<std::uint64_t>                     finishedWorkerIds_;
};

} // namespace mokz::ipc

#endif // defined(_WIN32)
