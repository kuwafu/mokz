#include "tray_icon.hpp"
#include "mokz_icon_ids.h"

#include <objbase.h>
#include <shellapi.h>

#include <string>

namespace mokz::server {

namespace {

constexpr wchar_t kSettingsExeName[] = L"mokz_settings.exe";
constexpr wchar_t kUserDictName[]    = L"user_dict.tsv";
constexpr wchar_t kTooltipText[]     = L"Mokz";

constexpr char kUserDictTemplate[] =
    "# Mokz ユーザー辞書 (UTF-8 TSV: 読み\\t表記\\t品詞)\n"
    "# 例: もくず\t藻屑\t名詞\n"
    "# 品詞を省略した場合は「名詞」として登録されます。\n"
    "# 使用できる品詞: 名詞, サ変名詞, 固有名詞, 人名, 名, 姓, 地名, 接尾人名, 数\n";

std::filesystem::path executableDirectory() {
    std::wstring buf(32768, L'\0');
    const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) {
        return {};
    }
    buf.resize(len);
    return std::filesystem::path(std::move(buf)).parent_path();
}

bool querySystemUsesLightTheme(bool& outLight) noexcept {
    DWORD value     = 0;
    DWORD valueSize = sizeof(value);
    const LSTATUS st = ::RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"SystemUsesLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &valueSize);
    if (st == ERROR_SUCCESS) {
        outLight = (value != 0);
        return true;
    }
    return false;
}

HICON loadTrayIconHandle(bool& outOwned) noexcept {
    outOwned = false;
    const HINSTANCE hInst = ::GetModuleHandleW(nullptr);
    bool isLight = false;
    UINT iconId = IDI_MOKZ_KELP;
    if (querySystemUsesLightTheme(isLight)) {
        iconId = isLight ? IDI_MOKZ_LIGHT : IDI_MOKZ_DARK;
    }
    const int cx = ::GetSystemMetrics(SM_CXSMICON);
    const int cy = ::GetSystemMetrics(SM_CYSMICON);
    HANDLE h = ::LoadImageW(
        hInst, MAKEINTRESOURCEW(iconId), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
    if (h == nullptr && iconId != IDI_MOKZ_KELP) {
        h = ::LoadImageW(
            hInst, MAKEINTRESOURCEW(IDI_MOKZ_KELP), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
    }
    if (h != nullptr) {
        outOwned = true;
        return static_cast<HICON>(h);
    }
    return ::LoadIconW(nullptr, MAKEINTRESOURCEW(32512)); // IDI_APPLICATION
}

bool launchProcess(const std::filesystem::path& exePath,
                   const std::wstring& args,
                   const std::filesystem::path& workDir,
                   DWORD* outWin32Error) noexcept {
    try {
        std::wstring cmdLine = L"\"" + exePath.wstring() + L"\"";
        if (!args.empty()) {
            cmdLine.push_back(L' ');
            cmdLine += args;
        }
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        const BOOL ok = ::CreateProcessW(
            exePath.c_str(),
            cmdLine.data(),
            nullptr,
            nullptr,
            FALSE,
            0,
            nullptr,
            workDir.empty() ? nullptr : workDir.c_str(),
            &si,
            &pi);
        if (!ok) {
            if (outWin32Error != nullptr) {
                *outWin32Error = ::GetLastError();
            }
            return false;
        }
        if (pi.hThread != nullptr) ::CloseHandle(pi.hThread);
        if (pi.hProcess != nullptr) ::CloseHandle(pi.hProcess);
        return true;
    } catch (...) {
        if (outWin32Error != nullptr) {
            *outWin32Error = ERROR_OUTOFMEMORY;
        }
        return false;
    }
}

bool ensureDirectory(const std::filesystem::path& dir) noexcept {
    if (dir.empty()) return false;
    try {
        std::error_code ec;
        if (std::filesystem::is_directory(dir, ec)) {
            return true;
        }
        ec.clear();
        std::filesystem::create_directories(dir, ec);
        return !ec && std::filesystem::is_directory(dir, ec);
    } catch (...) {
        return false;
    }
}

std::filesystem::path resolveSystemDirectory(DWORD* outWin32Error) noexcept {
    if (outWin32Error != nullptr) {
        *outWin32Error = ERROR_SUCCESS;
    }
    try {
        std::wstring buf(MAX_PATH, L'\0');
        for (int attempt = 0; attempt < 2; ++attempt) {
            const UINT len = ::GetSystemDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
            if (len == 0u) {
                if (outWin32Error != nullptr) {
                    *outWin32Error = ::GetLastError();
                }
                return {};
            }
            if (len < buf.size()) {
                buf.resize(len);
                return std::filesystem::path(std::move(buf));
            }
            if (len > 32768u) {
                if (outWin32Error != nullptr) {
                    *outWin32Error = ERROR_FILENAME_EXCED_RANGE;
                }
                return {};
            }
            buf.resize(static_cast<std::size_t>(len) + 1u);
        }
        if (outWin32Error != nullptr) {
            *outWin32Error = ERROR_INSUFFICIENT_BUFFER;
        }
        return {};
    } catch (...) {
        if (outWin32Error != nullptr) {
            *outWin32Error = ERROR_OUTOFMEMORY;
        }
        return {};
    }
}

bool launchSystemNotepad(const std::filesystem::path& filePath, DWORD* outWin32Error) noexcept {
    if (outWin32Error != nullptr) {
        *outWin32Error = ERROR_SUCCESS;
    }
    try {
        DWORD sysDirErr = ERROR_SUCCESS;
        const std::filesystem::path sysDir = resolveSystemDirectory(&sysDirErr);
        if (sysDir.empty()) {
            if (outWin32Error != nullptr) {
                *outWin32Error = (sysDirErr != ERROR_SUCCESS) ? sysDirErr : ERROR_PATH_NOT_FOUND;
            }
            return false;
        }

        const std::filesystem::path notepadPath = sysDir / L"notepad.exe";
        const std::wstring quotedArg = L"\"" + filePath.wstring() + L"\"";
        return launchProcess(notepadPath, quotedArg, sysDir, outWin32Error);
    } catch (...) {
        if (outWin32Error != nullptr) {
            *outWin32Error = ERROR_OUTOFMEMORY;
        }
        return false;
    }
}

enum class EnsureUserDictResult {
    Created,
    AlreadyExists,
    IsReparsePoint,
    Failed,
};

EnsureUserDictResult createUserDictTemplateIfMissing(const std::filesystem::path& dictPath,
                                                     DWORD* outWin32Error) noexcept {
    if (outWin32Error != nullptr) {
        *outWin32Error = ERROR_SUCCESS;
    }

    HANDLE hFile = ::CreateFileW(
        dictPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_FILE_EXISTS) {
            const DWORD attrs = ::GetFileAttributesW(dictPath.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                if (outWin32Error != nullptr) {
                    *outWin32Error = ::GetLastError();
                }
                return EnsureUserDictResult::Failed;
            }
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
                if (outWin32Error != nullptr) {
                    *outWin32Error = ERROR_CANT_ACCESS_FILE;
                }
                return EnsureUserDictResult::IsReparsePoint;
            }
            return EnsureUserDictResult::AlreadyExists;
        }
        if (outWin32Error != nullptr) {
            *outWin32Error = err;
        }
        return EnsureUserDictResult::Failed;
    }

    const char* ptr  = kUserDictTemplate;
    DWORD remaining  = static_cast<DWORD>(sizeof(kUserDictTemplate) - 1u);
    bool writeOk     = true;
    DWORD writeError = ERROR_SUCCESS;
    while (remaining > 0u) {
        DWORD written = 0u;
        if (::WriteFile(hFile, ptr, remaining, &written, nullptr) == FALSE || written == 0u) {
            writeOk    = false;
            writeError = ::GetLastError();
            break;
        }
        ptr       += written;
        remaining -= written;
    }
    if (::CloseHandle(hFile) == FALSE && writeOk) {
        writeOk    = false;
        writeError = ::GetLastError();
    }
    if (!writeOk) {
        if (outWin32Error != nullptr) {
            *outWin32Error = writeError;
        }
        return EnsureUserDictResult::Failed;
    }
    return EnsureUserDictResult::Created;
}

} // namespace

TrayIcon::~TrayIcon() noexcept {
    remove();
}

void TrayIcon::configure(HWND hwnd,
                         std::filesystem::path dataDir,
                         WarnCallback onWarn) noexcept {
    hwnd_              = hwnd;
    dataDir_           = std::move(dataDir);
    onWarn_            = std::move(onWarn);
    taskbarCreatedMsg_ = ::RegisterWindowMessageW(L"TaskbarCreated");
}

bool TrayIcon::add() noexcept {
    if (hwnd_ == nullptr || added_ || shuttingDown_) {
        return added_;
    }
    if (hIcon_ != nullptr && ownsIcon_) {
        ::DestroyIcon(hIcon_);
    }
    hIcon_ = loadTrayIconHandle(ownsIcon_);

    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = hwnd_;
    nid.uID              = kIconId;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kCallbackMessage;
    nid.hIcon            = hIcon_;
    ::lstrcpynW(nid.szTip, kTooltipText, static_cast<int>(sizeof(nid.szTip) / sizeof(nid.szTip[0])));

    if (::Shell_NotifyIconW(NIM_ADD, &nid) == FALSE) {
        warn("tray_icon_add_failed", "Shell_NotifyIconW(NIM_ADD) returned FALSE");
        if (hIcon_ != nullptr && ownsIcon_) {
            ::DestroyIcon(hIcon_);
        }
        hIcon_    = nullptr;
        ownsIcon_ = false;
        return false;
    }
    added_ = true;
    return true;
}

void TrayIcon::recreate() noexcept {
    if (shuttingDown_) {
        return;
    }
    added_ = false;
    (void)add();
}

void TrayIcon::joinOpenFolderThread() noexcept {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(threadMutex_);
        if (openFolderThread_.joinable()) {
            toJoin = std::move(openFolderThread_);
        }
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

void TrayIcon::beginShutdown() noexcept {
    shuttingDown_.store(true, std::memory_order_release);
    remove();
    joinOpenFolderThread();
}

void TrayIcon::remove() noexcept {
    shuttingDown_.store(true, std::memory_order_release);
    if (hwnd_ != nullptr && added_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd   = hwnd_;
        nid.uID    = kIconId;
        (void)::Shell_NotifyIconW(NIM_DELETE, &nid);
        added_ = false;
    }
    if (hIcon_ != nullptr && ownsIcon_) {
        ::DestroyIcon(hIcon_);
    }
    hIcon_    = nullptr;
    ownsIcon_ = false;
    joinOpenFolderThread();
}

void TrayIcon::handleCallbackMessage(WPARAM wParam, LPARAM lParam) noexcept {
    if (shuttingDown_ || static_cast<UINT>(wParam) != kIconId) {
        return;
    }
    const UINT event = LOWORD(static_cast<DWORD_PTR>(lParam));
    if (event == WM_LBUTTONDBLCLK) {
        launchSettingsApp();
    } else if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU) {
        showContextMenu();
    }
}

void TrayIcon::showContextMenu() noexcept {
    if (hwnd_ == nullptr || shuttingDown_) {
        return;
    }
    HMENU menu = ::CreatePopupMenu();
    if (menu == nullptr) {
        return;
    }

    // 誤操作による IME 停止を防ぐため、「サーバー終了」項目は配置しない
    ::AppendMenuW(menu, MF_STRING, kMenuIdSettings, L"設定...");
    ::AppendMenuW(menu, MF_STRING, kMenuIdOpenDir, L"設定・辞書フォルダを開く");
    ::AppendMenuW(menu, MF_STRING, kMenuIdOpenDict, L"user_dict.tsv を開く");

    POINT pt{};
    ::GetCursorPos(&pt);

    // Win32 通知領域メニューの常套処理: SetForegroundWindow -> TrackPopupMenu -> WM_NULL
    ::SetForegroundWindow(hwnd_);
    const UINT cmd = static_cast<UINT>(::TrackPopupMenu(
        menu,
        TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
        pt.x,
        pt.y,
        0,
        hwnd_,
        nullptr));
    ::DestroyMenu(menu);
    if (shuttingDown_) {
        return;
    }
    ::PostMessageW(hwnd_, WM_NULL, 0, 0);

    switch (cmd) {
    case kMenuIdSettings:
        launchSettingsApp();
        break;
    case kMenuIdOpenDir:
        openDataFolder();
        break;
    case kMenuIdOpenDict:
        openUserDictFile();
        break;
    default:
        break;
    }
}

void TrayIcon::launchSettingsApp() noexcept {
    try {
        const std::filesystem::path exeDir = executableDirectory();
        if (exeDir.empty()) {
            warn("tray_launch_settings_failed", "failed to resolve server executable directory");
            return;
        }
        const std::filesystem::path settingsPath = exeDir / kSettingsExeName;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(settingsPath, ec)) {
            warn("tray_launch_settings_missing", "mokz_settings.exe not found next to mokz_server.exe");
            return;
        }
        DWORD err = ERROR_SUCCESS;
        if (!launchProcess(settingsPath, L"", exeDir, &err)) {
            warn("tray_launch_settings_failed", "CreateProcessW error " + std::to_string(err));
        }
    } catch (...) {
        warn("tray_launch_settings_failed", "unexpected exception");
    }
}

void TrayIcon::openDataFolder() noexcept {
    if (shuttingDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (openFolderRunning_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // 完了済みの前回スレッドを回収してから非同期起動（UI / 保守タイマースレッドをブロックしない）
    joinOpenFolderThread();
    const std::filesystem::path targetDir = dataDir_;
    try {
        std::lock_guard<std::mutex> lock(threadMutex_);
        openFolderThread_ = std::thread([this, targetDir]() noexcept {
            const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            const bool needUninit = SUCCEEDED(hr);
            try {
                if (!ensureDirectory(targetDir)) {
                    warn("tray_open_dir_failed", "failed to ensure user data directory exists");
                } else {
                    const INT_PTR rc = reinterpret_cast<INT_PTR>(
                        ::ShellExecuteW(nullptr, L"open", targetDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
                    if (rc <= 32) {
                        warn("tray_open_dir_failed",
                             "ShellExecuteW returned " + std::to_string(static_cast<long long>(rc)));
                    }
                }
            } catch (...) {
                warn("tray_open_dir_failed", "unexpected exception");
            }
            if (needUninit) {
                ::CoUninitialize();
            }
            openFolderRunning_.store(false, std::memory_order_release);
        });
    } catch (...) {
        openFolderRunning_.store(false, std::memory_order_release);
        warn("tray_open_dir_failed", "failed to spawn background thread");
    }
}

void TrayIcon::openUserDictFile() noexcept {
    try {
        if (!ensureDirectory(dataDir_)) {
            warn("tray_open_user_dict_failed", "failed to ensure user data directory exists");
            return;
        }
        const std::filesystem::path dictPath = dataDir_ / kUserDictName;
        DWORD createErr = ERROR_SUCCESS;
        const EnsureUserDictResult res = createUserDictTemplateIfMissing(dictPath, &createErr);
        if (res == EnsureUserDictResult::IsReparsePoint) {
            warn("tray_open_user_dict_failed", "user_dict.tsv is a reparse point");
            return;
        }
        if (res == EnsureUserDictResult::Failed) {
            warn("tray_open_user_dict_failed",
                 "failed to create user_dict.tsv (error " + std::to_string(createErr) + ")");
            return;
        }

        DWORD launchErr = ERROR_SUCCESS;
        if (!launchSystemNotepad(dictPath, &launchErr)) {
            warn("tray_open_user_dict_failed",
                 "failed to launch System32 notepad.exe (error " + std::to_string(launchErr) + ")");
        }
    } catch (...) {
        warn("tray_open_user_dict_failed", "unexpected exception");
    }
}

void TrayIcon::warn(std::string_view event, std::string_view detail) const noexcept {
    if (shuttingDown_.load(std::memory_order_acquire) || !onWarn_) {
        return;
    }
    try {
        onWarn_(event, detail);
    } catch (...) {}
}

} // namespace mokz::server
