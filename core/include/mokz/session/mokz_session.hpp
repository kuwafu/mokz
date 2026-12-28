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
#include <utility>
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

    void setProfile(KeymapProfile profile) noexcept;
    KeymapProfile profile() const noexcept { return profile_; }

    void setCommitOnSegmentMove(bool enabled) noexcept { commitOnSegmentMove_ = enabled; }
    bool commitOnSegmentMove() const noexcept { return commitOnSegmentMove_; }

    bool canUndoLastCommit() const noexcept {
        return lastCommit_.valid && !lastCommit_.committedText.empty();
    }
    void clearLastCommit() noexcept { lastCommit_.clear(); }
    void confirmUndoCommit();
    void abortUndoCommit();
    bool isFlatConvertedEdit() const noexcept { return flatConvertedEdit_; }
    int currentGridCols() const noexcept;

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
    // Shift+BS / Shift+Delete はキーマップテーブルへ明け渡し、Ctrl+D / Ctrl+Delete（γ / η 限定）へ退避。
    static bool isPurgeKeyEvent(const KeyEvent& ev) noexcept {
        return !ev.hasAlt() && !ev.hasShift() && ev.hasCtrl() &&
               ((ev.code == KeyCode::PrintableAscii && (ev.ascii == 'd' || ev.ascii == 'D')) ||
                ev.code == KeyCode::Delete);
    }

    bool hasComposition() const noexcept;
    SessionState state() const noexcept { return state_; }
    bool conversionPopupVisible() const noexcept { return state_ == SessionState::GAMMA; }
    ImeMode mode() const noexcept {
        switch (state_) {
        case SessionState::OFF:
        case SessionState::IDLE:
        case SessionState::ALPHA:   return ImeMode::INPUTTING;
        case SessionState::ETA:     return ImeMode::CONVERT_STAGE1;
        case SessionState::BETA:
        case SessionState::GAMMA:   return ImeMode::CONVERT_STAGE2;
        case SessionState::EPSILON: return ImeMode::SEGMENT_EDITING;
        }
        return ImeMode::INPUTTING;
    }
    int charPos() const noexcept { return charPos_; }
    int cursorCharPos() const noexcept;
    bool isCharCaretMode() const noexcept {
        return state_ == SessionState::GAMMA;
    }
    int activeSegmentIndex() const noexcept { return focusedSegmentIndex_; }
    bool tempAsciiMode() const noexcept { return tempAsciiMode_; }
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
    const std::string& rawInputForTest() const noexcept {
        return rawInput_;
    }
    SessionOutput snapshot(bool consumed = false, std::string committedText = {}) const;

private:
    enum class KeyId : uint8_t {
        Unknown = 0,
        Printable,
        ShiftUpper,
        Space,
        ShiftSpace,
        Enter,
        CtrlEnter,
        Tab,
        ShiftTab,
        TabDigit,
        Escape,
        ShiftEscape,
        CtrlZ,
        CtrlG,
        BackSpace,
        ShiftBackSpace,
        CtrlBackSpace,
        CtrlH,
        CtrlM,
        Delete,
        CtrlDelete,
        CtrlD,
        Left,
        Right,
        ShiftLeft,
        ShiftRight,
        CtrlLeft,
        CtrlRight,
        Up,
        Down,
        ShiftUp,
        ShiftDown,
        CtrlDown,
        CtrlN,
        PageUp,
        PageDown,
        Home,
        End,
        Convert,
        NonConvert,
        FnKey,
        Count,
    };

    enum class SessionCommand : uint8_t {
        PassThrough = 0,
        IdleEnterClearContext,
        NoOp,
        Revert,
        Undo,

        InsertChar,
        InsertShiftUpper,
        CommitAndInsertChar,
        InsertSpace,
        InsertAltSpace,
        Convert,
        ConvertNext,
        ConvertPrev,
        ConvertNextPage,
        ConvertPrevPage,
        ClosePopup,
        Commit,
        CommitOrAction,
        MsImeEnterInGamma,
        CommitOnlyFirstSegment,
        CancelToComposition,
        ClearComposition,
        BackspaceChar,
        DeleteChar,
        MoveCursorLeft,
        MoveCursorRight,
        MoveCursorHome,
        MoveCursorEnd,
        SegmentFocusLeft,
        SegmentFocusRight,
        SegmentFocusFirst,
        SegmentFocusLast,
        CandidateFirst,
        CandidateLast,
        SegmentWidthShrink,
        SegmentWidthExpand,
        ConvertToFn,
        CycleNonConvert,
        PurgeCandidate,
        DigitSelect,
        DigitSelectIfSuggest,

        // η (CONVERT_STAGE1) 隔離予測サブ状態
        EnterPredictTab,
        EnterPredictDownOrNoOp,
        EnterPredictPageDownOrNoOp,
        PredictNext,
        PredictPrev,
        PredictPageMove,
        PredictGridMove,
        PredictEnterCommit,
        PredictEscape,

        // ε (SEGMENT_EDITING, msime 専用隔離サブ状態: RevertSegmentToEdit / EnterSegmentEditDelete 用)
        EnterFlatEditBackspace,
        EnterSegmentEditDelete,
        RevertSegmentToEdit,
        SegmentEditBackspace,
        SegmentEditDelete,
        SegmentEditMoveLeft,
        SegmentEditMoveRight,
        SegmentEditCursorHome,
        SegmentEditCursorEnd,
        SegmentEditCommitFirst,
        SegmentEditReconvert,
        SegmentEditEnter,
        SegmentEditRollback,
        SegmentEditShiftUpper,
        SegmentEditPrintable,
    };

    enum class SegmentEditEntryMode : uint8_t {
        Delete = 0,
        Revert = 1,
    };

    // γ 状態で → / ← による文節移動時に候補窓を開いたまま追従するか（実機確認後に閉じる挙動へ切り替える場合はここを変更）
    static constexpr bool kKeepGammaPopupOnSegmentMove = true;

    // Issue #39: 状態 ε (SEGMENT_EDITING) の 3 分割編集モデルとロールバック退避状態
    struct SegmentEditState {
        std::vector<ViterbiSegment> leftSegments;
        std::string                 leftYomi;
        DualInputBuffer             leftDual;

        std::vector<ViterbiSegment> rightSegments;
        std::string                 rightYomi;
        DualInputBuffer             rightDual;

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
            rollbackHasGammaBackup = false;
            rollbackGammaBackupFocusedIndex = 0;
            rollbackGammaBackupSegments.clear();
        }
    };

    struct LastCommitRecord {
        bool                                               valid          = false;
        std::string                                        committedText;
        std::uint32_t                                      utf8Chars      = 0;
        std::uint32_t                                      utf16Units     = 0;
        SessionState                                       restoreState   = SessionState::ALPHA;
        std::string                                        preedit;
        std::string                                        rawInput;
        DualInputBuffer                                    dualBuffer;
        std::vector<ViterbiSegment>                        segments;
        std::vector<std::pair<std::string, std::string>>   committedPairs;
        int                                                focusedSegment = 0;
        bool                                               flatConverted  = false;
        bool                                               tempAscii      = false;

        void clear() noexcept {
            valid          = false;
            committedText.clear();
            utf8Chars      = 0;
            utf16Units     = 0;
            restoreState   = SessionState::ALPHA;
            preedit.clear();
            rawInput.clear();
            dualBuffer.clear();
            segments.clear();
            committedPairs.clear();
            focusedSegment = 0;
            flatConverted  = false;
            tempAscii      = false;
        }
    };

    struct ResolvedKeyAction {
        SessionCommand command            = SessionCommand::PassThrough;
        KeyId          keyId              = KeyId::Unknown;
        FnKey          fnKey              = FnKey::None;
        char           shiftUppercaseChar = 0;
        int            digitSelectIndex   = -1;

        bool consumed() const noexcept {
            return command != SessionCommand::PassThrough &&
                   command != SessionCommand::IdleEnterClearContext &&
                   command != SessionCommand::Revert;
        }
    };

    static KeyId classifyKeyId(const KeyEvent& ev, char& outUpper, int& outDigit, FnKey& outFn) noexcept;
    static SessionCommand lookupCommand(KeymapProfile profile, SessionState state, KeyId keyId) noexcept;
    ResolvedKeyAction resolveKeyAction(const KeyEvent& ev) const noexcept;
    SessionOutput handleFnKey(FnKey fnKey, bool fromNonConvert = false);
    void clearFnCycleState() noexcept;
    SessionOutput handleTempAsciiKey(const KeyEvent& ev, const ResolvedKeyAction& action);
    SessionOutput handleInputtingKey(const KeyEvent& ev, const ResolvedKeyAction& action);
    SessionOutput handleStage1Key(const KeyEvent& ev, const ResolvedKeyAction& action);
    SessionOutput handleStage2Key(const KeyEvent& ev, const ResolvedKeyAction& action);
    SessionOutput handleSegmentEditingKey(const KeyEvent& ev, const ResolvedKeyAction& action);
    void resizeFocusedSegmentInStage2(bool expand);
    void clearGammaTransientState() noexcept;
    void moveSegmentFocusTo(int targetIndex);
    void moveSegmentFocusFromStage2(int segmentDelta);
    std::string commitOnlyFirstSegment();

    // 状態 ε (SEGMENT_EDITING) 専用ヘルパ群
    void enterFlatEditFromStage2Backspace();
    void enterSegmentEditingFromStage2(SegmentEditEntryMode mode = SegmentEditEntryMode::Delete);
    void saveLastCommitForUndo(const std::string& committedText,
                               SessionState restoreState,
                               const std::string& preedit,
                               const std::string& rawInput,
                               const DualInputBuffer& dualBuffer,
                               const std::vector<ViterbiSegment>& segments,
                               int focusedSegment,
                               bool flatConverted,
                               bool tempAscii,
                               std::vector<std::pair<std::string, std::string>> committedPairs = {});
    SessionOutput performUndoLastCommit();
    bool isSegmentEditEmpty() const noexcept;
    void discardEmptySegmentAndRebuildToBeta(int landingMode);
    void rollbackSegmentEditing();
    void reconvertSegmentEditingToBeta();
    std::string commitSegmentEditing();
    void flushPendingInSegmentEditing();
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
    void latchGammaGridIfExpanded() noexcept;
    bool expandSingleKanjiCandidates();
    bool reconvertFocusedSegmentAsJapanese();
    std::string_view buildForcedKanaForRangeFixed(int startChar,
                                                  int endChar,
                                                  bool* outTruncated = nullptr) const noexcept;
    bool tryAutoSplitTempAsciiToJapanese();
    std::vector<ViterbiSegment> segmentCurrentPreedit();
    void flushPendingAtCursor();
    void insertConfirmedAtCursor(std::string_view s);
    bool insertUnitsAtCursor(const std::vector<RomajiConverter::EmittedUnit>& units,
                             uint8_t extraFlags = FLAG_NONE);
    void insertExplicitAsciiAtCursor(char c);
    bool tryPromotePrecedingAsciiPunctuation(char nextAscii);
    void reabsorbTrailingRomajiPrefix();
    void updateInputtingSuggestions();
    int totalConvertedChars() const noexcept;
    void saveGammaBackup();
    void clearGammaBackup();
    bool restoreGammaBackup(bool clearBackup = true);
    void applySelectedCandidateToFocused();
    void enterGammaPopup();
    void moveGammaCandidateByColumnOrPage(bool moveRight);
    bool tryMoveGammaGridColumn(bool moveRight);
    void closeGammaPopupToBeta(int segmentDelta);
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
    KeymapProfile                    profile_             = KeymapProfile::Mozc;
    bool                             commitOnSegmentMove_ = false;
    RomajiConverter   romajiConverter_;
    DualInputBuffer   dualBuffer_;
    LeftContextBuffer leftContext_;

    SessionState state_               = SessionState::IDLE;
    bool tempAsciiMode_       = false;
    bool flatConvertedEdit_   = false;
    bool stage1FromPending_   = false;
    bool singleKanjiExpanded_ = false;
    bool gammaGridExpanded_   = false;
    FnKey   lastCycleFnKey_   = FnKey::None;
    uint8_t fnCycleStep_      = 0;
    bool    fnCycleIsNonConv_ = false;
    int     fnCycleSegment_   = -1;
    int  charPos_             = 0;
    int  selectedIndex_       = 0;
    int  focusedSegmentIndex_ = 0;

    std::string                 rawInput_;
    std::string                 currentPreedit_;
    std::vector<ViterbiSegment> currentSegments_;
    bool                        hasGammaBackup_          = false;
    int                         gammaBackupFocusedIndex_ = 0;
    std::vector<ViterbiSegment> gammaBackupSegments_;
    SegmentEditState            segEdit_;
    LastCommitRecord            lastCommit_;
    std::vector<std::pair<std::string, std::string>> pendingUndoPairs_;
    std::vector<CandidateEntry> currentCandidates_;
};

} // namespace mokz
