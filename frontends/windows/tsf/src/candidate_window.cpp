#include "candidate_window.hpp"
#include "globals.hpp"
#include "mokz/ipc/pipe_security.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace mokz::tsf {

namespace {

constexpr wchar_t kCandidateWndClass[] = L"MokzTsfCandidateWindowV1";

// Win10 / Win11 DWM 属性定数（MinGW / 旧 SDK でも静的リンク不要で動的解決できるようローカル定義）
constexpr DWORD kDwmwaUseImmersiveDarkMode   = 20;
constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwaBorderColor            = 34;
constexpr DWORD kDwmwcpRound                 = 2;

using PfnDwmSetWindowAttribute              = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
using PfnGetDpiForMonitor                   = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
using PfnGetDpiForWindow                    = UINT(WINAPI*)(HWND);
using PfnGetThreadDpiAwarenessContext       = HANDLE(WINAPI*)();
using PfnGetAwarenessFromDpiAwarenessContext = int(WINAPI*)(HANDLE);

constexpr int kDpiAwarenessInvalid          = -1;
constexpr int kDpiAwarenessPerMonitorAware  = 2;

struct ThemePalette {
    COLORREF bg;
    COLORREF border;
    COLORREF text;
    COLORREF indexText;
    COLORREF selBg;
    COLORREF selAccent;
    COLORREF selText;
    COLORREF selIndexText;
    COLORREF hoverBg;
    COLORREF footerBg;
    COLORREF footerText;
    COLORREF divider;
};

constexpr ThemePalette kLightPalette{
    RGB(252, 252, 253), // bg
    RGB(216, 220, 228), // border
    RGB(24, 24, 28),    // text
    RGB(128, 134, 145), // indexText (muted gray)
    RGB(232, 242, 252), // selBg (#E8F2FC)
    RGB(0, 103, 192),   // selAccent (#0067C0)
    RGB(18, 22, 28),    // selText
    RGB(92, 106, 124),  // selIndexText
    RGB(241, 243, 247), // hoverBg
    RGB(246, 247, 250), // footerBg
    RGB(110, 116, 128), // footerText
    RGB(232, 235, 241), // divider
};

constexpr ThemePalette kDarkPalette{
    RGB(34, 34, 36),    // bg
    RGB(66, 66, 72),    // border
    RGB(243, 243, 245), // text
    RGB(148, 152, 162), // indexText (muted gray)
    RGB(53, 53, 53),    // selBg (#353535)
    RGB(96, 205, 255),  // selAccent (#60CDFF)
    RGB(255, 255, 255), // selText
    RGB(172, 178, 188), // selIndexText
    RGB(45, 45, 48),    // hoverBg
    RGB(30, 30, 32),    // footerBg
    RGB(148, 152, 162), // footerText
    RGB(52, 52, 56),    // divider
};

bool querySystemHighContrast() noexcept {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE) {
        return (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
    }
    return false;
}

ThemePalette buildHighContrastPalette() noexcept {
    const COLORREF bg     = ::GetSysColor(COLOR_WINDOW);
    const COLORREF fg     = ::GetSysColor(COLOR_WINDOWTEXT);
    const COLORREF selBg  = ::GetSysColor(COLOR_HIGHLIGHT);
    const COLORREF selFg  = ::GetSysColor(COLOR_HIGHLIGHTTEXT);
    const COLORREF frame  = ::GetSysColor(COLOR_WINDOWFRAME);
    const COLORREF border = (frame != bg) ? frame : fg;
    const COLORREF btnBg  = ::GetSysColor(COLOR_BTNFACE);
    const COLORREF hover  = (btnBg != bg && btnBg != selBg) ? btnBg : bg;
    return ThemePalette{
        bg,     // bg
        border, // border
        fg,     // text
        fg,     // indexText
        selBg,  // selBg
        selFg,  // selAccent
        selFg,  // selText
        selFg,  // selIndexText
        hover,  // hoverBg
        bg,     // footerBg
        fg,     // footerText
        border, // divider
    };
}

ThemePalette resolveActivePalette(bool darkTheme, bool highContrast) noexcept {
    if (highContrast) {
        return buildHighContrastPalette();
    }
    return darkTheme ? kDarkPalette : kLightPalette;
}

bool querySystemDarkTheme() noexcept {
    DWORD value     = 1;
    DWORD valueSize = sizeof(value);
    const LSTATUS st = ::RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &valueSize);
    if (st == ERROR_SUCCESS) {
        return value == 0;
    }
    return false;
}

int scaleByDpi(int px96, int dpi) noexcept {
    return (px96 * dpi + 48) / 96;
}

int queryDpiYForRect(const RECT& rc, HWND hwnd) noexcept {
    // ホストスレッドが DPI-Unaware または System-DPI-Aware の場合は GetDpiForWindow(hwnd) を優先し、
    // 4K 200% 環境での DWM 仮想化による二重拡大 (400%) を防ぐ。
    // Per-Monitor DPI Aware の場合は移動先モニタの物理 DPI (GetDpiForMonitor) を即座に取得する。
    HMODULE hUser32 = ::GetModuleHandleW(L"user32.dll");
    int awareness = kDpiAwarenessInvalid;
    if (hUser32 != nullptr) {
        const auto pGetThreadCtx = reinterpret_cast<PfnGetThreadDpiAwarenessContext>(
            ::GetProcAddress(hUser32, "GetThreadDpiAwarenessContext"));
        const auto pGetAwareness = reinterpret_cast<PfnGetAwarenessFromDpiAwarenessContext>(
            ::GetProcAddress(hUser32, "GetAwarenessFromDpiAwarenessContext"));
        if (pGetThreadCtx != nullptr && pGetAwareness != nullptr) {
            awareness = pGetAwareness(pGetThreadCtx());
        }
        if (hwnd != nullptr &&
            awareness != kDpiAwarenessInvalid &&
            awareness != kDpiAwarenessPerMonitorAware) {
            const auto pGetDpiForWindow = reinterpret_cast<PfnGetDpiForWindow>(
                ::GetProcAddress(hUser32, "GetDpiForWindow"));
            if (pGetDpiForWindow != nullptr) {
                const UINT winDpi = pGetDpiForWindow(hwnd);
                if (winDpi > 0) {
                    return static_cast<int>(winDpi);
                }
            }
        }
    }

    HMONITOR hMon = ::MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    if (hMon != nullptr) {
        HMODULE hShcore = ::GetModuleHandleW(L"shcore.dll");
        bool loadedHere = false;
        if (hShcore == nullptr) {
            hShcore = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            loadedHere = (hShcore != nullptr);
        }
        if (hShcore != nullptr) {
            const auto pGetDpiForMonitor = reinterpret_cast<PfnGetDpiForMonitor>(
                ::GetProcAddress(hShcore, "GetDpiForMonitor"));
            UINT dpiX = 0;
            UINT dpiY = 0;
            const bool ok = (pGetDpiForMonitor != nullptr &&
                             SUCCEEDED(pGetDpiForMonitor(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) &&
                             dpiY > 0);
            if (loadedHere) {
                ::FreeLibrary(hShcore);
            }
            if (ok) {
                return static_cast<int>(dpiY);
            }
        }
    }

    HDC hdc = ::GetDC(nullptr);
    int dpiY = 96;
    if (hdc != nullptr) {
        dpiY = ::GetDeviceCaps(hdc, LOGPIXELSY);
        ::ReleaseDC(nullptr, hdc);
    }
    return dpiY > 0 ? dpiY : 96;
}

void drawRoundedFilledRect(HDC hdc,
                           const RECT& rc,
                           int cornerDiameter,
                           COLORREF fillColor) noexcept {
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;
    HBRUSH brush = ::CreateSolidBrush(fillColor);
    HPEN   pen   = ::CreatePen(PS_SOLID, 1, fillColor);
    HGDIOBJ oldBrush = brush ? ::SelectObject(hdc, brush) : nullptr;
    HGDIOBJ oldPen   = pen ? ::SelectObject(hdc, pen) : nullptr;
    ::RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, cornerDiameter, cornerDiameter);
    if (oldPen != nullptr) ::SelectObject(hdc, oldPen);
    if (oldBrush != nullptr) ::SelectObject(hdc, oldBrush);
    if (pen != nullptr) ::DeleteObject(pen);
    if (brush != nullptr) ::DeleteObject(brush);
}

// M-2: noexcept 描画・レイアウト関数内で std::wstring のヒープ確保を排除する固定長バッファ変換
std::size_t formatUintToBuf(wchar_t* dst, std::size_t cap, std::uint32_t value) noexcept {
    if (dst == nullptr || cap < 2u) {
        if (dst != nullptr && cap > 0u) dst[0] = L'\0';
        return 0u;
    }
    wchar_t rev[16]{};
    std::size_t digits = 0u;
    do {
        rev[digits++] = static_cast<wchar_t>(L'0' + (value % 10u));
        value /= 10u;
    } while (value != 0u && digits < 16u);

    const std::size_t count = (std::min)(digits, cap - 1u);
    for (std::size_t i = 0u; i < count; ++i) {
        dst[i] = rev[digits - 1u - i];
    }
    dst[count] = L'\0';
    return count;
}

int formatFooterToBuf(wchar_t (&buf)[48],
                      std::uint32_t pageNumber,
                      std::uint32_t totalPages) noexcept {
    constexpr wchar_t kPrefix[] = L"Mokz  ";
    constexpr std::size_t kPrefixLen = (sizeof(kPrefix) / sizeof(kPrefix[0])) - 1u;
    std::size_t pos = 0u;
    for (std::size_t i = 0u; i < kPrefixLen; ++i) {
        buf[pos++] = kPrefix[i];
    }
    pos += formatUintToBuf(buf + pos, 48u - pos, pageNumber);
    if (pos + 1u < 48u) {
        buf[pos++] = L'/';
    }
    pos += formatUintToBuf(buf + pos, 48u - pos, totalPages);
    buf[pos] = L'\0';
    return static_cast<int>(pos);
}

} // namespace

CandidateWindow::~CandidateWindow() noexcept {
    destroy();
}

void CandidateWindow::setSelectCallback(SelectCallback cb) {
    selectCallback_ = std::move(cb);
}

bool CandidateWindow::registerWindowClass() noexcept {
    WNDCLASSEXW existing{};
    if (::GetClassInfoExW(g_hInst, kCandidateWndClass, &existing) != 0) {
        return true;
    }

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_DROPSHADOW;
    wc.lpfnWndProc   = &CandidateWindow::wndProc;
    wc.hInstance     = g_hInst;
    wc.hCursor       = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr; // 自前ダブルバッファ描画
    wc.lpszClassName = kCandidateWndClass;

    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    return true;
}

bool CandidateWindow::ensureCreated(HWND ownerHint) noexcept {
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        return true;
    }
    hwnd_           = nullptr;
    dwmInitialized_ = false;
    if (!registerWindowClass()) {
        return false;
    }

    // WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST:
    // ホストアプリからキーボードフォーカスを絶対に奪わない候補ポップアップ
    hwnd_ = ::CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kCandidateWndClass,
        L"",
        WS_POPUP,
        0, 0, 1, 1,
        ownerHint,
        nullptr,
        g_hInst,
        this);
    return hwnd_ != nullptr;
}

void CandidateWindow::applyThemeAndDwmAttributes() noexcept {
    darkTheme_    = querySystemDarkTheme();
    highContrast_ = querySystemHighContrast();
    if (hwnd_ == nullptr) return;
    if (dwmInitialized_ && lastDwmDark_ == darkTheme_ && lastDwmHighCont_ == highContrast_) {
        return;
    }

    const ThemePalette pal = resolveActivePalette(darkTheme_, highContrast_);

    HMODULE hDwm = ::GetModuleHandleW(L"dwmapi.dll");
    bool loadedHere = false;
    if (hDwm == nullptr) {
        hDwm = ::LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        loadedHere = (hDwm != nullptr);
    }
    if (hDwm != nullptr) {
        const auto pDwmSetWindowAttribute = reinterpret_cast<PfnDwmSetWindowAttribute>(
            ::GetProcAddress(hDwm, "DwmSetWindowAttribute"));
        if (pDwmSetWindowAttribute != nullptr) {
            const DWORD cornerPref = kDwmwcpRound;
            (void)pDwmSetWindowAttribute(
                hwnd_, kDwmwaWindowCornerPreference, &cornerPref, sizeof(cornerPref));

            const BOOL darkVal = darkTheme_ ? TRUE : FALSE;
            (void)pDwmSetWindowAttribute(
                hwnd_, kDwmwaUseImmersiveDarkMode, &darkVal, sizeof(darkVal));

            const COLORREF borderColor = pal.border;
            (void)pDwmSetWindowAttribute(
                hwnd_, kDwmwaBorderColor, &borderColor, sizeof(borderColor));
        }
        if (loadedHere) {
            ::FreeLibrary(hDwm);
        }
    }

    dwmInitialized_  = true;
    lastDwmDark_     = darkTheme_;
    lastDwmHighCont_ = highContrast_;
}

void CandidateWindow::ensureFont(int dpiY) noexcept {
    if (font_ != nullptr && indexFont_ != nullptr && fontDpiY_ == dpiY) {
        return;
    }
    if (font_ != nullptr) {
        ::DeleteObject(font_);
        font_ = nullptr;
    }
    if (indexFont_ != nullptr) {
        ::DeleteObject(indexFont_);
        indexFont_ = nullptr;
    }

    fontDpiY_ = dpiY;

    // 候補テキスト: Yu Gothic UI (14px @ 96 DPI)
    LOGFONTW lf{};
    lf.lfHeight  = -scaleByDpi(14, dpiY);
    lf.lfWeight  = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    ::lstrcpynW(lf.lfFaceName, L"Yu Gothic UI", LF_FACESIZE);
    font_ = ::CreateFontIndirectW(&lf);

    // 番号ラベル・フッター: Segoe UI (11px @ 96 DPI)
    LOGFONTW sf{};
    sf.lfHeight  = -scaleByDpi(11, dpiY);
    sf.lfWeight  = FW_NORMAL;
    sf.lfCharSet = DEFAULT_CHARSET;
    sf.lfQuality = CLEARTYPE_QUALITY;
    ::lstrcpynW(sf.lfFaceName, L"Segoe UI", LF_FACESIZE);
    indexFont_ = ::CreateFontIndirectW(&sf);
}

void CandidateWindow::computeLayoutAndPosition(const RECT& targetRect, int dpiY) noexcept {
    padding_      = scaleByDpi(4, dpiY);
    rowHeight_    = scaleByDpi(25, dpiY);
    footerHeight_ = scaleByDpi(18, dpiY);

    const int rowMarginX   = scaleByDpi(3, dpiY);
    const int idxStartX    = scaleByDpi(6, dpiY);
    const int idxColW      = scaleByDpi(16, dpiY);
    const int idxGap       = scaleByDpi(2, dpiY);
    const int textRightPad = scaleByDpi(8, dpiY);

    const std::uint32_t cols = gridLayout_.columns > 0 ? gridLayout_.columns : 1u;
    const std::uint32_t rows = gridLayout_.rows > 0 ? gridLayout_.rows : static_cast<std::uint32_t>(pageItems_.size());

    int maxTextWidth = 0;
    int footerWidth  = 0;
    HDC hdc = ::GetDC(hwnd_);
    if (hdc != nullptr) {
        HGDIOBJ oldFont = font_ ? ::SelectObject(hdc, font_) : nullptr;
        for (const auto& item : pageItems_) {
            SIZE sz{};
            if (!item.empty() &&
                ::GetTextExtentPoint32W(hdc, item.c_str(), static_cast<int>(item.size()), &sz)) {
                if (sz.cx > maxTextWidth) {
                    maxTextWidth = sz.cx;
                }
            }
        }
        if (indexFont_ != nullptr) {
            ::SelectObject(hdc, indexFont_);
            wchar_t footerBuf[48]{};
            const int footerLen = formatFooterToBuf(footerBuf, pageNumber_, totalPages_);
            SIZE fsz{};
            if (::GetTextExtentPoint32W(hdc, footerBuf, footerLen, &fsz)) {
                footerWidth = fsz.cx;
            }
        }
        if (oldFont != nullptr) ::SelectObject(hdc, oldFont);
        ::ReleaseDC(hwnd_, hdc);
    }

    CandidateWindowStyleMetrics metrics;
    metrics.padding       = padding_;
    metrics.rowHeight     = rowHeight_;
    metrics.footerHeight  = footerHeight_;
    metrics.minSingleColW = scaleByDpi(140, dpiY);
    metrics.maxSingleColW = scaleByDpi(420, dpiY);
    metrics.minGridColW   = scaleByDpi(80, dpiY);
    metrics.maxGridColW   = scaleByDpi(180, dpiY);
    metrics.minGridWinW   = scaleByDpi(220, dpiY);
    metrics.cellChromeW   = rowMarginX * 2 + idxStartX + idxColW + idxGap + textRightPad;
    metrics.footerPadW    = scaleByDpi(20, dpiY);

    const CandidatePopupDimensions dims =
        computeCandidatePopupDimensions(cols, rows, maxTextWidth, footerWidth, metrics);
    colWidth_    = dims.colWidth;
    popupWidth_  = dims.popupWidth;
    popupHeight_ = dims.popupHeight;

    // モニター作業領域へクランプして配置
    RECT workRect{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
    HMONITOR hMon = ::MonitorFromRect(&targetRect, MONITOR_DEFAULTTONEAREST);
    if (hMon != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(hMon, &mi)) {
            workRect = mi.rcWork;
        }
    }

    const ScreenRect tRect{targetRect.left, targetRect.top, targetRect.right, targetRect.bottom};
    const ScreenRect wRect{workRect.left, workRect.top, workRect.right, workRect.bottom};
    const PopupPosition pos = computeCandidatePopupPosition(
        tRect, popupWidth_, popupHeight_, wRect, scaleByDpi(4, dpiY));

    ::SetWindowPos(
        hwnd_,
        HWND_TOPMOST,
        pos.x,
        pos.y,
        popupWidth_,
        popupHeight_,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void CandidateWindow::show(const ipc::CandidateList& candidates,
                           const RECT& targetRect,
                           HWND ownerHint,
                           bool forceGrid) {
    if (!candidates.visible || candidates.items.empty()) {
        hide();
        return;
    }

    const std::uint32_t total = static_cast<std::uint32_t>(candidates.items.size());
    gridLayout_               = computeCandidateGridLayout(
        total, candidates.selectedIndex, candidates.pageSize, kDefaultTsfGridMaxColumns,
        forceGrid, candidates.gridCols);

    pageStart_     = gridLayout_.gridStart;
    selectedLocal_ = gridLayout_.selectedLocal;
    pageNumber_    = gridLayout_.pageNumber;
    totalPages_    = gridLayout_.totalPages;

    pageItems_.clear();
    pageItems_.reserve(gridLayout_.gridEnd - gridLayout_.gridStart);
    for (std::uint32_t i = gridLayout_.gridStart; i < gridLayout_.gridEnd; ++i) {
        pageItems_.push_back(ipc::utf8ToWide(candidates.items[i]));
    }
    hoverRow_ = -1;

    if (!ensureCreated(ownerHint)) {
        return;
    }

    applyThemeAndDwmAttributes();

    const int dpiY = queryDpiYForRect(targetRect, hwnd_);
    ensureFont(dpiY);
    computeLayoutAndPosition(targetRect, dpiY);

    visible_ = true;
    ::InvalidateRect(hwnd_, nullptr, FALSE);
    ::UpdateWindow(hwnd_);
}

void CandidateWindow::hide() noexcept {
    visible_       = false;
    hoverRow_      = -1;
    trackingMouse_ = false;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::ShowWindow(hwnd_, SW_HIDE);
    }
}

void CandidateWindow::destroy() noexcept {
    visible_        = false;
    hoverRow_       = -1;
    trackingMouse_  = false;
    dwmInitialized_ = false;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
    if (font_ != nullptr) {
        ::DeleteObject(font_);
        font_ = nullptr;
    }
    if (indexFont_ != nullptr) {
        ::DeleteObject(indexFont_);
        indexFont_ = nullptr;
    }
    fontDpiY_ = 0;
}

int CandidateWindow::hitTestRow(int x, int y) const noexcept {
    if (x < 0 || x >= popupWidth_) return -1;
    const int relY = y - padding_;
    if (relY < 0 || rowHeight_ <= 0 || colWidth_ <= 0) return -1;
    const int row  = relY / rowHeight_;
    const int rows = static_cast<int>(gridLayout_.rows);
    const int cols = static_cast<int>(gridLayout_.columns > 0 ? gridLayout_.columns : 1u);
    if (row < 0 || row >= rows) return -1;
    const int col = (cols > 1) ? std::clamp(x / colWidth_, 0, cols - 1) : 0;
    const int idx = col * static_cast<int>(gridLayout_.rowsPerColumn) + row;
    if (idx < 0 || idx >= static_cast<int>(pageItems_.size())) return -1;
    return idx;
}

void CandidateWindow::paint(HDC hdc) noexcept {
    RECT rc{};
    ::GetClientRect(hwnd_, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    const ThemePalette pal = resolveActivePalette(darkTheme_, highContrast_);

    // ダブルバッファ描画でフリッカーを防止
    HDC     memDc  = ::CreateCompatibleDC(hdc);
    HBITMAP memBmp = memDc ? ::CreateCompatibleBitmap(hdc, w, h) : nullptr;
    if (memDc == nullptr || memBmp == nullptr) {
        if (memBmp) ::DeleteObject(memBmp);
        if (memDc) ::DeleteDC(memDc);
        return;
    }
    HGDIOBJ oldBmp = ::SelectObject(memDc, memBmp);

    HBRUSH bgBrush = ::CreateSolidBrush(pal.bg);
    ::FillRect(memDc, &rc, bgBrush);
    ::DeleteObject(bgBrush);

    ::SetBkMode(memDc, TRANSPARENT);
    HGDIOBJ oldFont = font_ ? ::SelectObject(memDc, font_) : nullptr;

    const int dpiY         = fontDpiY_ > 0 ? fontDpiY_ : 96;
    const int rowMarginX   = scaleByDpi(3, dpiY);
    const int rowInsetY    = (std::max)(1, scaleByDpi(1, dpiY));
    const int pillDiameter = scaleByDpi(8, dpiY);
    const int barW         = (std::max)(2, scaleByDpi(3, dpiY));
    const int barMarginX   = scaleByDpi(2, dpiY);
    const int barInsetY    = scaleByDpi(4, dpiY);
    const int idxStartX    = scaleByDpi(6, dpiY);
    const int idxColW      = scaleByDpi(16, dpiY);
    const int textRightPad = scaleByDpi(8, dpiY);

    const std::uint32_t cols       = gridLayout_.columns > 0 ? gridLayout_.columns : 1u;
    const std::uint32_t rowsPerCol = gridLayout_.rowsPerColumn > 0 ? gridLayout_.rowsPerColumn : 9u;
    const int           actualColW = (cols > 1u) ? (w / static_cast<int>(cols)) : w;

    // 複数列グリッド時は列区切り線を描画
    if (cols > 1u) {
        HPEN colPen = ::CreatePen(PS_SOLID, 1, pal.divider);
        HGDIOBJ oldColPen = ::SelectObject(memDc, colPen);
        for (std::uint32_t c = 1u; c < cols; ++c) {
            const int xDiv = static_cast<int>(c) * actualColW;
            ::MoveToEx(memDc, xDiv, padding_, nullptr);
            ::LineTo(memDc, xDiv, h - footerHeight_ - 1);
        }
        ::SelectObject(memDc, oldColPen);
        ::DeleteObject(colPen);
    }

    for (std::size_t i = 0; i < pageItems_.size(); ++i) {
        const std::uint32_t col = static_cast<std::uint32_t>(i) / rowsPerCol;
        const std::uint32_t row = static_cast<std::uint32_t>(i) % rowsPerCol;
        const int x0 = static_cast<int>(col) * actualColW;
        const int x1 = (col + 1u == cols) ? w : (x0 + actualColW);
        const int y0 = padding_ + static_cast<int>(row) * rowHeight_;
        RECT rowRc{x0 + rowMarginX, y0 + rowInsetY, x1 - rowMarginX, y0 + rowHeight_ - rowInsetY};

        const bool isSelected  = (static_cast<std::uint32_t>(i) == selectedLocal_);
        const bool isHovered   = (static_cast<int>(i) == hoverRow_ && !isSelected);
        const bool isActiveCol = (col == gridLayout_.activeCol);

        if (isSelected) {
            drawRoundedFilledRect(memDc, rowRc, pillDiameter, pal.selBg);

            RECT barRc{
                rowRc.left + barMarginX,
                rowRc.top + barInsetY,
                rowRc.left + barMarginX + barW,
                rowRc.bottom - barInsetY,
            };
            drawRoundedFilledRect(memDc, barRc, barW, pal.selAccent);
        } else if (isHovered) {
            drawRoundedFilledRect(memDc, rowRc, pillDiameter, pal.hoverBg);
        }

        // Issue #15: 現在選択中の列 (activeCol) の行のみ 1..9 の番号ラベルを付与
        RECT idxRc{rowRc.left + idxStartX, rowRc.top, rowRc.left + idxStartX + idxColW, rowRc.bottom};
        if (isActiveCol) {
            if (indexFont_ != nullptr) ::SelectObject(memDc, indexFont_);
            wchar_t idxBuf[16]{};
            const int idxLen = static_cast<int>(formatUintToBuf(idxBuf, 16u, row + 1u));
            ::SetTextColor(memDc, isSelected ? pal.selIndexText : pal.indexText);
            ::DrawTextW(memDc, idxBuf, idxLen, &idxRc,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        // 候補文字列 (Yu Gothic UI 14px)
        if (font_ != nullptr) ::SelectObject(memDc, font_);
        const int textLeft = isActiveCol ? (idxRc.right + scaleByDpi(2, dpiY))
                                         : (rowRc.left + idxStartX);
        RECT textRc{textLeft, rowRc.top, rowRc.right - textRightPad, rowRc.bottom};
        ::SetTextColor(memDc, isSelected ? pal.selText : pal.text);
        ::DrawTextW(memDc, pageItems_[i].c_str(), static_cast<int>(pageItems_[i].size()), &textRc,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    }

    // フッター（ページインジケータ）
    RECT footerRc{1, h - footerHeight_ - 1, w - 1, h - 1};
    HBRUSH footBrush = ::CreateSolidBrush(pal.footerBg);
    ::FillRect(memDc, &footerRc, footBrush);
    ::DeleteObject(footBrush);

    HPEN divPen = ::CreatePen(PS_SOLID, 1, pal.divider);
    HGDIOBJ oldPen = ::SelectObject(memDc, divPen);
    ::MoveToEx(memDc, 1, footerRc.top, nullptr);
    ::LineTo(memDc, w - 1, footerRc.top);
    ::SelectObject(memDc, oldPen);
    ::DeleteObject(divPen);

    if (indexFont_ != nullptr) ::SelectObject(memDc, indexFont_);
    wchar_t footerBuf[48]{};
    const int footerLen = formatFooterToBuf(footerBuf, pageNumber_, totalPages_);
    RECT footerTextRc{
        footerRc.left + scaleByDpi(8, dpiY),
        footerRc.top,
        footerRc.right - scaleByDpi(8, dpiY),
        footerRc.bottom,
    };
    ::SetTextColor(memDc, pal.footerText);
    ::DrawTextW(memDc, footerBuf, footerLen, &footerTextRc,
                DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // 1px の繊細な外枠
    HBRUSH borderBrush = ::CreateSolidBrush(pal.border);
    ::FrameRect(memDc, &rc, borderBrush);
    ::DeleteObject(borderBrush);

    if (oldFont != nullptr) ::SelectObject(memDc, oldFont);

    ::BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    ::SelectObject(memDc, oldBmp);
    ::DeleteObject(memBmp);
    ::DeleteDC(memDc);
}

LRESULT CALLBACK CandidateWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    CandidateWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<CandidateWindow*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) self->hwnd_ = hwnd;
        return TRUE;
    }

    self = reinterpret_cast<CandidateWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    // M-7: WM_NCDESTROY で GWLP_USERDATA を 0 クリアし hwnd_ を nullptr 化して
    // 破棄後メッセージでのダングリングポインタ参照を防ぐ。
    if (msg == WM_NCDESTROY) {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (self->hwnd_ == hwnd) {
            self->hwnd_           = nullptr;
            self->visible_        = false;
            self->hoverRow_       = -1;
            self->trackingMouse_  = false;
            self->dwmInitialized_ = false;
        }
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    try {
        return self->handleMessage(msg, wParam, lParam);
    } catch (...) {
        return 0;
    }
}

LRESULT CandidateWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        // クリック時にホストアプリからフォーカスを奪わない
        return MA_NOACTIVATE;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = ::BeginPaint(hwnd_, &ps);
        if (hdc != nullptr) {
            paint(hdc);
        }
        ::EndPaint(hwnd_, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        const int x   = static_cast<int>(static_cast<short>(LOWORD(lParam)));
        const int y   = static_cast<int>(static_cast<short>(HIWORD(lParam)));
        const int row = hitTestRow(x, y);
        if (row != hoverRow_) {
            hoverRow_ = row;
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        if (!trackingMouse_) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize    = sizeof(tme);
            tme.dwFlags   = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            trackingMouse_ = (::TrackMouseEvent(&tme) != 0);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (hoverRow_ != -1) {
            hoverRow_ = -1;
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONDOWN: {
        const int x   = static_cast<int>(static_cast<short>(LOWORD(lParam)));
        const int y   = static_cast<int>(static_cast<short>(HIWORD(lParam)));
        const int row = hitTestRow(x, y);
        if (row >= 0 && selectCallback_) {
            const std::uint32_t globalIdx = pageStart_ + static_cast<std::uint32_t>(row);
            try {
                // コールバック内での Deactivate() 再入による selectCallback_ 破棄に備えてローカル保持する
                const SelectCallback cb = selectCallback_;
                if (cb) {
                    cb(globalIdx);
                }
            } catch (...) {}
        }
        return 0;
    }

    default:
        return ::DefWindowProcW(hwnd_, msg, wParam, lParam);
    }
}

} // namespace mokz::tsf
