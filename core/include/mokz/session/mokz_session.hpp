#pragma once

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/key_event.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/session/input_intent.hpp"
#include "mokz/session/left_context.hpp"
#include "mokz/session/session_types.hpp"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mokz {

// Fcitx5 / Windows TSF 双方から共有される純粋 C++20 IME 状態機械。
// 既定では 1 セッションにつき 1 つのヒープ確保済み EngineWorkspace を保持する。
// Windows 変換サーバーでは、スレッド毎の EngineWorkspace を外部から注入して共有できる。
class MokzSession {
public:
    static constexpr int CANDIDATE_PAGE_SIZE     = kDefaultCandidatePageSize;
    static constexpr int CANDIDATE_GRID_MAX_COLS = kDefaultCandidateGridMaxCols;

    // 専用 EngineWorkspace を内部で確保する（Fcitx5 / IBus フロントエンド等）
    explicit MokzSession(EngineRuntime& runtime,
                         FrontendCapabilities capabilities = FrontendCapabilities::windowsTsfGrid());

    // 外部所有の EngineWorkspace を借用する（mokz_server のスレッド毎ワークスペース）。
    // 呼び出し側は (1) workspace が本セッションより長く生存すること、
    // (2) 同一 workspace を複数スレッドから同時に使用しないこと を保証しなければならない。
    MokzSession(EngineRuntime& runtime,
                EngineWorkspace& externalWorkspace,
                FrontendCapabilities capabilities = FrontendCapabilities::windowsTsfGrid());

    MokzSession(const MokzSession&) = delete;
    MokzSession& operator=(const MokzSession&) = delete;

    void setCapabilities(FrontendCapabilities capabilities) noexcept {
        capabilities_ = capabilities.normalized();
    }
    const FrontendCapabilities& capabilities() const noexcept { return capabilities_; }

    SessionOutput handleKeyEvent(const KeyEvent& ev);
    SessionOutput selectCandidate(int index);
    SessionOutput reconvertFocusedAsJapanese();
    SessionOutput commitOnDeactivate();
    SessionOutput reset();
    void flushPending();
    void restoreInputtingText(std::string preedit, int charPos);
    void exitTempAsciiMode();

    // handleKeyEvent(ev) を呼んだ場合に consumed == true となるかを、状態を一切変更せずに判定する。
    // TSF の ITfKeyEventSink::OnTestKeyDown（TEST_KEY_EVENT）用。resolveKeyAction() の単一判定を共有する。
    bool wouldConsume(const KeyEvent& ev) const noexcept;

    // 学習履歴パージ対象キー判定（MokzSession / Windows Server 共通単一ソース）
    static bool isPurgeKeyEvent(const KeyEvent& ev) noexcept {
        return (!ev.hasCtrl() && !ev.hasAlt() && ev.hasShift() &&
                (ev.code == KeyCode::Delete || ev.code == KeyCode::BackSpace)) ||
               (!ev.hasAlt() && ev.hasCtrl() && ev.code == KeyCode::PrintableAscii &&
                (ev.ascii == 'd' || ev.ascii == 'D'));
    }

    bool hasComposition() const noexcept;
    ImeMode mode() const noexcept { return currentMode_; }
    int charPos() const noexcept { return charPos_; }
    int cursorCharPos() const noexcept;
    bool isCharCaretMode() const noexcept {
        return currentMode_ == ImeMode::CONVERT_STAGE2 && showCandidatePopup_;
    }
    int activeSegmentIndex() const noexcept { return focusedSegmentIndex_; }
    bool tempAsciiMode() const noexcept { return tempAsciiMode_; }
    bool lastCommitWasAsciiSpace() const noexcept { return false; }
    InputIntent currentInputIntent() const;
    bool singleKanjiExpanded() const noexcept { return singleKanjiExpanded_; }
    bool isGridColumnNavigationActive() const noexcept;
    const std::string& currentPreedit() const noexcept { return currentPreedit_; }
    const DualInputBuffer& dualBuffer() const noexcept { return dualBuffer_; }
    DualBufferView dualBufferView() const noexcept {
        return dualBuffer_.view(romajiConverter_.pending(), romajiConverter_.pendingRaw());
    }
    const LeftContextBuffer& leftContext() const noexcept { return leftContext_; }
    hp_ime::LeftContextView leftContextView() const noexcept {
        return leftContext_.makeView(&runtime_.stage1());
    }
    void appendLeftContextForTest(std::string_view utf8) noexcept {
        leftContext_.appendCommitted(utf8, &runtime_.stage1());
    }
    SessionOutput snapshot(bool consumed = false, std::string committedText = {}) const;

private:
    enum class KeyActionKind : uint8_t {
        PassThrough = 0,
        IdleEnterClearContext,
        FnConvert,

        // INPUTTING / IDLE
        InputtingPurge,
        InputtingBackSpace,
        InputtingDelete,
        InputtingMoveCaret,
        InputtingTempAsciiSpace,
        InputtingTempAsciiEnter,
        InputtingTempAsciiEscape,
        InputtingTempAsciiShiftUpper,
        InputtingTempAsciiPrintable,
        InputtingTempAsciiNoOp,
        InputtingDigitSelect,
        InputtingEnterStage1Tab,
        InputtingEnterStage1DownOrPageDown,
        IdleSpace,
        InputtingStartConversion,
        InputtingEnter,
        InputtingEscape,
        InputtingShiftUpper,
        InputtingPrintable,

        // CONVERT_STAGE1
        Stage1Purge,
        Stage1DigitSelect,
        Stage1PageMove,
        Stage1BackSpace,
        Stage1StartConversion,
        Stage1NextCandidate,
        Stage1PrevCandidate,
        Stage1GridMove,
        Stage1Commit,
        Stage1Escape,
        Stage1ShiftUpper,
        Stage1PrintableCommitAndStart,
        Stage1NoOp,

        // CONVERT_STAGE2
        Stage2Purge,
        Stage2DigitSelect,
        Stage2PageMove,
        Stage2BackSpace,
        Stage2Delete,
        Stage2ResizeSegment,
        Stage2HorizontalMove,
        Stage2NextCandidate,
        Stage2PrevCandidate,
        Stage2Enter,
        Stage2Escape,
        Stage2ShiftUpper,
        Stage2PrintableCommitAndStart,

        // SEGMENT_EDITING (状態 ε)
        SegmentEditingBackSpace,
        SegmentEditingDelete,
        SegmentEditingMoveCaret,
        SegmentEditingReconvert,
        SegmentEditingEnter,
        SegmentEditingEscape,
        SegmentEditingShiftUpper,
        SegmentEditingPrintable,
        SegmentEditingNoOp,
    };

    // Issue #39: 状態 ε (SEGMENT_EDITING) の 3 分割編集モデルとロールバック退避状態
    struct SegmentEditState {
        std::vector<ViterbiSegment> leftSegments;
        std::string                 leftYomi;
        DualInputBuffer             leftDual;

        std::vector<ViterbiSegment> rightSegments;
        std::string                 rightYomi;
        DualInputBuffer             rightDual;

        std::string                 fixedPrefix;
        std::string                 remainingPrefixYomi;
        std::string                 editPreedit;
        std::string                 editRawInput;
        DualInputBuffer             editDual;
        int                         cursorInSeg = 0;

        bool                        hasRollback                     = false;
        bool                        rollbackPopup                   = false;
        bool                        rollbackSingleKanji             = false;
        int                         rollbackFocused                 = 0;
        int                         rollbackSelected                = 0;
        std::string                 rollbackPreedit;
        std::string                 rollbackRawInput;
        DualInputBuffer             rollbackDual;
        std::vector<ViterbiSegment> rollbackSegments;
        std::vector<CandidateEntry> rollbackCandidates;
        std::string                 rollbackPreSingleKanjiWord;
        bool                        rollbackHasGammaBackup          = false;
        int                         rollbackGammaBackupFocusedIndex = 0;
        std::vector<ViterbiSegment> rollbackGammaBackupSegments;

        void clear() noexcept {
            leftSegments.clear();
            leftYomi.clear();
            leftDual.clear();
            rightSegments.clear();
            rightYomi.clear();
            rightDual.clear();
            fixedPrefix.clear();
            remainingPrefixYomi.clear();
            editPreedit.clear();
            editRawInput.clear();
            editDual.clear();
            cursorInSeg = 0;
            hasRollback = false;
            rollbackPopup = false;
            rollbackSingleKanji = false;
            rollbackFocused = 0;
            rollbackSelected = 0;
            rollbackPreedit.clear();
            rollbackRawInput.clear();
            rollbackDual.clear();
            rollbackSegments.clear();
            rollbackCandidates.clear();
            rollbackPreSingleKanjiWord.clear();
            rollbackHasGammaBackup = false;
            rollbackGammaBackupFocusedIndex = 0;
            rollbackGammaBackupSegments.clear();
        }
    };

    struct ResolvedKeyAction {
        KeyActionKind kind               = KeyActionKind::PassThrough;
        FnKey         fnKey              = FnKey::None;
        char          shiftUppercaseChar = 0;
        int           digitSelectIndex   = -1;

        bool consumed() const noexcept {
            return kind != KeyActionKind::PassThrough &&
                   kind != KeyActionKind::IdleEnterClearContext;
        }
    };

    ResolvedKeyAction resolveKeyAction(const KeyEvent& ev) const noexcept;
    SessionOutput handleFnKey(FnKey fnKey);
    SessionOutput handleTempAsciiKey(const KeyEvent& ev, const ResolvedKeyAction& action);
    SessionOutput handleInputtingKey(const KeyEvent& ev, const ResolvedKeyAction& action);
    SessionOutput handleStage1Key(const KeyEvent& ev, const ResolvedKeyAction& action);
    SessionOutput handleStage2Key(const KeyEvent& ev, const ResolvedKeyAction& action);
    SessionOutput handleSegmentEditingKey(const KeyEvent& ev, const ResolvedKeyAction& action);
    void resizeFocusedSegmentInStage2(bool expand);
    void cancelSingleKanjiOrGammaInStage2();

    // 状態 ε (SEGMENT_EDITING) 専用ヘルパ群
    void enterSegmentEditingFromStage2();
    void rollbackSegmentEditing();
    void reconvertSegmentEditingToGamma();
    std::string commitSegmentEditing();
    void flushPendingInSegmentEditing();
    void ensureEditInsertionBoundary();
    bool canAppendInSegmentEditing(size_t addBytes, size_t addChars) const noexcept;
    void insertUnitsInSegmentEditing(const std::vector<RomajiConverter::EmittedUnit>& units,
                                     uint8_t extraFlags = FLAG_NONE);
    void insertExplicitAsciiInSegmentEditing(char c);
    bool tryPromotePunctuationInSegmentEditing(char nextAscii);
    void reabsorbTrailingRomajiInSegmentEditing();
    bool tryAutoSplitTempAsciiInSegmentEditing();
    std::string makeSegmentEditRawDisplay() const;
    IntentEvaluation evaluateSegmentEditIntent() const;
    std::string makeSegmentEditingFullDisplay() const;
    void computeSegmentEditingCaret(int& outCharPos, int& outCursorByte) const;

    std::string makeDisplayedTextForCommit() const;
    std::string makeRawInputtingDisplayText() const;
    std::string makeInputtingDisplayText() const;
    IntentEvaluation evaluateCurrentIntent() const;
    bool isCurrentSelectionWhole() const noexcept;
    bool isSingleKanjiTriggerIndex(int idx) const noexcept;
    bool isReconvertJapaneseTriggerIndex(int idx) const noexcept;
    bool isActionTriggerIndex(int idx) const noexcept;
    int  findNormalCandidateIndex(std::string_view text) const noexcept;
    bool expandSingleKanjiCandidates();
    bool reconvertFocusedSegmentAsJapanese();
    std::string_view buildForcedKanaForRangeFixed(int startChar, int endChar) const noexcept;
    bool tryAutoSplitTempAsciiToJapanese();
    std::vector<ViterbiSegment> segmentCurrentPreedit();
    void flushPendingAtCursor();
    void insertConfirmedAtCursor(std::string_view s);
    void insertUnitsAtCursor(const std::vector<RomajiConverter::EmittedUnit>& units,
                             uint8_t extraFlags = FLAG_NONE);
    void insertExplicitAsciiAtCursor(char c);
    bool tryPromotePrecedingAsciiPunctuation(char nextAscii);
    void reabsorbTrailingRomajiPrefix();
    void updateInputtingSuggestions();
    int totalConvertedChars() const noexcept;
    void saveGammaBackup();
    void clearGammaBackup();
    bool restoreGammaBackup();
    void applySelectedCandidateToFocused();
    void enterGammaPopup();
    void moveGammaCandidateByColumnOrPage(bool moveRight);
    bool tryMoveGammaGridColumn(bool moveRight);
    void closeGammaPopupToBeta(int segmentDelta);
    void reconvertInStage2();
    void resegmentFromFocused(int chosenCharLen, const std::string& chosenWord);
    void buildSegmentCandidateList(bool showPopup);
    void cancelConversionToInputting();
    void resetInternal();
    void enterTempAsciiWithUppercase(char c);
    void startViterbiConversion();
    std::string commitStage1Selection();
    std::string commitCurrentSelection();

    EngineRuntime&                   runtime_;
    std::unique_ptr<EngineWorkspace> ownedWorkspace_; // workspace_ より先に宣言（初期化順序依存）
    EngineWorkspace&                 workspace_;
    FrontendCapabilities             capabilities_;
    RomajiConverter   romajiConverter_;
    DualInputBuffer   dualBuffer_;
    LeftContextBuffer leftContext_;

    bool showCandidatePopup_  = false;
    bool tempAsciiMode_       = false;
    bool stage1FromPending_   = false;
    bool singleKanjiExpanded_ = false;
    int  charPos_             = 0;
    int  selectedIndex_       = 0;
    int  focusedSegmentIndex_ = 0;

    std::string                 rawInput_;
    std::string                 currentPreedit_;
    std::string                 preSingleKanjiWord_;
    std::vector<ViterbiSegment> currentSegments_;
    bool                        hasGammaBackup_          = false;
    int                         gammaBackupFocusedIndex_ = 0;
    std::vector<ViterbiSegment> gammaBackupSegments_;
    SegmentEditState            segEdit_;
    ImeMode                     currentMode_ = ImeMode::INPUTTING;
    std::vector<CandidateEntry> currentCandidates_;
};

} // namespace mokz
