#pragma once

// IPC プロトコルディスパッチャ（OS 非依存 C++20）:
// - mokz::ipc の全要求メッセージを復号し、SessionManager / EngineRuntime へ橋渡しする
// - C++ 例外ファイアウォール（不正入力や内部例外でサーバープロセスを絶対に落とさない）
// - 応答サイズ上限（256 KiB）の安全な切り詰め＋ResponseTooLarge フォールバック
// - 学習履歴のデバウンス自動保存トラッキング＋シャットダウン時即時フラッシュ

#include "mokz/engine_runtime.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/pipe_security.hpp"
#include "mokz/ipc/protocol.hpp"
#include "mokz/server/session_manager.hpp"
#include "mokz/server/structured_logger.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace mokz::server {

// mokz::ipc::KeyEvent <-> mokz::KeyEvent / mokz::SessionOutput -> mokz::ipc::SessionSnapshot 変換
mokz::KeyEvent       toCoreKeyEvent(const ipc::KeyEvent& ev) noexcept;
ipc::SessionSnapshot toIpcSnapshot(const mokz::SessionOutput& out, bool imeOpen = true);

class ServerDispatcher {
public:
    using Clock = std::chrono::steady_clock;

    ServerDispatcher(mokz::EngineRuntime& runtime,
                     SessionManager& sessions,
                     StructuredLogger* logger = nullptr,
                     bool historyPersistent = false,
                     std::uint32_t serverPid = 0);

    // PONG の active_connections を正確にするための接続数取得コールバック（未設定時は SessionManager 側を使用）
    void setActiveConnectionCounter(std::function<std::uint32_t()> fn);

    // 接続確立時に二段認証済みクライアント情報を記録する（未指定時は未特権として扱う＝フェイルクローズ）
    void onConnectionOpened(std::uint64_t connectionId,
                            const ipc::VerifiedClientInfo& client = {});
    void onConnectionClosed(std::uint64_t connectionId);
    bool hasActiveSession(std::uint64_t connectionId) const noexcept;

    // 1 フレームを処理して応答フレームバイト列を返す。
    // outRequestShutdown が true になった場合、呼び出し元は応答送信後にサーバー停止を開始する。
    std::vector<std::uint8_t> handleMessage(std::uint64_t connectionId,
                                            const ipc::FrameHeader& header,
                                            const std::vector<std::uint8_t>& payload,
                                            bool& outRequestShutdown);

    // 外部（WM_ENDSESSION 等）からシャットダウン状態へ移行させる
    void markShuttingDown() noexcept { shuttingDown_.store(true, std::memory_order_release); }
    bool isShuttingDown() const noexcept { return shuttingDown_.load(std::memory_order_acquire); }

    // 低頻度タイミング（保守タイマー・CreateSession 等）で config.ini / user_dict.tsv の更新を検知して再読込し、
    // アイドル状態のセッションへプロファイル変更を反映する。キー処理ホットパスからは呼ばないこと。
    static constexpr std::chrono::milliseconds kCreateSessionReloadMinInterval{1000};
    bool reloadConfigIfChanged() noexcept;
    bool reloadConfigIfChangedThrottled() noexcept;

    // 履歴デバウンス保存・即時フラッシュ
    void markHistoryDirty() noexcept;
    bool flushHistoryIfDue(std::chrono::milliseconds debounceInterval,
                           Clock::time_point now = Clock::now()) noexcept;
    void flushHistoryNow() noexcept;

private:
    std::vector<std::uint8_t> buildStateResponseFrame(std::uint64_t requestId,
                                                      ipc::Status status,
                                                      std::uint64_t sessionId,
                                                      ipc::SessionSnapshot snap) const;
    std::vector<std::uint8_t> buildErrorFrame(std::uint64_t requestId,
                                              ipc::Status status,
                                              std::uint64_t sessionId = 0) const;

    mokz::EngineRuntime&          runtime_;
    SessionManager&               sessions_;
    StructuredLogger*             logger_            = nullptr;
    bool                          historyPersistent_ = false;
    std::uint32_t                 serverPid_         = 0;
    std::function<std::uint32_t()> activeConnFn_;

    std::atomic<bool> shuttingDown_{false};

    std::mutex          configSyncMutex_;
    Clock::time_point   lastReloadCheck_{};
    mokz::KeymapProfile syncedProfile_       = mokz::KeymapProfile::Mozc;
    bool                deferredProfileSync_ = false;

    mutable std::mutex                                        clientsMutex_;
    std::unordered_map<std::uint64_t, ipc::VerifiedClientInfo> verifiedClients_;

    std::mutex        historyMutex_;
    bool              historyDirty_ = false;
    Clock::time_point lastHistoryWrite_{};
};

} // namespace mokz::server
