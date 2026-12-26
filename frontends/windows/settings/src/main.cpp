#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>

#include "mokz/config/mokz_config.hpp"
#include "mokz/ipc/pipe_security.hpp"
#include "mokz/storage/user_dict_import.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr wchar_t kWindowClass[]   = L"MokzSettingsWindowV1";
constexpr wchar_t kInstanceMutex[] = L"Local\\MokzSettingsWindowMutexV1";
constexpr wchar_t kAppTitle[]      = L"Mokz 設定";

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
constexpr int kIdBtnSave            = IDOK;
constexpr int kIdBtnCancel          = IDCANCEL;

constexpr int kBaseClientW = 468;
constexpr int kBaseClientH = 354;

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
    HWND lblHint       = nullptr;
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

    moveChild(st.btnOpenDir,    16, 234, 168,  30, d);
    moveChild(st.btnOpenDict,  192, 234, 144,  30, d);
    moveChild(st.btnImportDict, 344, 234, 108,  30, d);

    moveChild(st.lblHint,     16, 272, 436,  20, d);
    moveChild(st.lblWarning,  16, 290, 436,  18, d);

    moveChild(st.btnDefaults, 16, 312, 108,  28, d);
    moveChild(st.btnSave,    232, 312, 120,  28, d);
    moveChild(st.btnCancel,  360, 312,  92,  28, d);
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
                         const std::vector<std::filesystem::path>& paths) {
    if (paths.empty()) return;
    if (!ensureDirectoryExists(hwnd, st.dataDir)) {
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
        ::MessageBoxW(hwnd, msg.c_str(), kAppTitle, MB_OK | MB_ICONWARNING);
        return;
    }

    std::wstring msg =
        L"追加 " + std::to_wstring(totalAdded) +
        L" 件 / 重複スキップ " + std::to_wstring(totalDup) +
        L" 件 / 読み込み不可 " + std::to_wstring(totalInvalid) + L" 件";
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

void promptAndImportUserDict(HWND hwnd, const SettingsState& st) {
    std::vector<wchar_t> fileBuf(4096u, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter =
        L"辞書ファイル (*.tsv;*.txt)\0*.tsv;*.txt\0すべてのファイル (*.*)\0*.*\0\0";
    ofn.lpstrFile   = fileBuf.data();
    ofn.nMaxFile    = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrTitle  = L"ユーザー辞書に取り込むファイルを選択";
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;

    if (::GetOpenFileNameW(&ofn) == FALSE) {
        return;
    }
    const std::vector<std::filesystem::path> paths{std::filesystem::path(fileBuf.data())};
    importUserDictFiles(hwnd, st, paths);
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
        hwnd, L"BUTTON", L"辞書を取り込む",
        BS_PUSHBUTTON | WS_TABSTOP, kIdBtnImportDict, hInst);

    st.lblHint = createCtrl(
        hwnd, L"STATIC", L"設定は再インストール不要で自動反映されます。",
        SS_LEFT | SS_NOPREFIX, kIdLblHint, hInst);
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
           st.btnImportDict != nullptr &&
           st.lblHint != nullptr && st.lblWarning != nullptr &&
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
        ::SetBkMode(hdc, TRANSPARENT);
        ::SetTextColor(hdc, ::GetSysColor(COLOR_WINDOWTEXT));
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
            promptAndImportUserDict(hwnd, *st);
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
        std::vector<std::filesystem::path> paths;
        if (st != nullptr) {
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
        }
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

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_STANDARD_CLASSES;
    (void)::InitCommonControlsEx(&icc);

    SettingsState state;
    state.configPath = mokz::resolveDefaultConfigPath();
    if (state.configPath.empty()) {
        ::MessageBoxW(nullptr, L"config.ini のパスを解決できませんでした。", kAppTitle,
                      MB_OK | MB_ICONERROR);
        return 1;
    }
    std::error_code absEc;
    const std::filesystem::path absConfigPath = std::filesystem::absolute(state.configPath, absEc);
    if (!absEc && !absConfigPath.empty()) {
        state.configPath = absConfigPath.lexically_normal();
    } else if (state.configPath.parent_path().empty()) {
        ::MessageBoxW(nullptr, L"config.ini のフォルダパスを解決できませんでした。", kAppTitle,
                      MB_OK | MB_ICONERROR);
        return 1;
    }
    state.dataDir = state.configPath.parent_path();
    if (state.dataDir.empty()) {
        ::MessageBoxW(nullptr, L"config.ini のフォルダパスを解決できませんでした。", kAppTitle,
                      MB_OK | MB_ICONERROR);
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
    wc.hIcon         = ::LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm       = wc.hIcon;
    wc.hbrBackground = ::GetSysColorBrush(COLOR_3DFACE);
    wc.lpszClassName = kWindowClass;
    if (::RegisterClassExW(&wc) == 0) {
        ::MessageBoxW(nullptr, L"設定ウィンドウの初期化に失敗しました。", kAppTitle,
                      MB_OK | MB_ICONERROR);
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
        ::UnregisterClassW(kWindowClass, hInstance);
        ::MessageBoxW(nullptr, L"設定ウィンドウを作成できませんでした。", kAppTitle,
                      MB_OK | MB_ICONERROR);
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

    ::UnregisterClassW(kWindowClass, hInstance);
    return 0;
}
