#pragma once

// 候補ウィンドウの表示位置計算およびモニター作業領域クランプ（OS 非依存純粋 C++20）。
// ITfContextView::GetTextExt のターゲット矩形と MONITORINFO::rcWork を受け取り、
// マルチモニタ（負座標含む）・画面端での見切れ・フリップを正確に処理する。

#include <algorithm>
#include <cstdint>

namespace mokz::tsf {

struct ScreenRect {
    std::int32_t left   = 0;
    std::int32_t top    = 0;
    std::int32_t right  = 0;
    std::int32_t bottom = 0;

    constexpr std::int32_t width() const noexcept { return right - left; }
    constexpr std::int32_t height() const noexcept { return bottom - top; }
};

struct PopupPosition {
    std::int32_t x = 0;
    std::int32_t y = 0;
};

struct CandidatePageInfo {
    std::uint32_t pageStart     = 0;
    std::uint32_t pageEnd       = 0;
    std::uint32_t selectedLocal = 0;
    std::uint32_t pageNumber    = 1;
    std::uint32_t totalPages    = 1;
};

inline constexpr CandidatePageInfo computeCandidatePage(
    std::uint32_t totalItems,
    std::uint32_t selectedIndex,
    std::uint32_t pageSize = 9u) noexcept {

    CandidatePageInfo info{};
    if (totalItems == 0) {
        return info;
    }
    const std::uint32_t safePageSize = pageSize > 0 ? pageSize : 9u;
    const std::uint32_t sel          = (std::min)(selectedIndex, totalItems - 1u);

    info.pageStart     = (sel / safePageSize) * safePageSize;
    info.pageEnd       = (std::min)(info.pageStart + safePageSize, totalItems);
    info.selectedLocal = sel - info.pageStart;
    info.pageNumber    = (sel / safePageSize) + 1u;
    info.totalPages    = (totalItems + safePageSize - 1u) / safePageSize;
    return info;
}

// Issue #15 / A-1: MS-IME 準拠の複数列グリッドレイアウト（Windows TSF 既定: 最大横 4 列 × 縦 9 行）
inline constexpr std::uint32_t kDefaultTsfGridRowsPerColumn = 9u;
inline constexpr std::uint32_t kDefaultTsfGridMaxColumns    = 4u;

struct CandidateGridLayout {
    bool          expanded       = false; // 複数列グリッド展開中か
    std::uint32_t gridStart      = 0;     // 現在グリッド先頭のグローバルインデックス
    std::uint32_t gridEnd        = 0;     // 現在グリッド末尾（排他）のグローバルインデックス
    std::uint32_t columns        = 1;     // 表示列数 (1..4)
    std::uint32_t rows           = 0;     // 表示行数 (1..9)
    std::uint32_t rowsPerColumn  = 9;     // 1 列あたりの最大行数
    std::uint32_t activeCol      = 0;     // 選択中セルの列 (0..columns-1)
    std::uint32_t activeRow      = 0;     // 選択中セルの行 (0..rows-1)
    std::uint32_t selectedLocal  = 0;     // gridStart からの相対インデックス
    std::uint32_t pageNumber     = 1;     // 列単位ページ番号 (1..totalPages)
    std::uint32_t totalPages     = 1;     // 全列ページ数 (ceil(totalItems / rowsPerColumn))
};

inline constexpr bool isCandidateGridExpanded(
    std::uint32_t totalItems,
    std::uint32_t selectedIndex,
    std::uint32_t rowsPerColumn = 9u,
    bool forceExpanded = false) noexcept {
    const std::uint32_t safeRows = rowsPerColumn > 0 ? rowsPerColumn : 9u;
    if (totalItems <= safeRows) {
        return false;
    }
    if (forceExpanded) {
        return true;
    }
    const std::uint32_t sel = (std::min)(selectedIndex, totalItems - 1u);
    return sel >= safeRows;
}

inline constexpr std::uint32_t computeCandidateGridColumnMove(
    std::uint32_t totalItems,
    std::uint32_t selectedIndex,
    bool moveRight,
    std::uint32_t rowsPerColumn = 9u) noexcept {
    if (totalItems == 0) {
        return 0u;
    }
    const std::uint32_t safeRows = rowsPerColumn > 0 ? rowsPerColumn : 9u;
    const std::uint32_t sel      = (std::min)(selectedIndex, totalItems - 1u);
    if (moveRight) {
        return (sel + safeRows < totalItems) ? (sel + safeRows) : (totalItems - 1u);
    }
    return (sel >= safeRows) ? (sel - safeRows) : 0u;
}

inline constexpr CandidateGridLayout computeCandidateGridLayout(
    std::uint32_t totalItems,
    std::uint32_t selectedIndex,
    std::uint32_t rowsPerColumn = 9u,
    std::uint32_t maxColumns = 4u,
    bool forceExpanded = false,
    std::uint32_t overrideColumns = 0u) noexcept {

    CandidateGridLayout out{};
    if (totalItems == 0) {
        return out;
    }

    const std::uint32_t safeRows = rowsPerColumn > 0 ? rowsPerColumn : 9u;
    const std::uint32_t safeCols = maxColumns > 0 ? maxColumns : 4u;
    const std::uint32_t sel      = (std::min)(selectedIndex, totalItems - 1u);

    out.rowsPerColumn = safeRows;
    out.pageNumber    = (sel / safeRows) + 1u;
    out.totalPages    = (totalItems + safeRows - 1u) / safeRows;

    const bool useExpanded =
        (overrideColumns > 0u)
            ? (overrideColumns >= 2u && totalItems > safeRows)
            : isCandidateGridExpanded(totalItems, sel, safeRows, forceExpanded);

    if (!useExpanded) {
        out.expanded      = false;
        out.gridStart     = (sel / safeRows) * safeRows;
        out.gridEnd       = (std::min)(out.gridStart + safeRows, totalItems);
        out.columns       = 1u;
        out.rows          = out.gridEnd - out.gridStart;
        out.activeCol     = 0u;
        out.activeRow     = sel - out.gridStart;
        out.selectedLocal = sel - out.gridStart;
        return out;
    }

    const std::uint32_t gridCap   = safeRows * safeCols;
    const std::uint32_t gridIndex = sel / gridCap;
    const std::uint32_t start     = gridIndex * gridCap;
    const std::uint32_t end       = (std::min)(start + gridCap, totalItems);
    const std::uint32_t count     = end - start;
    const std::uint32_t calcCols  = (std::min)(safeCols, (count + safeRows - 1u) / safeRows);
    const std::uint32_t cols      = (overrideColumns > 0u)
                                        ? (std::min)(safeCols, (std::max)(1u, overrideColumns))
                                        : calcCols;
    const std::uint32_t localSel  = sel - start;

    out.expanded      = (cols >= 2u);
    out.gridStart     = start;
    out.gridEnd       = end;
    out.columns       = cols;
    out.rows          = (std::min)(safeRows, count);
    out.activeCol     = localSel / safeRows;
    out.activeRow     = localSel % safeRows;
    out.selectedLocal = localSel;
    return out;
}

// Issue #15: 1列表示と複数列グリッド表示それぞれのコンパクト幅計算
struct CandidatePopupDimensions {
    std::int32_t colWidth    = 0;
    std::int32_t popupWidth  = 0;
    std::int32_t popupHeight = 0;
};

struct CandidateWindowStyleMetrics {
    std::int32_t padding       = 4;
    std::int32_t rowHeight     = 25;
    std::int32_t footerHeight  = 18;
    std::int32_t minSingleColW = 140; // 1列表示時の最小列幅（フッター収容）
    std::int32_t maxSingleColW = 420; // 1列表示時の最大列幅
    std::int32_t minGridColW   = 80;  // 複数列(2..4列)表示時の1列最小幅（コンパクト 80px）
    std::int32_t maxGridColW   = 180; // 複数列表示時の1列最大幅
    std::int32_t minGridWinW   = 220; // 複数列表示時の全体最小ウィンドウ幅（フッター収容）
    std::int32_t cellChromeW   = 38;  // セル内の左右マージン＋番号ラベル＋余白合計
    std::int32_t footerPadW    = 20;  // フッターの左右余白合計
};

inline constexpr CandidatePopupDimensions computeCandidatePopupDimensions(
    std::uint32_t columns,
    std::uint32_t rows,
    std::int32_t maxTextWidth,
    std::int32_t footerTextWidth,
    const CandidateWindowStyleMetrics& m = CandidateWindowStyleMetrics{}) noexcept {

    const std::uint32_t safeCols = columns > 0 ? columns : 1u;
    const std::int32_t  safeText = maxTextWidth > 0 ? maxTextWidth : 0;
    const std::int32_t  safeFoot = footerTextWidth > 0 ? footerTextWidth : 0;

    const std::int32_t itemsReqW  = m.cellChromeW + safeText;
    const std::int32_t footerReqW = m.padding * 2 + safeFoot + m.footerPadW;

    std::int32_t colW   = 0;
    std::int32_t popupW = 0;
    if (safeCols == 1u) {
        colW   = std::clamp(itemsReqW, m.minSingleColW, m.maxSingleColW);
        popupW = (std::max)(colW, footerReqW);
        colW   = popupW;
    } else {
        const std::int32_t baseColW = std::clamp(itemsReqW, m.minGridColW, m.maxGridColW);
        const std::int32_t minWinW  = (std::max)(m.minGridWinW, footerReqW);
        popupW = (std::max)(baseColW * static_cast<std::int32_t>(safeCols), minWinW);
        colW   = popupW / static_cast<std::int32_t>(safeCols);
    }

    const std::int32_t popupH =
        m.padding * 2 + static_cast<std::int32_t>(rows) * m.rowHeight + m.footerHeight;
    return CandidatePopupDimensions{colW, popupW, popupH};
}

// GetTextExt / キャッシュ矩形の妥当性検証（OS 非依存）。
// マルチモニター環境の負座標を許容し、以下を異常矩形として拒否する:
// - 全ゼロ矩形 (0,0,0,0)
// - 反転矩形 (right < left || bottom < top)
// - 高さ 0 以下 (bottom <= top; キャレット幅 0 は許容)
// - 仮想スクリーンサイズ 2 倍超の巨大異常値
// - 現在の仮想スクリーン範囲と交差しない矩形（最小化センチネル値・切断モニタ残骸）
inline constexpr bool isValidTargetScreenRect(
    const ScreenRect& rc,
    const ScreenRect& virtualScreen) noexcept {
    if (rc.left == 0 && rc.top == 0 && rc.right == 0 && rc.bottom == 0) {
        return false;
    }
    if (rc.right < rc.left || rc.bottom <= rc.top) {
        return false;
    }
    if (virtualScreen.right <= virtualScreen.left ||
        virtualScreen.bottom <= virtualScreen.top) {
        return false;
    }
    const std::int64_t rcW = static_cast<std::int64_t>(rc.right) - static_cast<std::int64_t>(rc.left);
    const std::int64_t rcH = static_cast<std::int64_t>(rc.bottom) - static_cast<std::int64_t>(rc.top);
    const std::int64_t vsW = static_cast<std::int64_t>(virtualScreen.right) - static_cast<std::int64_t>(virtualScreen.left);
    const std::int64_t vsH = static_cast<std::int64_t>(virtualScreen.bottom) - static_cast<std::int64_t>(virtualScreen.top);
    if (rcW > vsW * 2 || rcH > vsH * 2) {
        return false;
    }
    if (rc.right < virtualScreen.left || rc.left > virtualScreen.right ||
        rc.bottom < virtualScreen.top || rc.top > virtualScreen.bottom) {
        return false;
    }
    return true;
}

// キャレット／変換範囲矩形 targetRect の直下へ (popupWidth x popupHeight) を配置し、
// 下端が workArea.bottom を超える場合は上側へ反転した上で workArea 内へクランプする。
inline constexpr PopupPosition computeCandidatePopupPosition(
    const ScreenRect& targetRect,
    std::int32_t popupWidth,
    std::int32_t popupHeight,
    const ScreenRect& workArea,
    std::int32_t caretGap = 4) noexcept {

    std::int32_t x = targetRect.left;
    std::int32_t y = targetRect.bottom + caretGap;

    // 下方向に収まらない場合、上側へ配置する
    if (y + popupHeight > workArea.bottom) {
        const std::int32_t aboveY = targetRect.top - popupHeight - caretGap;
        if (aboveY >= workArea.top) {
            y = aboveY;
        } else {
            // 上下どちらも狭い場合は作業領域内に収める
            y = workArea.bottom - popupHeight;
        }
    }

    // 水平クランプ（右端優先、左端下限）
    if (x + popupWidth > workArea.right) {
        x = workArea.right - popupWidth;
    }
    if (x < workArea.left) {
        x = workArea.left;
    }

    // 垂直クランプ
    if (y + popupHeight > workArea.bottom) {
        y = workArea.bottom - popupHeight;
    }
    if (y < workArea.top) {
        y = workArea.top;
    }

    return PopupPosition{x, y};
}

} // namespace mokz::tsf
