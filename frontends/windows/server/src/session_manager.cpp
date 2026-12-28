#include "mokz/server/session_manager.hpp"
#include "mokz/input/kana_utils.hpp"

#include <algorithm>
#include <limits>
#include <vector>

namespace mokz::server {

namespace {

bool canAppendPausedPreedit(size_t curBytes,
                            size_t curChars,
                            size_t addBytes,
                            size_t addChars) noexcept {
    if (addBytes > mokz::kMaxPausedPreeditBytes ||
        curBytes > mokz::kMaxPausedPreeditBytes - addBytes) {
        return false;
    }
    if (addChars > mokz::kMaxPausedPreeditChars ||
        curChars > mokz::kMaxPausedPreeditChars - addChars) {
        return false;
    }
    return true;
}

std::string truncatePausedPreedit(std::string_view text) {
    size_t pos   = 0;
    size_t chars = 0;
    while (pos < text.size() && chars < mokz::kMaxPausedPreeditChars) {
        const size_t step = mokz::KanaUtils::nextUtf8Step(text, pos);
        if (step == 0u || pos + step > mokz::kMaxPausedPreeditBytes) break;
        pos += step;
        ++chars;
    }
    return std::string(text.substr(0, pos));
}

std::string joinPreeditSegments(const mokz::SessionOutput& out) {
    std::string s;
    for (const auto& seg : out.preeditSegments) {
        s += seg.text;
    }
    return s;
}

mokz::SessionOutput buildPausedSnapshot(const std::string& preedit,
                                          int charPos,
                                          bool consumed,
                                          std::string committedText = {}) {
    mokz::SessionOutput out;
    out.consumed       = consumed;
    out.mode           = mokz::ImeMode::INPUTTING;
    out.hasComposition = !preedit.empty();
    out.committedText  = std::move(committedText);
    if (!preedit.empty()) {
        const int totalChars = static_cast<int>(mokz::KanaUtils::countUtf8Chars(preedit));
        const int safePos    = std::clamp(charPos, 0, totalChars);
        out.charPos           = safePos;
        out.preeditCursorByte = static_cast<int>(
            mokz::KanaUtils::charIndexToByteOffset(preedit, safePos));
        out.preeditSegments.push_back({preedit, mokz::PreeditStyle::Underline});
    }
    return out;
}

bool wouldConsumePausedKey(const mokz::KeyEvent& ev) noexcept {
    if (ev.hasCtrl() || ev.hasAlt()) return false;
    switch (ev.code) {
    case mokz::KeyCode::PrintableAscii:
    case mokz::KeyCode::Space:
    case mokz::KeyCode::BackSpace:
    case mokz::KeyCode::Delete:
    case mokz::KeyCode::Left:
    case mokz::KeyCode::Right:
    case mokz::KeyCode::Enter:
    case mokz::KeyCode::Escape:
        return true;
    default:
        return false;
    }
}

mokz::SessionOutput handlePausedKeyEvent(std::string& preedit,
                                           int& charPos,
                                           const mokz::KeyEvent& ev) {
    if (!wouldConsumePausedKey(ev)) {
        return buildPausedSnapshot(preedit, charPos, false);
    }

    const int totalChars = static_cast<int>(mokz::KanaUtils::countUtf8Chars(preedit));
    charPos              = std::clamp(charPos, 0, totalChars);

    if (ev.code == mokz::KeyCode::PrintableAscii || ev.code == mokz::KeyCode::Space) {
        // I-4: 一時停止プレエディットの上限超過時は入力を安全に拒否する
        if (!canAppendPausedPreedit(preedit.size(), static_cast<size_t>(totalChars), 1u, 1u)) {
            return buildPausedSnapshot(preedit, charPos, true);
        }
        const char ch       = (ev.code == mokz::KeyCode::Space) ? ' ' : ev.ascii;
        const char buf[2]   = {ch, '\0'};
        preedit             = mokz::KanaUtils::insertAtUtf8Char(preedit, charPos, std::string_view(buf, 1));
        ++charPos;
        return buildPausedSnapshot(preedit, charPos, true);
    }

    if (ev.code == mokz::KeyCode::BackSpace) {
        if (charPos > 0) {
            mokz::KanaUtils::eraseUtf8CharAt(preedit, charPos - 1);
            --charPos;
        }
        return buildPausedSnapshot(preedit, charPos, true);
    }

    if (ev.code == mokz::KeyCode::Delete) {
        if (charPos < totalChars) {
            mokz::KanaUtils::eraseUtf8CharAt(preedit, charPos);
        }
        return buildPausedSnapshot(preedit, charPos, true);
    }

    if (ev.code == mokz::KeyCode::Left || ev.code == mokz::KeyCode::Right) {
        charPos = std::clamp(charPos + (ev.code == mokz::KeyCode::Right ? 1 : -1), 0, totalChars);
        return buildPausedSnapshot(preedit, charPos, true);
    }

    if (ev.code == mokz::KeyCode::Enter) {
        std::string committed = std::move(preedit);
        preedit.clear();
        charPos = 0;
        return buildPausedSnapshot(preedit, charPos, true, std::move(committed));
    }

    // Escape
    preedit.clear();
    charPos = 0;
    return buildPausedSnapshot(preedit, charPos, true);
}

} // namespace

SessionManager::SessionManager(mokz::EngineRuntime& runtime, SessionManagerConfig config)
    : runtime_(runtime), config_(config) {
    std::uint64_t seed = static_cast<std::uint64_t>(
        Clock::now().time_since_epoch().count());
    seed ^= reinterpret_cast<std::uintptr_t>(this);
    try {
        std::random_device rd;
        seed ^= (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    } catch (...) {}
    fallbackRng_.seed(seed);
}

std::shared_ptr<SessionManager::ConnectionSlot>
SessionManager::getOrCreateConnectionLocked(std::uint64_t connectionId) {
    auto it = connections_.find(connectionId);
    if (it != connections_.end()) {
        return it->second;
    }
    auto slot = std::make_shared<ConnectionSlot>();
    slot->connectionId = connectionId;
    connections_.emplace(connectionId, slot);
    return slot;
}

std::uint64_t SessionManager::generateSessionIdLocked() {
    auto nextRandom64 = [&]() -> std::uint64_t {
        try {
            std::random_device rd;
            const std::uint64_t hi = static_cast<std::uint64_t>(rd());
            const std::uint64_t lo = static_cast<std::uint64_t>(rd());
            return (hi << 32) | lo;
        } catch (...) {
            return fallbackRng_();
        }
    };

    for (int attempt = 0; attempt < 64; ++attempt) {
        const std::uint64_t id = nextRandom64();
        if (id != 0 && sessions_.find(id) == sessions_.end()) {
            return id;
        }
    }

    // 極端にまれなフォールバック
    std::uint64_t id = fallbackRng_();
    while (id == 0 || sessions_.find(id) != sessions_.end()) {
        ++id;
    }
    return id;
}

void SessionManager::registerConnection(std::uint64_t connectionId) {
    std::lock_guard lock(mutex_);
    (void)getOrCreateConnectionLocked(connectionId);
}

void SessionManager::registerConnection(std::uint64_t connectionId,
                                        const ipc::VerifiedClientInfo& client) {
    std::lock_guard lock(mutex_);
    auto slot = getOrCreateConnectionLocked(connectionId);
    slot->isUnprivileged = client.isUnprivileged();
    slot->verifiedPid    = client.clientPid;
}

void SessionManager::releaseUnprivilegedQuotaLocked(const SessionEntry& entry) noexcept {
    if (!entry.isUnprivileged) return;
    if (unprivilegedSessionCount_ > 0) {
        --unprivilegedSessionCount_;
    }
    auto pit = unprivilegedPidSessions_.find(entry.quotaPid);
    if (pit != unprivilegedPidSessions_.end()) {
        if (pit->second <= 1u) {
            unprivilegedPidSessions_.erase(pit);
        } else {
            --pit->second;
        }
    }
}

std::size_t SessionManager::destroyConnectionSessions(std::uint64_t connectionId) {
    std::shared_ptr<ConnectionSlot>                connSlot;
    std::vector<std::shared_ptr<SessionEntry>>     removed;

    {
        std::lock_guard lock(mutex_);
        auto cit = connections_.find(connectionId);
        if (cit != connections_.end()) {
            connSlot = std::move(cit->second);
            connections_.erase(cit);
        }

        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (it->second->connectionId == connectionId) {
                releaseUnprivilegedQuotaLocked(*it->second);
                removed.push_back(std::move(it->second));
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
        if (connSlot) {
            connSlot->sessionCount = 0;
        }
    }

    const std::size_t count = removed.size();
    if (connSlot) {
        // この接続の実行ロックを取ってから全 MokzSession を破棄し、その後 EngineWorkspace を解放する
        std::lock_guard execLock(connSlot->execMutex);
        removed.clear();
    } else {
        removed.clear();
    }
    connSlot.reset();
    return count;
}

ipc::Status SessionManager::createSession(std::uint64_t connectionId,
                                          const ipc::CreateSessionRequest& req,
                                          std::uint64_t& outSessionId,
                                          mokz::SessionOutput& outInitialSnapshot,
                                          bool* outImeOpen) {
    outSessionId       = 0;
    outInitialSnapshot = mokz::SessionOutput{};
    if (outImeOpen) *outImeOpen = true;

    std::shared_ptr<ConnectionSlot> connSlot;
    {
        std::lock_guard lock(mutex_);
        if (sessions_.size() >= config_.maxTotalSessions) {
            return ipc::Status::SessionLimitExceeded;
        }
        connSlot = getOrCreateConnectionLocked(connectionId);
        if (connSlot->sessionCount >= config_.maxSessionsPerConnection) {
            return ipc::Status::SessionLimitExceeded;
        }

        const bool unprivileged = connSlot->isUnprivileged;
        const std::uint32_t quotaPid = (connSlot->verifiedPid != 0) ? connSlot->verifiedPid : req.clientPid;
        if (unprivileged) {
            if (config_.maxUnprivilegedTotalSessions == 0 ||
                unprivilegedSessionCount_ >= config_.maxUnprivilegedTotalSessions) {
                return ipc::Status::SessionLimitExceeded;
            }
            const auto pit = unprivilegedPidSessions_.find(quotaPid);
            const std::size_t pidCount = (pit != unprivilegedPidSessions_.end()) ? pit->second : 0u;
            if (config_.maxUnprivilegedSessionsPerPid == 0 ||
                pidCount >= config_.maxUnprivilegedSessionsPerPid) {
                return ipc::Status::SessionLimitExceeded;
            }
        }

        auto entry            = std::make_shared<SessionEntry>();
        entry->sessionId      = generateSessionIdLocked();
        entry->connectionId   = connectionId;
        entry->clientPid      = req.clientPid;
        entry->quotaPid       = quotaPid;
        entry->isUnprivileged = unprivileged;
        entry->clientArch     = req.clientArch;
        entry->clientName     = req.clientName;
        entry->owner          = connSlot;
        entry->session        = std::make_unique<mokz::MokzSession>(
            runtime_, connSlot->workspace, mokz::FrontendCapabilities::windowsTsfGrid());
        entry->lastActive     = Clock::now();

        outSessionId       = entry->sessionId;
        outInitialSnapshot = entry->session->snapshot(false);

        sessions_.emplace(entry->sessionId, std::move(entry));
        ++connSlot->sessionCount;
        if (unprivileged) {
            ++unprivilegedSessionCount_;
            ++unprivilegedPidSessions_[quotaPid];
        }
    }

    return ipc::Status::Ok;
}

ipc::Status SessionManager::destroySession(std::uint64_t connectionId, std::uint64_t sessionId) {
    std::shared_ptr<SessionEntry> entry;
    {
        std::lock_guard lock(mutex_);
        auto it = sessions_.find(sessionId);
        if (it == sessions_.end() || it->second->connectionId != connectionId) {
            return ipc::Status::UnknownSession;
        }
        entry = std::move(it->second);
        sessions_.erase(it);
        releaseUnprivilegedQuotaLocked(*entry);
        if (entry->owner && entry->owner->sessionCount > 0) {
            --entry->owner->sessionCount;
        }
    }

    if (entry && entry->owner) {
        auto owner = entry->owner;
        std::lock_guard execLock(owner->execMutex);
        entry.reset();
    }
    return ipc::Status::Ok;
}

void SessionManager::discardSession(std::uint64_t connectionId, std::uint64_t sessionId) {
    (void)destroySession(connectionId, sessionId);
}

template <class Fn>
ipc::Status SessionManager::withSession(std::uint64_t connectionId, std::uint64_t sessionId, Fn&& fn) {
    std::shared_ptr<SessionEntry> entry;
    {
        std::lock_guard lock(mutex_);
        auto it = sessions_.find(sessionId);
        if (it == sessions_.end() || it->second->connectionId != connectionId) {
            return ipc::Status::UnknownSession;
        }
        entry = it->second;
        ++entry->inFlight;
        entry->lastActive = Clock::now();
    }

    struct InFlightGuard {
        SessionManager*               self;
        std::shared_ptr<SessionEntry> entry;
        ~InFlightGuard() noexcept {
            std::lock_guard lock(self->mutex_);
            if (entry->inFlight > 0) {
                --entry->inFlight;
            }
            entry->lastActive = Clock::now();
        }
    } guard{this, entry};

    // SessionManager::mutex_ を解放した状態で接続専用 execMutex のみ取得するため、
    // 他接続の変換とは完全に並列実行される。
    std::lock_guard execLock(entry->owner->execMutex);
    fn(*entry);
    return ipc::Status::Ok;
}

ipc::Status SessionManager::testKeyEvent(std::uint64_t connectionId,
                                         std::uint64_t sessionId,
                                         const mokz::KeyEvent& ev,
                                         mokz::SessionOutput& outSnapshot,
                                         bool* outImeOpen) {
    outSnapshot = mokz::SessionOutput{};
    return withSession(connectionId, sessionId, [&](SessionEntry& e) {
        if (outImeOpen) *outImeOpen = e.imeOpen;
        if (!e.imeOpen) {
            if (!e.pausedPreedit.empty()) {
                outSnapshot = buildPausedSnapshot(e.pausedPreedit, e.pausedCharPos, wouldConsumePausedKey(ev));
            } else {
                outSnapshot = mokz::SessionOutput{};
            }
            return;
        }
        const bool consumed = e.session->wouldConsume(ev);
        outSnapshot         = e.session->snapshot(consumed);
    });
}

ipc::Status SessionManager::handleKeyEvent(std::uint64_t connectionId,
                                           std::uint64_t sessionId,
                                           const mokz::KeyEvent& ev,
                                           mokz::SessionOutput& outSnapshot,
                                           bool* outImeOpen) {
    outSnapshot = mokz::SessionOutput{};
    return withSession(connectionId, sessionId, [&](SessionEntry& e) {
        if (outImeOpen) *outImeOpen = e.imeOpen;
        if (!e.imeOpen) {
            if (!e.pausedPreedit.empty()) {
                outSnapshot = handlePausedKeyEvent(e.pausedPreedit, e.pausedCharPos, ev);
            } else {
                outSnapshot = mokz::SessionOutput{};
            }
            return;
        }
        outSnapshot = e.session->handleKeyEvent(ev);
    });
}

ipc::Status SessionManager::selectCandidate(std::uint64_t connectionId,
                                            std::uint64_t sessionId,
                                            std::uint32_t index,
                                            mokz::SessionOutput& outSnapshot,
                                            bool* outImeOpen) {
    outSnapshot = mokz::SessionOutput{};
    if (index > static_cast<std::uint32_t>((std::numeric_limits<int>::max)())) {
        return ipc::Status::MalformedRequest;
    }
    return withSession(connectionId, sessionId, [&](SessionEntry& e) {
        if (outImeOpen) *outImeOpen = e.imeOpen;
        outSnapshot = e.session->selectCandidate(static_cast<int>(index));
    });
}

ipc::Status SessionManager::commitAction(std::uint64_t connectionId,
                                         std::uint64_t sessionId,
                                         ipc::CommitActionKind action,
                                         mokz::SessionOutput& outSnapshot,
                                         bool* outImeOpen) {
    outSnapshot = mokz::SessionOutput{};
    return withSession(connectionId, sessionId, [&](SessionEntry& e) {
        switch (action) {
        case ipc::CommitActionKind::Commit:
            if (!e.imeOpen && !e.pausedPreedit.empty()) {
                std::string committed = std::move(e.pausedPreedit);
                e.pausedPreedit.clear();
                e.pausedCharPos = 0;
                outSnapshot = e.session->snapshot(true, std::move(committed));
            } else {
                outSnapshot = e.session->commitOnDeactivate();
            }
            break;
        case ipc::CommitActionKind::Cancel:
            e.pausedPreedit.clear();
            e.pausedCharPos = 0;
            outSnapshot = e.session->reset();
            break;
        case ipc::CommitActionKind::QueryState:
            if (!e.imeOpen && !e.pausedPreedit.empty()) {
                outSnapshot = buildPausedSnapshot(e.pausedPreedit, e.pausedCharPos, false);
            } else {
                outSnapshot = e.session->snapshot(false);
            }
            break;
        case ipc::CommitActionKind::SetImeOpen:
            if (!e.imeOpen) {
                e.imeOpen = true;
                if (!e.pausedPreedit.empty()) {
                    e.session->restoreInputtingText(std::move(e.pausedPreedit), e.pausedCharPos);
                    e.pausedPreedit.clear();
                    e.pausedCharPos = 0;
                }
            } else if (e.session->tempAsciiMode()) {
                e.session->exitTempAsciiMode();
            }
            outSnapshot = e.session->snapshot(false);
            break;
        case ipc::CommitActionKind::SetImeClose:
            if (e.imeOpen) {
                e.imeOpen = false;
                if (e.session->hasComposition()) {
                    e.session->flushPending();
                    const mokz::SessionOutput snap = e.session->snapshot(false);
                    const std::string inner = joinPreeditSegments(snap);
                    e.pausedPreedit         = truncatePausedPreedit(inner);
                    // 半角英数モードへ切替後は生の ASCII を常に末尾（一番右）へ追記できるようにする
                    e.pausedCharPos = static_cast<int>(mokz::KanaUtils::countUtf8Chars(e.pausedPreedit));
                    (void)e.session->reset();
                } else {
                    // #47: IME OFF 遷移時に未確定がなくても単発 Undo をクリアし、OFF→ON 往復での復活を防ぐ
                    e.session->clearLastCommit();
                }
            }
            if (!e.pausedPreedit.empty()) {
                outSnapshot = buildPausedSnapshot(e.pausedPreedit, e.pausedCharPos, false);
            } else {
                outSnapshot = e.session->snapshot(false);
            }
            break;
        }
        if (outImeOpen) *outImeOpen = e.imeOpen;
        if (!e.session->hasComposition() && e.pausedPreedit.empty()) {
            const mokz::KeymapProfile target = runtime_.activeProfile();
            if (e.session->profile() != target) {
                e.session->setProfile(target);
            }
            const bool targetCommitOnMove = runtime_.config().commitOnSegmentMove;
            if (e.session->commitOnSegmentMove() != targetCommitOnMove) {
                e.session->setCommitOnSegmentMove(targetCommitOnMove);
            }
        }
    });
}

std::size_t SessionManager::syncIdleSessionProfiles(mokz::KeymapProfile targetProfile,
                                                    bool* outAnyDeferred) {
    if (outAnyDeferred) *outAnyDeferred = false;

    std::vector<std::shared_ptr<SessionEntry>> snapshot;
    {
        std::lock_guard lock(mutex_);
        snapshot.reserve(sessions_.size());
        for (const auto& [_, entry] : sessions_) {
            if (entry) {
                snapshot.push_back(entry);
            }
        }
    }

    std::size_t updated  = 0;
    bool        deferred = false;
    const bool  targetCommitOnMove = runtime_.config().commitOnSegmentMove;
    for (const auto& entry : snapshot) {
        if (!entry || !entry->owner) continue;
        std::lock_guard execLock(entry->owner->execMutex);
        if (!entry->session ||
            (entry->session->profile() == targetProfile &&
             entry->session->commitOnSegmentMove() == targetCommitOnMove)) {
            continue;
        }
        if (!entry->session->hasComposition() && entry->pausedPreedit.empty()) {
            entry->session->setProfile(targetProfile);
            entry->session->setCommitOnSegmentMove(targetCommitOnMove);
            ++updated;
        } else {
            deferred = true;
        }
    }

    if (outAnyDeferred) *outAnyDeferred = deferred;
    return updated;
}

std::size_t SessionManager::reapIdleSessions(Clock::time_point now) {
    if (config_.idleTtl.count() <= 0) return 0;

    std::vector<std::shared_ptr<SessionEntry>> expired;
    {
        std::lock_guard lock(mutex_);
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            auto& entry = it->second;
            if (entry->inFlight == 0 && (now - entry->lastActive) >= config_.idleTtl) {
                releaseUnprivilegedQuotaLocked(*entry);
                if (entry->owner && entry->owner->sessionCount > 0) {
                    --entry->owner->sessionCount;
                }
                expired.push_back(std::move(entry));
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // mutex_ の外で破棄する（各 entry は owner を保持しているため workspace 寿命は安全）
    const std::size_t count = expired.size();
    expired.clear();
    return count;
}

void SessionManager::clearAll() {
    std::unordered_map<std::uint64_t, std::shared_ptr<SessionEntry>>   oldSessions;
    std::unordered_map<std::uint64_t, std::shared_ptr<ConnectionSlot>> oldConns;
    {
        std::lock_guard lock(mutex_);
        oldSessions.swap(sessions_);
        oldConns.swap(connections_);
        unprivilegedPidSessions_.clear();
        unprivilegedSessionCount_ = 0;
    }
    // 必ずセッションを先に破棄し、その後接続ワークスペースを破棄する
    oldSessions.clear();
    oldConns.clear();
}

std::uint32_t SessionManager::activeSessionCount() const noexcept {
    std::lock_guard lock(mutex_);
    return static_cast<std::uint32_t>(sessions_.size());
}

std::uint32_t SessionManager::activeConnectionCount() const noexcept {
    std::lock_guard lock(mutex_);
    return static_cast<std::uint32_t>(connections_.size());
}

std::uint32_t SessionManager::unprivilegedSessionCount() const noexcept {
    std::lock_guard lock(mutex_);
    return static_cast<std::uint32_t>(unprivilegedSessionCount_);
}

std::uint32_t SessionManager::unprivilegedPidSessionCount(std::uint32_t pid) const {
    std::lock_guard lock(mutex_);
    auto it = unprivilegedPidSessions_.find(pid);
    return it != unprivilegedPidSessions_.end() ? static_cast<std::uint32_t>(it->second) : 0u;
}

bool SessionManager::hasActiveSessionForConnection(std::uint64_t connectionId) const noexcept {
    std::lock_guard lock(mutex_);
    auto it = connections_.find(connectionId);
    return it != connections_.end() && it->second && it->second->sessionCount > 0;
}

} // namespace mokz::server
