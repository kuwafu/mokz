#include "mokz/ipc/pipe_server.hpp"
#include "pipe_io_win32.hpp"

#include <utility>
#include <vector>

namespace mokz::ipc {

PipeServer::PipeServer(PipeServerConfig config)
    : config_(std::move(config)) {}

PipeServer::~PipeServer() noexcept {
    stop();
}

void PipeServer::log(int level, std::string_view event, std::string_view detail) const noexcept {
    if (!config_.logCallback) return;
    try {
        config_.logCallback(level, event, detail);
    } catch (...) {}
}

HANDLE PipeServer::createPipeInstance(bool isFirstInstance, DWORD* outWinError) noexcept {
    if (outWinError) *outWinError = ERROR_SUCCESS;

    DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
    if (isFirstInstance) {
        openMode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
    }

    const DWORD pipeMode =
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;

    HANDLE h = ::CreateNamedPipeW(
        pipeNameW_.c_str(),
        openMode,
        pipeMode,
        PIPE_UNLIMITED_INSTANCES,
        config_.pipeBufferSize,
        config_.pipeBufferSize,
        kDefaultPipeWaitTimeoutMs,
        pipeSecAttr_.get());
    if (h == INVALID_HANDLE_VALUE && outWinError) {
        *outWinError = ::GetLastError();
    }
    return h;
}

bool PipeServer::start(IPipeRequestHandler& handler, std::uint32_t* outWinError) {
    if (outWinError) *outWinError = ERROR_SUCCESS;
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    handler_ = &handler;

    if (!queryCurrentProcessIdentity(serverIdentity_, outWinError)) {
        log(3, "pipe_server_identity_failed", "queryCurrentProcessIdentity failed");
        return false;
    }

    if (!pipeSecAttr_.initForPipe(serverIdentity_, outWinError)) {
        log(3, "pipe_server_sddl_failed", "ConvertStringSecurityDescriptorToSecurityDescriptorW failed");
        return false;
    }

    pipeNameW_ = !config_.pipeNameOverride.empty()
                     ? config_.pipeNameOverride
                     : serverIdentity_.pipeNameW();
    if (pipeNameW_.empty()) {
        if (outWinError) *outWinError = ERROR_INVALID_NAME;
        log(3, "pipe_server_name_invalid", "Empty pipe name");
        return false;
    }

    stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stopEvent_ == nullptr) {
        if (outWinError) *outWinError = ::GetLastError();
        pipeSecAttr_.reset();
        return false;
    }

    // 初回インスタンスは必ず FILE_FLAG_FIRST_PIPE_INSTANCE 付きで同期作成する。
    // すでに別プロセスが同名パイプを作成済み（ハイジャック等）の場合は ERROR_ACCESS_DENIED で即失敗。
    DWORD firstErr = ERROR_SUCCESS;
    HANDLE firstPipe = createPipeInstance(true, &firstErr);
    if (firstPipe == INVALID_HANDLE_VALUE) {
        if (outWinError) *outWinError = firstErr;
        log(3, "pipe_first_instance_failed",
            "CreateNamedPipeW(FILE_FLAG_FIRST_PIPE_INSTANCE) failed win32=" + std::to_string(firstErr));
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        pipeSecAttr_.reset();
        return false;
    }

    admission_.reset(ConnectionAdmissionLimits{
        config_.maxConnections,
        config_.maxConnectionsPerPid,
        config_.maxUnprivilegedConnections,
        config_.maxPendingConnections,
        config_.maxUnknownPidConnections,
    });
    stopping_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    try {
        acceptThread_ = std::thread(&PipeServer::acceptLoop, this, firstPipe);
    } catch (...) {
        ::CloseHandle(firstPipe);
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        pipeSecAttr_.reset();
        running_.store(false, std::memory_order_release);
        if (outWinError) *outWinError = ERROR_OUTOFMEMORY;
        return false;
    }

    log(1, "pipe_server_started", wideToUtf8(pipeNameW_));
    return true;
}

void PipeServer::stop() noexcept {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    stopping_.store(true, std::memory_order_release);
    if (stopEvent_ != nullptr) {
        ::SetEvent(stopEvent_);
    }

    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }

    std::unordered_map<std::uint64_t, std::thread> remaining;
    {
        std::lock_guard lock(workersMutex_);
        remaining.swap(workers_);
        finishedWorkerIds_.clear();
    }
    for (auto& [id, t] : remaining) {
        (void)id;
        if (t.joinable()) {
            t.join();
        }
    }

    if (stopEvent_ != nullptr) {
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    pipeSecAttr_.reset();
    log(1, "pipe_server_stopped", "all workers joined");
}

void PipeServer::reapFinishedWorkers() {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard lock(workersMutex_);
        if (finishedWorkerIds_.empty()) return;
        toJoin.reserve(finishedWorkerIds_.size());
        for (std::uint64_t id : finishedWorkerIds_) {
            auto it = workers_.find(id);
            if (it != workers_.end()) {
                toJoin.push_back(std::move(it->second));
                workers_.erase(it);
            }
        }
        finishedWorkerIds_.clear();
    }
    for (auto& t : toJoin) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void PipeServer::acceptLoop(HANDLE firstPipe) {
    constexpr std::size_t kSpareListeningPipes = 2;

    HANDLE acceptEvent   = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE listeningPipe = firstPipe;
    std::vector<HANDLE> sparePipes;
    sparePipes.reserve(kSpareListeningPipes);

    auto closeSparePipes = [&]() noexcept {
        for (HANDLE h : sparePipes) {
            if (h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(h);
            }
        }
        sparePipes.clear();
    };

    auto replenishSparePipes = [&]() {
        while (!stopping_.load(std::memory_order_acquire) &&
               sparePipes.size() < kSpareListeningPipes) {
            DWORD spareErr = ERROR_SUCCESS;
            HANDLE h = createPipeInstance(false, &spareErr);
            if (h == INVALID_HANDLE_VALUE) {
                log(2, "pipe_create_spare_failed", "win32=" + std::to_string(spareErr));
                break;
            }
            sparePipes.push_back(h);
        }
    };

    if (acceptEvent == nullptr) {
        log(3, "pipe_accept_event_failed", "CreateEventW failed");
        if (listeningPipe != INVALID_HANDLE_VALUE) {
            ::CloseHandle(listeningPipe);
        }
        return;
    }

    // 起動直後の複数アプリ同時接続で待ち受け 0 本の空白時間を作らないよう予備パイプを先行作成
    replenishSparePipes();

    while (!stopping_.load(std::memory_order_acquire)) {
        reapFinishedWorkers();

        if (listeningPipe == INVALID_HANDLE_VALUE) {
            if (!sparePipes.empty()) {
                listeningPipe = sparePipes.back();
                sparePipes.pop_back();
            } else {
                DWORD createErr = ERROR_SUCCESS;
                listeningPipe = createPipeInstance(false, &createErr);
                if (listeningPipe == INVALID_HANDLE_VALUE) {
                    log(3, "pipe_create_instance_failed", "win32=" + std::to_string(createErr));
                    if (::WaitForSingleObject(stopEvent_, kDefaultAcceptErrorBackoffMs) == WAIT_OBJECT_0) {
                        break;
                    }
                    continue;
                }
            }
        }
        replenishSparePipes();

        ::ResetEvent(acceptEvent);
        OVERLAPPED ov{};
        ov.hEvent = acceptEvent;

        bool connected = false;
        const BOOL res = ::ConnectNamedPipe(listeningPipe, &ov);
        if (res) {
            connected = true;
        } else {
            const DWORD err = ::GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE handles[2] = {acceptEvent, stopEvent_};
                const DWORD w = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                if (w == WAIT_OBJECT_0) {
                    DWORD dummy = 0;
                    if (::GetOverlappedResult(listeningPipe, &ov, &dummy, FALSE)) {
                        connected = true;
                    } else {
                        log(2, "pipe_connect_overlapped_failed", "win32=" + std::to_string(::GetLastError()));
                    }
                } else {
                    // stopEvent_ シグナルまたはエラー: 未完了の ConnectNamedPipe を安全回収
                    (void)::CancelIoEx(listeningPipe, &ov);
                    DWORD dummy = 0;
                    (void)::GetOverlappedResult(listeningPipe, &ov, &dummy, TRUE);
                    break;
                }
            } else {
                log(2, "pipe_connect_failed", "win32=" + std::to_string(err));
            }
        }

        if (!connected) {
            ::CloseHandle(listeningPipe);
            listeningPipe = INVALID_HANDLE_VALUE;
            continue;
        }

        HANDLE clientPipe = listeningPipe;
        listeningPipe     = INVALID_HANDLE_VALUE;

        // 接続成立直後（認証・スレッド生成前）に予備パイプを即補充し 0 本の瞬間ギャップを排除
        replenishSparePipes();

        // I-3: 総数上限および PID 別接続上限を受付直後（スレッド生成前）に検証する
        ULONG rawClientPid = 0;
        const std::uint32_t clientPid =
            ::GetNamedPipeClientProcessId(clientPipe, &rawClientPid)
                ? static_cast<std::uint32_t>(rawClientPid)
                : 0u;
        const std::uint64_t connId = nextConnectionId_.fetch_add(1, std::memory_order_relaxed);
        const AdmissionResult adm  = admission_.tryAcquireOnAccept(connId, clientPid);
        if (adm != AdmissionResult::Allowed) {
            log(2, "pipe_connection_rejected",
                "reason=" + std::string(admissionResultName(adm)) +
                " pid=" + std::to_string(clientPid));
            ::DisconnectNamedPipe(clientPipe);
            ::CloseHandle(clientPipe);
            continue;
        }

        try {
            std::lock_guard lock(workersMutex_);
            workers_.emplace(connId, std::thread(&PipeServer::workerLoop, this, connId, clientPipe));
        } catch (...) {
            admission_.release(connId);
            ::DisconnectNamedPipe(clientPipe);
            ::CloseHandle(clientPipe);
            log(3, "pipe_worker_spawn_failed", "failed to spawn worker thread");
        }
    }

    if (listeningPipe != INVALID_HANDLE_VALUE) {
        ::CloseHandle(listeningPipe);
    }
    closeSparePipes();
    ::CloseHandle(acceptEvent);
    reapFinishedWorkers();
}

void PipeServer::workerLoop(std::uint64_t connectionId, HANDLE pipeHandle) {
    HANDLE ioEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool authenticated = false;

    auto cleanup = [&]() noexcept {
        if (authenticated && handler_ != nullptr) {
            try {
                handler_->onConnectionClosed(connectionId);
            } catch (...) {}
            authenticated = false;
        }
        if (pipeHandle != INVALID_HANDLE_VALUE) {
            ::DisconnectNamedPipe(pipeHandle);
            ::CloseHandle(pipeHandle);
            pipeHandle = INVALID_HANDLE_VALUE;
        }
        if (ioEvent != nullptr) {
            ::CloseHandle(ioEvent);
            ioEvent = nullptr;
        }
        admission_.release(connectionId);
        try {
            std::lock_guard lock(workersMutex_);
            finishedWorkerIds_.push_back(connectionId);
        } catch (...) {}
    };

    if (ioEvent == nullptr) {
        log(3, "pipe_worker_event_failed", "CreateEventW failed");
        cleanup();
        return;
    }

    // ステップ 1: 未認証クライアントから最初の固定 24 byte ヘッダのみを受信する（動的確保ゼロ）。
    // Win32 の ImpersonateNamedPipeClient は最低 1 回の ReadFile 完了後に呼ぶ必要があるため、
    // ここで 24 byte を読み取った直後、ペイロード読取・処理の前に二段認証を実行する。
    std::uint8_t                 firstHdrBuf[kFrameHeaderSize] = {};
    detail::SteadyClock::time_point firstDeadline{};
    DWORD                        winErr = ERROR_SUCCESS;

    const detail::PipeIoStatus firstReadSt = detail::overlappedReadExact(
        pipeHandle, ioEvent, stopEvent_,
        firstHdrBuf, kFrameHeaderSize,
        config_.initialAuthTimeoutMs,
        config_.initialAuthTimeoutMs,
        &firstDeadline, &winErr);
    if (firstReadSt != detail::PipeIoStatus::Ok) {
        if (firstReadSt == detail::PipeIoStatus::Timeout) {
            log(2, "pipe_initial_auth_timeout", "conn=" + std::to_string(connectionId));
        }
        cleanup();
        return;
    }

    // ステップ 2: サーバー側二段認証（ImpersonateNamedPipeClient + OpenThreadToken）
    VerifiedClientInfo clientInfo;
    std::uint32_t authWinErr = 0;
    if (!verifyConnectedPipeClient(pipeHandle, serverIdentity_, &clientInfo, &authWinErr)) {
        log(2, "pipe_client_auth_rejected",
            "conn=" + std::to_string(connectionId) + " win32=" + std::to_string(authWinErr));
        cleanup();
        return;
    }

    // ステップ 2.5 (I-3): AppContainer / Low IL クォータおよび認証後 PID 上限を検証する
    const AdmissionResult promo = admission_.tryPromoteAuthenticated(connectionId, clientInfo);
    if (promo != AdmissionResult::Allowed) {
        log(2, "pipe_client_quota_rejected",
            "conn=" + std::to_string(connectionId) +
            " pid=" + std::to_string(clientInfo.clientPid) +
            " reason=" + std::string(admissionResultName(promo)) +
            " ac=" + std::string(clientInfo.isAppContainer ? "true" : "false") +
            " il=" + std::to_string(clientInfo.integrityRid));
        cleanup();
        return;
    }

    authenticated = true;
    log(1, "pipe_client_authenticated",
        "conn=" + std::to_string(connectionId) +
        " pid=" + std::to_string(clientInfo.clientPid) +
        " ac=" + std::string(clientInfo.isAppContainer ? "true" : "false"));

    try {
        handler_->onConnectionOpened(connectionId, clientInfo);
    } catch (...) {
        cleanup();
        return;
    }

    // ステップ 3: 初回フレームの検証＋ペイロード受信から、以降のフレームループを実行
    bool firstFrame = true;
    while (!stopping_.load(std::memory_order_acquire)) {
        FrameHeader               hdr;
        std::vector<std::uint8_t> payload;
        HeaderError               hdrErr = HeaderError::None;
        DWORD                     ioErr  = ERROR_SUCCESS;
        detail::PipeIoStatus      readSt = detail::PipeIoStatus::Ok;

        if (firstFrame) {
            firstFrame = false;
            readSt = detail::readPayloadForHeader(
                pipeHandle, ioEvent, stopEvent_,
                firstHdrBuf, firstDeadline,
                hdr, payload, &hdrErr, &ioErr);
        } else {
            // H5: アクティブセッション保持中は 60 秒周期でセッション有無を再確認しつつ待機を継続し
            // （長時間放置した通常のメモ帳等を誤切断しない）、TTL 回収後は sessionlessIdleTimeoutMs で
            // 接続スロットを回収する。1 バイト以上受信後のフレーム途切れは frameTimeoutMs (2 秒) で切断する。
            bool partialFrame = false;
            bool gotFrame = false;
            while (!stopping_.load(std::memory_order_acquire)) {
                bool hasSession = false;
                try {
                    hasSession = handler_->hasActiveSession(connectionId);
                } catch (...) {
                    hasSession = false;
                }
                const DWORD firstByteTimeoutMs = hasSession
                    ? static_cast<DWORD>(kDefaultActiveSessionPollMs)
                    : (config_.sessionlessIdleTimeoutMs == 0
                           ? INFINITE
                           : static_cast<DWORD>(config_.sessionlessIdleTimeoutMs));
                readSt = detail::readFrame(
                    pipeHandle, ioEvent, stopEvent_,
                    firstByteTimeoutMs,
                    config_.frameTimeoutMs,
                    hdr, payload, &hdrErr, &ioErr, &partialFrame);
                if (readSt == detail::PipeIoStatus::Timeout && !partialFrame && hasSession) {
                    continue;
                }
                gotFrame = (readSt == detail::PipeIoStatus::Ok);
                break;
            }
            if (!gotFrame && readSt == detail::PipeIoStatus::Ok) {
                break;
            }
        }

        if (readSt != detail::PipeIoStatus::Ok) {
            if (readSt == detail::PipeIoStatus::ProtocolError) {
                log(2, "pipe_frame_header_invalid",
                    "conn=" + std::to_string(connectionId) + " err=" + std::string(headerErrorName(hdrErr)));
            } else if (readSt == detail::PipeIoStatus::Timeout) {
                bool hasSessionNow = false;
                try {
                    hasSessionNow = handler_->hasActiveSession(connectionId);
                } catch (...) {
                    hasSessionNow = false;
                }
                log(2,
                    hasSessionNow ? "pipe_frame_read_timeout" : "pipe_sessionless_idle_timeout",
                    "conn=" + std::to_string(connectionId));
            }
            break;
        }

        bool requestShutdown = false;
        std::vector<std::uint8_t> response;
        try {
            response = handler_->handleMessage(connectionId, hdr, payload, requestShutdown);
        } catch (...) {
            log(3, "pipe_handler_uncaught_exception", "conn=" + std::to_string(connectionId));
            break;
        }

        auto notifyShutdown = [&]() {
            log(1, "pipe_shutdown_requested", "conn=" + std::to_string(connectionId));
            if (config_.onShutdownRequested) {
                try {
                    config_.onShutdownRequested();
                } catch (...) {}
            }
        };

        if (response.empty()) {
            if (requestShutdown) {
                notifyShutdown();
            }
            break;
        }

        const detail::PipeIoStatus writeSt = detail::overlappedWriteAll(
            pipeHandle, ioEvent, stopEvent_,
            response.data(), response.size(),
            config_.frameTimeoutMs, &ioErr);
        if (writeSt != detail::PipeIoStatus::Ok) {
            log(2, "pipe_frame_write_failed",
                "conn=" + std::to_string(connectionId) + " win32=" + std::to_string(ioErr));
        }

        if (requestShutdown) {
            notifyShutdown();
            break;
        }

        if (writeSt != detail::PipeIoStatus::Ok) {
            break;
        }
    }

    cleanup();
}

} // namespace mokz::ipc
