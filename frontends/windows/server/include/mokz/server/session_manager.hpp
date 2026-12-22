#pragma once

// 変換サーバーのセッション管理:
// - 64bit 高エントロピー乱数 session_id の発行（0 除外・衝突回避）
// - 接続あたりセッション上限 64 / 全体上限 1024 の強制
// - 接続所有者検証（他接続の session_id へのアクセスを UnknownSession で拒否）
// - 接続単位（＝ワーカースレッド単位）の EngineWorkspace による完全並列変換
// - パイプ切断時の即時セッション破棄（destroyConnectionSessions）とアイドル TTL 回収（reapIdleSessions）

#include "mokz/engine_runtime.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/pipe_security.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/session/mokz_session.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>

namespace mokz::server {

struct SessionManagerConfig {
    std::size_t          maxSessionsPerConnection      = 64;
    std::size_t          maxTotalSessions              = 1024;
    std::chrono::seconds idleTtl{1800}; // 既定 30 分
    std::size_t          maxUnprivilegedTotalSessions  = 256; // H5: Medium+ IL 向けに 768 枠を予約
    std::size_t          maxUnprivilegedSessionsPerPid = 32;  // H5: 単一 AppContainer/Low IL PID の占有防止
};

class SessionManager {
public:
    using Clock = std::chrono::steady_clock;

    explicit SessionManager(mokz::EngineRuntime& runtime, SessionManagerConfig config = {});
    ~SessionManager() = default;

    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    // 接続の初期登録（任意。createSession 時に未登録なら遅延作成される）
    void registerConnection(std::uint64_t connectionId);
    void registerConnection(std::uint64_t connectionId, const ipc::VerifiedClientInfo& client);

    // パイプ切断時に呼び出し、該当接続が所有する全セッションと EngineWorkspace を即時破棄する
    std::size_t destroyConnectionSessions(std::uint64_t connectionId);

    // 新規セッション作成
    ipc::Status createSession(std::uint64_t connectionId,
                              const ipc::CreateSessionRequest& req,
                              std::uint64_t& outSessionId,
                              mokz::SessionOutput& outInitialSnapshot,
                              bool* outImeOpen = nullptr);

    // 明示的セッション破棄
    ipc::Status destroySession(std::uint64_t connectionId, std::uint64_t sessionId);

    // 状態変更なしのキー消費判定（TEST_KEY_EVENT）
    ipc::Status testKeyEvent(std::uint64_t connectionId,
                             std::uint64_t sessionId,
                             const mokz::KeyEvent& ev,
                             mokz::SessionOutput& outSnapshot,
                             bool* outImeOpen = nullptr);

    // キーイベント処理（KEY_EVENT）
    ipc::Status handleKeyEvent(std::uint64_t connectionId,
                               std::uint64_t sessionId,
                               const mokz::KeyEvent& ev,
                               mokz::SessionOutput& outSnapshot,
                               bool* outImeOpen = nullptr);

    // 候補クリック選択（SELECT_CANDIDATE）
    ipc::Status selectCandidate(std::uint64_t connectionId,
                                std::uint64_t sessionId,
                                std::uint32_t index,
                                mokz::SessionOutput& outSnapshot,
                                bool* outImeOpen = nullptr);

    // フォーカス喪失確定 / リセット / 状態照会 / IME ON-OFF 切替（COMMIT_ACTION）
    ipc::Status commitAction(std::uint64_t connectionId,
                             std::uint64_t sessionId,
                             ipc::CommitActionKind action,
                             mokz::SessionOutput& outSnapshot,
                             bool* outImeOpen = nullptr);

    // 異常例外を起こしたセッションを安全に破棄する
    void discardSession(std::uint64_t connectionId, std::uint64_t sessionId);

    // アイドル TTL を超過したセッションを回収し、回収件数を返す
    std::size_t reapIdleSessions(Clock::time_point now = Clock::now());

    // アイドル状態（未確定入力・pausedPreedit なし）のセッションへ目標プロファイルを反映する。
    // 変換中のセッションは壊さずにスキップし、スキップ件数がある場合は *outAnyDeferred = true を返す。
    std::size_t syncIdleSessionProfiles(mokz::KeymapProfile targetProfile,
                                        bool* outAnyDeferred = nullptr);

    // 全セッション・全接続ワークスペースを破棄（サーバー停止時）
    void clearAll();

    std::uint32_t activeSessionCount() const noexcept;
    std::uint32_t activeConnectionCount() const noexcept;
    std::uint32_t unprivilegedSessionCount() const noexcept;
    std::uint32_t unprivilegedPidSessionCount(std::uint32_t pid) const;
    bool          hasActiveSessionForConnection(std::uint64_t connectionId) const noexcept;

private:
    struct ConnectionSlot {
        std::uint64_t         connectionId = 0;
        std::mutex            execMutex; // この接続専用 EngineWorkspace の排他（他接続とは無競合）
        mokz::EngineWorkspace workspace;
        std::size_t           sessionCount   = 0;     // SessionManager::mutex_ 保護下
        bool                  isUnprivileged = false; // SessionManager::mutex_ 保護下
        std::uint32_t         verifiedPid    = 0;     // SessionManager::mutex_ 保護下
    };

    struct SessionEntry {
        std::uint64_t                      sessionId    = 0;
        std::uint64_t                      connectionId = 0;
        std::uint32_t                      clientPid    = 0;
        std::uint32_t                      quotaPid     = 0;     // H5: 検証済み PID（未特権クォータ計上用）
        bool                               isUnprivileged = false; // H5: 未特権セッション計上フラグ
        ipc::ClientArch                    clientArch   = ipc::ClientArch::Unknown;
        std::string                        clientName;
        // 重要: owner は session より先に宣言する。これにより ~SessionEntry() で
        // MokzSession が必ず ConnectionSlot::workspace より先に破棄される。
        std::shared_ptr<ConnectionSlot>    owner;
        std::unique_ptr<mokz::MokzSession> session;
        bool                               imeOpen       = true;
        std::string                        pausedPreedit;
        int                                pausedCharPos = 0;
        std::uint32_t                      inFlight      = 0; // SessionManager::mutex_ 保護下
        Clock::time_point                  lastActive{}; // SessionManager::mutex_ 保護下
    };

    std::shared_ptr<ConnectionSlot> getOrCreateConnectionLocked(std::uint64_t connectionId);
    std::uint64_t                   generateSessionIdLocked();
    void                            releaseUnprivilegedQuotaLocked(const SessionEntry& entry) noexcept;

    template <class Fn>
    ipc::Status withSession(std::uint64_t connectionId, std::uint64_t sessionId, Fn&& fn);

    mokz::EngineRuntime& runtime_;
    SessionManagerConfig config_;

    mutable std::mutex mutex_;
    std::unordered_map<std::uint64_t, std::shared_ptr<ConnectionSlot>> connections_;
    std::unordered_map<std::uint64_t, std::shared_ptr<SessionEntry>>   sessions_;
    std::unordered_map<std::uint32_t, std::size_t>                     unprivilegedPidSessions_;
    std::size_t                                                        unprivilegedSessionCount_ = 0;
    std::mt19937_64 fallbackRng_;
};

} // namespace mokz::server
