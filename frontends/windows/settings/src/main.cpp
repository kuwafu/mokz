#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <ole2.h>
#include <shellapi.h>

#include "mokz/config/mokz_config.hpp"
#include "mokz/ipc/pipe_security.hpp"
#include "mokz/storage/user_dict_import.hpp"
#include "mokz_icon_ids.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace {

#ifndef MOKZ_VERSION
#define MOKZ_VERSION "0.0.0"
#endif
#define MOKZ_WIDE_LITERAL_IMPL(s) L##s
#define MOKZ_WIDE_LITERAL(s)      MOKZ_WIDE_LITERAL_IMPL(s)

constexpr wchar_t kWindowClass[]    = L"MokzSettingsWindowV1";
constexpr wchar_t kImportDlgClass[] = L"MokzDictImportDialogV1";
constexpr wchar_t kInstanceMutex[]  = L"Local\\MokzSettingsWindowMutexV1";
constexpr wchar_t kAppTitle[]       = L"Mokz 設定";
constexpr wchar_t kAppVersionText[] = L"v" MOKZ_WIDE_LITERAL(MOKZ_VERSION);
constexpr wchar_t kImportDlgTitle[] = L"ユーザー辞書を取り込む";

constexpr char kUserDictTemplate[] =
    "# Mokz ユーザー辞書 (UTF-8 TSV: 読み\\t表記\\t品詞)\n"
    "# 例: もくず\t藻屑\t名詞\n"
    "# 品詞を省略した場合は「名詞」として登録されます。\n"
    "# 使用できる品詞: 名詞, サ変名詞, 固有名詞, 人名, 名, 姓, 地名, 接尾人名, 数\n";

constexpr int kIdGroupProfile  = 1001;
constexpr int kIdRadMozc       = 1002;
constexpr int kIdRadMsIme      = 1003;
constexpr int kIdGroupFeatures = 1004;
constexpr int kIdChkUserDict   = 1005;
constexpr int kIdChkLearning   = 1006;
constexpr int kIdBtnOpenDir    = 1007;
constexpr int kIdBtnOpenDict   = 1008;
constexpr int kIdLblHint       = 1009;
constexpr int kIdLblWarning    = 1010;
constexpr int kIdBtnDefaults        = 1011;
constexpr int kIdChkUserDictRescore = 1012;
constexpr int kIdChkLearningRescore = 1013;
constexpr int kIdBtnImportDict      = 1014;
constexpr int kIdLblVersion         = 1015;
constexpr int kIdBtnExportDict      = 1016;
constexpr int kIdBtnSave            = IDOK;
constexpr int kIdBtnCancel          = IDCANCEL;

constexpr int  kIdImportBtnBrowse     = 2001;
constexpr int  kIdImportLblResult     = 2002;
constexpr int  kIdImportBtnClose      = IDCANCEL;
constexpr UINT kMsgImportDeferredDrop = WM_APP + 1;

constexpr int kBaseClientW   = 468;
constexpr int kBaseClientH   = 390;
constexpr int kImportClientW = 396;
constexpr int kImportClientH = 264;

using PfnGetDpiForWindow = UINT(WINAPI*)(HWND);
using PfnGetDpiForSystem = UINT(WINAPI*)();
using PfnSysParamsForDpi = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT, UINT);

std::wstring utf8ToWide(std::string_view utf8) {
    return mokz::ipc::utf8ToWide(utf8);
}

// std::error_code::message() など Windows ロケール（CP_ACP）文字列を含み得る診断表示用。
// まず厳格な UTF-8 変換を試み、不正バイト列で空文字になった場合のみ INT_MAX ガード付き CP_ACP へフォールバックする。
std::wstring diagnosticToWide(std::string_view text) {
    if (text.empty()) return {};
    std::wstring wide = mokz::ipc::utf8ToWide(text);
    if (!wide.empty()) return wide;
    if (text.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return {};
    }
    const int srcLen = static_cast<int>(text.size());
    const int needed = ::MultiByteToWideChar(CP_ACP, 0, text.data(), srcLen, nullptr, 0);
    if (needed <= 0) return {};
    wide.resize(static_cast<std::size_t>(needed), L'\0');
    const int written = ::MultiByteToWideChar(CP_ACP, 0, text.data(), srcLen, wide.data(), needed);
    if (written <= 0) return {};
    wide.resize(static_cast<std::size_t>(written));
    return wide;
}

int queryWindowDpi(HWND hwnd) noexcept {
    HMODULE hUser32 = ::GetModuleHandleW(L"user32.dll");
    if (hUser32 != nullptr) {
        if (hwnd != nullptr) {
            const auto pGetDpiForWindow = reinterpret_cast<PfnGetDpiForWindow>(
                ::GetProcAddress(hUser32, "GetDpiForWindow"));
            if (pGetDpiForWindow != nullptr) {
                const UINT dpi = pGetDpiForWindow(hwnd);
                if (dpi > 0u) return static_cast<int>(dpi);
            }
        }
        const auto pGetDpiForSystem = reinterpret_cast<PfnGetDpiForSystem>(
            ::GetProcAddress(hUser32, "GetDpiForSystem"));
        if (pGetDpiForSystem != nullptr) {
            const UINT dpi = pGetDpiForSystem();
            if (dpi > 0u) return static_cast<int>(dpi);
        }
    }
    HDC hdc = ::GetDC(hwnd);
    int dpi = 96;
    if (hdc != nullptr) {
        dpi = ::GetDeviceCaps(hdc, LOGPIXELSY);
        ::ReleaseDC(hwnd, hdc);
    }
    return dpi > 0 ? dpi : 96;
}

int scalePx(int px96, int dpi) noexcept {
    return ::MulDiv(px96, dpi, 96);
}

HFONT createUiFont(int dpi) noexcept {
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    bool gotMetrics = false;
    HMODULE hUser32 = ::GetModuleHandleW(L"user32.dll");
    if (hUser32 != nullptr) {
        const auto pSysParamsForDpi = reinterpret_cast<PfnSysParamsForDpi>(
            ::GetProcAddress(hUser32, "SystemParametersInfoForDpi"));
        if (pSysParamsForDpi != nullptr) {
            gotMetrics = (pSysParamsForDpi(
                              SPI_GETNONCLIENTMETRICS,
                              sizeof(ncm),
                              &ncm,
                              0,
                              static_cast<UINT>(dpi)) != FALSE);
        }
    }
    if (gotMetrics) {
        HFONT hFont = ::CreateFontIndirectW(&ncm.lfMessageFont);
        if (hFont != nullptr) return hFont;
    }
    LOGFONTW lf{};
    lf.lfHeight  = -scalePx(12, dpi);
    lf.lfWeight  = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    ::lstrcpynW(lf.lfFaceName, L"Yu Gothic UI", LF_FACESIZE);
    return ::CreateFontIndirectW(&lf);
}

struct SettingsState {
    std::filesystem::path configPath;
    std::filesystem::path dataDir;
    std::filesystem::path userDictPath;
    mokz::MokzConfig      initialConfig{};
    bool                  hasLoadWarnings = false;
    std::wstring          warningSummary;

    int   dpi      = 96;
    HFONT uiFont   = nullptr;

    HWND grpProfile  = nullptr;
    HWND radMozc     = nullptr;
    HWND radMsIme    = nullptr;
    HWND grpFeatures        = nullptr;
    HWND chkUserDict        = nullptr;
    HWND chkUserDictRescore = nullptr;
    HWND chkLearning        = nullptr;
    HWND chkLearningRescore = nullptr;
    HWND btnOpenDir    = nullptr;
    HWND btnOpenDict   = nullptr;
    HWND btnImportDict = nullptr;
    HWND btnExportDict = nullptr;
    HWND lblHint       = nullptr;
    HWND lblVersion    = nullptr;
    HWND lblWarning  = nullptr;
    HWND btnDefaults = nullptr;
    HWND btnSave     = nullptr;
    HWND btnCancel   = nullptr;

    void releaseFont() noexcept {
        if (uiFont != nullptr) {
            ::DeleteObject(uiFont);
            uiFont = nullptr;
        }
    }
};

void applyFontToChildren(HWND hwnd, HFONT font) noexcept {
    if (font == nullptr) return;
    HWND child = ::GetWindow(hwnd, GW_CHILD);
    while (child != nullptr) {
        ::SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        child = ::GetWindow(child, GW_HWNDNEXT);
    }
}

void moveChild(HWND child, int x, int y, int w, int h, int dpi) noexcept {
    if (child == nullptr) return;
    ::MoveWindow(
        child,
        scalePx(x, dpi),
        scalePx(y, dpi),
        scalePx(w, dpi),
        scalePx(h, dpi),
        TRUE);
}

HWND createCtrl(HWND parent,
                const wchar_t* cls,
                const wchar_t* text,
                DWORD style,
                int id,
                HINSTANCE hInst) noexcept {
    return ::CreateWindowExW(
        0,
        cls,
        text,
        WS_CHILD | WS_VISIBLE | style,
        0, 0, 0, 0,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        hInst,
        nullptr);
}

void layoutControls(SettingsState& st) noexcept {
    const int d = st.dpi;
    moveChild(st.grpProfile,  16,  14, 436,  68, d);
    moveChild(st.radMozc,     34,  40, 160,  26, d);
    moveChild(st.radMsIme,   216,  40, 180,  26, d);

    moveChild(st.grpFeatures,        16,  92, 436, 130, d);
    moveChild(st.chkUserDict,        34, 114, 400,  24, d);
    moveChild(st.chkUserDictRescore, 54, 138, 380,  22, d);
    moveChild(st.chkLearning,        34, 166, 400,  24, d);
    moveChild(st.chkLearningRescore, 54, 190, 380,  22, d);

    moveChild(st.btnOpenDir,    16, 234, 214,  30, d);
    moveChild(st.btnOpenDict,  238, 234, 214,  30, d);
    moveChild(st.btnImportDict, 16, 270, 214,  30, d);
    moveChild(st.btnExportDict,238, 270, 214,  30, d);

    moveChild(st.lblHint,     16, 308, 344,  20, d);
    moveChild(st.lblVersion, 364, 308,  88,  20, d);
    moveChild(st.lblWarning,  16, 326, 436,  18, d);

    moveChild(st.btnDefaults, 16, 348, 108,  28, d);
    moveChild(st.btnSave,    232, 348, 120,  28, d);
    moveChild(st.btnCancel,  360, 348,  92,  28, d);
}

void calcOuterWindowSize(HWND hwnd, int dpi, int& outW, int& outH) noexcept {
    RECT rc{0, 0, scalePx(kBaseClientW, dpi), scalePx(kBaseClientH, dpi)};
    const DWORD style   = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_STYLE));
    const DWORD exStyle = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    ::AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    outW = rc.right - rc.left;
    outH = rc.bottom - rc.top;
}

void centerWindowOnWorkArea(HWND hwnd, int winW, int winH) noexcept {
    POINT cursor{};
    ::GetCursorPos(&cursor);
    HMONITOR mon = ::MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT wa{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
    if (::GetMonitorInfoW(mon, &mi) != FALSE &&
        mi.rcWork.right > mi.rcWork.left &&
        mi.rcWork.bottom > mi.rcWork.top) {
        wa = mi.rcWork;
    }
    const int waW = wa.right - wa.left;
    const int waH = wa.bottom - wa.top;
    const int x   = wa.left + (waW - winW) / 2;
    const int y   = wa.top + (waH - winH) / 2;
    ::SetWindowPos(hwnd, nullptr, x, y, winW, winH, SWP_NOZORDER | SWP_NOACTIVATE);
}

void syncRadioTabStop(const SettingsState& st, bool isMsIme) noexcept {
    auto setTabStop = [](HWND ctrl, bool enable) noexcept {
        if (ctrl == nullptr) return;
        const LONG_PTR style = ::GetWindowLongPtrW(ctrl, GWL_STYLE);
        const LONG_PTR next  = enable ? (style | WS_TABSTOP) : (style & ~static_cast<LONG_PTR>(WS_TABSTOP));
        if (next != style) {
            ::SetWindowLongPtrW(ctrl, GWL_STYLE, next);
        }
    };
    setTabStop(st.radMozc, !isMsIme);
    setTabStop(st.radMsIme, isMsIme);
}

void syncRescoreCheckEnabled(const SettingsState& st) noexcept {
    const bool userDictOn = (::SendMessageW(st.chkUserDict, BM_GETCHECK, 0, 0) == BST_CHECKED);
    const bool learningOn = (::SendMessageW(st.chkLearning, BM_GETCHECK, 0, 0) == BST_CHECKED);
    if (st.chkUserDictRescore != nullptr) {
        ::EnableWindow(st.chkUserDictRescore, userDictOn ? TRUE : FALSE);
    }
    if (st.chkLearningRescore != nullptr) {
        ::EnableWindow(st.chkLearningRescore, learningOn ? TRUE : FALSE);
    }
}

void applyConfigToControls(const SettingsState& st, const mokz::MokzConfig& cfg) noexcept {
    const bool isMsIme = (cfg.profile == mokz::KeymapProfile::MsIme);
    ::SendMessageW(st.radMozc, BM_SETCHECK, isMsIme ? BST_UNCHECKED : BST_CHECKED, 0);
    ::SendMessageW(st.radMsIme, BM_SETCHECK, isMsIme ? BST_CHECKED : BST_UNCHECKED, 0);
    syncRadioTabStop(st, isMsIme);
    ::SendMessageW(st.chkUserDict, BM_SETCHECK, cfg.userDict ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(st.chkUserDictRescore, BM_SETCHECK, cfg.userDictRescore ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(st.chkLearning, BM_SETCHECK, cfg.learning ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(st.chkLearningRescore, BM_SETCHECK, cfg.learningRescore ? BST_CHECKED : BST_UNCHECKED, 0);
    syncRescoreCheckEnabled(st);
}

bool ensureDirectoryExists(HWND hwnd, const std::filesystem::path& dir) {
    if (dir.empty()) {
        ::MessageBoxW(hwnd, L"設定・辞書フォルダのパスを解決できませんでした。", kAppTitle,
                      MB_OK | MB_ICONWARNING);
        return false;
    }
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec)) {
        return true;
    }
    ec.clear();
    std::filesystem::create_directories(dir, ec);
    if (ec || !std::filesystem::is_directory(dir, ec)) {
        std::wstring msg = L"設定・辞書フォルダを作成できませんでした。\n";
        msg += dir.wstring();
        if (ec) {
            msg += L"\n";
            msg += diagnosticToWide(ec.message());
        }
        ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
        return false;
    }
    return true;
}

void openDataFolder(HWND hwnd, const SettingsState& st) {
    if (!ensureDirectoryExists(hwnd, st.dataDir)) {
        return;
    }
    const INT_PTR rc = reinterpret_cast<INT_PTR>(
        ::ShellExecuteW(hwnd, L"open", st.dataDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (rc <= 32) {
        std::wstring msg = L"フォルダを開けませんでした。\n";
        msg += st.dataDir.wstring();
        ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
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
        std::wstring cmdLine =
            L"\"" + notepadPath.wstring() + L"\" \"" + filePath.wstring() + L"\"";

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        const BOOL ok = ::CreateProcessW(
            notepadPath.c_str(),
            cmdLine.data(),
            nullptr,
            nullptr,
            FALSE,
            0,
            nullptr,
            sysDir.c_str(),
            &si,
            &pi);
        if (ok == FALSE) {
            if (outWin32Error != nullptr) {
                *outWin32Error = ::GetLastError();
            }
            return false;
        }
        if (pi.hThread != nullptr) {
            ::CloseHandle(pi.hThread);
        }
        if (pi.hProcess != nullptr) {
            ::CloseHandle(pi.hProcess);
        }
        return true;
    } catch (...) {
        if (outWin32Error != nullptr) {
            *outWin32Error = ERROR_OUTOFMEMORY;
        }
        return false;
    }
}

void openUserDictFile(HWND hwnd, const SettingsState& st) {
    if (!ensureDirectoryExists(hwnd, st.dataDir)) {
        return;
    }
    const DWORD attrs = ::GetFileAttributesW(st.userDictPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD attrErr = ::GetLastError();
        if (attrErr != ERROR_FILE_NOT_FOUND) {
            std::wstring msg = L"user_dict.tsv にアクセスできませんでした。\n";
            msg += st.userDictPath.wstring();
            msg += L"\nWin32 error: " + std::to_wstring(attrErr);
            ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
            return;
        }
        const int choice = ::MessageBoxW(
            hwnd,
            L"user_dict.tsv がまだ作成されていません。\nテンプレートを作成して開きますか？",
            kAppTitle,
            MB_YESNO | MB_ICONQUESTION);
        if (choice != IDYES) {
            return;
        }
        DWORD createErr = ERROR_SUCCESS;
        const EnsureUserDictResult res = createUserDictTemplateIfMissing(st.userDictPath, &createErr);
        if (res == EnsureUserDictResult::IsReparsePoint) {
            std::wstring msg = L"user_dict.tsv がリンク（リパースポイント）のため操作を中止しました。\n";
            msg += st.userDictPath.wstring();
            ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
            return;
        }
        if (res == EnsureUserDictResult::Failed) {
            std::wstring msg = L"user_dict.tsv を作成できませんでした。\n";
            msg += st.userDictPath.wstring();
            msg += L"\nWin32 error: " + std::to_wstring(createErr);
            ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
            return;
        }
    } else if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        std::wstring msg = L"user_dict.tsv がリンク（リパースポイント）のため操作を中止しました。\n";
        msg += st.userDictPath.wstring();
        ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
        return;
    }

    DWORD launchErr = ERROR_SUCCESS;
    if (!launchSystemNotepad(st.userDictPath, &launchErr)) {
        std::wstring msg = L"user_dict.tsv を開けませんでした。\n";
        msg += st.userDictPath.wstring();
        msg += L"\nWin32 error: " + std::to_wstring(launchErr);
        ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
    }
}

void importUserDictFiles(HWND hwnd,
                         const SettingsState& st,
                         const std::vector<std::filesystem::path>& paths,
                         std::wstring* outSummary = nullptr) {
    if (paths.empty()) return;
    if (!ensureDirectoryExists(hwnd, st.dataDir)) {
        if (outSummary != nullptr) {
            *outSummary = L"保存先フォルダを作成できませんでした。";
        }
        return;
    }

    const bool multiFile = (paths.size() > 1u);
    bool   anySucceeded  = false;
    size_t totalAdded    = 0u;
    size_t totalDup      = 0u;
    size_t totalInvalid  = 0u;
    std::vector<std::wstring> failedLines;
    std::vector<std::wstring> sampleLines;

    for (const auto& srcPath : paths) {
        const mokz::UserDictImportResult res = mokz::importUserDictFile(srcPath, st.userDictPath);
        const std::wstring name = srcPath.filename().wstring();
        if (!res.ok) {
            std::wstring line;
            if (multiFile && !name.empty()) {
                line = name + L": ";
            }
            line += utf8ToWide(res.errorReason);
            failedLines.push_back(std::move(line));
            continue;
        }
        anySucceeded = true;
        totalAdded   += res.addedCount;
        totalDup     += res.duplicateCount;
        totalInvalid += res.invalidCount;
        for (const auto& sample : res.invalidSamples) {
            if (sampleLines.size() >= mokz::kUserDictImportMaxSamples) break;
            std::wstring sLine = L"  ";
            if (multiFile && !name.empty()) {
                sLine += name + L" ";
            }
            sLine += L"L" + std::to_wstring(sample.lineNo) + L": " + utf8ToWide(sample.reason);
            sampleLines.push_back(std::move(sLine));
        }
    }

    if (!anySucceeded) {
        std::wstring msg;
        for (size_t i = 0; i < failedLines.size(); ++i) {
            if (i > 0u) msg += L"\n";
            msg += failedLines[i];
        }
        msg += L"\n既存の user_dict.tsv は変更されていません。";
        if (outSummary != nullptr) {
            *outSummary = failedLines.empty() ? L"取り込みに失敗しました。" : failedLines[0];
        }
        ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
        return;
    }

    std::wstring summary =
        L"追加 " + std::to_wstring(totalAdded) +
        L" 件 / 重複スキップ " + std::to_wstring(totalDup) +
        L" 件 / 読み込み不可 " + std::to_wstring(totalInvalid) + L" 件";
    if (outSummary != nullptr) {
        *outSummary = summary;
        if (!failedLines.empty()) {
            *outSummary += L"（失敗 " + std::to_wstring(failedLines.size()) + L" ファイル）";
        }
    }

    std::wstring msg = summary;
    if (totalInvalid > 0u && !sampleLines.empty()) {
        msg += L"\n\n読み込み不可（先頭 " + std::to_wstring(sampleLines.size()) + L" 件）:";
        for (const auto& sLine : sampleLines) {
            msg += L"\n" + sLine;
        }
    }
    if (!failedLines.empty()) {
        msg += L"\n\n取り込めなかったファイル:";
        for (const auto& fLine : failedLines) {
            msg += L"\n  " + fLine;
        }
    }

    const UINT icon = failedLines.empty() ? MB_ICONINFORMATION : MB_ICONWARNING;
    ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | icon);
}

void promptAndImportUserDict(HWND hwnd,
                             const SettingsState& st,
                             std::wstring* outSummary = nullptr) {
    std::vector<wchar_t> fileBuf(4096u, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter =
        L"辞書ファイル (*.tsv;*.txt)\0*.tsv;*.txt\0すべてのファイル (*.*)\0*.*\0\0";
    ofn.lpstrFile   = fileBuf.data();
    ofn.nMaxFile    = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrTitle  = kImportDlgTitle;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;

    if (::GetOpenFileNameW(&ofn) == FALSE) {
        return;
    }
    const std::vector<std::filesystem::path> paths{std::filesystem::path(fileBuf.data())};
    importUserDictFiles(hwnd, st, paths, outSummary);
}

void promptAndExportUserDict(HWND hwnd, const SettingsState& st) {
    constexpr wchar_t kDefaultExportName[] = L"user_dict.tsv";
    std::vector<wchar_t> fileBuf(4096u, L'\0');
    std::copy_n(kDefaultExportName,
                sizeof(kDefaultExportName) / sizeof(wchar_t),
                fileBuf.data());

    OPENFILENAMEW ofn{};
    ofn.lStructSize  = sizeof(ofn);
    ofn.hwndOwner    = hwnd;
    ofn.lpstrFilter  = L"TSV ファイル (*.tsv)\0*.tsv\0すべてのファイル (*.*)\0*.*\0\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrDefExt  = L"tsv";
    ofn.lpstrFile    = fileBuf.data();
    ofn.nMaxFile     = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrTitle   = L"ユーザー辞書を書き出す";
    ofn.Flags        = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_NOREADONLYRETURN;

    if (::GetSaveFileNameW(&ofn) == FALSE) {
        const DWORD dlgErr = ::CommDlgExtendedError();
        if (dlgErr != 0u) {
            std::wstring msg = L"保存ダイアログを開けませんでした。\nCommDlg error: " +
                               std::to_wstring(dlgErr);
            ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
        }
        return;
    }

    const std::filesystem::path destPath(fileBuf.data());
    // 親ディレクトリの DACL / 権限を変更しない PreserveExistingParent 契約を含む
    // 既存の exportUserDictFile() をそのまま呼び出す（独自書込は行わない）。
    const mokz::UserDictExportResult res = mokz::exportUserDictFile(st.userDictPath, destPath);
    if (!res.ok) {
        std::wstring msg = L"ユーザー辞書の書き出しに失敗しました。\n";
        msg += utf8ToWide(res.errorReason);
        ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
        return;
    }

    std::wstring msg = L"エクスポート完了: " + std::to_wstring(res.entryCount) + L" 件\n";
    msg += destPath.wstring();
    ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONINFORMATION);
}

std::vector<std::filesystem::path> extractPathsFromHdrop(HDROP hDrop) {
    std::vector<std::filesystem::path> paths;
    if (hDrop == nullptr) return paths;
    const UINT fileCount = ::DragQueryFileW(hDrop, 0xFFFFFFFFu, nullptr, 0);
    paths.reserve(fileCount);
    for (UINT i = 0; i < fileCount; ++i) {
        const UINT len = ::DragQueryFileW(hDrop, i, nullptr, 0);
        if (len == 0u) continue;
        std::wstring buf(static_cast<size_t>(len) + 1u, L'\0');
        const UINT copied = ::DragQueryFileW(hDrop, i, buf.data(), len + 1u);
        if (copied > 0u) {
            buf.resize(copied);
            paths.emplace_back(std::move(buf));
        }
    }
    return paths;
}

class DictImportDropTarget;

struct DictImportDialogState {
    const SettingsState*               settings   = nullptr;
    int                                dpi        = 96;
    HFONT                              uiFont     = nullptr;
    HWND                               lblResult  = nullptr;
    HWND                               btnBrowse  = nullptr;
    HWND                               btnClose   = nullptr;
    bool                               dragActive = false;
    bool                               dropRegOk  = false;
    bool                               closed     = false;
    std::wstring                       resultText;
    std::vector<std::filesystem::path> pendingDropPaths;
    DictImportDropTarget*              dropTarget = nullptr;

    void releaseFont() noexcept {
        if (uiFont != nullptr) {
            ::DeleteObject(uiFont);
            uiFont = nullptr;
        }
    }
};

RECT calcImportDropZoneRect(int dpi) noexcept {
    return RECT{
        scalePx(16, dpi),
        scalePx(16, dpi),
        scalePx(380, dpi),
        scalePx(168, dpi),
    };
}

class DictImportDropTarget final : public IDropTarget {
public:
    DictImportDropTarget(HWND hwnd, DictImportDialogState* state) noexcept
        : hwnd_(hwnd), state_(state) {}

    void detach() noexcept {
        hwnd_  = nullptr;
        state_ = nullptr;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (ppvObject == nullptr) return E_POINTER;
        if (::IsEqualIID(riid, IID_IUnknown) || ::IsEqualIID(riid, IID_IDropTarget)) {
            *ppvObject = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG next = refCount_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (next == 0u) {
            delete this;
        }
        return next;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj,
                                        DWORD,
                                        POINTL,
                                        DWORD* pdwEffect) override {
        acceptDrop_ = hasFileDrop(pDataObj);
        setHighlight(acceptDrop_);
        if (pdwEffect != nullptr) {
            *pdwEffect = acceptDrop_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* pdwEffect) override {
        if (pdwEffect != nullptr) {
            *pdwEffect = acceptDrop_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        acceptDrop_ = false;
        setHighlight(false);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj,
                                   DWORD,
                                   POINTL,
                                   DWORD* pdwEffect) override {
        acceptDrop_ = false;
        setHighlight(false);
        if (pdwEffect != nullptr) {
            *pdwEffect = DROPEFFECT_NONE;
        }
        if (hwnd_ == nullptr || state_ == nullptr || pDataObj == nullptr) {
            return S_OK;
        }

        FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        if (FAILED(pDataObj->GetData(&fmt, &stg))) {
            return S_OK;
        }

        std::vector<std::filesystem::path> paths;
        if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr) {
            const HDROP hDrop = static_cast<HDROP>(::GlobalLock(stg.hGlobal));
            if (hDrop != nullptr) {
                paths = extractPathsFromHdrop(hDrop);
                ::GlobalUnlock(stg.hGlobal);
            }
        }
        ::ReleaseStgMedium(&stg);

        if (!paths.empty()) {
            // Drop コールバック内で MessageBoxW を開くとドラッグ元がブロックされるため遅延実行する
            state_->pendingDropPaths.insert(
                state_->pendingDropPaths.end(),
                std::make_move_iterator(paths.begin()),
                std::make_move_iterator(paths.end()));
            ::PostMessageW(hwnd_, kMsgImportDeferredDrop, 0, 0);
            if (pdwEffect != nullptr) {
                *pdwEffect = DROPEFFECT_COPY;
            }
        }
        return S_OK;
    }

private:
    static bool hasFileDrop(IDataObject* pDataObj) noexcept {
        if (pDataObj == nullptr) return false;
        FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        return pDataObj->QueryGetData(&fmt) == S_OK;
    }

    void setHighlight(bool active) noexcept {
        if (state_ == nullptr || hwnd_ == nullptr) return;
        if (state_->dragActive != active) {
            state_->dragActive = active;
            const RECT zone = calcImportDropZoneRect(state_->dpi);
            ::InvalidateRect(hwnd_, &zone, FALSE);
        }
    }

    std::atomic<ULONG>     refCount_{1u};
    HWND                   hwnd_       = nullptr;
    DictImportDialogState* state_      = nullptr;
    bool                   acceptDrop_ = false;
};

void layoutImportDialogControls(DictImportDialogState& ds) noexcept {
    const int d = ds.dpi;
    moveChild(ds.lblResult,  16, 176, 364, 34, d);
    moveChild(ds.btnBrowse,  16, 220, 132, 28, d);
    moveChild(ds.btnClose,  288, 220,  92, 28, d);
}

void calcImportDialogOuterSize(HWND hwnd, int dpi, int& outW, int& outH) noexcept {
    RECT rc{0, 0, scalePx(kImportClientW, dpi), scalePx(kImportClientH, dpi)};
    const DWORD style   = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_STYLE));
    const DWORD exStyle = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    ::AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    outW = rc.right - rc.left;
    outH = rc.bottom - rc.top;
}

void centerChildWindowOnOwner(HWND child, HWND owner, int winW, int winH) noexcept {
    RECT ownerRc{};
    if (owner != nullptr && ::GetWindowRect(owner, &ownerRc) != FALSE) {
        const int x = ownerRc.left + ((ownerRc.right - ownerRc.left) - winW) / 2;
        const int y = ownerRc.top + ((ownerRc.bottom - ownerRc.top) - winH) / 2;
        ::SetWindowPos(child, nullptr, x, y, winW, winH, SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }
    centerWindowOnWorkArea(child, winW, winH);
}

void updateImportResultLabel(DictImportDialogState& ds, const std::wstring& summary) {
    ds.resultText = summary;
    if (ds.lblResult != nullptr) {
        ::SetWindowTextW(ds.lblResult, ds.resultText.c_str());
    }
}

void paintImportDropZone(HDC hdc, const DictImportDialogState& ds) noexcept {
    const RECT zone = calcImportDropZoneRect(ds.dpi);
    const COLORREF bgColor = ds.dragActive ? RGB(229, 241, 251) : ::GetSysColor(COLOR_WINDOW);
    const COLORREF borderColor = ds.dragActive ? RGB(0, 103, 192) : RGB(130, 138, 148);
    const COLORREF textColor = ds.dragActive ? RGB(0, 84, 166) : ::GetSysColor(COLOR_WINDOWTEXT);
    const COLORREF subTextColor = ds.dragActive ? RGB(0, 103, 192) : ::GetSysColor(COLOR_GRAYTEXT);
    const int penWidth = ds.dragActive ? scalePx(2, ds.dpi) : 1;

    HBRUSH bgBrush = ::CreateSolidBrush(bgColor);
    if (bgBrush != nullptr) {
        ::FillRect(hdc, &zone, bgBrush);
        ::DeleteObject(bgBrush);
    }

    LOGBRUSH penBrush{};
    penBrush.lbStyle = BS_SOLID;
    penBrush.lbColor = borderColor;
    penBrush.lbHatch = 0;
    const DWORD penStyle = PS_GEOMETRIC | (ds.dragActive ? PS_DASH : PS_DOT) | PS_ENDCAP_FLAT | PS_JOIN_MITER;
    HPEN dashPen = ::ExtCreatePen(
        penStyle,
        static_cast<DWORD>(penWidth > 0 ? penWidth : 1),
        &penBrush,
        0,
        nullptr);
    if (dashPen == nullptr) {
        dashPen = ::CreatePen(ds.dragActive ? PS_DASH : PS_DOT, 1, borderColor);
    }
    if (dashPen != nullptr) {
        const int inset = (penWidth > 1) ? (penWidth / 2) : 0;
        HGDIOBJ oldPen   = ::SelectObject(hdc, dashPen);
        HGDIOBJ oldBrush = ::SelectObject(hdc, ::GetStockObject(NULL_BRUSH));
        ::Rectangle(hdc, zone.left + inset, zone.top + inset,
                    zone.right - inset, zone.bottom - inset);
        ::SelectObject(hdc, oldBrush);
        ::SelectObject(hdc, oldPen);
        ::DeleteObject(dashPen);
    }

    const int prevBkMode = ::SetBkMode(hdc, TRANSPARENT);
    HGDIOBJ oldFont = (ds.uiFont != nullptr) ? ::SelectObject(hdc, ds.uiFont) : nullptr;

    const int midY = (zone.top + zone.bottom) / 2;
    RECT mainTextRc{
        zone.left + scalePx(12, ds.dpi),
        midY - scalePx(18, ds.dpi),
        zone.right - scalePx(12, ds.dpi),
        midY + scalePx(6, ds.dpi),
    };
    const wchar_t* mainText = ds.dragActive
                                  ? L"ここでドロップして取り込む"
                                  : L"ここに .txt / .tsv をドロップ";
    ::SetTextColor(hdc, textColor);
    ::DrawTextW(hdc, mainText, -1, &mainTextRc,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    RECT subTextRc{
        zone.left + scalePx(12, ds.dpi),
        midY + scalePx(6, ds.dpi),
        zone.right - scalePx(12, ds.dpi),
        midY + scalePx(26, ds.dpi),
    };
    ::SetTextColor(hdc, subTextColor);
    ::DrawTextW(hdc, L"UTF-8 / Shift_JIS（複数ファイル可）", -1, &subTextRc,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    if (oldFont != nullptr) {
        ::SelectObject(hdc, oldFont);
    }
    ::SetBkMode(hdc, prevBkMode);
}

LRESULT CALLBACK dictImportWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* ds = reinterpret_cast<DictImportDialogState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_NCCREATE: {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    case WM_CREATE: {
        if (ds == nullptr) return -1;
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ds->dpi    = queryWindowDpi(hwnd);
        ds->uiFont = createUiFont(ds->dpi);

        ds->lblResult = createCtrl(
            hwnd, L"STATIC", L"", SS_LEFT | SS_NOPREFIX, kIdImportLblResult, cs->hInstance);
        ds->btnBrowse = createCtrl(
            hwnd, L"BUTTON", L"ファイルを選択…",
            BS_PUSHBUTTON | WS_TABSTOP, kIdImportBtnBrowse, cs->hInstance);
        ds->btnClose = createCtrl(
            hwnd, L"BUTTON", L"閉じる",
            BS_DEFPUSHBUTTON | WS_TABSTOP, kIdImportBtnClose, cs->hInstance);
        if (ds->lblResult == nullptr || ds->btnBrowse == nullptr || ds->btnClose == nullptr) {
            return -1;
        }

        applyFontToChildren(hwnd, ds->uiFont);
        layoutImportDialogControls(*ds);

        // ドラッグ中ハイライト対応のため IDropTarget を優先登録し、失敗時は WM_DROPFILES へフォールバックする
        auto* target = new (std::nothrow) DictImportDropTarget(hwnd, ds);
        if (target != nullptr) {
            if (SUCCEEDED(::RegisterDragDrop(hwnd, target))) {
                ds->dropTarget = target;
                ds->dropRegOk  = true;
            } else {
                target->detach();
                target->Release();
            }
        }
        if (!ds->dropRegOk) {
            ::DragAcceptFiles(hwnd, TRUE);
        }

        int winW = 0;
        int winH = 0;
        calcImportDialogOuterSize(hwnd, ds->dpi, winW, winH);
        centerChildWindowOnOwner(hwnd, ::GetWindow(hwnd, GW_OWNER), winW, winH);
        return 0;
    }

    case WM_DPICHANGED: {
        if (ds == nullptr) return 0;
        const int newDpi = static_cast<int>(HIWORD(wParam));
        if (newDpi > 0) {
            ds->dpi = newDpi;
            ds->releaseFont();
            ds->uiFont = createUiFont(ds->dpi);
            applyFontToChildren(hwnd, ds->uiFont);
            layoutImportDialogControls(*ds);
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested != nullptr) {
                ::SetWindowPos(
                    hwnd, nullptr,
                    suggested->left, suggested->top,
                    suggested->right - suggested->left,
                    suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
            }
            ::InvalidateRect(hwnd, nullptr, TRUE);
        }
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        ::SetBkMode(hdc, TRANSPARENT);
        ::SetTextColor(hdc, ::GetSysColor(COLOR_WINDOWTEXT));
        return reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_3DFACE));
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = ::BeginPaint(hwnd, &ps);
        if (ds != nullptr) {
            paintImportDropZone(hdc, *ds);
        }
        ::EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_COMMAND: {
        if (ds == nullptr) return 0;
        const int id   = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (code != BN_CLICKED && id != kIdImportBtnClose) {
            return 0;
        }
        if (id == kIdImportBtnBrowse && ds->settings != nullptr) {
            std::wstring summary;
            promptAndImportUserDict(hwnd, *ds->settings, &summary);
            if (!summary.empty()) {
                updateImportResultLabel(*ds, summary);
            }
            return 0;
        }
        if (id == kIdImportBtnClose) {
            ::SendMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        return 0;
    }

    case kMsgImportDeferredDrop: {
        if (ds != nullptr && ds->settings != nullptr && !ds->pendingDropPaths.empty()) {
            std::vector<std::filesystem::path> paths;
            paths.swap(ds->pendingDropPaths);
            std::wstring summary;
            importUserDictFiles(hwnd, *ds->settings, paths, &summary);
            if (!summary.empty()) {
                updateImportResultLabel(*ds, summary);
            }
        }
        return 0;
    }

    case WM_DROPFILES: {
        const HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        const std::vector<std::filesystem::path> paths = extractPathsFromHdrop(hDrop);
        ::DragFinish(hDrop);
        if (ds != nullptr && ds->settings != nullptr && !paths.empty()) {
            std::wstring summary;
            importUserDictFiles(hwnd, *ds->settings, paths, &summary);
            if (!summary.empty()) {
                updateImportResultLabel(*ds, summary);
            }
        }
        return 0;
    }

    case WM_CLOSE: {
        if (ds != nullptr) {
            ds->closed = true;
        }
        const HWND owner = ::GetWindow(hwnd, GW_OWNER);
        if (owner != nullptr) {
            ::EnableWindow(owner, TRUE);
        }
        ::DestroyWindow(hwnd);
        if (owner != nullptr) {
            ::SetActiveWindow(owner);
        }
        return 0;
    }

    case WM_DESTROY:
        if (ds != nullptr) {
            if (ds->dropRegOk) {
                (void)::RevokeDragDrop(hwnd);
                ds->dropRegOk = false;
            } else {
                ::DragAcceptFiles(hwnd, FALSE);
            }
            if (ds->dropTarget != nullptr) {
                ds->dropTarget->detach();
                ds->dropTarget->Release();
                ds->dropTarget = nullptr;
            }
            ds->pendingDropPaths.clear();
            ds->releaseFont();
            ds->closed = true;
        }
        return 0;

    default:
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void showDictImportDialog(HWND owner, const SettingsState& st) {
    HINSTANCE hInst = reinterpret_cast<HINSTANCE>(::GetWindowLongPtrW(owner, GWLP_HINSTANCE));
    DictImportDialogState ds;
    ds.settings = &st;

    constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    HWND dlg = ::CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kImportDlgClass,
        kImportDlgTitle,
        kStyle,
        CW_USEDEFAULT, CW_USEDEFAULT,
        scalePx(kImportClientW, 96),
        scalePx(kImportClientH, 96),
        owner,
        nullptr,
        hInst,
        &ds);
    if (dlg == nullptr) {
        promptAndImportUserDict(owner, st);
        return;
    }

    if (owner != nullptr) {
        ::EnableWindow(owner, FALSE);
    }
    ::ShowWindow(dlg, SW_SHOW);
    ::UpdateWindow(dlg);
    ::SetForegroundWindow(dlg);

    MSG msg{};
    while (!ds.closed && ::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!::IsDialogMessageW(dlg, &msg)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }
    if (msg.message == WM_QUIT) {
        if (owner != nullptr) {
            ::EnableWindow(owner, TRUE);
        }
        if (::IsWindow(dlg)) {
            ::DestroyWindow(dlg);
        }
        ::PostQuitMessage(static_cast<int>(msg.wParam));
        return;
    }
    if (owner != nullptr) {
        ::EnableWindow(owner, TRUE);
        ::SetActiveWindow(owner);
    }
}

bool saveSettings(HWND hwnd, const SettingsState& st) {
    mokz::ConfigPatch patch;
    const bool isMsIme = (::SendMessageW(st.radMsIme, BM_GETCHECK, 0, 0) == BST_CHECKED);
    patch.profile         = isMsIme ? mokz::KeymapProfile::MsIme : mokz::KeymapProfile::Mozc;
    patch.userDict        = (::SendMessageW(st.chkUserDict, BM_GETCHECK, 0, 0) == BST_CHECKED);
    patch.userDictRescore = (::SendMessageW(st.chkUserDictRescore, BM_GETCHECK, 0, 0) == BST_CHECKED);
    patch.learning        = (::SendMessageW(st.chkLearning, BM_GETCHECK, 0, 0) == BST_CHECKED);
    patch.learningRescore = (::SendMessageW(st.chkLearningRescore, BM_GETCHECK, 0, 0) == BST_CHECKED);

    // commit_on_segment_move は UI 非公開のため patch に含めず、updateConfigFileAtomically() で既存値を温存する
    std::string writeError;
    if (!mokz::updateConfigFileAtomically(st.configPath, patch, &writeError)) {
        std::wstring msg = L"設定の保存に失敗しました。\n";
        msg += diagnosticToWide(writeError);
        ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONERROR);
        return false;
    }
    return true;
}

bool createAllControls(HWND hwnd, SettingsState& st, HINSTANCE hInst) noexcept {
    st.grpProfile = createCtrl(
        hwnd, L"BUTTON", L"キー操作スタイル", BS_GROUPBOX, kIdGroupProfile, hInst);
    st.radMozc = createCtrl(
        hwnd, L"BUTTON", L"Mozc 互換", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, kIdRadMozc, hInst);
    st.radMsIme = createCtrl(
        hwnd, L"BUTTON", L"MS-IME 互換", BS_AUTORADIOBUTTON, kIdRadMsIme, hInst);

    st.grpFeatures = createCtrl(
        hwnd, L"BUTTON", L"機能設定", BS_GROUPBOX | WS_GROUP, kIdGroupFeatures, hInst);
    st.chkUserDict = createCtrl(
        hwnd, L"BUTTON", L"ユーザー辞書を有効にする (user_dict)",
        BS_AUTOCHECKBOX | WS_TABSTOP, kIdChkUserDict, hInst);
    st.chkUserDictRescore = createCtrl(
        hwnd, L"BUTTON", L"スコア再計算に反映する (user_dict_rescore)",
        BS_AUTOCHECKBOX | WS_TABSTOP, kIdChkUserDictRescore, hInst);
    st.chkLearning = createCtrl(
        hwnd, L"BUTTON", L"学習機能を有効にする (learning)",
        BS_AUTOCHECKBOX | WS_TABSTOP, kIdChkLearning, hInst);
    st.chkLearningRescore = createCtrl(
        hwnd, L"BUTTON", L"スコア再計算に反映する (learning_rescore)",
        BS_AUTOCHECKBOX | WS_TABSTOP, kIdChkLearningRescore, hInst);

    st.btnOpenDir = createCtrl(
        hwnd, L"BUTTON", L"設定・辞書フォルダを開く",
        BS_PUSHBUTTON | WS_TABSTOP, kIdBtnOpenDir, hInst);
    st.btnOpenDict = createCtrl(
        hwnd, L"BUTTON", L"user_dict.tsv を開く",
        BS_PUSHBUTTON | WS_TABSTOP, kIdBtnOpenDict, hInst);
    st.btnImportDict = createCtrl(
        hwnd, L"BUTTON", L"ユーザー辞書を取り込む",
        BS_PUSHBUTTON | WS_TABSTOP, kIdBtnImportDict, hInst);
    st.btnExportDict = createCtrl(
        hwnd, L"BUTTON", L"辞書を書き出す…",
        BS_PUSHBUTTON | WS_TABSTOP, kIdBtnExportDict, hInst);

    st.lblHint = createCtrl(
        hwnd, L"STATIC", L"設定は再インストール不要で自動反映されます。",
        SS_LEFT | SS_NOPREFIX, kIdLblHint, hInst);
    st.lblVersion = createCtrl(
        hwnd, L"STATIC", kAppVersionText,
        SS_RIGHT | SS_NOPREFIX, kIdLblVersion, hInst);
    st.lblWarning = createCtrl(
        hwnd, L"STATIC", st.hasLoadWarnings ? st.warningSummary.c_str() : L"",
        SS_LEFT | SS_NOPREFIX, kIdLblWarning, hInst);

    st.btnDefaults = createCtrl(
        hwnd, L"BUTTON", L"既定に戻す",
        BS_PUSHBUTTON | WS_TABSTOP, kIdBtnDefaults, hInst);
    st.btnSave = createCtrl(
        hwnd, L"BUTTON", L"保存して閉じる",
        BS_DEFPUSHBUTTON | WS_TABSTOP, kIdBtnSave, hInst);
    st.btnCancel = createCtrl(
        hwnd, L"BUTTON", L"キャンセル",
        BS_PUSHBUTTON | WS_TABSTOP, kIdBtnCancel, hInst);

    return st.grpProfile != nullptr && st.radMozc != nullptr && st.radMsIme != nullptr &&
           st.grpFeatures != nullptr && st.chkUserDict != nullptr &&
           st.chkUserDictRescore != nullptr && st.chkLearning != nullptr &&
           st.chkLearningRescore != nullptr &&
           st.btnOpenDir != nullptr && st.btnOpenDict != nullptr &&
           st.btnImportDict != nullptr && st.btnExportDict != nullptr &&
           st.lblHint != nullptr && st.lblVersion != nullptr && st.lblWarning != nullptr &&
           st.btnDefaults != nullptr && st.btnSave != nullptr && st.btnCancel != nullptr;
}

LRESULT CALLBACK settingsWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<SettingsState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_NCCREATE: {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    case WM_CREATE: {
        if (st == nullptr) return -1;
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        st->dpi    = queryWindowDpi(hwnd);
        st->uiFont = createUiFont(st->dpi);
        if (!createAllControls(hwnd, *st, cs->hInstance)) {
            return -1;
        }
        applyFontToChildren(hwnd, st->uiFont);
        layoutControls(*st);
        applyConfigToControls(*st, st->initialConfig);
        ::DragAcceptFiles(hwnd, TRUE);

        int winW = 0;
        int winH = 0;
        calcOuterWindowSize(hwnd, st->dpi, winW, winH);
        centerWindowOnWorkArea(hwnd, winW, winH);
        return 0;
    }

    case WM_DPICHANGED: {
        if (st == nullptr) return 0;
        const int newDpi = static_cast<int>(HIWORD(wParam));
        if (newDpi > 0) {
            st->dpi = newDpi;
            st->releaseFont();
            st->uiFont = createUiFont(st->dpi);
            applyFontToChildren(hwnd, st->uiFont);
            layoutControls(*st);
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested != nullptr) {
                ::SetWindowPos(
                    hwnd, nullptr,
                    suggested->left, suggested->top,
                    suggested->right - suggested->left,
                    suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        const HWND ctrl = reinterpret_cast<HWND>(lParam);
        ::SetBkMode(hdc, TRANSPARENT);
        const bool isVersion = (st != nullptr && ctrl == st->lblVersion);
        ::SetTextColor(hdc, ::GetSysColor(isVersion ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT));
        return reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_3DFACE));
    }

    case WM_COMMAND: {
        if (st == nullptr) return 0;
        const int id   = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (code != BN_CLICKED && id != kIdBtnSave && id != kIdBtnCancel) {
            return 0;
        }
        switch (id) {
        case kIdRadMozc:
            syncRadioTabStop(*st, false);
            return 0;
        case kIdRadMsIme:
            syncRadioTabStop(*st, true);
            return 0;
        case kIdChkUserDict:
        case kIdChkLearning:
            syncRescoreCheckEnabled(*st);
            return 0;
        case kIdBtnOpenDir:
            openDataFolder(hwnd, *st);
            return 0;
        case kIdBtnOpenDict:
            openUserDictFile(hwnd, *st);
            return 0;
        case kIdBtnImportDict:
            showDictImportDialog(hwnd, *st);
            return 0;
        case kIdBtnExportDict:
            promptAndExportUserDict(hwnd, *st);
            return 0;
        case kIdBtnDefaults:
            applyConfigToControls(*st, mokz::MokzConfig{});
            return 0;
        case kIdBtnSave:
            if (saveSettings(hwnd, *st)) {
                ::DestroyWindow(hwnd);
            }
            return 0;
        case kIdBtnCancel:
            ::DestroyWindow(hwnd);
            return 0;
        default:
            return 0;
        }
    }

    case WM_DROPFILES: {
        const HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        const std::vector<std::filesystem::path> paths = extractPathsFromHdrop(hDrop);
        ::DragFinish(hDrop);
        if (st != nullptr && !paths.empty()) {
            importUserDictFiles(hwnd, *st, paths);
        }
        return 0;
    }

    case WM_CLOSE:
        ::DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        ::DragAcceptFiles(hwnd, FALSE);
        if (st != nullptr) {
            st->releaseFont();
        }
        ::PostQuitMessage(0);
        return 0;

    default:
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

class UniqueMutex {
public:
    UniqueMutex(HANDLE h, bool owned) noexcept : h_(h), owned_(h != nullptr && owned) {}
    ~UniqueMutex() noexcept {
        reset();
    }
    UniqueMutex(const UniqueMutex&) = delete;
    UniqueMutex& operator=(const UniqueMutex&) = delete;
    HANDLE get() const noexcept { return h_; }
    void setOwned(bool owned) noexcept { owned_ = (h_ != nullptr && owned); }
    void reset() noexcept {
        if (h_ != nullptr) {
            if (owned_) {
                ::ReleaseMutex(h_);
                owned_ = false;
            }
            ::CloseHandle(h_);
            h_ = nullptr;
        }
    }

private:
    HANDLE h_     = nullptr;
    bool   owned_ = false;
};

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

HICON loadAppIcon(HINSTANCE hInstance, int cx, int cy) noexcept {
    bool isLight = false;
    UINT iconId = IDI_MOKZ_KELP;
    if (querySystemUsesLightTheme(isLight)) {
        iconId = isLight ? IDI_MOKZ_LIGHT : IDI_MOKZ_DARK;
    }
    HANDLE h = ::LoadImageW(
        hInstance, MAKEINTRESOURCEW(iconId), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR | LR_SHARED);
    if (h == nullptr && iconId != IDI_MOKZ_KELP) {
        h = ::LoadImageW(
            hInstance, MAKEINTRESOURCEW(IDI_MOKZ_KELP), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR | LR_SHARED);
    }
    if (h != nullptr) {
        return static_cast<HICON>(h);
    }
    return ::LoadIconW(nullptr, IDI_APPLICATION);
}

bool focusExistingSettingsWindow() noexcept {
    HWND existing = ::FindWindowW(kWindowClass, nullptr);
    if (existing == nullptr) {
        return false;
    }
    if (::IsIconic(existing)) {
        ::ShowWindow(existing, SW_RESTORE);
    }
    ::SetForegroundWindow(existing);
    return true;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    // 2-4: 単一インスタンス Mutex を同一ユーザー＋Medium IL 以上の保護 SDDL で作成し、
    // Low IL による先取り DoS を防ぐ。
    mokz::ipc::ProcessIdentity identity;
    mokz::ipc::PipeSecurityAttributes ownerSa;
    const bool hasIdentity = mokz::ipc::queryCurrentProcessIdentity(identity);
    const bool hasOwnerSa  = hasIdentity && ownerSa.initForOwnerOnly(identity);

    std::wstring mutexName = kInstanceMutex;
    if (hasIdentity && !identity.userSidHash.empty()) {
        mutexName += L"-";
        mutexName += mokz::ipc::utf8ToWide(identity.userSidHash);
    }

    HANDLE rawMutex = ::CreateMutexW(
        hasOwnerSa ? ownerSa.get() : nullptr,
        TRUE,
        mutexName.c_str());
    const DWORD mutexErr = ::GetLastError();
    UniqueMutex singleMutex(rawMutex, rawMutex != nullptr && mutexErr != ERROR_ALREADY_EXISTS);

    if (singleMutex.get() != nullptr && mutexErr == ERROR_ALREADY_EXISTS) {
        const bool trustedExisting =
            hasIdentity &&
            mokz::ipc::verifyKernelObjectOwnerAndIntegrity(
                singleMutex.get(), identity, SECURITY_MANDATORY_MEDIUM_RID);
        if (focusExistingSettingsWindow()) {
            return 0;
        }
        if (trustedExisting) {
            // 正規の先行インスタンスがウィンドウ生成中または終了直前の可能性があるため短時間だけ待機する。
            // - ウィンドウが出現したら前面化して終了
            // - 先行インスタンスが正常／異常終了 (WAIT_OBJECT_0 / WAIT_ABANDONED) したら所有権を引き継いで起動継続
            // - タイムアウト後もウィンドウが出現しない場合（先行ハング等）は起動不能を防ぐため Mutex を手放して起動継続
            bool acquired = false;
            for (int attempt = 0; attempt < 10; ++attempt) {
                const DWORD waitRes = ::WaitForSingleObject(singleMutex.get(), 50);
                if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_ABANDONED) {
                    singleMutex.setOwned(true);
                    acquired = true;
                    break;
                }
                if (focusExistingSettingsWindow()) {
                    return 0;
                }
                if (waitRes == WAIT_FAILED) {
                    break;
                }
            }
            if (focusExistingSettingsWindow()) {
                return 0;
            }
            if (!acquired) {
                singleMutex.reset();
            }
        } else {
            // Low IL 等による先取り検知かつ既存ウィンドウなし: 偽 Mutex ハンドルを手放して起動を継続する
            singleMutex.reset();
        }
    } else if (singleMutex.get() == nullptr) {
        // 排他 DACL 先取り (ERROR_ACCESS_DENIED) 等: 既存ウィンドウがあれば前面化、なければ起動継続
        if (focusExistingSettingsWindow()) {
            return 0;
        }
    }

    const HRESULT oleHr = ::OleInitialize(nullptr);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_STANDARD_CLASSES;
    (void)::InitCommonControlsEx(&icc);

    SettingsState state;
    state.configPath = mokz::resolveDefaultConfigPath();
    if (state.configPath.empty()) {
        ::MessageBoxW(nullptr, L"config.ini のパスを解決できませんでした。", kAppTitle,
                      MB_OK | MB_ICONERROR);
        if (SUCCEEDED(oleHr)) ::OleUninitialize();
        return 1;
    }
    std::error_code absEc;
    const std::filesystem::path absConfigPath = std::filesystem::absolute(state.configPath, absEc);
    if (!absEc && !absConfigPath.empty()) {
        state.configPath = absConfigPath.lexically_normal();
    } else if (state.configPath.parent_path().empty()) {
        ::MessageBoxW(nullptr, L"config.ini のフォルダパスを解決できませんでした。", kAppTitle,
                      MB_OK | MB_ICONERROR);
        if (SUCCEEDED(oleHr)) ::OleUninitialize();
        return 1;
    }
    state.dataDir = state.configPath.parent_path();
    if (state.dataDir.empty()) {
        ::MessageBoxW(nullptr, L"config.ini のフォルダパスを解決できませんでした。", kAppTitle,
                      MB_OK | MB_ICONERROR);
        if (SUCCEEDED(oleHr)) ::OleUninitialize();
        return 1;
    }
    state.userDictPath = state.dataDir / L"user_dict.tsv";

    const mokz::ConfigLoadResult loaded = mokz::loadConfigFile(state.configPath);
    state.initialConfig = loaded.config;
    if (!loaded.warnings.empty()) {
        state.hasLoadWarnings = true;
        state.warningSummary  =
            L"※ config.ini に警告があります（不正項目は既定値表示）。";
    }

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &settingsWindowProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon         = loadAppIcon(hInstance, ::GetSystemMetrics(SM_CXICON), ::GetSystemMetrics(SM_CYICON));
    wc.hIconSm       = loadAppIcon(hInstance, ::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON));
    wc.hbrBackground = ::GetSysColorBrush(COLOR_3DFACE);
    wc.lpszClassName = kWindowClass;
    if (::RegisterClassExW(&wc) == 0) {
        ::MessageBoxW(nullptr, L"設定ウィンドウの初期化に失敗しました。", kAppTitle,
                      MB_OK | MB_ICONERROR);
        if (SUCCEEDED(oleHr)) ::OleUninitialize();
        return 1;
    }

    WNDCLASSEXW importWc{};
    importWc.cbSize        = sizeof(importWc);
    importWc.lpfnWndProc   = &dictImportWindowProc;
    importWc.hInstance     = hInstance;
    importWc.hCursor       = ::LoadCursorW(nullptr, IDC_ARROW);
    importWc.hIcon         = wc.hIcon;
    importWc.hIconSm       = wc.hIconSm;
    importWc.hbrBackground = ::GetSysColorBrush(COLOR_3DFACE);
    importWc.lpszClassName = kImportDlgClass;
    if (::RegisterClassExW(&importWc) == 0) {
        ::MessageBoxW(nullptr, L"辞書取り込みダイアログの初期化に失敗しました。", kAppTitle,
                      MB_OK | MB_ICONERROR);
        ::UnregisterClassW(kWindowClass, hInstance);
        if (SUCCEEDED(oleHr)) ::OleUninitialize();
        return 1;
    }

    constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    HWND hwnd = ::CreateWindowExW(
        0,
        kWindowClass,
        kAppTitle,
        kStyle,
        CW_USEDEFAULT, CW_USEDEFAULT,
        scalePx(kBaseClientW, 96),
        scalePx(kBaseClientH, 96),
        nullptr,
        nullptr,
        hInstance,
        &state);
    if (hwnd == nullptr) {
        ::UnregisterClassW(kImportDlgClass, hInstance);
        ::UnregisterClassW(kWindowClass, hInstance);
        ::MessageBoxW(nullptr, L"設定ウィンドウを作成できませんでした。", kAppTitle,
                      MB_OK | MB_ICONERROR);
        if (SUCCEEDED(oleHr)) ::OleUninitialize();
        return 1;
    }

    ::ShowWindow(hwnd, nCmdShow);
    ::UpdateWindow(hwnd);
    ::SetForegroundWindow(hwnd);

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!::IsDialogMessageW(hwnd, &msg)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }

    ::UnregisterClassW(kImportDlgClass, hInstance);
    ::UnregisterClassW(kWindowClass, hInstance);
    if (SUCCEEDED(oleHr)) {
        ::OleUninitialize();
    }
    return 0;
}
