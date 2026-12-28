#include "mokz/server/server_dispatcher.hpp"

#include <algorithm>
#include <exception>

namespace mokz::server {

// IPC 型と mokz_core 型の値一致をコンパイル時保証する
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Unknown) == static_cast<std::uint16_t>(mokz::KeyCode::Unknown));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::PrintableAscii) == static_cast<std::uint16_t>(mokz::KeyCode::PrintableAscii));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Space) == static_cast<std::uint16_t>(mokz::KeyCode::Space));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Enter) == static_cast<std::uint16_t>(mokz::KeyCode::Enter));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Tab) == static_cast<std::uint16_t>(mokz::KeyCode::Tab));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Escape) == static_cast<std::uint16_t>(mokz::KeyCode::Escape));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::BackSpace) == static_cast<std::uint16_t>(mokz::KeyCode::BackSpace));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Delete) == static_cast<std::uint16_t>(mokz::KeyCode::Delete));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Left) == static_cast<std::uint16_t>(mokz::KeyCode::Left));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Right) == static_cast<std::uint16_t>(mokz::KeyCode::Right));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Up) == static_cast<std::uint16_t>(mokz::KeyCode::Up));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Down) == static_cast<std::uint16_t>(mokz::KeyCode::Down));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::PageUp) == static_cast<std::uint16_t>(mokz::KeyCode::PageUp));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::PageDown) == static_cast<std::uint16_t>(mokz::KeyCode::PageDown));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::F6) == static_cast<std::uint16_t>(mokz::KeyCode::F6));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::F7) == static_cast<std::uint16_t>(mokz::KeyCode::F7));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::F8) == static_cast<std::uint16_t>(mokz::KeyCode::F8));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::F9) == static_cast<std::uint16_t>(mokz::KeyCode::F9));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::F10) == static_cast<std::uint16_t>(mokz::KeyCode::F10));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Home) == static_cast<std::uint16_t>(mokz::KeyCode::Home));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::End) == static_cast<std::uint16_t>(mokz::KeyCode::End));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::Convert) == static_cast<std::uint16_t>(mokz::KeyCode::Convert));
static_assert(static_cast<std::uint16_t>(ipc::KeyCode::NonConvert) == static_cast<std::uint16_t>(mokz::KeyCode::NonConvert));

static_assert(static_cast<std::uint8_t>(ipc::kModShift) == static_cast<std::uint8_t>(mokz::KeyMod_Shift));
static_assert(static_cast<std::uint8_t>(ipc::kModCtrl) == static_cast<std::uint8_t>(mokz::KeyMod_Ctrl));
static_assert(static_cast<std::uint8_t>(ipc::kModAlt) == static_cast<std::uint8_t>(mokz::KeyMod_Alt));
static_assert(static_cast<std::uint8_t>(ipc::kModTab) == static_cast<std::uint8_t>(mokz::KeyMod_Tab));

static_assert(static_cast<std::uint8_t>(ipc::ImeMode::Inputting) == static_cast<std::uint8_t>(mokz::ImeMode::INPUTTING));
static_assert(static_cast<std::uint8_t>(ipc::ImeMode::ConvertStage1) == static_cast<std::uint8_t>(mokz::ImeMode::CONVERT_STAGE1));
static_assert(static_cast<std::uint8_t>(ipc::ImeMode::ConvertStage2) == static_cast<std::uint8_t>(mokz::ImeMode::CONVERT_STAGE2));
static_assert(static_cast<std::uint8_t>(ipc::ImeMode::SegmentEditing) == static_cast<std::uint8_t>(mokz::ImeMode::SEGMENT_EDITING));

static_assert(static_cast<std::uint8_t>(ipc::PreeditStyle::Underline) == static_cast<std::uint8_t>(mokz::PreeditStyle::Underline));
static_assert(static_cast<std::uint8_t>(ipc::PreeditStyle::Highlight) == static_cast<std::uint8_t>(mokz::PreeditStyle::Highlight));

static_assert(static_cast<std::uint8_t>(ipc::CandidateKind::Normal) == static_cast<std::uint8_t>(mokz::CandidateKind::Normal));
static_assert(static_cast<std::uint8_t>(ipc::CandidateKind::ExpandSingleKanji) == static_cast<std::uint8_t>(mokz::CandidateKind::ExpandSingleKanji));
static_assert(static_cast<std::uint8_t>(ipc::CandidateKind::ReconvertJapanese) == static_cast<std::uint8_t>(mokz::CandidateKind::ReconvertJapanese));

mokz::KeyEvent toCoreKeyEvent(const ipc::KeyEvent& ev) noexcept {
    mokz::KeyEvent out;
    out.code      = static_cast<mokz::KeyCode>(static_cast<std::uint16_t>(ev.code));
    out.modifiers = ev.modifiers & ipc::kModKnownMask;
    out.ascii     = static_cast<char>(ev.ascii);
    return out;
}

ipc::SessionSnapshot toIpcSnapshot(const mokz::SessionOutput& out, bool imeOpen) {
    ipc::SessionSnapshot snap;
    snap.consumed          = out.consumed;
    snap.mode              = static_cast<ipc::ImeMode>(static_cast<std::uint8_t>(out.mode));
    snap.hasComposition    = out.hasComposition;
    snap.committedText     = out.committedText;
    snap.charPos            = out.charPos > 0 ? static_cast<std::uint32_t>(out.charPos) : 0u;
    snap.preeditCursorByte  = out.preeditCursorByte > 0 ? static_cast<std::uint32_t>(out.preeditCursorByte) : 0u;
    snap.activeSegmentIndex = out.activeSegmentIndex > 0 ? static_cast<std::uint32_t>(out.activeSegmentIndex) : 0u;
    snap.tempAsciiMode       = out.tempAsciiMode;
    // Issue #8 / #9: 一時英数モード中 (tempAsciiMode == true) は公開 IME 状態 (imeOpen) も英数 (false) とする。
    // SessionEntry::imeOpen（半角/全角による手動 ON/OFF）とは分離されているため、手動 OFF と混同しない。
    snap.imeOpen             = imeOpen && !out.tempAsciiMode;
    snap.singleKanjiExpanded = out.singleKanjiExpanded;
    snap.canUndoLastCommit   = out.canUndoLastCommit;
    snap.undoCommit.active       = out.undoCommit.active;
    snap.undoCommit.utf8Chars    = out.undoCommit.utf8Chars;
    snap.undoCommit.utf16Units   = out.undoCommit.utf16Units;
    snap.undoCommit.expectedText = out.undoCommit.expectedText;

    snap.preedit.reserve(out.preeditSegments.size());
    for (const auto& seg : out.preeditSegments) {
        snap.preedit.push_back(ipc::PreeditSegment{
            seg.text,
            static_cast<ipc::PreeditStyle>(static_cast<std::uint8_t>(seg.style)),
        });
    }

    snap.candidates.visible = out.candidates.visible;
    snap.candidates.selectedIndex =
        out.candidates.selectedIndex > 0
            ? static_cast<std::uint32_t>(out.candidates.selectedIndex)
            : 0u;
    snap.candidates.pageSize =
        out.candidates.pageSize > 0
            ? static_cast<std::uint32_t>(out.candidates.pageSize)
            : static_cast<std::uint32_t>(mokz::kDefaultCandidatePageSize);
    snap.candidates.gridCols =
        out.candidates.gridCols > 0
            ? static_cast<std::uint32_t>(out.candidates.gridCols)
            : 0u;
    snap.candidates.items = out.candidates.items;
    if (!out.candidates.itemKinds.empty() &&
        out.candidates.itemKinds.size() == out.candidates.items.size()) {
        snap.candidates.itemKinds.reserve(out.candidates.itemKinds.size());
        for (const auto kind : out.candidates.itemKinds) {
            snap.candidates.itemKinds.push_back(
                static_cast<ipc::CandidateKind>(static_cast<std::uint8_t>(kind)));
        }
    }

    ipc::clampSnapshotToLimits(snap);
    return snap;
}

ServerDispatcher::ServerDispatcher(mokz::EngineRuntime& runtime,
                                   SessionManager& sessions,
                                   StructuredLogger* logger,
                                   bool historyPersistent,
                                   std::uint32_t serverPid)
    : runtime_(runtime),
      sessions_(sessions),
      logger_(logger),
      historyPersistent_(historyPersistent),
      serverPid_(serverPid),
      syncedProfile_(runtime.activeProfile()) {}

bool ServerDispatcher::reloadConfigIfChanged() noexcept {
    try {
        // WM_TIMER と CreateSession からの並列呼び出しで古い activeProfile が新しい値を
        // 上書きしないよう、リロード判定〜アイドルセッション同期〜状態更新までを一括直列化する。
        // ロック順序: configSyncMutex_ -> EngineRuntime::configMutex_ / SessionManager::mutex_ / execMutex
        // （逆順取得は存在しないためデッドロックフリー）。
        std::lock_guard lock(configSyncMutex_);
        lastReloadCheck_ = Clock::now();
        const auto res = runtime_.reloadConfigAndUserDictIfChanged();
        const bool shouldSync = res.configChanged || res.userDictChanged ||
                                deferredProfileSync_ || syncedProfile_ != res.activeProfile;
        std::size_t updatedSessions = 0;
        bool        anyDeferred     = false;
        if (shouldSync) {
            updatedSessions      = sessions_.syncIdleSessionProfiles(res.activeProfile, &anyDeferred);
            syncedProfile_       = res.activeProfile;
            deferredProfileSync_ = anyDeferred;
        }
        if ((res.configChanged || res.userDictChanged) && logger_ != nullptr) {
            logger_->log(LogLevel::Info, "config_reloaded", {
                {"profile", std::string(mokz::toString(res.activeProfile))},
                {"user_dict", std::string(mokz::toBoolString(runtime_.userDictEnabled()))},
                {"learning", std::string(mokz::toBoolString(runtime_.learningEnabled()))},
                {"config_changed", res.configChanged ? "true" : "false"},
                {"user_dict_changed", res.userDictChanged ? "true" : "false"},
                {"updated_sessions", std::to_string(updatedSessions)},
                {"deferred_profile_sync", anyDeferred ? "true" : "false"},
                {"warnings", std::to_string(res.warnings.size())},
            });
            for (const auto& w : res.warnings) {
                logger_->logRateLimited(LogLevel::Warn, "config_reload_warning",
                                        std::chrono::seconds(10), {{"message", w}});
            }
        }
        return res.configChanged || res.userDictChanged;
    } catch (...) {
        return false;
    }
}

bool ServerDispatcher::reloadConfigIfChangedThrottled() noexcept {
    try {
        {
            std::lock_guard lock(configSyncMutex_);
            const auto now = Clock::now();
            if (lastReloadCheck_ != Clock::time_point{} &&
                (now - lastReloadCheck_) < kCreateSessionReloadMinInterval) {
                return false;
            }
        }
        return reloadConfigIfChanged();
    } catch (...) {
        return false;
    }
}

void ServerDispatcher::setActiveConnectionCounter(std::function<std::uint32_t()> fn) {
    activeConnFn_ = std::move(fn);
}

void ServerDispatcher::onConnectionOpened(std::uint64_t connectionId,
                                          const ipc::VerifiedClientInfo& client) {
    {
        std::lock_guard lock(clientsMutex_);
        verifiedClients_[connectionId] = client;
    }
    sessions_.registerConnection(connectionId, client);
}

void ServerDispatcher::onConnectionClosed(std::uint64_t connectionId) {
    {
        std::lock_guard lock(clientsMutex_);
        verifiedClients_.erase(connectionId);
    }
    const std::size_t destroyed = sessions_.destroyConnectionSessions(connectionId);
    if (logger_ != nullptr && destroyed > 0) {
        logger_->log(LogLevel::Info, "connection_sessions_destroyed", {
            {"conn_id", std::to_string(connectionId)},
            {"destroyed_sessions", std::to_string(destroyed)},
        });
    }
}

bool ServerDispatcher::hasActiveSession(std::uint64_t connectionId) const noexcept {
    return sessions_.hasActiveSessionForConnection(connectionId);
}

void ServerDispatcher::markHistoryDirty() noexcept {
    std::lock_guard lock(historyMutex_);
    historyDirty_     = true;
    lastHistoryWrite_ = Clock::now();
}

bool ServerDispatcher::flushHistoryIfDue(std::chrono::milliseconds debounceInterval,
                                         Clock::time_point now) noexcept {
    bool shouldFlush = false;
    {
        std::lock_guard lock(historyMutex_);
        if (historyDirty_ && (now - lastHistoryWrite_) >= debounceInterval) {
            historyDirty_ = false;
            shouldFlush   = true;
        }
    }
    if (!shouldFlush) return false;

    try {
        runtime_.saveHistory();
        if (logger_ != nullptr) {
            logger_->log(LogLevel::Debug, "history_debounced_flush");
        }
    } catch (...) {}
    return true;
}

void ServerDispatcher::flushHistoryNow() noexcept {
    {
        std::lock_guard lock(historyMutex_);
        historyDirty_ = false;
    }
    try {
        runtime_.saveHistory();
        if (logger_ != nullptr) {
            logger_->log(LogLevel::Info, "history_flushed");
        }
    } catch (...) {}
}

std::vector<std::uint8_t> ServerDispatcher::buildStateResponseFrame(std::uint64_t requestId,
                                                                    ipc::Status status,
                                                                    std::uint64_t sessionId,
                                                                    ipc::SessionSnapshot snap) const {
    ipc::clampSnapshotToLimits(snap);

    ipc::SessionStateResponse resp;
    resp.status    = status;
    resp.sessionId = sessionId;
    resp.snapshot  = std::move(snap);

    std::vector<std::uint8_t> frame =
        ipc::buildMessageFrame(ipc::MsgType::SessionStateResp, ipc::kFlagResponse, requestId, resp);
    if (!frame.empty()) return frame;

    // ペイロード上限 256 KiB 超過時は候補数を半減させながら収まるまで切り詰める
    while (!resp.snapshot.candidates.items.empty()) {
        const std::size_t newSize = resp.snapshot.candidates.items.size() / 2;
        resp.snapshot.candidates.items.resize(newSize);
        if (resp.snapshot.candidates.itemKinds.size() > newSize) {
            resp.snapshot.candidates.itemKinds.resize(newSize);
        }
        if (resp.snapshot.candidates.items.empty()) {
            resp.snapshot.candidates.visible       = false;
            resp.snapshot.candidates.selectedIndex = 0;
            resp.snapshot.candidates.gridCols      = 0;
            resp.snapshot.candidates.itemKinds.clear();
            resp.snapshot.singleKanjiExpanded      = false;
        } else if (resp.snapshot.candidates.selectedIndex >= newSize) {
            resp.snapshot.candidates.selectedIndex = static_cast<std::uint32_t>(newSize - 1);
        }
        frame = ipc::buildMessageFrame(ipc::MsgType::SessionStateResp, ipc::kFlagResponse, requestId, resp);
        if (!frame.empty()) return frame;
    }

    // 候補をすべて削っても収まらない場合は最小エラー応答を返す
    return buildErrorFrame(requestId, ipc::Status::ResponseTooLarge, sessionId);
}

std::vector<std::uint8_t> ServerDispatcher::buildErrorFrame(std::uint64_t requestId,
                                                            ipc::Status status,
                                                            std::uint64_t sessionId) const {
    ipc::SessionStateResponse resp;
    resp.status    = status;
    resp.sessionId = sessionId;
    return ipc::buildMessageFrame(ipc::MsgType::SessionStateResp, ipc::kFlagResponse, requestId, resp);
}

std::vector<std::uint8_t> ServerDispatcher::handleMessage(std::uint64_t connectionId,
                                                          const ipc::FrameHeader& header,
                                                          const std::vector<std::uint8_t>& payload,
                                                          bool& outRequestShutdown) {
    outRequestShutdown = false;

    // 要求フラグに kFlagResponse が立っている、あるいは未知／応答専用種別なら UnsupportedMessage
    if (header.isResponse() ||
        !ipc::isKnownMsgType(header.msgType) ||
        !ipc::isRequestMsgType(header.type())) {
        return buildErrorFrame(header.requestId, ipc::Status::UnsupportedMessage);
    }

    const ipc::MsgType type = header.type();

    // シャットダウン移行中は PING 以外の新規要求を拒否
    if (shuttingDown_.load(std::memory_order_acquire) && type != ipc::MsgType::Ping) {
        return buildErrorFrame(header.requestId, ipc::Status::ServerShuttingDown);
    }

    if (type == ipc::MsgType::Ping) {
        ipc::PingRequest req;
        if (!ipc::decodePayload(payload, req)) {
            return buildErrorFrame(header.requestId, ipc::Status::MalformedRequest);
        }
        ipc::PongResponse pong;
        pong.token     = req.token;
        pong.serverPid = serverPid_;
        if (runtime_.enginesReady()) {
            pong.serverFlags |= ipc::kServerFlagEnginesReady;
        }
        if (historyPersistent_) {
            pong.serverFlags |= ipc::kServerFlagHistoryPersistent;
        }
        pong.activeSessions    = sessions_.activeSessionCount();
        pong.activeConnections = activeConnFn_ ? activeConnFn_() : sessions_.activeConnectionCount();
        return ipc::buildMessageFrame(ipc::MsgType::Pong, ipc::kFlagResponse, header.requestId, pong);
    }

    if (type == ipc::MsgType::ShutdownServer) {
        ipc::ShutdownServerRequest req;
        if (!ipc::decodePayload(payload, req)) {
            return buildErrorFrame(header.requestId, ipc::Status::MalformedRequest);
        }

        // I-2: ShutdownServer は非 AppContainer かつ Medium IL 以上の認証済み接続のみ許可する
        ipc::VerifiedClientInfo clientInfo;
        bool                    foundClient = false;
        {
            std::lock_guard lock(clientsMutex_);
            auto it = verifiedClients_.find(connectionId);
            if (it != verifiedClients_.end()) {
                clientInfo  = it->second;
                foundClient = true;
            }
        }
        if (!foundClient || !clientInfo.canShutdownServer()) {
            if (logger_ != nullptr) {
                logger_->log(LogLevel::Warn, "shutdown_command_denied", {
                    {"conn_id", std::to_string(connectionId)},
                    {"known_conn", foundClient ? "true" : "false"},
                    {"client_pid", std::to_string(clientInfo.clientPid)},
                    {"is_app_container", clientInfo.isAppContainer ? "true" : "false"},
                    {"integrity_rid", std::to_string(clientInfo.integrityRid)},
                });
            }
            return buildErrorFrame(header.requestId, ipc::Status::PermissionDenied);
        }

        shuttingDown_.store(true, std::memory_order_release);
        flushHistoryNow();
        outRequestShutdown = true;
        if (logger_ != nullptr) {
            logger_->log(LogLevel::Info, "shutdown_command_accepted", {
                {"conn_id", std::to_string(connectionId)},
                {"client_pid", std::to_string(clientInfo.clientPid)},
                {"integrity_rid", std::to_string(clientInfo.integrityRid)},
            });
        }
        return buildStateResponseFrame(header.requestId, ipc::Status::Ok, 0, ipc::SessionSnapshot{});
    }

    if (type == ipc::MsgType::CreateSession) {
        ipc::CreateSessionRequest req;
        if (!ipc::decodePayload(payload, req)) {
            return buildErrorFrame(header.requestId, ipc::Status::MalformedRequest);
        }
        try {
            (void)reloadConfigIfChangedThrottled();
            std::uint64_t       newSessionId = 0;
            mokz::SessionOutput initialOut;
            bool                imeOpen = true;
            const ipc::Status st = sessions_.createSession(connectionId, req, newSessionId, initialOut, &imeOpen);
            if (st != ipc::Status::Ok) {
                if (logger_ != nullptr && st == ipc::Status::SessionLimitExceeded) {
                    logger_->logRateLimited(LogLevel::Warn, "session_limit_exceeded",
                                            std::chrono::seconds(10), {
                                                {"conn_id", std::to_string(connectionId)},
                                                {"client_pid", std::to_string(req.clientPid)},
                                            });
                }
                return buildErrorFrame(header.requestId, st);
            }
            if (logger_ != nullptr) {
                logger_->log(LogLevel::Debug, "session_created", {
                    {"conn_id", std::to_string(connectionId)},
                    {"session_id", std::to_string(newSessionId)},
                    {"client_pid", std::to_string(req.clientPid)},
                    {"client_name", req.clientName},
                });
            }
            return buildStateResponseFrame(header.requestId, ipc::Status::Ok, newSessionId, toIpcSnapshot(initialOut, imeOpen));
        } catch (const std::exception& ex) {
            if (logger_ != nullptr) {
                logger_->log(LogLevel::Error, "create_session_exception", {{"error", ex.what()}});
            }
            return buildErrorFrame(header.requestId, ipc::Status::InternalError);
        } catch (...) {
            if (logger_ != nullptr) {
                logger_->log(LogLevel::Error, "create_session_exception", {{"error", "unknown"}});
            }
            return buildErrorFrame(header.requestId, ipc::Status::InternalError);
        }
    }

    if (type == ipc::MsgType::DestroySession) {
        ipc::DestroySessionRequest req;
        if (!ipc::decodePayload(payload, req)) {
            return buildErrorFrame(header.requestId, ipc::Status::MalformedRequest);
        }
        const ipc::Status st = sessions_.destroySession(connectionId, req.sessionId);
        return buildStateResponseFrame(header.requestId, st, req.sessionId, ipc::SessionSnapshot{});
    }

    if (type == ipc::MsgType::TestKeyEvent || type == ipc::MsgType::KeyEvent) {
        ipc::KeyEventRequest req;
        if (!ipc::decodePayload(payload, req)) {
            return buildErrorFrame(header.requestId, ipc::Status::MalformedRequest);
        }
        const mokz::KeyEvent coreEv = toCoreKeyEvent(req.key);
        try {
            mokz::SessionOutput out;
            bool                imeOpen = true;
            const ipc::Status st =
                (type == ipc::MsgType::TestKeyEvent)
                    ? sessions_.testKeyEvent(connectionId, req.sessionId, coreEv, out, &imeOpen)
                    : sessions_.handleKeyEvent(connectionId, req.sessionId, coreEv, out, &imeOpen);
            if (st != ipc::Status::Ok) {
                return buildErrorFrame(header.requestId, st, req.sessionId);
            }
            if (type == ipc::MsgType::KeyEvent &&
                (!out.committedText.empty() ||
                 (out.consumed && mokz::MokzSession::isPurgeKeyEvent(coreEv)))) {
                markHistoryDirty();
            }
            return buildStateResponseFrame(header.requestId, ipc::Status::Ok, req.sessionId, toIpcSnapshot(out, imeOpen));
        } catch (const std::exception& ex) {
            sessions_.discardSession(connectionId, req.sessionId);
            if (logger_ != nullptr) {
                logger_->log(LogLevel::Error, "key_event_exception", {
                    {"session_id", std::to_string(req.sessionId)},
                    {"error", ex.what()},
                });
            }
            return buildErrorFrame(header.requestId, ipc::Status::InternalError, req.sessionId);
        } catch (...) {
            sessions_.discardSession(connectionId, req.sessionId);
            if (logger_ != nullptr) {
                logger_->log(LogLevel::Error, "key_event_exception", {
                    {"session_id", std::to_string(req.sessionId)},
                    {"error", "unknown"},
                });
            }
            return buildErrorFrame(header.requestId, ipc::Status::InternalError, req.sessionId);
        }
    }

    if (type == ipc::MsgType::SelectCandidate) {
        ipc::SelectCandidateRequest req;
        if (!ipc::decodePayload(payload, req)) {
            return buildErrorFrame(header.requestId, ipc::Status::MalformedRequest);
        }
        try {
            mokz::SessionOutput out;
            bool                imeOpen = true;
            const ipc::Status st = sessions_.selectCandidate(connectionId, req.sessionId, req.index, out, &imeOpen);
            if (st != ipc::Status::Ok) {
                return buildErrorFrame(header.requestId, st, req.sessionId);
            }
            if (!out.committedText.empty()) {
                markHistoryDirty();
            }
            return buildStateResponseFrame(header.requestId, ipc::Status::Ok, req.sessionId, toIpcSnapshot(out, imeOpen));
        } catch (const std::exception& ex) {
            sessions_.discardSession(connectionId, req.sessionId);
            if (logger_ != nullptr) {
                logger_->log(LogLevel::Error, "select_candidate_exception", {
                    {"session_id", std::to_string(req.sessionId)},
                    {"error", ex.what()},
                });
            }
            return buildErrorFrame(header.requestId, ipc::Status::InternalError, req.sessionId);
        } catch (...) {
            sessions_.discardSession(connectionId, req.sessionId);
            return buildErrorFrame(header.requestId, ipc::Status::InternalError, req.sessionId);
        }
    }

    if (type == ipc::MsgType::CommitAction) {
        ipc::CommitActionRequest req;
        if (!ipc::decodePayload(payload, req)) {
            return buildErrorFrame(header.requestId, ipc::Status::MalformedRequest);
        }
        try {
            mokz::SessionOutput out;
            bool                imeOpen = true;
            const ipc::Status st = sessions_.commitAction(connectionId, req.sessionId, req.action, out, &imeOpen);
            if (st != ipc::Status::Ok) {
                return buildErrorFrame(header.requestId, st, req.sessionId);
            }
            return buildStateResponseFrame(header.requestId, ipc::Status::Ok, req.sessionId, toIpcSnapshot(out, imeOpen));
        } catch (const std::exception& ex) {
            sessions_.discardSession(connectionId, req.sessionId);
            if (logger_ != nullptr) {
                logger_->log(LogLevel::Error, "commit_action_exception", {
                    {"session_id", std::to_string(req.sessionId)},
                    {"error", ex.what()},
                });
            }
            return buildErrorFrame(header.requestId, ipc::Status::InternalError, req.sessionId);
        } catch (...) {
            sessions_.discardSession(connectionId, req.sessionId);
            return buildErrorFrame(header.requestId, ipc::Status::InternalError, req.sessionId);
        }
    }

    return buildErrorFrame(header.requestId, ipc::Status::UnsupportedMessage);
}

} // namespace mokz::server
