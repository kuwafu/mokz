#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <knownfolders.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include "mokz/engine_runtime.hpp"
#include "mokz/ipc/pipe_names.hpp"
#include "mokz/ipc/pipe_security.hpp"
#include "mokz/ipc/pipe_server.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/server/server_dispatcher.hpp"
#include "mokz/server/session_manager.hpp"
#include "mokz/server/structured_logger.hpp"
#include "tray_icon.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr wchar_t  kServerWindowClass[]  = L"MokzConversionServerWindowV1";
constexpr UINT     kMsgAppShutdown       = WM_APP + 1;
constexpr UINT_PTR kMaintenanceTimerId   = 1;
constexpr UINT     kMaintenanceTickMs    = 1000;
constexpr int      kReapIntervalTicks    = 30;

struct ServerCliOptions {
    std::filesystem::path dataDir;
    std::filesystem::path userDataDir;
    std::filesystem::path logDir;
    std::wstring          pipeNameOverride;
    std::uint32_t         idleTtlSec       = 1800;
    std::uint32_t         historyFlushSec  = 5;
    bool                  debugLog         = false;
};

std::uint32_t parseUint32Or(const wchar_t* s, std::uint32_t fallback) noexcept {
    if (s == nullptr || *s == L'\0') return fallback;
    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long v = std::wcstoul(s, &end, 10);
    if (errno == ERANGE || end == s || *end != L'\0' ||
        v > (std::numeric_limits<std::uint32_t>::max)()) {
        return fallback;
    }
    return static_cast<std::uint32_t>(v);
}

ServerCliOptions parseCommandLine() {
    ServerCliOptions opt;
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr) return opt;

    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--data-dir" && i + 1 < argc) {
            opt.dataDir = std::filesystem::path(argv[++i]);
        } else if (arg == L"--user-data-dir" && i + 1 < argc) {
            opt.userDataDir = std::filesystem::path(argv[++i]);
        } else if (arg == L"--log-dir" && i + 1 < argc) {
            opt.logDir = std::filesystem::path(argv[++i]);
        } else if (arg == L"--pipe-name" && i + 1 < argc) {
            opt.pipeNameOverride = argv[++i];
        } else if (arg == L"--idle-ttl-sec" && i + 1 < argc) {
            opt.idleTtlSec = parseUint32Or(argv[++i], opt.idleTtlSec);
        } else if (arg == L"--history-flush-sec" && i + 1 < argc) {
            opt.historyFlushSec = parseUint32Or(argv[++i], opt.historyFlushSec);
        } else if (arg == L"--debug-log") {
            opt.debugLog = true;
        }
    }

    ::LocalFree(argv);
    return opt;
}

std::filesystem::path executableDirectory() {
    std::wstring buf(32768, L'\0');
    const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) return {};
    buf.resize(len);
    return std::filesystem::path(std::move(buf)).parent_path();
}

std::filesystem::path programDataDirectory() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &raw)) && raw != nullptr) {
        std::filesystem::path p(raw);
        ::CoTaskMemFree(raw);
        return p;
    }
    return {};
}

std::filesystem::path envVarPath(const wchar_t* name) {
    const DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0 || needed > 32768) return {};
    std::wstring buf(needed, L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, buf.data(), needed);
    if (written == 0 || written >= needed) return {};
    buf.resize(written);
    return std::filesystem::path(std::move(buf));
}

std::filesystem::path resolveServerConfigPath(const ServerCliOptions& opt,
                                              const std::filesystem::path& userDataDir) {
    if (auto envCfg = envVarPath(L"MOKZ_CONFIG_PATH"); !envCfg.empty()) {
        return envCfg;
    }
    if (!opt.userDataDir.empty()) {
        return userDataDir / L"config.ini";
    }
    return mokz::resolveDefaultConfigPath();
}

std::filesystem::path resolveServerUserDictPath(const ServerCliOptions& opt,
                                                const std::filesystem::path& userDataDir) {
    if (!opt.userDataDir.empty()) {
        return userDataDir / L"user_dict.tsv";
    }
    return mokz::resolveDefaultUserDictPath();
}

bool directoryHasModels(const std::filesystem::path& dir) noexcept {
    if (dir.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / L"dict.bin", ec) &&
           std::filesystem::is_regular_file(dir / L"kenlm.binary", ec) &&
           std::filesystem::is_regular_file(dir / L"reranker.bin", ec);
}

std::filesystem::path discoverDataDirectory(const ServerCliOptions& opt,
                                            const std::filesystem::path& userDataDir,
                                            std::vector<std::filesystem::path>& outSearched) {
    outSearched.clear();
    auto addCandidate = [&](const std::filesystem::path& p) {
        if (!p.empty()) outSearched.push_back(p);
    };

    if (!opt.dataDir.empty()) {
        addCandidate(opt.dataDir);
    }
    if (auto envDir = envVarPath(L"MOKZ_DATA_DIR"); !envDir.empty()) {
        addCandidate(envDir);
    }
    const auto exeDir = executableDirectory();
    if (!exeDir.empty()) {
        addCandidate(exeDir / L"data");
        addCandidate(exeDir);
    }
    if (auto progData = programDataDirectory(); !progData.empty()) {
        addCandidate(progData / L"Mokz" / L"data");
        addCandidate(progData / L"Mokz");
    }
    if (!userDataDir.empty()) {
        addCandidate(userDataDir / L"data");
    }

    for (const auto& candidate : outSearched) {
        if (directoryHasModels(candidate)) {
            return candidate;
        }
    }
    return {};
}

class PipeHandlerAdapter final : public mokz::ipc::IPipeRequestHandler {
public:
    explicit PipeHandlerAdapter(mokz::server::ServerDispatcher& dispatcher)
        : dispatcher_(dispatcher) {}

    void onConnectionOpened(std::uint64_t connectionId,
                            const mokz::ipc::VerifiedClientInfo& client) override {
        dispatcher_.onConnectionOpened(connectionId, client);
    }

    void onConnectionClosed(std::uint64_t connectionId) override {
        dispatcher_.onConnectionClosed(connectionId);
    }

    bool hasActiveSession(std::uint64_t connectionId) const override {
        return dispatcher_.hasActiveSession(connectionId);
    }

    std::vector<std::uint8_t> handleMessage(std::uint64_t connectionId,
                                            const mokz::ipc::FrameHeader& header,
                                            const std::vector<std::uint8_t>& payload,
                                            bool& outRequestShutdown) override {
        return dispatcher_.handleMessage(connectionId, header, payload, outRequestShutdown);
    }

private:
    mokz::server::ServerDispatcher& dispatcher_;
};

struct ServerWindowContext {
    mokz::server::StructuredLogger* logger          = nullptr;
    mokz::server::SessionManager*   sessions        = nullptr;
    mokz::server::ServerDispatcher* dispatcher      = nullptr;
    mokz::ipc::PipeServer*          pipeServer      = nullptr;
    mokz::server::TrayIcon*         trayIcon        = nullptr;
    HANDLE                          readyEvent      = nullptr;
    std::chrono::milliseconds       historyDebounce{5000};
    int                             tickCounter     = 0;
    std::atomic<bool>               shutdownStarted{false};

    void beginShutdown(const char* reason) noexcept {
        if (shutdownStarted.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (logger != nullptr) {
            logger->log(mokz::server::LogLevel::Info, "server_shutdown_begin", {
                {"reason", reason},
            });
        }
        if (readyEvent != nullptr) {
            ::ResetEvent(readyEvent);
        }
        if (trayIcon != nullptr) {
            trayIcon->beginShutdown();
        }
        if (dispatcher != nullptr) {
            dispatcher->markShuttingDown();
        }
        if (pipeServer != nullptr) {
            pipeServer->stop();
        }
        if (dispatcher != nullptr) {
            dispatcher->flushHistoryNow();
        }
        if (sessions != nullptr) {
            sessions->clearAll();
        }
    }
};

LRESULT CALLBACK serverWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* ctx = reinterpret_cast<ServerWindowContext*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (ctx != nullptr && ctx->trayIcon != nullptr) {
        const UINT tbCreated = ctx->trayIcon->taskbarCreatedMessage();
        if (tbCreated != 0u && msg == tbCreated) {
            ctx->trayIcon->recreate();
            return 0;
        }
    }

    switch (msg) {
    case WM_NCCREATE: {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }

    case mokz::server::TrayIcon::kCallbackMessage:
        if (ctx != nullptr && ctx->trayIcon != nullptr) {
            ctx->trayIcon->handleCallbackMessage(wParam, lParam);
        }
        return 0;

    case WM_TIMER: {
        if (ctx != nullptr && wParam == kMaintenanceTimerId) {
            if (ctx->dispatcher != nullptr) {
                (void)ctx->dispatcher->reloadConfigIfChanged();
                ctx->dispatcher->flushHistoryIfDue(ctx->historyDebounce);
            }
            ++ctx->tickCounter;
            if (ctx->tickCounter >= kReapIntervalTicks) {
                ctx->tickCounter = 0;
                if (ctx->sessions != nullptr) {
                    const std::size_t reaped = ctx->sessions->reapIdleSessions();
                    if (reaped > 0 && ctx->logger != nullptr) {
                        ctx->logger->log(mokz::server::LogLevel::Info, "idle_sessions_reaped", {
                            {"count", std::to_string(reaped)},
                        });
                    }
                }
            }
        }
        return 0;
    }

    case WM_POWERBROADCAST:
        if (ctx != nullptr && ctx->logger != nullptr) {
            const char* kind = nullptr;
            switch (wParam) {
            case PBT_APMSUSPEND:
                kind = "apm_suspend";
                break;
            case PBT_APMRESUMEAUTOMATIC:
                kind = "apm_resume_automatic";
                break;
            case PBT_APMRESUMESUSPEND:
                kind = "apm_resume_suspend";
                break;
            default:
                break;
            }
            if (kind != nullptr) {
                const std::uint32_t activeSessions =
                    ctx->sessions ? ctx->sessions->activeSessionCount() : 0u;
                const std::uint32_t activeConnections =
                    ctx->pipeServer ? ctx->pipeServer->activeConnections() : 0u;
                ctx->logger->log(mokz::server::LogLevel::Info, "power_event", {
                    {"kind", kind},
                    {"active_sessions", std::to_string(activeSessions)},
                    {"active_connections", std::to_string(activeConnections)},
                });
            }
        }
        return TRUE;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wParam == TRUE && ctx != nullptr) {
            ctx->beginShutdown("wm_endsession");
            ::PostQuitMessage(0);
        }
        return 0;

    case kMsgAppShutdown:
        if (ctx != nullptr) {
            ctx->beginShutdown("ipc_shutdown_server");
        }
        ::DestroyWindow(hwnd);
        return 0;

    case WM_CLOSE:
        if (ctx != nullptr) {
            ctx->beginShutdown("wm_close");
        }
        ::DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (ctx != nullptr && ctx->trayIcon != nullptr) {
            ctx->trayIcon->remove();
        }
        ::KillTimer(hwnd, kMaintenanceTimerId);
        ::PostQuitMessage(0);
        return 0;

    default:
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

class UniqueKernelHandle {
public:
    UniqueKernelHandle() noexcept = default;
    explicit UniqueKernelHandle(HANDLE h) noexcept : h_(h) {}
    ~UniqueKernelHandle() noexcept { reset(); }

    UniqueKernelHandle(const UniqueKernelHandle&) = delete;
    UniqueKernelHandle& operator=(const UniqueKernelHandle&) = delete;

    void reset(HANDLE h = nullptr) noexcept {
        if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h_);
        }
        h_ = h;
    }

    HANDLE get() const noexcept { return h_; }
    bool valid() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_ = nullptr;
};

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    // ログオフ・シャットダウン時に早期に WM_ENDSESSION を受け取って安全に履歴フラッシュする
    ::SetProcessShutdownParameters(0x280, 0);

    const ServerCliOptions opt = parseCommandLine();

    const std::filesystem::path userDataDir =
        !opt.userDataDir.empty() ? opt.userDataDir : mokz::platform::defaultUserDataDir();
    const std::filesystem::path logDir =
        !opt.logDir.empty() ? opt.logDir : (userDataDir / L"logs");

    mokz::server::StructuredLogger logger;
    (void)logger.init(
        logDir / L"mokz_server.log",
        opt.debugLog ? mokz::server::LogLevel::Debug : mokz::server::LogLevel::Info);
#ifndef MOKZ_VERSION
#define MOKZ_VERSION "0.0.0"
#endif
    logger.log(mokz::server::LogLevel::Info, "server_starting", {
        {"version", MOKZ_VERSION},
        {"pid", std::to_string(::GetCurrentProcessId())},
    });

    mokz::ipc::ProcessIdentity identity;
    std::uint32_t idErr = 0;
    if (!mokz::ipc::queryCurrentProcessIdentity(identity, &idErr)) {
        logger.log(mokz::server::LogLevel::Error, "identity_query_failed", {
            {"win32_error", std::to_string(idErr)},
        });
        return 1;
    }

    // Named Mutex によるユーザーセッション単一インスタンス保証
    mokz::ipc::PipeSecurityAttributes ownerSa;
    std::uint32_t saErr = 0;
    if (!ownerSa.initForOwnerOnly(identity, &saErr)) {
        logger.log(mokz::server::LogLevel::Error, "owner_sddl_failed", {
            {"win32_error", std::to_string(saErr)},
        });
        return 1;
    }

    std::wstring mutexName = identity.serverMutexNameW();
    std::wstring readyName = identity.serverReadyEventNameW();
    if (!opt.pipeNameOverride.empty()) {
        // テスト用カスタムパイプ指定時は本番インスタンスと競合しない別名に分離する
        const std::string tag = mokz::ipc::sha256Hex(mokz::ipc::wideToUtf8(opt.pipeNameOverride)).substr(0, 12);
        const std::wstring tagW = mokz::ipc::utf8ToWide(tag);
        mutexName += L"-" + tagW;
        readyName += L"-" + tagW;
    }

    UniqueKernelHandle instanceMutex(::CreateMutexW(ownerSa.get(), TRUE, mutexName.c_str()));
    if (!instanceMutex.valid()) {
        logger.log(mokz::server::LogLevel::Error, "mutex_create_failed", {
            {"win32_error", std::to_string(::GetLastError())},
        });
        return 1;
    }
    if (::GetLastError() == ERROR_ALREADY_EXISTS) {
        // I-1: Low IL による Mutex スクワッティング DoS を防ぐため、既存 Mutex が
        // 同一ユーザー所有かつ Medium IL 以上の必須ラベルを持つ正規サーバーのものかを検証する。
        std::uint32_t mutexIl  = 0;
        std::uint32_t mutexErr = ERROR_SUCCESS;
        if (mokz::ipc::verifyKernelObjectOwnerAndIntegrity(
                instanceMutex.get(), identity, SECURITY_MANDATORY_MEDIUM_RID, &mutexIl, &mutexErr)) {
            logger.log(mokz::server::LogLevel::Info, "server_already_running", {
                {"mutex", mokz::ipc::wideToUtf8(mutexName)},
                {"integrity_rid", std::to_string(mutexIl)},
            });
            return 0;
        }
        logger.log(mokz::server::LogLevel::Error, "mutex_squatting_detected", {
            {"mutex", mokz::ipc::wideToUtf8(mutexName)},
            {"integrity_rid", std::to_string(mutexIl)},
            {"win32_error", std::to_string(mutexErr)},
            {"action", "continuing_with_first_pipe_instance_guard"},
        });
    }

    // 起動完了通知 Named Event（初期非シグナル、AC/LPAC に SYNCHRONIZE のみ許可）
    mokz::ipc::PipeSecurityAttributes readySa;
    if (!readySa.initForReadyEvent(identity, &saErr)) {
        logger.log(mokz::server::LogLevel::Error, "ready_event_sddl_failed", {
            {"win32_error", std::to_string(saErr)},
        });
        return 1;
    }

    UniqueKernelHandle readyEvent(::CreateEventW(readySa.get(), TRUE, FALSE, readyName.c_str()));
    if (!readyEvent.valid()) {
        // 2-1: 攻撃者が排他 DACL で readyEvent を先取りした場合でもサーバー起動 DoS を防ぐため、
        // 警告ログのみ出力して readyEvent を使わず FILE_FLAG_FIRST_PIPE_INSTANCE ガードで起動を継続する。
        logger.log(mokz::server::LogLevel::Warn, "ready_event_create_failed", {
            {"event", mokz::ipc::wideToUtf8(readyName)},
            {"win32_error", std::to_string(::GetLastError())},
            {"action", "disabling_ready_event_continuing_with_first_pipe_instance_guard"},
        });
    } else if (::GetLastError() == ERROR_ALREADY_EXISTS) {
        std::uint32_t evIl  = 0;
        std::uint32_t evErr = ERROR_SUCCESS;
        if (!mokz::ipc::verifyKernelObjectOwnerAndIntegrity(
                readyEvent.get(), identity, SECURITY_MANDATORY_MEDIUM_RID, &evIl, &evErr)) {
            // 2-1: Low IL 等による readyEvent スクワッティング検知時はハンドルを閉じて一切操作せず、
            // instanceMutex と同じく FILE_FLAG_FIRST_PIPE_INSTANCE ガードを信頼して起動を継続する。
            logger.log(mokz::server::LogLevel::Warn, "ready_event_squatting_detected", {
                {"event", mokz::ipc::wideToUtf8(readyName)},
                {"integrity_rid", std::to_string(evIl)},
                {"win32_error", std::to_string(evErr)},
                {"action", "disabling_ready_event_continuing_with_first_pipe_instance_guard"},
            });
            readyEvent.reset();
        }
    }
    if (readyEvent.valid()) {
        ::ResetEvent(readyEvent.get());
    }

    // 辞書・モデル探索と設定ロード + EngineRuntime 初期化
    const std::filesystem::path configPath = resolveServerConfigPath(opt, userDataDir);
    std::vector<std::filesystem::path> searchedDirs;
    const std::filesystem::path dataDir = discoverDataDirectory(opt, userDataDir, searchedDirs);

    mokz::EngineRuntime runtime;
    // init() より先に config.ini を明示読込し、learning=false / user_dict=false 時の不要な読込を避ける
    const auto configWarnings = runtime.loadAndApplyConfigFile(configPath);

    bool enginesLoaded = false;
    if (!dataDir.empty()) {
        enginesLoaded = runtime.init(dataDir, userDataDir);
        logger.log(
            enginesLoaded ? mokz::server::LogLevel::Info : mokz::server::LogLevel::Warn,
            enginesLoaded ? "engines_loaded" : "engines_load_failed",
            {
                {"data_dir", mokz::ipc::wideToUtf8(dataDir.wstring())},
                {"user_data_dir", mokz::ipc::wideToUtf8(userDataDir.wstring())},
            });
    } else {
        runtime.initHistoryOnly(userDataDir);
        std::string searchedJoined;
        for (std::size_t i = 0; i < searchedDirs.size(); ++i) {
            if (i > 0) searchedJoined += ";";
            searchedJoined += mokz::ipc::wideToUtf8(searchedDirs[i].wstring());
        }
        logger.log(mokz::server::LogLevel::Warn, "engines_not_found_degraded_mode", {
            {"searched", searchedJoined},
            {"user_data_dir", mokz::ipc::wideToUtf8(userDataDir.wstring())},
        });
    }

    const std::filesystem::path userDictPath = resolveServerUserDictPath(opt, userDataDir);
    std::vector<std::string> userDictWarnings;
    if (runtime.userDictEnabled() && !userDictPath.empty()) {
        userDictWarnings = runtime.loadUserDictFile(userDictPath);
    }

    const auto effectiveCfg = runtime.config();
    logger.log(mokz::server::LogLevel::Info, "config_loaded", {
        {"profile", std::string(mokz::toString(effectiveCfg.profile))},
        {"user_dict", std::string(mokz::toBoolString(effectiveCfg.userDict))},
        {"learning", std::string(mokz::toBoolString(effectiveCfg.learning))},
        {"config_path", mokz::ipc::wideToUtf8(configPath.wstring())},
        {"warnings", std::to_string(configWarnings.size() + userDictWarnings.size())},
    });
    for (const auto& w : configWarnings) {
        logger.log(mokz::server::LogLevel::Warn, "config_warning", {{"message", w}});
    }
    for (const auto& w : userDictWarnings) {
        logger.log(mokz::server::LogLevel::Warn, "user_dict_warning", {{"message", w}});
    }
    for (const auto& w : runtime.history().lastLoadWarnings()) {
        logger.log(mokz::server::LogLevel::Warn, "history_warning", {{"message", w}});
    }

    mokz::server::SessionManagerConfig smCfg;
    smCfg.idleTtl = std::chrono::seconds(opt.idleTtlSec);
    mokz::server::SessionManager sessions(runtime, smCfg);

    mokz::server::ServerDispatcher dispatcher(
        runtime,
        sessions,
        &logger,
        !userDataDir.empty(),
        static_cast<std::uint32_t>(::GetCurrentProcessId()));

    // WM_ENDSESSION を受け取るため、HWND_MESSAGE ではなく非表示トップレベルウィンドウを作成する
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &serverWindowProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = kServerWindowClass;
    bool registeredClass = false;
    if (::RegisterClassExW(&wc) == 0) {
        if (::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            logger.log(mokz::server::LogLevel::Error, "window_class_register_failed", {
                {"win32_error", std::to_string(::GetLastError())},
            });
            return 1;
        }
    } else {
        registeredClass = true;
    }

    struct WindowClassGuard {
        HINSTANCE hInst;
        bool      active;
        ~WindowClassGuard() noexcept {
            if (active) {
                ::UnregisterClassW(kServerWindowClass, hInst);
            }
        }
    } classGuard{hInstance, registeredClass};

    ServerWindowContext winCtx;
    winCtx.logger          = &logger;
    winCtx.sessions        = &sessions;
    winCtx.dispatcher      = &dispatcher;
    winCtx.readyEvent      = readyEvent.get();
    winCtx.historyDebounce = std::chrono::milliseconds(static_cast<std::uint64_t>(opt.historyFlushSec) * 1000u);

    HWND hwnd = ::CreateWindowExW(
        0,
        kServerWindowClass,
        L"Mokz Conversion Server",
        WS_OVERLAPPED,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        hInstance,
        &winCtx);
    if (hwnd == nullptr) {
        logger.log(mokz::server::LogLevel::Error, "hidden_window_create_failed", {
            {"win32_error", std::to_string(::GetLastError())},
        });
        return 1;
    }

    ::SetTimer(hwnd, kMaintenanceTimerId, kMaintenanceTickMs, nullptr);

    mokz::ipc::PipeServerConfig pipeCfg;
    pipeCfg.pipeNameOverride = opt.pipeNameOverride;
    pipeCfg.onShutdownRequested = [hwnd]() {
        ::PostMessageW(hwnd, kMsgAppShutdown, 0, 0);
    };
    pipeCfg.logCallback = [&logger](int level, std::string_view event, std::string_view detail) {
        const auto lvl = static_cast<mokz::server::LogLevel>(level);
        if (lvl == mokz::server::LogLevel::Warn) {
            logger.logSimpleRateLimited(lvl, event, detail, std::chrono::seconds(10));
        } else {
            logger.logSimple(lvl, event, detail);
        }
    };

    mokz::ipc::PipeServer pipeServer(std::move(pipeCfg));
    winCtx.pipeServer = &pipeServer;
    dispatcher.setActiveConnectionCounter([&pipeServer]() {
        return pipeServer.activeConnections();
    });

    PipeHandlerAdapter adapter(dispatcher);
    std::uint32_t startErr = 0;
    if (!pipeServer.start(adapter, &startErr)) {
        logger.log(mokz::server::LogLevel::Error, "pipe_server_start_failed", {
            {"win32_error", std::to_string(startErr)},
        });
        ::DestroyWindow(hwnd);
        return 1;
    }

    // 初回パイプ作成 (FILE_FLAG_FIRST_PIPE_INSTANCE) と受付開始が完了した時点で検証済み Ready Event を発火
    if (readyEvent.valid()) {
        ::SetEvent(readyEvent.get());
    }

    const std::filesystem::path trayDataDir = userDataDir;
    mokz::server::TrayIcon trayIcon;
    trayIcon.configure(hwnd, trayDataDir, [&logger](std::string_view event, std::string_view detail) {
        logger.logSimple(mokz::server::LogLevel::Warn, event, detail);
    });
    winCtx.trayIcon = &trayIcon;
    (void)trayIcon.add();

    logger.log(mokz::server::LogLevel::Info, "server_ready", {
        {"pipe", mokz::ipc::wideToUtf8(pipeServer.pipeName())},
        {"session_id", std::to_string(identity.sessionId)},
        {"engines_ready", enginesLoaded ? "true" : "false"},
    });

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    winCtx.beginShutdown("main_exit");
    trayIcon.remove();
    winCtx.trayIcon = nullptr;
    logger.log(mokz::server::LogLevel::Info, "server_exited");
    return 0;
}
