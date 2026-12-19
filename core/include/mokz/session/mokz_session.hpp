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
#include <set>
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
    // TSF の ITfKeyEventSink::OnTestKeyDown（TEST_KEY_EVENT）用。handleKeyEvent の分岐と厳密に一致させること。
    bool wouldConsume(const KeyEvent& ev) const noexcept;

    bool hasComposition() const noexcept;
    ImeMode mode() const noexcept { return currentMode_; }
    int charPos() const noexcept { return charPos_; }
    int cursorCharPos() const noexcept { return cursor_char_pos_; }
    bool isCharCaretMode() const noexcept { return charCaretMode_; }
    int activeSegmentIndex() const noexcept { return focusedSegmentIndex_; }
    bool tempAsciiMode() const noexcept { return tempAsciiMode_; }
    bool lastCommitWasAsciiSpace() const noexcept { return lastCommitWasAsciiSpace_; }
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
    void clearLeftContext() noexcept { leftContext_.clear(); }
    void appendLeftContextForTest(std::string_view utf8) noexcept {
        leftContext_.appendCommitted(utf8, &runtime_.stage1());
    }
    SessionOutput snapshot(bool consumed = false, std::string committedText = {}) const;

private:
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
    void syncForcedBoundaries();
    int totalConvertedChars() const noexcept;
    void syncCaretToCompositionEnd() noexcept;
    void saveGammaBackup();
    void clearGammaBackup();
    bool restoreGammaBackup();
    void applySelectedCandidateToFocused();
    void enterGammaPopup();
    void moveGammaCandidateByColumnOrPage(bool moveRight);
    bool tryMoveGammaGridColumn(bool moveRight);
    void deleteTrailingCharInBeta();
    void closeGammaPopupToBeta(int segmentDelta);
    int segmentIndexForCursorPos(int cursorPos) const noexcept;
    void syncCursorAfterCandidateChange(int prevTotalConv) noexcept;
    void syncFocusedSegmentFromCursor(bool rebuildCandidates);
    void prepareEnterPhase3AtEnd();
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

    bool segmentEdited_       = false;
    bool showCandidatePopup_  = false;
    bool charCaretMode_       = false;
    bool tempAsciiMode_           = false;
    bool lastCommitWasAsciiSpace_ = false;
    bool stage1FromPending_       = false;
    bool singleKanjiExpanded_     = false;
    bool betaTailDeleted_         = false;
    int  charPos_             = 0;
    int  cursor_char_pos_     = 0;
    int  selectedIndex_       = 0;
    int  focusedSegmentIndex_ = 0;

    std::string                 rawInput_;
    std::string                 currentPreedit_;
    std::string                 preSingleKanjiWord_;
    std::vector<ViterbiSegment> currentSegments_;
    std::set<int>               forcedBoundaries_;
    bool                        hasGammaBackup_              = false;
    bool                        gammaBackupSegmentEdited_    = false;
    int                         gammaBackupFocusedIndex_     = 0;
    std::vector<ViterbiSegment> gammaBackupSegments_;
    std::set<int>               gammaBackupForcedBoundaries_;
    ImeMode                     currentMode_ = ImeMode::INPUTTING;
    std::vector<CandidateEntry> currentCandidates_;
};

} // namespace mokz
