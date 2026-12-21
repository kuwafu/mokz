#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace mokz {

// フロントエンド UI の候補表示・ナビゲーション幾何定数（マジックナンバー禁止）
inline constexpr int kDefaultCandidatePageSize    = 9;
inline constexpr int kDefaultCandidateGridMaxCols = 4;
inline constexpr int kSingleColumnGridMaxCols     = 1;

// 各フロントエンドから MokzSession へ注入する UI 能力設定（A-1）
struct FrontendCapabilities {
    bool supportsGridNavigation = true;
    int  pageSize               = kDefaultCandidatePageSize;
    int  maxGridCols            = kDefaultCandidateGridMaxCols;

    static constexpr FrontendCapabilities windowsTsfGrid() noexcept {
        return FrontendCapabilities{
            true,
            kDefaultCandidatePageSize,
            kDefaultCandidateGridMaxCols,
        };
    }

    static constexpr FrontendCapabilities singleColumnList() noexcept {
        return FrontendCapabilities{
            false,
            kDefaultCandidatePageSize,
            kSingleColumnGridMaxCols,
        };
    }

    constexpr FrontendCapabilities normalized() const noexcept {
        FrontendCapabilities out = *this;
        if (out.pageSize < 1) {
            out.pageSize = kDefaultCandidatePageSize;
        }
        if (!out.supportsGridNavigation || out.maxGridCols <= kSingleColumnGridMaxCols) {
            out.supportsGridNavigation = false;
            out.maxGridCols            = kSingleColumnGridMaxCols;
        }
        return out;
    }

    friend bool operator==(const FrontendCapabilities&, const FrontendCapabilities&) = default;
};

// 候補グリッドの表示列数を算出する単一真実源 (SSOT)。
// 判定 (MokzSession) と描画 (SessionOutput / IPC / CandidateWindow) の双方で同一値を使う。
inline constexpr int computeCandidateGridCols(int candCount,
                                              int selectedIndex,
                                              int rowsPerCol,
                                              const FrontendCapabilities& capabilities,
                                              bool forceExpanded) noexcept {
    if (candCount <= 0) {
        return 0;
    }
    const int safeRows = rowsPerCol > 0 ? rowsPerCol : kDefaultCandidatePageSize;
    if (!capabilities.supportsGridNavigation ||
        capabilities.maxGridCols <= kSingleColumnGridMaxCols ||
        candCount <= safeRows) {
        return kSingleColumnGridMaxCols;
    }
    const int sel = std::clamp(selectedIndex, 0, candCount - 1);
    if (!forceExpanded && sel < safeRows) {
        return kSingleColumnGridMaxCols;
    }
    const int gridCap   = safeRows * capabilities.maxGridCols;
    const int gridIndex = sel / gridCap;
    const int gridStart = gridIndex * gridCap;
    const int gridEnd   = std::min(gridStart + gridCap, candCount);
    const int pageCount = gridEnd - gridStart;
    const int rawCols   = (pageCount + safeRows - 1) / safeRows;
    return std::min(capabilities.maxGridCols, std::max(kSingleColumnGridMaxCols, rawCols));
}

enum class ImeMode : uint8_t {
    INPUTTING       = 0,
    CONVERT_STAGE1  = 1,
    CONVERT_STAGE2  = 2,
    SEGMENT_EDITING = 3
};

// 単一真実源 (SSOT) となるセッション内部状態 (docs/IME_SPEC_NEXT.md §3.1)
enum class SessionState : uint8_t {
    OFF     = 0, // DIRECT_INPUT
    IDLE    = 1, // PRECOMPOSITION
    ALPHA   = 2, // INPUTTING
    BETA    = 3, // CONVERTING_HIDDEN (変換候補窓 閉)
    GAMMA   = 4, // CONVERTING_POPUP  (変換候補窓 開)
    EPSILON = 5, // SEGMENT_EDITING   (msime 専用隔離サブ状態)
    ETA     = 6, // PREDICTING        (CONVERT_STAGE1 独立サブ状態)
};

enum class PreeditStyle : uint8_t {
    Underline = 0, // 入力中または非フォーカス文節の下線
    Highlight = 1  // フォーカス文節・選択中候補の強調表示
};

// 候補項目の型付き種別（A-2: アクションラベル文字列比較の排除）
enum class CandidateKind : uint8_t {
    Normal            = 0, // 通常変換・予測・記号・単漢字候補
    ExpandSingleKanji = 1, // 単漢字展開トリガー（「単漢字...」）
    ReconvertJapanese = 2, // 英語判定文節の日本語再変換トリガー（「日本語で再変換...」）
};

struct CandidateEntry {
    std::string   text;
    CandidateKind kind       = CandidateKind::Normal;
    int           charLength = 0;
    bool          isWhole    = false;

    bool isAction() const noexcept { return kind != CandidateKind::Normal; }
};

struct PreeditSegment {
    std::string  text;
    PreeditStyle style = PreeditStyle::Underline;
};

struct CandidateState {
    bool                       visible       = false;
    int                        selectedIndex = 0;
    int                        pageSize      = kDefaultCandidatePageSize;
    std::vector<std::string>   items;
    std::vector<CandidateKind> itemKinds; // items と 1 対 1 対応（空の場合は全件 Normal）
    int                        gridCols      = 0; // core 算出の表示列数 (0=非表示, 1..maxGridCols)

    CandidateKind kindAt(std::size_t idx) const noexcept {
        return idx < itemKinds.size() ? itemKinds[idx] : CandidateKind::Normal;
    }
};

// Ctrl+BackSpace 確定取消 (Undo) 時にフロントエンドへ送る安全周囲削除要求。
// expectedText と直前テキストが完全一致かつ書込可能・選択なしの場合のみ削除を実行する。
struct UndoCommitRequest {
    bool          active       = false;
    std::uint32_t utf8Chars    = 0;
    std::uint32_t utf16Units   = 0;
    std::string   expectedText;
};

// UI フレームワーク非依存のセッション応答スナップショット（Fcitx5 / Windows IPC 共通）
struct SessionOutput {
    bool    consumed       = false;
    ImeMode mode           = ImeMode::INPUTTING;
    bool    hasComposition = false;

    std::string                 committedText;
    std::vector<PreeditSegment> preeditSegments;
    CandidateState              candidates;

    int               charPos             = 0;
    int               preeditCursorByte   = 0;
    int               activeSegmentIndex  = 0;
    bool              tempAsciiMode       = false;
    bool              singleKanjiExpanded = false;
    UndoCommitRequest undoCommit;
    bool              canUndoLastCommit   = false;
};

} // namespace mokz
