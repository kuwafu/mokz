#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string_view>
#include <thread>

namespace mokz::server {

// mokz_server.exe 用の通知領域トレイアイコン管理クラス。
// 登録失敗時もサーバー本体を阻害せず、TaskbarCreated 受信時の再登録と
// 終了経路での NIM_DELETE 冪等解除を担う。
class TrayIcon final {
public:
    using WarnCallback = std::function<void(std::string_view event, std::string_view detail)>;

    static constexpr UINT kCallbackMessage = WM_APP + 2;

    TrayIcon() noexcept = default;
    ~TrayIcon() noexcept;

    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    void configure(HWND hwnd,
                   std::filesystem::path dataDir,
                   WarnCallback onWarn) noexcept;

    bool add() noexcept;
    void recreate() noexcept;
    void beginShutdown() noexcept;
    void remove() noexcept;

    UINT taskbarCreatedMessage() const noexcept { return taskbarCreatedMsg_; }
    bool isAdded() const noexcept { return added_; }
    bool isShuttingDown() const noexcept { return shuttingDown_.load(std::memory_order_acquire); }

    void handleCallbackMessage(WPARAM wParam, LPARAM lParam) noexcept;

private:
    void showContextMenu() noexcept;
    void launchSettingsApp() noexcept;
    void openDataFolder() noexcept;
    void openUserDictFile() noexcept;
    void joinOpenFolderThread() noexcept;
    void warn(std::string_view event, std::string_view detail) const noexcept;

    static constexpr UINT kIconId            = 1;
    static constexpr UINT kMenuIdSettings    = 1;
    static constexpr UINT kMenuIdOpenDir     = 2;
    static constexpr UINT kMenuIdOpenDict    = 3;

    HWND                  hwnd_              = nullptr;
    HICON                 hIcon_             = nullptr;
    bool                  ownsIcon_          = false;
    std::filesystem::path dataDir_;
    WarnCallback          onWarn_;
    UINT                  taskbarCreatedMsg_ = 0;
    bool                  added_             = false;
    std::atomic<bool>     shuttingDown_{false};
    std::atomic<bool>     openFolderRunning_{false};
    std::mutex            threadMutex_;
    std::thread           openFolderThread_;
};

} // namespace mokz::server
