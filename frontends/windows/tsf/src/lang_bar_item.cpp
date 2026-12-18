#include "lang_bar_item.hpp"
#include "globals.hpp"
#include "guids.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <new>
#include <utility>

namespace mokz::tsf {

namespace {

using PfnGetDpiForSystem       = UINT(WINAPI*)();
using PfnGetSystemMetricsForDpi = int(WINAPI*)(int, UINT);

bool querySystemUsesLightTheme() noexcept {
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
        return value != 0;
    }
    return false;
}

int querySystemDpi() noexcept {
    HMODULE hUser32 = ::GetModuleHandleW(L"user32.dll");
    if (hUser32 != nullptr) {
        const auto pGetDpiForSystem = reinterpret_cast<PfnGetDpiForSystem>(
            ::GetProcAddress(hUser32, "GetDpiForSystem"));
        if (pGetDpiForSystem != nullptr) {
            const UINT dpi = pGetDpiForSystem();
            if (dpi > 0) {
                return static_cast<int>(dpi);
            }
        }
    }

    HDC hdc = ::GetDC(nullptr);
    int dpi = 96;
    if (hdc != nullptr) {
        dpi = ::GetDeviceCaps(hdc, LOGPIXELSY);
        ::ReleaseDC(nullptr, hdc);
    }
    return dpi > 0 ? dpi : 96;
}

int querySmallIconSize(int dpi) noexcept {
    HMODULE hUser32 = ::GetModuleHandleW(L"user32.dll");
    if (hUser32 != nullptr) {
        const auto pGetSystemMetricsForDpi = reinterpret_cast<PfnGetSystemMetricsForDpi>(
            ::GetProcAddress(hUser32, "GetSystemMetricsForDpi"));
        if (pGetSystemMetricsForDpi != nullptr) {
            const int sz = pGetSystemMetricsForDpi(SM_CXSMICON, static_cast<UINT>(dpi));
            if (sz > 0) {
                return sz;
            }
        }
    }
    const int fallback = ::GetSystemMetrics(SM_CXSMICON);
    return fallback > 0 ? fallback : (16 * dpi + 48) / 96;
}

bool querySystemHighContrast() noexcept {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE) {
        return (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
    }
    return false;
}

HICON createModeGlyphIcon(bool imeOpen) noexcept {
    const int dpi  = querySystemDpi();
    const int size = (std::max)(16, querySmallIconSize(dpi));

    const bool     highContrast = querySystemHighContrast();
    const bool     lightTheme   = querySystemUsesLightTheme();
    const COLORREF fgColor      = highContrast
                                      ? ::GetSysColor(COLOR_WINDOWTEXT)
                                      : (lightTheme ? RGB(24, 24, 28) : RGB(255, 255, 255));
    const std::uint8_t fgR    = GetRValue(fgColor);
    const std::uint8_t fgG    = GetGValue(fgColor);
    const std::uint8_t fgB    = GetBValue(fgColor);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = size;
    bmi.bmiHeader.biHeight      = -size; // top-down
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void*   bits  = nullptr;
    HDC     memDc = ::CreateCompatibleDC(nullptr);
    HBITMAP colorBmp = memDc
                           ? ::CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0)
                           : nullptr;
    if (memDc == nullptr || colorBmp == nullptr || bits == nullptr) {
        if (colorBmp != nullptr) ::DeleteObject(colorBmp);
        if (memDc != nullptr) ::DeleteDC(memDc);
        return nullptr;
    }

    const std::size_t pixelCount = static_cast<std::size_t>(size) * static_cast<std::size_t>(size);
    std::memset(bits, 0, pixelCount * 4);

    HGDIOBJ oldBmp = ::SelectObject(memDc, colorBmp);

    LOGFONTW lf{};
    lf.lfHeight  = -((size * 13 + 8) / 16);
    lf.lfWeight  = FW_SEMIBOLD;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = ANTIALIASED_QUALITY;
    ::lstrcpynW(lf.lfFaceName, imeOpen ? L"Yu Gothic UI" : L"Segoe UI", LF_FACESIZE);
    HFONT font    = ::CreateFontIndirectW(&lf);
    HGDIOBJ oldFont = font ? ::SelectObject(memDc, font) : nullptr;

    ::SetBkMode(memDc, TRANSPARENT);
    ::SetTextColor(memDc, RGB(255, 255, 255));

    RECT rc{0, 0, size, size};
    const wchar_t* glyph = imeOpen ? L"\u3042" : L"A"; // 「あ」 or 「A」
    ::DrawTextW(memDc, glyph, 1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    ::GdiFlush();

    if (oldFont != nullptr) ::SelectObject(memDc, oldFont);
    if (font != nullptr) ::DeleteObject(font);
    ::SelectObject(memDc, oldBmp);
    ::DeleteDC(memDc);

    // 描画された白文字の輝度をアルファ値に変換し、テーマ前景色をプリマルチプライする
    auto* px = static_cast<std::uint32_t*>(bits);
    for (std::size_t i = 0; i < pixelCount; ++i) {
        const std::uint32_t p = px[i];
        const std::uint8_t  r = static_cast<std::uint8_t>((p >> 16) & 0xFFu);
        const std::uint8_t  g = static_cast<std::uint8_t>((p >> 8) & 0xFFu);
        const std::uint8_t  b = static_cast<std::uint8_t>(p & 0xFFu);
        const std::uint8_t  a = (std::max)({r, g, b});
        if (a == 0) {
            px[i] = 0;
        } else {
            const std::uint32_t outR = (static_cast<std::uint32_t>(fgR) * a + 127u) / 255u;
            const std::uint32_t outG = (static_cast<std::uint32_t>(fgG) * a + 127u) / 255u;
            const std::uint32_t outB = (static_cast<std::uint32_t>(fgB) * a + 127u) / 255u;
            px[i] = (static_cast<std::uint32_t>(a) << 24) | (outR << 16) | (outG << 8) | outB;
        }
    }

    HBITMAP maskBmp = ::CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon    = TRUE;
    ii.hbmMask  = maskBmp;
    ii.hbmColor = colorBmp;
    HICON hIcon = (maskBmp != nullptr) ? ::CreateIconIndirect(&ii) : nullptr;

    if (maskBmp != nullptr) ::DeleteObject(maskBmp);
    ::DeleteObject(colorBmp);
    return hIcon;
}

} // namespace

CLangBarItemButton::CLangBarItemButton(bool initialImeOpen, ModeChangeCallback onModeChange) noexcept
    : imeOpen_(initialImeOpen),
      onModeChange_(std::move(onModeChange)) {
    dllAddRef();
}

CLangBarItemButton::~CLangBarItemButton() noexcept {
    sinks_.clear();
    dllRelease();
}

void CLangBarItemButton::setImeOpen(bool open) noexcept {
    if (imeOpen_ == open) return;
    imeOpen_ = open;
    notifyUpdate(TF_LBI_ICON | TF_LBI_TEXT | TF_LBI_STATUS | TF_LBI_TOOLTIP);
}

void CLangBarItemButton::clearCallback() noexcept {
    detached_     = true;
    onModeChange_ = nullptr;
}

void CLangBarItemButton::notifyUpdate(DWORD dwFlags) noexcept {
    // M-1 / M-2: 通知中の UnadviseSink・Deactivate 再入に備え、自己 COM 参照をピン留めしつつ
    // 固定長スタックバッファ経由でゼロアロケーション通知する（noexcept 内 std::vector 確保を排除）。
    ComPtr<CLangBarItemButton> selfRef(this, true);
    std::array<ComPtr<ITfLangBarItemSink>, kMaxLangBarSinks> targets{};
    std::size_t count = 0u;
    for (const auto& entry : sinks_) {
        if (entry.second && count < targets.size()) {
            targets[count++] = entry.second;
        }
    }
    for (std::size_t i = 0u; i < count; ++i) {
        (void)targets[i]->OnUpdate(dwFlags);
    }
}

void CLangBarItemButton::showContextMenu(POINT pt) {
    // M-1: TrackPopupMenuEx() のモーダルループ中に Deactivate() -> uninitLangBarItem() が走っても
    // 復帰後の OnMenuSelect() で UAF しないよう、スタックローカル寿命で自己 COM 参照をピン留めする。
    ComPtr<CLangBarItemButton> selfRef(this, true);

    HMENU menu = ::CreatePopupMenu();
    if (menu == nullptr) return;

    ::AppendMenuW(menu,
                  MF_STRING | (imeOpen_ ? MF_CHECKED : MF_UNCHECKED),
                  kMenuIdHiragana,
                  L"\u3072\u3089\u304C\u306A (\u3042)");
    ::AppendMenuW(menu,
                  MF_STRING | (!imeOpen_ ? MF_CHECKED : MF_UNCHECKED),
                  kMenuIdAlphanumeric,
                  L"\u534A\u89D2\u82F1\u6570 (A)");

    const HWND owner = ::GetForegroundWindow();
    const UINT cmd   = ::TrackPopupMenuEx(
        menu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        pt.x,
        pt.y,
        owner,
        nullptr);
    ::DestroyMenu(menu);

    if (!detached_ && (cmd == kMenuIdHiragana || cmd == kMenuIdAlphanumeric)) {
        (void)OnMenuSelect(cmd);
    }
}

// ---------------------------------------------------------------------------
// IUnknown
// ---------------------------------------------------------------------------

STDMETHODIMP CLangBarItemButton::QueryInterface(REFIID riid, void** ppvObj) {
    if (ppvObj == nullptr) return E_POINTER;
    *ppvObj = nullptr;

    if (::IsEqualIID(riid, IID_IUnknown) ||
        ::IsEqualIID(riid, IID_ITfLangBarItem) ||
        ::IsEqualIID(riid, IID_ITfLangBarItemButton)) {
        *ppvObj = static_cast<ITfLangBarItemButton*>(this);
    } else if (::IsEqualIID(riid, IID_ITfSource)) {
        *ppvObj = static_cast<ITfSource*>(this);
    } else {
        return E_NOINTERFACE;
    }

    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) CLangBarItemButton::AddRef() {
    return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
}

STDMETHODIMP_(ULONG) CLangBarItemButton::Release() {
    const LONG count = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (count == 0) {
        delete this;
    }
    return static_cast<ULONG>(count);
}

// ---------------------------------------------------------------------------
// ITfLangBarItem
// ---------------------------------------------------------------------------

STDMETHODIMP CLangBarItemButton::GetInfo(TF_LANGBARITEMINFO* pInfo) {
    if (pInfo == nullptr) return E_INVALIDARG;
    *pInfo = TF_LANGBARITEMINFO{};
    pInfo->clsidService = guids::kClsidTextService;
    pInfo->guidItem     = guids::kGuidLbiInputMode;
    pInfo->dwStyle      = TF_LBI_STYLE_BTN_BUTTON | TF_LBI_STYLE_SHOWNINTRAY;
    pInfo->ulSort       = 0;
    ::lstrcpynW(pInfo->szDescription, L"Mokz Input Mode", TF_LBI_DESC_MAXLEN);
    return S_OK;
}

STDMETHODIMP CLangBarItemButton::GetStatus(DWORD* pdwStatus) {
    if (pdwStatus == nullptr) return E_INVALIDARG;
    *pdwStatus = 0;
    return S_OK;
}

STDMETHODIMP CLangBarItemButton::Show(BOOL) {
    return E_NOTIMPL;
}

STDMETHODIMP CLangBarItemButton::GetTooltipString(BSTR* pbstrToolTip) {
    if (pbstrToolTip == nullptr) return E_INVALIDARG;
    const wchar_t* tip = imeOpen_
                             ? L"Mokz: \u3072\u3089\u304C\u306A (\u3042)"
                             : L"Mokz: \u534A\u89D2\u82F1\u6570 (A)";
    *pbstrToolTip = ::SysAllocString(tip);
    return *pbstrToolTip != nullptr ? S_OK : E_OUTOFMEMORY;
}

// ---------------------------------------------------------------------------
// ITfLangBarItemButton
// ---------------------------------------------------------------------------

STDMETHODIMP CLangBarItemButton::OnClick(TfLBIClick click, POINT pt, const RECT*) {
    // M-1: コールバックや TrackPopupMenuEx モーダルループ中の Deactivate() 再入に対する自己ピン留め
    ComPtr<CLangBarItemButton> selfRef(this, true);
    try {
        if (detached_) {
            return S_OK;
        }
        if (click == TF_LBI_CLK_LEFT) {
            const bool nextOpen = !imeOpen_;
            const ModeChangeCallback cb = onModeChange_;
            if (cb) {
                cb(nextOpen);
            } else {
                setImeOpen(nextOpen);
            }
        } else if (click == TF_LBI_CLK_RIGHT) {
            showContextMenu(pt);
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

STDMETHODIMP CLangBarItemButton::InitMenu(ITfMenu* pMenu) {
    if (pMenu == nullptr) return E_INVALIDARG;
    const wchar_t* hiraText = L"\u3072\u3089\u304C\u306A (\u3042)";
    const wchar_t* alphaText = L"\u534A\u89D2\u82F1\u6570 (A)";

    (void)pMenu->AddMenuItem(
        kMenuIdHiragana,
        imeOpen_ ? TF_LBMENUF_RADIOCHECKED : 0,
        nullptr,
        nullptr,
        hiraText,
        static_cast<ULONG>(::wcslen(hiraText)),
        nullptr);
    (void)pMenu->AddMenuItem(
        kMenuIdAlphanumeric,
        !imeOpen_ ? TF_LBMENUF_RADIOCHECKED : 0,
        nullptr,
        nullptr,
        alphaText,
        static_cast<ULONG>(::wcslen(alphaText)),
        nullptr);
    return S_OK;
}

STDMETHODIMP CLangBarItemButton::OnMenuSelect(UINT wID) {
    ComPtr<CLangBarItemButton> selfRef(this, true);
    try {
        if (detached_) {
            return S_OK;
        }
        if (wID == kMenuIdHiragana || wID == kMenuIdAlphanumeric) {
            const bool nextOpen = (wID == kMenuIdHiragana);
            const ModeChangeCallback cb = onModeChange_;
            if (cb) {
                cb(nextOpen);
            } else {
                setImeOpen(nextOpen);
            }
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

STDMETHODIMP CLangBarItemButton::GetIcon(HICON* phIcon) {
    if (phIcon == nullptr) return E_INVALIDARG;
    *phIcon = createModeGlyphIcon(imeOpen_);
    return *phIcon != nullptr ? S_OK : E_FAIL;
}

STDMETHODIMP CLangBarItemButton::GetText(BSTR* pbstrText) {
    if (pbstrText == nullptr) return E_INVALIDARG;
    *pbstrText = ::SysAllocString(imeOpen_ ? L"\u3042" : L"A");
    return *pbstrText != nullptr ? S_OK : E_OUTOFMEMORY;
}

// ---------------------------------------------------------------------------
// ITfSource
// ---------------------------------------------------------------------------

STDMETHODIMP CLangBarItemButton::AdviseSink(REFIID riid, IUnknown* punk, DWORD* pdwCookie) {
    if (punk == nullptr || pdwCookie == nullptr) return E_INVALIDARG;
    *pdwCookie = 0;

    if (!::IsEqualIID(riid, IID_ITfLangBarItemSink)) {
        return CONNECT_E_CANNOTCONNECT;
    }

    ComPtr<ITfLangBarItemSink> sink;
    if (FAILED(punk->QueryInterface(IID_ITfLangBarItemSink, sink.putVoid())) || !sink) {
        return E_NOINTERFACE;
    }

    if (sinks_.size() >= kMaxLangBarSinks) {
        return CONNECT_E_ADVISELIMIT;
    }

    const DWORD cookie = nextSinkCookie_++;
    if (nextSinkCookie_ == 0) {
        nextSinkCookie_ = 1;
    }
    try {
        sinks_.emplace_back(cookie, std::move(sink));
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    *pdwCookie = cookie;
    return S_OK;
}

STDMETHODIMP CLangBarItemButton::UnadviseSink(DWORD dwCookie) {
    for (auto it = sinks_.begin(); it != sinks_.end(); ++it) {
        if (it->first == dwCookie) {
            sinks_.erase(it);
            return S_OK;
        }
    }
    return CONNECT_E_NOCONNECTION;
}

} // namespace mokz::tsf
