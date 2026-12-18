#pragma once

// タスクバー インプットインジケーター（「あ」⇔「A」）用 ITfLangBarItemButton 実装:
// - GUID_LBI_INPUTMODE / TF_LBI_STYLE_BTN_BUTTON | TF_LBI_STYLE_SHOWNINTRAY
// - SystemUsesLightTheme 連動の高 DPI 動的 HICON 生成
// - 左クリック（OnClick: トグル）＋右クリックメニュー（ひらがな / 半角英数）
// - ITfSource 経由の ITfLangBarItemSink::OnUpdate リアルタイム通知

#include "com_ptr.hpp"
#include "tsf_compat.hpp"

#include <atomic>
#include <functional>
#include <utility>
#include <vector>

namespace mokz::tsf {

class CLangBarItemButton final
    : public ITfLangBarItemButton,
      public ITfSource {
public:
    using ModeChangeCallback = std::function<void(bool imeOpen)>;

    explicit CLangBarItemButton(bool initialImeOpen, ModeChangeCallback onModeChange) noexcept;
    ~CLangBarItemButton() noexcept;

    CLangBarItemButton(const CLangBarItemButton&) = delete;
    CLangBarItemButton& operator=(const CLangBarItemButton&) = delete;

    // 状態更新＆ITfLangBarItemSink::OnUpdate(TF_LBI_ICON | TF_LBI_TEXT | TF_LBI_STATUS) 通知
    void setImeOpen(bool open) noexcept;
    bool imeOpen() const noexcept { return imeOpen_; }
    void clearCallback() noexcept;

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObj) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // ITfLangBarItem
    STDMETHODIMP GetInfo(TF_LANGBARITEMINFO* pInfo) override;
    STDMETHODIMP GetStatus(DWORD* pdwStatus) override;
    STDMETHODIMP Show(BOOL fShow) override;
    STDMETHODIMP GetTooltipString(BSTR* pbstrToolTip) override;

    // ITfLangBarItemButton
    STDMETHODIMP OnClick(TfLBIClick click, POINT pt, const RECT* prcArea) override;
    STDMETHODIMP InitMenu(ITfMenu* pMenu) override;
    STDMETHODIMP OnMenuSelect(UINT wID) override;
    STDMETHODIMP GetIcon(HICON* phIcon) override;
    STDMETHODIMP GetText(BSTR* pbstrText) override;

    // ITfSource
    STDMETHODIMP AdviseSink(REFIID riid, IUnknown* punk, DWORD* pdwCookie) override;
    STDMETHODIMP UnadviseSink(DWORD dwCookie) override;

private:
    void notifyUpdate(DWORD dwFlags) noexcept;
    void showContextMenu(POINT pt);

    static constexpr UINT        kMenuIdHiragana     = 1;
    static constexpr UINT        kMenuIdAlphanumeric = 2;
    static constexpr std::size_t kMaxLangBarSinks    = 16;

    std::atomic<LONG>  refCount_{1};
    bool               imeOpen_        = true;
    bool               detached_       = false;
    ModeChangeCallback onModeChange_;
    DWORD              nextSinkCookie_ = 1;
    std::vector<std::pair<DWORD, ComPtr<ITfLangBarItemSink>>> sinks_;
};

} // namespace mokz::tsf
