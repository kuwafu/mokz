#pragma once

// 最小候補ウィンドウ（GDI ダブルバッファ・非アクティブ最前面ポップアップ）:
// - WS_POPUP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST
// - ITfContextView::GetTextExt のキャレット矩形からモニター作業領域内へクランプ配置
// - ページ表示（最大 9 件）・選択ハイライト・マウスホバー＆クリック選択（フォーカス非奪取）

#include "mokz/ipc/messages.hpp"
#include "mokz/tsf/candidate_layout.hpp"
#include "tsf_compat.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mokz::tsf {

class CandidateWindow {
public:
    using SelectCallback = std::function<void(std::uint32_t globalIndex)>;

    CandidateWindow() noexcept = default;
    ~CandidateWindow() noexcept;

    CandidateWindow(const CandidateWindow&) = delete;
    CandidateWindow& operator=(const CandidateWindow&) = delete;

    void setSelectCallback(SelectCallback cb);

    // 候補一覧とターゲット矩形を更新して表示（未作成なら遅延 CreateWindowExW）
    void show(const ipc::CandidateList& candidates,
              const RECT& targetRect,
              HWND ownerHint = nullptr,
              bool forceGrid = false);

    void hide() noexcept;
    void destroy() noexcept;

    bool isVisible() const noexcept { return visible_; }

private:
    bool ensureCreated(HWND ownerHint) noexcept;
    void ensureFont(int dpiY) noexcept;
    void applyThemeAndDwmAttributes() noexcept;
    void computeLayoutAndPosition(const RECT& targetRect, int dpiY) noexcept;
    int  hitTestRow(int x, int y) const noexcept;
    void paint(HDC hdc) noexcept;

    static bool registerWindowClass() noexcept;
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

    HWND  hwnd_      = nullptr;
    HFONT font_      = nullptr;
    HFONT indexFont_ = nullptr;
    int   fontDpiY_  = 0;

    bool                       visible_         = false;
    bool                       darkTheme_       = false;
    bool                       highContrast_    = false;
    bool                       dwmInitialized_  = false;
    bool                       lastDwmDark_     = false;
    bool                       lastDwmHighCont_ = false;
    std::uint32_t              pageStart_     = 0;
    std::uint32_t              selectedLocal_ = 0;
    std::uint32_t              pageNumber_    = 1;
    std::uint32_t              totalPages_    = 1;
    CandidateGridLayout        gridLayout_{};
    std::vector<std::wstring>  pageItems_;
    int                        hoverRow_      = -1;
    bool                       trackingMouse_ = false;

    // 現在 DPI でスケーリング済みの描画メトリクス
    int padding_      = 4;
    int rowHeight_    = 25;
    int footerHeight_ = 18;
    int colWidth_     = 140;
    int popupWidth_   = 140;
    int popupHeight_  = 60;

    SelectCallback selectCallback_;
};

} // namespace mokz::tsf
