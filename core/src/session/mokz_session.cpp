#include "mokz/session/mokz_session.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/nlp/number_converter.hpp"
#include "mokz/session/candidate_builder.hpp"
#include <algorithm>

namespace mokz {

MokzSession::MokzSession(EngineRuntime& runtime)
    : runtime_(runtime),
      ownedWorkspace_(std::make_unique<EngineWorkspace>()),
      workspace_(*ownedWorkspace_) {}

MokzSession::MokzSession(EngineRuntime& runtime, EngineWorkspace& externalWorkspace)
    : runtime_(runtime),
      ownedWorkspace_(),
      workspace_(externalWorkspace) {}

bool MokzSession::hasComposition() const noexcept {
    return !currentPreedit_.empty() || !romajiConverter_.pending().empty() || !currentSegments_.empty();
}

bool MokzSession::isCurrentSelectionWhole() const noexcept {
    if (selectedIndex_ >= 0 && selectedIndex_ < static_cast<int>(currentCandidateIsWhole_.size())) {
        return currentCandidateIsWhole_[static_cast<size_t>(selectedIndex_)];
    }
    return false;
}

bool MokzSession::isSingleKanjiTriggerIndex(int idx) const noexcept {
    if (singleKanjiExpanded_) return false;
    if (idx < 0 || idx >= static_cast<int>(currentSegmentCandidates_.size())) return false;
    return currentSegmentCandidates_[static_cast<size_t>(idx)] == CandidateBuilder::kSingleKanjiTriggerLabel;
}

bool MokzSession::isGridColumnNavigationActive() const noexcept {
    // 表示側 (computeCandidateGridLayout / isCandidateGridExpanded) と完全一致する判定条件:
    // 候補ポップアップが表示中かつ総候補数が 1 列 (9 件) を超えており、
    // 2 列目以降へ進んでいるか「単漢字...」展開中の場合に複数列グリッド列移動を有効化する。
    const int count = static_cast<int>(currentSegmentCandidates_.size());
    if (!showCandidatePopup_ || count <= CANDIDATE_PAGE_SIZE) {
        return false;
    }
    if (singleKanjiExpanded_) {
        return true;
    }
    const int sel = std::clamp(selectedIndex_, 0, count - 1);
    return sel >= CANDIDATE_PAGE_SIZE;
}

bool MokzSession::expandSingleKanjiCandidates() {
    if (currentSegments_.empty()) return false;
    std::vector<std::string> expanded;
    std::vector<int>         lengths;
    std::vector<bool>        wholes;
    CandidateBuilder::buildSingleKanjiCandidates(
        runtime_, currentSegments_, focusedSegmentIndex_, expanded, lengths, wholes);
    if (expanded.empty()) return false;

    currentSegmentCandidates_ = std::move(expanded);
    candidateCharLengths_     = std::move(lengths);
    currentCandidateIsWhole_  = std::move(wholes);
    singleKanjiExpanded_      = true;
    selectedIndex_            = 0;
    showCandidatePopup_       = true;
    if (focusedSegmentIndex_ >= 0 &&
        focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
        preSingleKanjiWord_ = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = currentSegmentCandidates_[0];
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    }
    return true;
}

bool MokzSession::tryAutoSplitTempAsciiToJapanese() {
    if (!tempAsciiMode_ || currentMode_ != ImeMode::INPUTTING || charPos_ <= 0) {
        return false;
    }
    const size_t cursorByte = KanaUtils::charIndexToByteOffset(currentPreedit_, charPos_);
    if (cursorByte < 4 || cursorByte > currentPreedit_.size()) {
        return false;
    }

    // カーソル直前の連続する印字可能 ASCII トークン（空白・非 ASCII で区切られる）を抽出
    size_t tokenStart = cursorByte;
    while (tokenStart > 0) {
        const unsigned char c = static_cast<unsigned char>(currentPreedit_[tokenStart - 1]);
        if (c >= 0x21u && c <= 0x7Eu) {
            --tokenStart;
        } else {
            break;
        }
    }
    const std::string_view token(currentPreedit_.data() + tokenStart, cursorByte - tokenStart);
    if (token.size() < 4) return false;

    EnglishJapaneseSplitter::SplitResult splitRes;
    if (!EnglishJapaneseSplitter::splitMixedToken(token, runtime_, workspace_, splitRes, true)) {
        return false;
    }

    const size_t romajiByteStart = tokenStart + splitRes.splitByteOffset;
    const size_t romajiByteLen   = cursorByte - romajiByteStart;
    if (romajiByteLen == 0) return false;

    const std::string romajiSlice(token.substr(splitRes.splitByteOffset));
    const int removedChars     = static_cast<int>(romajiByteLen); // 純粋 ASCII なので 1 byte == 1 char
    const int replaceStartChar = std::max(0, charPos_ - removedChars);
    const int replaceEndChar   = charPos_;

    auto splitUnits = DualInputBuffer::convertAsciiToUnits(romajiSlice);
    std::string rebuiltKana;
    for (const auto& u : splitUnits) {
        rebuiltKana += u.kana;
    }
    if (rebuiltKana != splitRes.kanaPart) {
        splitUnits.clear();
        splitUnits.push_back({splitRes.kanaPart, romajiSlice, false});
    }
    dualBuffer_.replaceCharRange(replaceStartChar, replaceEndChar, splitUnits);

    currentPreedit_.replace(romajiByteStart, romajiByteLen, splitRes.kanaPart);
    const int addedChars = static_cast<int>(KanaUtils::countUtf8Chars(splitRes.kanaPart));
    charPos_             = std::max(0, charPos_ - removedChars + addedChars);

    tempAsciiMode_ = false;
    romajiConverter_.clear();
    updateInputtingSuggestions();
    return true;
}

std::string MokzSession::makeRawInputtingDisplayText() const {
    const std::string& pending = romajiConverter_.pending();
    if (pending.empty()) return currentPreedit_;
    return KanaUtils::insertAtUtf8Char(currentPreedit_, charPos_, pending);
}

IntentEvaluation MokzSession::evaluateCurrentIntent() const {
    const std::string rawDisplay = makeRawInputtingDisplayText();
    if (currentMode_ != ImeMode::INPUTTING || tempAsciiMode_) {
        IntentEvaluation res{};
        res.displayText = rawDisplay;
        return res;
    }
    return InputIntentEvaluator::evaluate(
        runtime_, dualBufferView(), rawDisplay, charPos_, tempAsciiMode_, lastCommitWasAsciiSpace_);
}

InputIntent MokzSession::currentInputIntent() const {
    return evaluateCurrentIntent().intent;
}

std::string MokzSession::makeInputtingDisplayText() const {
    return evaluateCurrentIntent().displayText;
}

std::vector<ViterbiSegment> MokzSession::segmentCurrentPreedit() {
    if (currentPreedit_.empty()) return {};

    const DualBufferView dualView = dualBufferView();
    const hp_ime::LeftContextView leftCtx = leftContextView();
    auto segments = ViterbiEngine::convertToSegments(
        runtime_, workspace_, currentPreedit_, forcedBoundaries_, &dualView, &leftCtx);
    if (!segments.empty()) {
        return segments;
    }

    // 辞書未ロード（履歴専用・縮退モード）でも単一文節へフォールバックし変換状態へ移行可能にする
    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    if (totalChars <= 0) return {};

    std::string bestWord = currentPreedit_;
    const auto decayExact = runtime_.history().getDecayExact(currentPreedit_);
    if (!decayExact.empty()) {
        bestWord = decayExact.front();
    } else {
        const auto commitExact = runtime_.history().getCommitExact(currentPreedit_);
        if (!commitExact.empty()) {
            bestWord = commitExact.front();
        } else {
            std::string primaryNum = NumberConverter::primarySurfaceForSegment(currentPreedit_);
            if (!primaryNum.empty()) {
                bestWord = std::move(primaryNum);
            }
        }
    }

    segments.push_back(ViterbiSegment{
        0, totalChars, std::move(bestWord), currentPreedit_, currentPreedit_, ""
    });
    return segments;
}

void MokzSession::flushPending() {
    if (romajiConverter_.pending().empty()) return;

    if (currentMode_ == ImeMode::CONVERT_STAGE2) {
        charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        flushPendingAtCursor();
        cancelConversionToInputting();
        return;
    }

    flushPendingAtCursor();
    if (currentMode_ == ImeMode::INPUTTING && !tempAsciiMode_) {
        updateInputtingSuggestions();
    }
}

void MokzSession::restoreInputtingText(std::string preedit, int charPos) {
    resetInternal();
    leftContext_.clear();
    currentPreedit_ = std::move(preedit);
    dualBuffer_.assignPlainText(currentPreedit_);
    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    charPos_ = std::clamp(charPos, 0, totalChars);
    currentMode_ = ImeMode::INPUTTING;
    tempAsciiMode_ = false;
    showCandidatePopup_ = false;
}

void MokzSession::exitTempAsciiMode() {
    if (!tempAsciiMode_) return;
    tempAsciiMode_ = false;
    romajiConverter_.clear();
    if (currentMode_ == ImeMode::INPUTTING && hasComposition()) {
        updateInputtingSuggestions();
    }
}

void MokzSession::flushPendingAtCursor() {
    const auto units = romajiConverter_.flushWithUnits();
    if (!units.empty()) {
        insertUnitsAtCursor(units);
    }
}

void MokzSession::insertConfirmedAtCursor(std::string_view s) {
    if (s.empty()) return;
    currentPreedit_ = KanaUtils::insertAtUtf8Char(currentPreedit_, charPos_, s);
    charPos_ += static_cast<int>(KanaUtils::countUtf8Chars(s));
    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    charPos_ = std::clamp(charPos_, 0, totalChars);
}

void MokzSession::insertUnitsAtCursor(const std::vector<RomajiConverter::EmittedUnit>& units,
                                      uint8_t extraFlags) {
    if (units.empty()) return;
    std::string combinedKana;
    for (const auto& u : units) {
        combinedKana += u.kana;
    }
    if (combinedKana.empty()) return;
    dualBuffer_.insertUnitsAt(charPos_, units, extraFlags);
    insertConfirmedAtCursor(combinedKana);
}

void MokzSession::insertExplicitAsciiAtCursor(char c) {
    dualBuffer_.insertExplicitAsciiAt(charPos_, c);
    const char buf[2] = {c, '\0'};
    insertConfirmedAtCursor(std::string_view(buf, 1));
}

void MokzSession::reabsorbTrailingRomajiPrefix() {
    if (tempAsciiMode_ || !romajiConverter_.pending().empty() || charPos_ <= 0) {
        return;
    }

    const size_t cursorByte = KanaUtils::charIndexToByteOffset(currentPreedit_, charPos_);
    if (cursorByte == 0) return;

    size_t maxAscii = 0;
    while (maxAscii < 3 && maxAscii < cursorByte) {
        const char ch = currentPreedit_[cursorByte - 1 - maxAscii];
        if (ch >= 'a' && ch <= 'z') {
            ++maxAscii;
        } else {
            break;
        }
    }
    if (maxAscii == 0) return;

    // 英語単語（例: "GitHub"）の末尾小文字を誤吸収しないよう、
    // プレフィックス直前の文字が ASCII でない（先頭または日本語文字の直後）場合のみ復元する。
    for (size_t len = maxAscii; len >= 1; --len) {
        const size_t startByte = cursorByte - len;
        if (startByte > 0) {
            const unsigned char before = static_cast<unsigned char>(currentPreedit_[startByte - 1]);
            if ((before & 0x80u) == 0u) {
                continue;
            }
        }
        const std::string_view candidate(currentPreedit_.data() + startByte, len);
        if (romajiConverter_.isValidPendingPrefix(candidate)) {
            const int eraseStart = charPos_ - static_cast<int>(len);
            const std::string rawCand(
                dualBuffer_.rawSliceForKanaRange(static_cast<size_t>(eraseStart),
                                                 static_cast<size_t>(charPos_)));
            romajiConverter_.setPending(candidate, rawCand);
            dualBuffer_.eraseCharRange(eraseStart, charPos_);
            currentPreedit_.erase(startByte, len);
            charPos_ -= static_cast<int>(len);
            return;
        }
    }
}

std::string MokzSession::makeDisplayedTextForCommit() const {
    std::string display;
    const bool hasSelectedCandidate =
        !currentSegmentCandidates_.empty() && selectedIndex_ >= 0 &&
        selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size());
    std::string chosen =
        hasSelectedCandidate ? currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)] : std::string();
    if (chosen == CandidateBuilder::kSingleKanjiTriggerLabel) {
        chosen.clear();
    }

    if (currentMode_ == ImeMode::INPUTTING) {
        display = makeInputtingDisplayText();
    } else if (currentMode_ == ImeMode::CONVERT_STAGE1) {
        display = (hasSelectedCandidate && !chosen.empty())
                      ? chosen
                      : makeInputtingDisplayText();
    } else {
        if (!currentSegments_.empty()) {
            for (size_t i = 0; i < currentSegments_.size(); ++i) {
                const std::string& w =
                    (static_cast<int>(i) == focusedSegmentIndex_ && hasSelectedCandidate && !chosen.empty())
                        ? chosen
                        : currentSegments_[i].word;
                display += w;
            }
            const std::string trailing = romajiConverter_.previewFlush();
            if (!trailing.empty()) {
                display += trailing;
            }
        } else if (hasSelectedCandidate && !chosen.empty()) {
            display = chosen;
        } else {
            display = makeInputtingDisplayText();
        }
    }
    return display;
}

SessionOutput MokzSession::snapshot(bool consumed, std::string committedText) const {
    SessionOutput out;
    out.consumed       = consumed;
    out.mode           = currentMode_;
    out.hasComposition = hasComposition();
    out.committedText       = std::move(committedText);
    out.tempAsciiMode       = tempAsciiMode_;
    out.singleKanjiExpanded = singleKanjiExpanded_;

    const std::string& pending = romajiConverter_.pending();

    if (currentMode_ == ImeMode::INPUTTING) {
        const IntentEvaluation intentEval = evaluateCurrentIntent();
        const std::string& display = intentEval.displayText;
        if (intentEval.intent == InputIntent::LikelyEnglish ||
            intentEval.intent == InputIntent::MixedEnJaPreview) {
            out.charPos           = static_cast<int>(KanaUtils::countUtf8Chars(display));
            out.preeditCursorByte = static_cast<int>(display.size());
        } else {
            const size_t byteBefore = KanaUtils::charIndexToByteOffset(currentPreedit_, charPos_);
            out.charPos             = charPos_ + static_cast<int>(KanaUtils::countUtf8Chars(pending));
            out.preeditCursorByte   = static_cast<int>(byteBefore + pending.size());
        }
        if (!display.empty()) {
            out.preeditSegments.push_back({display, PreeditStyle::Underline});
        }
    } else if (currentMode_ == ImeMode::CONVERT_STAGE1) {
        if (!currentSegmentCandidates_.empty()) {
            const int idx = std::clamp(selectedIndex_, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
            const std::string& chosen = currentSegmentCandidates_[static_cast<size_t>(idx)];
            out.charPos           = static_cast<int>(KanaUtils::countUtf8Chars(chosen));
            out.preeditCursorByte = static_cast<int>(chosen.size());
            out.preeditSegments.push_back({chosen, PreeditStyle::Highlight});
        } else {
            const std::string display = makeInputtingDisplayText();
            out.charPos           = charPos_;
            out.preeditCursorByte = static_cast<int>(display.size());
            if (!display.empty()) {
                out.preeditSegments.push_back({display, PreeditStyle::Underline});
            }
        }
    } else {
        // CONVERT_STAGE2:
        // 入力キャレット（縦棒）は常にプリエディット末尾へ固定し、
        // アクティブ文節（focusedSegmentIndex_ / Highlight）とは完全に分離する。
        std::string chosen;
        if (!currentSegmentCandidates_.empty() &&
            selectedIndex_ >= 0 &&
            selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size())) {
            chosen = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
            if (chosen == CandidateBuilder::kSingleKanjiTriggerLabel) {
                chosen.clear();
            }
        }

        const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        out.charPos = totalChars + static_cast<int>(KanaUtils::countUtf8Chars(pending));
        out.activeSegmentIndex = currentSegments_.empty()
                                     ? 0
                                     : std::clamp(focusedSegmentIndex_, 0,
                                                  static_cast<int>(currentSegments_.size()) - 1);

        size_t runningBytes = 0;
        if (!currentSegments_.empty()) {
            for (size_t i = 0; i < currentSegments_.size(); ++i) {
                const auto& seg = currentSegments_[i];
                const bool isFocused = (static_cast<int>(i) == out.activeSegmentIndex);
                std::string w = (isFocused && !chosen.empty()) ? chosen : seg.word;

                runningBytes += w.size();
                out.preeditSegments.push_back({
                    std::move(w),
                    isFocused ? PreeditStyle::Highlight : PreeditStyle::Underline
                });
            }
        }
        if (!pending.empty()) {
            runningBytes += pending.size();
            out.preeditSegments.push_back({pending, PreeditStyle::Underline});
        }
        out.preeditCursorByte = static_cast<int>(runningBytes);
    }

    out.candidates.pageSize = CANDIDATE_PAGE_SIZE;
    if (showCandidatePopup_ && !currentSegmentCandidates_.empty()) {
        out.candidates.visible       = true;
        out.candidates.selectedIndex = std::clamp(
            selectedIndex_, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
        out.candidates.items         = currentSegmentCandidates_;
    } else {
        out.candidates.visible       = false;
        out.candidates.selectedIndex = 0;
    }

    return out;
}

void MokzSession::updateInputtingSuggestions() {
    const std::string display = makeInputtingDisplayText();
    if (display.empty()) {
        currentSegmentCandidates_.clear();
        currentCandidateIsWhole_.clear();
        showCandidatePopup_ = false;
        selectedIndex_      = 0;
        return;
    }

    const std::string& pending = romajiConverter_.pending();
    std::string evalYomi;
    std::vector<std::string> expandedPrefixes;
    if (pending.empty()) {
        evalYomi = currentPreedit_;
        expandedPrefixes.emplace_back("");
    } else {
        const size_t bytePos = KanaUtils::charIndexToByteOffset(currentPreedit_, charPos_);
        evalYomi = currentPreedit_.substr(0, bytePos);
        expandedPrefixes = romajiConverter_.expandPendingPrefixes();
        if (expandedPrefixes.empty()) {
            evalYomi += pending;
            expandedPrefixes.emplace_back("");
        }
    }

    const DualBufferView dualView = dualBufferView();
    const DualBufferView* dualPtr = pending.empty() ? &dualView : nullptr;
    const hp_ime::LeftContextView leftCtx = leftContextView();
    CandidateBuilder::buildInputtingSuggestions(
        runtime_, workspace_, evalYomi, expandedPrefixes, rawInput_, forcedBoundaries_,
        currentSegmentCandidates_, currentCandidateIsWhole_, dualPtr, &leftCtx);

    selectedIndex_      = 0;
    showCandidatePopup_ = !currentSegmentCandidates_.empty();
}

void MokzSession::syncForcedBoundaries() {
    forcedBoundaries_.clear();
    if (currentSegments_.empty()) return;

    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    if (totalChars <= 0) return;

    for (const auto& seg : currentSegments_) {
        const int start = std::clamp(seg.startChar, 0, totalChars);
        const int end   = std::clamp(seg.endChar, start, totalChars);
        if (start > 0 && start < totalChars) forcedBoundaries_.insert(start);
        if (end > 0 && end < totalChars) forcedBoundaries_.insert(end);
    }
}

void MokzSession::reconvertInStage2() {
    if (currentPreedit_.empty() && romajiConverter_.pending().empty()) {
        resetInternal();
        return;
    }

    forcedBoundaries_.clear();
    segmentEdited_ = false;
    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    charPos_ = totalChars;

    if (currentPreedit_.empty()) {
        currentSegments_.clear();
        currentSegmentCandidates_.clear();
        currentCandidateIsWhole_.clear();
        candidateCharLengths_.clear();
        focusedSegmentIndex_ = 0;
        currentMode_ = ImeMode::INPUTTING;
        updateInputtingSuggestions();
        return;
    }

    currentSegments_ = segmentCurrentPreedit();
    if (currentSegments_.empty()) {
        currentSegmentCandidates_.clear();
        currentCandidateIsWhole_.clear();
        candidateCharLengths_.clear();
        focusedSegmentIndex_ = 0;
        currentMode_ = ImeMode::INPUTTING;
        updateInputtingSuggestions();
        return;
    }

    // アクティブ文節は入力キャレット位置から完全分離し、有効範囲内へクランプして維持する
    for (auto& seg : currentSegments_) {
        seg.candidateIndex = 0;
    }
    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    selectedIndex_ = 0;
    buildSegmentCandidateList();
}

void MokzSession::resegmentFromFocused(int chosenCharLen, const std::string& chosenWord) {
    if (focusedSegmentIndex_ < 0 || focusedSegmentIndex_ >= static_cast<int>(currentSegments_.size())) return;

    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    if (totalChars <= 0) return;

    auto& activeSeg    = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
    const int segStart = std::clamp(activeSeg.startChar, 0, totalChars);
    if (segStart >= totalChars) {
        activeSeg.startChar = activeSeg.endChar = totalChars;
        if (static_cast<int>(currentSegments_.size()) > focusedSegmentIndex_ + 1) {
            currentSegments_.resize(static_cast<size_t>(focusedSegmentIndex_ + 1));
        }
        syncForcedBoundaries();
        return;
    }

    if (chosenCharLen <= 0) {
        activeSeg.startChar = segStart;
        activeSeg.endChar   = std::clamp(activeSeg.endChar, segStart, totalChars);
        syncForcedBoundaries();
        return;
    }

    const int maxLen  = totalChars - segStart;
    const int safeLen = std::min(chosenCharLen, maxLen);
    const int newEnd  = segStart + safeLen;

    // 同一文節長なら Viterbi 再分割をスキップし候補差し替えのみ行う（高速化）
    if (newEnd == activeSeg.endChar && segStart == activeSeg.startChar) {
        activeSeg.word = chosenWord;
        return;
    }

    activeSeg.startChar = segStart;
    activeSeg.endChar   = newEnd;
    activeSeg.word      = chosenWord;

    if (newEnd >= totalChars) {
        if (static_cast<int>(currentSegments_.size()) > focusedSegmentIndex_ + 1) {
            currentSegments_.resize(static_cast<size_t>(focusedSegmentIndex_ + 1));
        }
        syncForcedBoundaries();
        return;
    }

    std::set<int> boundaries;
    for (int i = 0; i <= focusedSegmentIndex_; ++i) {
        const int start = std::clamp(currentSegments_[static_cast<size_t>(i)].startChar, 0, totalChars);
        const int end   = std::clamp(currentSegments_[static_cast<size_t>(i)].endChar, start, totalChars);
        if (start > 0 && start < totalChars) boundaries.insert(start);
        if (i < focusedSegmentIndex_ && end > 0 && end < totalChars) boundaries.insert(end);
    }
    boundaries.insert(newEnd);

    const DualBufferView dualView = dualBufferView();
    const hp_ime::LeftContextView leftCtx = leftContextView();
    auto reseg = ViterbiEngine::convertToSegments(
        runtime_, workspace_, currentPreedit_, boundaries, &dualView, &leftCtx);

    std::vector<ViterbiSegment> updated;
    updated.reserve(currentSegments_.size());
    for (int i = 0; i <= focusedSegmentIndex_; ++i) {
        updated.push_back(currentSegments_[static_cast<size_t>(i)]);
    }
    for (const auto& seg : reseg) {
        if (seg.startChar >= newEnd) {
            updated.push_back(seg);
        }
    }
    currentSegments_ = std::move(updated);
    syncForcedBoundaries();
}

void MokzSession::buildSegmentCandidateList() {
    if (currentSegments_.empty()) return;
    const DualBufferView dualView = dualBufferView();
    const hp_ime::LeftContextView leftCtx = leftContextView();
    CandidateBuilder::buildConversionCandidatesDynamic(
        runtime_, workspace_, currentPreedit_, rawInput_, currentSegments_,
        focusedSegmentIndex_, segmentEdited_,
        currentSegmentCandidates_, candidateCharLengths_, currentCandidateIsWhole_, &dualView, &leftCtx);
    showCandidatePopup_ = !currentSegmentCandidates_.empty();
}

void MokzSession::cancelConversionToInputting() {
    currentSegments_.clear();
    currentSegmentCandidates_.clear();
    currentCandidateIsWhole_.clear();
    candidateCharLengths_.clear();
    forcedBoundaries_.clear();
    focusedSegmentIndex_ = 0;
    selectedIndex_       = 0;
    segmentEdited_       = false;
    stage1FromPending_   = false;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();
    currentMode_         = ImeMode::INPUTTING;
    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    charPos_             = std::clamp(charPos_, 0, totalChars);
    updateInputtingSuggestions();
}

void MokzSession::resetInternal() {
    currentPreedit_.clear();
    rawInput_.clear();
    romajiConverter_.clear();
    dualBuffer_.clear();
    currentSegments_.clear();
    currentSegmentCandidates_.clear();
    currentCandidateIsWhole_.clear();
    candidateCharLengths_.clear();
    forcedBoundaries_.clear();
    focusedSegmentIndex_ = 0;
    selectedIndex_       = 0;
    charPos_             = 0;
    segmentEdited_           = false;
    showCandidatePopup_      = false;
    tempAsciiMode_           = false;
    lastCommitWasAsciiSpace_ = false;
    stage1FromPending_       = false;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();
    currentMode_         = ImeMode::INPUTTING;
}

void MokzSession::enterTempAsciiWithUppercase(char c) {
    // Issue #8 (MS-IME 準拠):
    // Shift + 大文字入力時は直前の日本語文を確定せず未確定のまま保持し、
    // 確定・キャンセルされるまで一時英語入力モード（tempAsciiMode_ = true）へ完全に切り替える。
    if (currentMode_ == ImeMode::CONVERT_STAGE1 || currentMode_ == ImeMode::CONVERT_STAGE2) {
        std::string preserved = makeDisplayedTextForCommit();
        currentSegments_.clear();
        currentSegmentCandidates_.clear();
        candidateCharLengths_.clear();
        currentCandidateIsWhole_.clear();
        forcedBoundaries_.clear();
        focusedSegmentIndex_ = 0;
        selectedIndex_       = 0;
        segmentEdited_       = false;
        stage1FromPending_   = false;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        showCandidatePopup_  = false;
        romajiConverter_.clear();

        currentMode_    = ImeMode::INPUTTING;
        currentPreedit_ = std::move(preserved);
        dualBuffer_.assignPlainText(currentPreedit_);
        charPos_        = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    } else {
        flushPendingAtCursor();
        currentSegmentCandidates_.clear();
        currentCandidateIsWhole_.clear();
        showCandidatePopup_ = false;
        selectedIndex_      = 0;
    }

    insertExplicitAsciiAtCursor(c);
    rawInput_ += c;
    tempAsciiMode_ = true;
}

void MokzSession::startViterbiConversion() {
    tempAsciiMode_ = false;
    flushPendingAtCursor();
    forcedBoundaries_.clear();
    currentSegments_.clear();
    currentSegmentCandidates_.clear();
    candidateCharLengths_.clear();
    currentCandidateIsWhole_.clear();
    focusedSegmentIndex_ = 0;
    selectedIndex_       = 0;
    segmentEdited_       = false;
    stage1FromPending_   = false;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();

    currentSegments_ = segmentCurrentPreedit();
    if (!currentSegments_.empty()) {
        // 全セグメントの候補選択インデックスを必ず 0（1番目の最良候補）へ初期化する
        for (auto& seg : currentSegments_) {
            seg.candidateIndex = 0;
        }
        // 縦棒キャレットはプリエディット末尾へ固定し、文節選択のみ左端（0番目）から開始する
        charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        focusedSegmentIndex_ = 0;
        selectedIndex_       = 0;
        segmentEdited_       = false;
        stage1FromPending_   = false;
        currentMode_         = ImeMode::CONVERT_STAGE2;
        buildSegmentCandidateList();
        selectedIndex_ = 0;
        if (!currentSegmentCandidates_.empty()) {
            currentSegments_[0].word           = currentSegmentCandidates_[0];
            currentSegments_[0].candidateIndex = 0;
        }
    }
}

std::string MokzSession::commitStage1Selection() {
    const bool wasPending = stage1FromPending_ || !romajiConverter_.pending().empty();
    flushPendingAtCursor();
    std::string yomi = currentPreedit_;
    std::string chosen = (!currentSegmentCandidates_.empty() && selectedIndex_ >= 0 &&
                          selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size()))
                             ? currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)]
                             : yomi;
    if (!wasPending) {
        runtime_.history().recordCommit(yomi, chosen);
    }
    leftContext_.appendCommitted(chosen, &runtime_.stage1());
    resetInternal();
    return chosen;
}

std::string MokzSession::commitCurrentSelection() {
    if (currentMode_ == ImeMode::CONVERT_STAGE1) {
        return commitStage1Selection();
    }
    if (currentSegments_.empty()) return {};

    std::string trailingFlushed;
    if (!romajiConverter_.pending().empty()) {
        const auto flushedUnits = romajiConverter_.flushWithUnits();
        for (const auto& u : flushedUnits) {
            trailingFlushed += u.kana;
        }
        if (!flushedUnits.empty()) {
            charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
            insertUnitsAtCursor(flushedUnits);
        }
    }
    const std::string chosen = (!currentSegmentCandidates_.empty() && selectedIndex_ >= 0 &&
                                selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size()) &&
                                currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)] !=
                                    CandidateBuilder::kSingleKanjiTriggerLabel)
                                   ? currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)]
                                   : currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word;

    auto learnSegment = [&](const ViterbiSegment& seg) {
        if (!seg.stemYomi.empty() && !seg.suffixWord.empty() && seg.word.size() > seg.suffixWord.size()) {
            const std::string stemWord = seg.word.substr(0, seg.word.size() - seg.suffixWord.size());
            runtime_.history().recordCommit(seg.stemYomi, stemWord);
        } else {
            runtime_.history().recordCommit(seg.yomi, seg.word);
        }
    };

    if (isCurrentSelectionWhole() && currentSegments_.size() == 1) {
        if (trailingFlushed.empty()) {
            runtime_.history().recordCommit(currentPreedit_, chosen);
            leftContext_.appendCommitted(chosen, &runtime_.stage1());
            resetInternal();
            return chosen;
        }
        std::string commitStr = chosen + trailingFlushed;
        leftContext_.appendCommitted(commitStr, &runtime_.stage1());
        resetInternal();
        return commitStr;
    }

    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = chosen;
    std::string commitStr;
    for (const auto& seg : currentSegments_) {
        commitStr += seg.word;
        learnSegment(seg);
    }
    commitStr += trailingFlushed;
    leftContext_.appendCommitted(commitStr, &runtime_.stage1());
    resetInternal();
    return commitStr;
}

SessionOutput MokzSession::selectCandidate(int index) {
    if (index < 0 || index >= static_cast<int>(currentSegmentCandidates_.size())) {
        return snapshot(false);
    }
    if (currentMode_ == ImeMode::CONVERT_STAGE2 && isSingleKanjiTriggerIndex(index)) {
        (void)expandSingleKanjiCandidates();
        return snapshot(true);
    }
    selectedIndex_ = index;
    std::string committed;
    if (currentMode_ == ImeMode::INPUTTING || currentMode_ == ImeMode::CONVERT_STAGE1) {
        committed = commitStage1Selection();
    } else {
        committed = commitCurrentSelection();
    }
    return snapshot(true, std::move(committed));
}

SessionOutput MokzSession::commitOnDeactivate() {
    std::string committed = makeDisplayedTextForCommit();
    resetInternal();
    leftContext_.clear();
    return snapshot(!committed.empty(), std::move(committed));
}

SessionOutput MokzSession::reset() {
    resetInternal();
    leftContext_.clear();
    return snapshot(false);
}

SessionOutput MokzSession::handleKeyEvent(const KeyEvent& ev) {
    const bool hasShift = ev.hasShift();
    const bool hasCtrl  = ev.hasCtrl();
    const bool hasAlt   = ev.hasAlt();
    const bool hasTab   = ev.hasTab();

    const bool isSpace     = (ev.code == KeyCode::Space);
    const bool isEnter     = (ev.code == KeyCode::Enter);
    const bool isTab       = (ev.code == KeyCode::Tab);
    const bool isEscape    = (ev.code == KeyCode::Escape);
    const bool isBackSpace = (ev.code == KeyCode::BackSpace);
    const bool isDelete    = (ev.code == KeyCode::Delete && !hasShift && !hasCtrl && !hasAlt);
    const bool isLeft      = (ev.code == KeyCode::Left);
    const bool isRight     = (ev.code == KeyCode::Right);
    const bool isUp        = (ev.code == KeyCode::Up);
    const bool isDown      = (ev.code == KeyCode::Down);
    const bool isPageUp    = (ev.code == KeyCode::PageUp);
    const bool isPageDown  = (ev.code == KeyCode::PageDown);
    const FnKey fnKey      = ev.toFnKey();
    const bool isFnKey     = (fnKey != FnKey::None);
    const bool isPrintable = (ev.code == KeyCode::PrintableAscii &&
                              ev.ascii >= 0x20 && ev.ascii <= 0x7E);

    const bool isShiftUppercaseLetter =
        !hasCtrl && !hasAlt && isPrintable &&
        ((ev.ascii >= 'A' && ev.ascii <= 'Z') ||
         (hasShift && ev.ascii >= 'a' && ev.ascii <= 'z'));
    char shiftUppercaseChar = 0;
    if (isShiftUppercaseLetter) {
        shiftUppercaseChar = static_cast<char>(
            (ev.ascii >= 'a' && ev.ascii <= 'z') ? (ev.ascii - 'a' + 'A') : ev.ascii);
    }

    // Issue #14: 単体数字キーでの候補番号選択を廃止し、Tab+1..9 同時押し限定とする
    int digitSelectIndex = -1;
    if (hasTab && !hasCtrl && !hasAlt && !hasShift && isPrintable &&
        ev.ascii >= '1' && ev.ascii <= '9') {
        digitSelectIndex = static_cast<int>(ev.ascii - '1');
    }

    const bool isPurgeKey =
        (hasShift && ev.code == KeyCode::Delete) ||
        (hasShift && isBackSpace) ||
        (hasCtrl && isPrintable && (ev.ascii == 'd' || ev.ascii == 'D'));

    // --- F6 / F7 / F8 / F9 / F10 ---
    if (isFnKey && (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
        tempAsciiMode_ = false;
        flushPendingAtCursor();

        if (currentMode_ == ImeMode::INPUTTING || currentSegments_.empty()) {
            const std::string converted = KanaUtils::applyFnConversion(currentPreedit_, rawInput_, fnKey);
            const int totalChars        = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));

            currentSegments_.clear();
            currentSegments_.push_back({0, totalChars, converted, currentPreedit_, currentPreedit_, "", 0});
            focusedSegmentIndex_ = 0;
            charPos_             = totalChars;

            currentSegmentCandidates_.clear();
            currentSegmentCandidates_.push_back(converted);
            candidateCharLengths_.clear();
            candidateCharLengths_.push_back(totalChars);
            currentCandidateIsWhole_.clear();
            currentCandidateIsWhole_.push_back(true);
            selectedIndex_      = 0;
            segmentEdited_      = true;
            stage1FromPending_  = false;
            showCandidatePopup_ = false;
            currentMode_        = ImeMode::CONVERT_STAGE2;
        } else if (!currentSegments_.empty()) {
            focusedSegmentIndex_ = std::clamp(
                focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
            auto& seg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
            const std::string rawForSeg = (currentSegments_.size() == 1 && !rawInput_.empty())
                                              ? rawInput_
                                              : KanaUtils::kanaToRomaji(seg.yomi);
            const std::string converted = KanaUtils::applyFnConversion(seg.yomi, rawForSeg, fnKey);
            seg.word       = converted;
            segmentEdited_ = true;

            auto it = std::find(currentSegmentCandidates_.begin(), currentSegmentCandidates_.end(), converted);
            if (it != currentSegmentCandidates_.end()) {
                currentSegmentCandidates_.erase(it);
            }
            currentSegmentCandidates_.insert(currentSegmentCandidates_.begin(), converted);
            candidateCharLengths_.clear();
            currentCandidateIsWhole_.clear();
            const int segLen = std::max(1, seg.endChar - seg.startChar);
            const bool isWhole = (currentSegments_.size() <= 1);
            for (size_t k = 0; k < currentSegmentCandidates_.size(); ++k) {
                candidateCharLengths_.push_back(segLen);
                currentCandidateIsWhole_.push_back(isWhole);
            }
            selectedIndex_      = 0;
            showCandidatePopup_ = !currentSegmentCandidates_.empty();
        }
        return snapshot(true);
    }

    // --- 状態 1: INPUTTING ---
    if (currentMode_ == ImeMode::INPUTTING) {
        if (isPurgeKey && !currentSegmentCandidates_.empty()) {
            runtime_.history().purgeWord(currentSegmentCandidates_[0]);
            updateInputtingSuggestions();
            return snapshot(true);
        }

        if (isBackSpace && !hasCtrl && !hasAlt) {
            if (!romajiConverter_.pending().empty()) {
                if (!rawInput_.empty()) rawInput_.pop_back();
                romajiConverter_.backspace();
                if (currentPreedit_.empty() && romajiConverter_.pending().empty()) {
                    resetInternal();
                } else if (!tempAsciiMode_) {
                    updateInputtingSuggestions();
                }
                return snapshot(true);
            }
            if (!currentPreedit_.empty()) {
                if (!rawInput_.empty()) rawInput_.pop_back();
                if (charPos_ > 0) {
                    KanaUtils::eraseUtf8CharAt(currentPreedit_, charPos_ - 1);
                    dualBuffer_.eraseCharAt(charPos_ - 1);
                    --charPos_;
                    if (!tempAsciiMode_) {
                        reabsorbTrailingRomajiPrefix();
                    }
                }
                if (currentPreedit_.empty() && romajiConverter_.pending().empty()) {
                    resetInternal();
                } else if (!tempAsciiMode_) {
                    updateInputtingSuggestions();
                }
                return snapshot(true);
            }
            return snapshot(false);
        }

        if (isDelete) {
            if (!romajiConverter_.pending().empty() || !currentPreedit_.empty()) {
                const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                if (!romajiConverter_.pending().empty()) {
                    romajiConverter_.clear();
                } else if (charPos_ < totalChars) {
                    KanaUtils::eraseUtf8CharAt(currentPreedit_, charPos_);
                    dualBuffer_.eraseCharAt(charPos_);
                    if (!tempAsciiMode_) {
                        reabsorbTrailingRomajiPrefix();
                    }
                }
                if (currentPreedit_.empty() && romajiConverter_.pending().empty()) {
                    resetInternal();
                } else if (!tempAsciiMode_) {
                    updateInputtingSuggestions();
                }
                return snapshot(true);
            }
            return snapshot(false);
        }

        if ((isLeft || isRight) && !hasCtrl && !hasAlt) {
            if (hasComposition()) {
                lastCommitWasAsciiSpace_ = false;
                flushPendingAtCursor();
                const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                charPos_ = std::clamp(charPos_ + (isRight ? 1 : -1), 0, totalChars);
                if (!tempAsciiMode_) {
                    updateInputtingSuggestions();
                }
                return snapshot(true);
            }
            lastCommitWasAsciiSpace_ = false;
            return snapshot(false);
        }

        // 一時英語入力モード（Issue #8 / #9: MS-IME 準拠）:
        // Shift+大文字押下中の一時英数モードでは未確定文字列として英数字・記号を保持し、
        // Enter 確定・Space 確定・Esc キャンセル・日英境界検出（UIwo -> UIを 等）で
        // 即座に tempAsciiMode_ を解除して日本語入力（「あ」）へ自動復帰する。
        if (tempAsciiMode_ && currentPreedit_.empty() && romajiConverter_.pending().empty()) {
            tempAsciiMode_ = false;
        }
        if (tempAsciiMode_) {
            if (isSpace && !hasCtrl && !hasAlt &&
                (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
                flushPendingAtCursor();
                std::string commitStr = currentPreedit_;
                const bool pureAsciiCommit = InputIntentEvaluator::isPureAsciiPrintable(commitStr);
                commitStr.push_back(' ');
                leftContext_.appendCommitted(commitStr, &runtime_.stage1());
                resetInternal(); // 確定＋スペース出力と同時に tempAsciiMode_ = false で日本語へ自動復帰
                // 直前確定が純半角英字＋スペースなら英文連続入力（例: "I use mokz "）を可能にする
                lastCommitWasAsciiSpace_ = pureAsciiCommit;
                return snapshot(true, std::move(commitStr));
            }

            if (isEnter && (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
                flushPendingAtCursor();
                std::string commitStr = currentPreedit_;
                leftContext_.appendCommitted(commitStr, &runtime_.stage1());
                resetInternal(); // 確定と同時に tempAsciiMode_ = false で日本語へ自動復帰
                return snapshot(true, std::move(commitStr));
            }

            if (isEscape) {
                if (!currentPreedit_.empty() || !romajiConverter_.pending().empty()) {
                    resetInternal();
                    return snapshot(true);
                }
                return snapshot(false);
            }

            if (isShiftUppercaseLetter) {
                insertExplicitAsciiAtCursor(shiftUppercaseChar);
                rawInput_ += shiftUppercaseChar;
                return snapshot(true);
            }

            if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
                insertExplicitAsciiAtCursor(ev.ascii);
                rawInput_ += ev.ascii;
                if (ev.ascii >= 'a' && ev.ascii <= 'z') {
                    // Issue #9: Shift+大文字起点の英語部分＋後続日本語ローマ字の境界を自動判別
                    (void)tryAutoSplitTempAsciiToJapanese();
                }
                return snapshot(true);
            }

            return snapshot(false);
        }

        // Issue #14: INPUTTING 予測候補表示中の Tab+1..9 同時押しで直接選択確定
        if (digitSelectIndex >= 0 && showCandidatePopup_ && !currentSegmentCandidates_.empty()) {
            const int pageOffset = (selectedIndex_ / CANDIDATE_PAGE_SIZE) * CANDIDATE_PAGE_SIZE;
            const int targetIdx  = pageOffset + digitSelectIndex;
            if (targetIdx < static_cast<int>(currentSegmentCandidates_.size())) {
                selectedIndex_ = targetIdx;
                return snapshot(true, commitStage1Selection());
            }
            return snapshot(true);
        }

        // Tab は予測候補リストの選択移動（CONVERT_STAGE1）のみ行い、自動文節変換には移行しない
        if (isTab && (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
            tempAsciiMode_     = false;
            stage1FromPending_ = !romajiConverter_.pending().empty() && romajiConverter_.pending() != "n";
            if (currentSegmentCandidates_.empty()) {
                flushPendingAtCursor();
                updateInputtingSuggestions();
            } else if (!romajiConverter_.pending().empty() && !stage1FromPending_) {
                flushPendingAtCursor();
            }
            if (!currentSegmentCandidates_.empty()) {
                currentMode_        = ImeMode::CONVERT_STAGE1;
                const int n         = static_cast<int>(currentSegmentCandidates_.size());
                selectedIndex_      = hasShift ? (n - 1) : 0;
                showCandidatePopup_ = true;
            }
            return snapshot(true);
        }

        if ((isDown || isPageDown) && !currentSegmentCandidates_.empty()) {
            tempAsciiMode_     = false;
            stage1FromPending_ = !romajiConverter_.pending().empty() && romajiConverter_.pending() != "n";
            if (!romajiConverter_.pending().empty() && !stage1FromPending_) {
                flushPendingAtCursor();
            }
            currentMode_        = ImeMode::CONVERT_STAGE1;
            showCandidatePopup_ = true;
            const int n = static_cast<int>(currentSegmentCandidates_.size());
            if (isDown) {
                selectedIndex_ = (n > 1) ? 1 : 0;
            } else {
                selectedIndex_ = std::min(CANDIDATE_PAGE_SIZE, n - 1);
            }
            return snapshot(true);
        }

        // Space キー押下時の 3 分岐:
        //   1. LikelyEnglish かつ即確定条件全適合 (en_dict Tier1 完全一致 / 連続英文 / 助詞余地なし識別子):
        //      変換窓を出さず surface + " " を即確定し lastCommitWasAsciiSpace_ = true
        //   2. Ambiguous / MixedEnJaPreview / 未知語・タイポ: Stage 1 ラティス競合変換 (CONVERT_STAGE2)
        //   3. LikelyJapanese: 従来通りの日本語連文節変換 (CONVERT_STAGE2)
        if (isSpace && (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
            const IntentEvaluation intentEval = evaluateCurrentIntent();
            if (intentEval.intent == InputIntent::LikelyEnglish && intentEval.canImmediateCommit &&
                !intentEval.commitSurface.empty()) {
                std::string commitStr = intentEval.commitSurface;
                commitStr.push_back(' ');
                leftContext_.appendCommitted(commitStr, &runtime_.stage1());
                resetInternal();
                lastCommitWasAsciiSpace_ = true;
                return snapshot(true, std::move(commitStr));
            }
            lastCommitWasAsciiSpace_ = false;
            startViterbiConversion();
            return snapshot(true);
        }

        if (isEnter) {
            if (!currentPreedit_.empty() || !romajiConverter_.pending().empty()) {
                const IntentEvaluation intentEval = evaluateCurrentIntent();
                tempAsciiMode_ = false;
                if (intentEval.intent == InputIntent::LikelyEnglish && !intentEval.displayText.empty()) {
                    std::string commitStr = intentEval.displayText;
                    leftContext_.appendCommitted(commitStr, &runtime_.stage1());
                    resetInternal();
                    return snapshot(true, std::move(commitStr));
                }
                flushPendingAtCursor();
                std::string commitStr = currentPreedit_;
                runtime_.history().recordCommit(commitStr, commitStr);
                leftContext_.appendCommitted(commitStr, &runtime_.stage1());
                resetInternal();
                return snapshot(true, std::move(commitStr));
            }
            // 未確定文字なしでの Enter（アプリ側改行）時は左文脈をクリア
            leftContext_.clear();
            return snapshot(false);
        }

        if (isEscape) {
            lastCommitWasAsciiSpace_ = false;
            if (!currentPreedit_.empty() || !romajiConverter_.pending().empty()) {
                resetInternal();
                return snapshot(true);
            }
            return snapshot(false);
        }

        if (isShiftUppercaseLetter) {
            enterTempAsciiWithUppercase(shiftUppercaseChar);
            return snapshot(true);
        }

        if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
            // 記号保護ルール:
            // LikelyEnglish 状態での記号 (. / _ - ( ) :) は日本語記号へ変換せず半角 ASCII のまま連結する。
            // LikelyJapanese / Ambiguous 状態での , . / - 等は 1 ビットも変えず RomajiConverter へ通す。
            const bool isCodeSymbol =
                (ev.ascii == '.' || ev.ascii == '/' || ev.ascii == '_' || ev.ascii == '-' ||
                 ev.ascii == '(' || ev.ascii == ')' || ev.ascii == ':');
            if (isCodeSymbol && (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
                const IntentEvaluation curIntent = evaluateCurrentIntent();
                if (curIntent.intent == InputIntent::LikelyEnglish) {
                    flushPendingAtCursor();
                    rawInput_ += ev.ascii;
                    const std::string sym(1, ev.ascii);
                    insertUnitsAtCursor({{sym, sym, false}}, FLAG_NONE);
                    updateInputtingSuggestions();
                    return snapshot(true);
                }
            }
            rawInput_ += ev.ascii;
            auto res = romajiConverter_.feedWithUnits(ev.ascii);
            if (!res.units.empty()) {
                insertUnitsAtCursor(res.units);
            }
            updateInputtingSuggestions();
            return snapshot(true);
        }
        return snapshot(false);
    }

    // --- 状態 2: CONVERT_STAGE1 (Tab サジェスト選択) ---
    if (currentMode_ == ImeMode::CONVERT_STAGE1) {
        if (isPurgeKey && !currentSegmentCandidates_.empty()) {
            const int delIdx = std::clamp(selectedIndex_, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
            runtime_.history().purgeWord(currentSegmentCandidates_[static_cast<size_t>(delIdx)]);
            currentSegmentCandidates_.erase(currentSegmentCandidates_.begin() + delIdx);
            if (delIdx < static_cast<int>(currentCandidateIsWhole_.size())) {
                currentCandidateIsWhole_.erase(currentCandidateIsWhole_.begin() + delIdx);
            }
            if (currentSegmentCandidates_.empty()) {
                currentMode_       = ImeMode::INPUTTING;
                stage1FromPending_ = false;
                updateInputtingSuggestions();
            } else {
                selectedIndex_ = std::clamp(delIdx, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
            }
            return snapshot(true);
        }

        if (digitSelectIndex >= 0 && !currentSegmentCandidates_.empty()) {
            const int pageOffset = (selectedIndex_ / CANDIDATE_PAGE_SIZE) * CANDIDATE_PAGE_SIZE;
            const int targetIdx  = pageOffset + digitSelectIndex;
            if (targetIdx < static_cast<int>(currentSegmentCandidates_.size())) {
                selectedIndex_ = targetIdx;
                return snapshot(true, commitStage1Selection());
            }
            return snapshot(true);
        }

        if ((isPageDown || isPageUp) && !currentSegmentCandidates_.empty()) {
            const int delta = isPageDown ? CANDIDATE_PAGE_SIZE : -CANDIDATE_PAGE_SIZE;
            selectedIndex_  = std::clamp(
                selectedIndex_ + delta, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
            return snapshot(true);
        }

        if (isBackSpace && !hasShift && !hasCtrl && !hasAlt) {
            // 予測候補選択中の確定前 BackSpace: 表示中の選択文字列の末尾 1 文字を削除してその場で確定する
            // （元の文字列が 1 文字のみだった場合は空文字列として確定しコンポジション終了）
            std::string committed = makeDisplayedTextForCommit();
            KanaUtils::popBackUtf8(committed);
            leftContext_.appendCommitted(committed, &runtime_.stage1());
            resetInternal();
            return snapshot(true, std::move(committed));
        }

        if (isSpace) {
            startViterbiConversion();
            return snapshot(true);
        }

        if ((isTab && !hasShift) || isDown) {
            if (!currentSegmentCandidates_.empty()) {
                selectedIndex_ = (selectedIndex_ + 1) % static_cast<int>(currentSegmentCandidates_.size());
            }
            return snapshot(true);
        }

        if ((isTab && hasShift) || isUp) {
            if (!currentSegmentCandidates_.empty()) {
                const int n    = static_cast<int>(currentSegmentCandidates_.size());
                selectedIndex_ = (selectedIndex_ - 1 + n) % n;
            }
            return snapshot(true);
        }

        if ((isLeft || isRight) && !hasShift && !hasCtrl && !hasAlt && isGridColumnNavigationActive()) {
            const int count = static_cast<int>(currentSegmentCandidates_.size());
            const int delta = isRight ? CANDIDATE_PAGE_SIZE : -CANDIDATE_PAGE_SIZE;
            selectedIndex_  = std::clamp(selectedIndex_ + delta, 0, count - 1);
            return snapshot(true);
        }

        if (isEnter || isRight) {
            return snapshot(true, commitStage1Selection());
        }

        if (isEscape) {
            cancelConversionToInputting();
            return snapshot(true);
        }

        if (isShiftUppercaseLetter) {
            // Issue #8: Shift + 大文字入力時は直前の選択文字列を確定せず未確定のまま保持し、
            // 一時英語入力モードへ切り替える。
            enterTempAsciiWithUppercase(shiftUppercaseChar);
            return snapshot(true);
        }

        if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
            // 確定前の次文字入力時は選択中候補をその場で強制確定し、新しい文字から新規 INPUTTING を開始する
            std::string committed = commitStage1Selection();
            rawInput_ += ev.ascii;
            auto res = romajiConverter_.feedWithUnits(ev.ascii);
            if (!res.units.empty()) {
                insertUnitsAtCursor(res.units);
            }
            updateInputtingSuggestions();
            return snapshot(true, std::move(committed));
        }
        return snapshot(false);
    }

    // --- 状態 3: CONVERT_STAGE2 (Viterbi 連文節変換) ---
    if (currentMode_ == ImeMode::CONVERT_STAGE2) {
        if (isPurgeKey && !currentSegmentCandidates_.empty()) {
            const int delIdx = std::clamp(selectedIndex_, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
            runtime_.history().purgeWord(currentSegmentCandidates_[static_cast<size_t>(delIdx)]);

            currentSegmentCandidates_.erase(currentSegmentCandidates_.begin() + delIdx);
            if (delIdx < static_cast<int>(currentCandidateIsWhole_.size())) {
                currentCandidateIsWhole_.erase(currentCandidateIsWhole_.begin() + delIdx);
            }
            if (delIdx < static_cast<int>(candidateCharLengths_.size())) {
                candidateCharLengths_.erase(candidateCharLengths_.begin() + delIdx);
            }

            if (currentSegmentCandidates_.empty()) {
                selectedIndex_      = 0;
                showCandidatePopup_ = false;
            } else {
                selectedIndex_ = std::clamp(delIdx, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
                if (selectedIndex_ < static_cast<int>(candidateCharLengths_.size())) {
                    segmentEdited_ = true;
                    resegmentFromFocused(
                        candidateCharLengths_[static_cast<size_t>(selectedIndex_)],
                        currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)]);
                }
            }
            return snapshot(true);
        }

        if (!tempAsciiMode_ && romajiConverter_.pending().empty() &&
            showCandidatePopup_ && digitSelectIndex >= 0 && !currentSegmentCandidates_.empty()) {
            const int pageOffset = (selectedIndex_ / CANDIDATE_PAGE_SIZE) * CANDIDATE_PAGE_SIZE;
            const int targetIdx  = pageOffset + digitSelectIndex;
            if (targetIdx < static_cast<int>(currentSegmentCandidates_.size())) {
                if (isSingleKanjiTriggerIndex(targetIdx)) {
                    (void)expandSingleKanjiCandidates();
                    return snapshot(true);
                }
                selectedIndex_ = targetIdx;
                return snapshot(true, commitCurrentSelection());
            }
            return snapshot(true);
        }

        if ((isPageDown || isPageUp) && !currentSegmentCandidates_.empty()) {
            tempAsciiMode_ = false;
            const int delta = isPageDown ? CANDIDATE_PAGE_SIZE : -CANDIDATE_PAGE_SIZE;
            selectedIndex_  = std::clamp(
                selectedIndex_ + delta, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
            if (!currentSegments_.empty() && !isSingleKanjiTriggerIndex(selectedIndex_)) {
                segmentEdited_ = true;
                auto& seg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                seg.word           = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
                seg.candidateIndex = selectedIndex_;
            }
            return snapshot(true);
        }

        if (isBackSpace && !hasShift && !hasCtrl && !hasAlt) {
            // 文節変換中の確定前 BackSpace: 表示中の変換文字列の末尾 1 文字を削除してその場で確定する
            // （元の文字列が 1 文字のみだった場合は空文字列として確定しコンポジション終了）
            std::string committed = makeDisplayedTextForCommit();
            KanaUtils::popBackUtf8(committed);
            leftContext_.appendCommitted(committed, &runtime_.stage1());
            resetInternal();
            return snapshot(true, std::move(committed));
        }

        if (isDelete) {
            if (!romajiConverter_.pending().empty()) {
                romajiConverter_.clear();
            } else {
                const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                charPos_ = totalChars;
            }
            return snapshot(true);
        }

        // Shift + 左右: フォーカス文節境界の手動伸縮し、後続のみ局所再構築（縦棒キャレットは末尾固定）
        if ((isLeft || isRight) && hasShift && !hasCtrl && !hasAlt && !currentSegments_.empty()) {
            tempAsciiMode_ = false;
            if (!romajiConverter_.pending().empty()) {
                charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                flushPendingAtCursor();
                reconvertInStage2();
                return snapshot(true);
            }
            segmentEdited_       = true;
            singleKanjiExpanded_ = false;
            preSingleKanjiWord_.clear();
            focusedSegmentIndex_ = std::clamp(
                focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
            auto& seg            = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
            const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
            const int newEnd     = seg.endChar + (isRight ? 1 : -1);

            if (newEnd > seg.startChar && newEnd <= totalChars) {
                seg.endChar    = newEnd;
                seg.yomi       = KanaUtils::substrByUtf8Char(currentPreedit_, seg.startChar, newEnd - seg.startChar);
                seg.stemYomi   = seg.yomi;
                seg.suffixWord.clear();
                seg.word.clear();

                currentSegments_.resize(static_cast<size_t>(focusedSegmentIndex_ + 1));
                if (newEnd < totalChars) {
                    const std::string restYomi =
                        KanaUtils::substrByUtf8Char(currentPreedit_, newEnd, totalChars - newEnd);
                    auto restSegments = ViterbiEngine::convertToSegments(
                        runtime_, workspace_, restYomi, emptyIntSet());

                    if (restSegments.empty()) {
                        currentSegments_.push_back({newEnd, totalChars, restYomi, restYomi, restYomi, ""});
                    } else {
                        for (auto& rseg : restSegments) {
                            rseg.startChar += newEnd;
                            rseg.endChar   += newEnd;
                            currentSegments_.push_back(std::move(rseg));
                        }
                    }
                }

                syncForcedBoundaries();
                selectedIndex_ = 0;
                buildSegmentCandidateList();

                if (!currentSegmentCandidates_.empty()) {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word           = currentSegmentCandidates_[0];
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
                } else {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word =
                        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].yomi;
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
                }
                charPos_ = totalChars;
            }
            return snapshot(true);
        }

        // 左右:
        // - 複数列グリッド表示中（総候補数 > 9 で 2 列目以降、または「単漢字...」展開中）は
        //   次の列 / 前の列の同じ行 (selectedIndex ± 9、先頭/末尾クランプ) へ移動する。
        // - 1 列表示時は従来通りアクティブ文節を文節単位で選択移動する。
        if ((isLeft || isRight) && !hasShift && !hasCtrl && !hasAlt && !currentSegments_.empty()) {
            tempAsciiMode_ = false;
            if (!romajiConverter_.pending().empty()) {
                charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                flushPendingAtCursor();
                reconvertInStage2();
                return snapshot(true);
            }

            if (isGridColumnNavigationActive()) {
                const int count = static_cast<int>(currentSegmentCandidates_.size());
                const int delta = isRight ? CANDIDATE_PAGE_SIZE : -CANDIDATE_PAGE_SIZE;
                selectedIndex_  = std::clamp(selectedIndex_ + delta, 0, count - 1);
                if (!isSingleKanjiTriggerIndex(selectedIndex_)) {
                    segmentEdited_     = true;
                    auto& seg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                    seg.word           = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
                    seg.candidateIndex = selectedIndex_;
                }
                return snapshot(true);
            }

            if (selectedIndex_ >= 0 && selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size()) &&
                !isSingleKanjiTriggerIndex(selectedIndex_)) {
                auto& curSeg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                curSeg.word           = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
                curSeg.candidateIndex = selectedIndex_;
            }

            const int segCount   = static_cast<int>(currentSegments_.size());
            const int newFocused = std::clamp(focusedSegmentIndex_ + (isRight ? 1 : -1), 0, segCount - 1);
            charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));

            if (newFocused != focusedSegmentIndex_) {
                focusedSegmentIndex_ = newFocused;
                singleKanjiExpanded_ = false;
                preSingleKanjiWord_.clear();
                auto& targetSeg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                const std::string savedWord = targetSeg.word;
                selectedIndex_ = 0;
                buildSegmentCandidateList();
                auto it = std::find(currentSegmentCandidates_.begin(), currentSegmentCandidates_.end(), savedWord);
                if (it != currentSegmentCandidates_.end()) {
                    selectedIndex_ = static_cast<int>(it - currentSegmentCandidates_.begin());
                } else if (!currentSegmentCandidates_.empty()) {
                    selectedIndex_ = std::clamp(
                        targetSeg.candidateIndex, 0,
                        static_cast<int>(currentSegmentCandidates_.size()) - 1);
                }
                targetSeg.candidateIndex = selectedIndex_;
            }
            return snapshot(true);
        }

        if ((isTab && !hasShift) || isSpace || isDown) {
            tempAsciiMode_ = false;
            if (!romajiConverter_.pending().empty()) {
                charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                flushPendingAtCursor();
                reconvertInStage2();
                return snapshot(true);
            }
            if (!currentSegmentCandidates_.empty()) {
                selectedIndex_ = (selectedIndex_ + 1) % static_cast<int>(currentSegmentCandidates_.size());
                if (!isSingleKanjiTriggerIndex(selectedIndex_)) {
                    if (selectedIndex_ < static_cast<int>(candidateCharLengths_.size())) {
                        segmentEdited_ = true;
                        resegmentFromFocused(
                            candidateCharLengths_[static_cast<size_t>(selectedIndex_)],
                            currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)]);
                    }
                    if (focusedSegmentIndex_ >= 0 &&
                        focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
                        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = selectedIndex_;
                    }
                }
                showCandidatePopup_ = true;
            }
            return snapshot(true);
        }

        if ((isTab && hasShift) || isUp) {
            tempAsciiMode_ = false;
            if (!romajiConverter_.pending().empty()) {
                charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                flushPendingAtCursor();
                reconvertInStage2();
                return snapshot(true);
            }
            if (!currentSegmentCandidates_.empty()) {
                const int n    = static_cast<int>(currentSegmentCandidates_.size());
                selectedIndex_ = (selectedIndex_ - 1 + n) % n;
                if (!isSingleKanjiTriggerIndex(selectedIndex_)) {
                    if (selectedIndex_ < static_cast<int>(candidateCharLengths_.size())) {
                        segmentEdited_ = true;
                        resegmentFromFocused(
                            candidateCharLengths_[static_cast<size_t>(selectedIndex_)],
                            currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)]);
                    }
                    if (focusedSegmentIndex_ >= 0 &&
                        focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
                        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = selectedIndex_;
                    }
                }
                showCandidatePopup_ = true;
            }
            return snapshot(true);
        }

        if (isEnter) {
            if (isSingleKanjiTriggerIndex(selectedIndex_)) {
                (void)expandSingleKanjiCandidates();
                return snapshot(true);
            }
            return snapshot(true, commitCurrentSelection());
        }

        if (isEscape) {
            tempAsciiMode_ = false;
            if (!romajiConverter_.pending().empty()) {
                romajiConverter_.clear();
                return snapshot(true);
            }
            if (singleKanjiExpanded_) {
                singleKanjiExpanded_ = false;
                selectedIndex_       = 0;
                if (focusedSegmentIndex_ >= 0 &&
                    focusedSegmentIndex_ < static_cast<int>(currentSegments_.size()) &&
                    !preSingleKanjiWord_.empty()) {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = preSingleKanjiWord_;
                }
                preSingleKanjiWord_.clear();
                buildSegmentCandidateList();
                if (!currentSegmentCandidates_.empty() &&
                    focusedSegmentIndex_ >= 0 &&
                    focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = currentSegmentCandidates_[0];
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
                }
                return snapshot(true);
            }
            if (selectedIndex_ > 0) {
                selectedIndex_ = 0;
                if (focusedSegmentIndex_ >= 0 &&
                    focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
                }
                buildSegmentCandidateList();
            } else {
                cancelConversionToInputting();
            }
            return snapshot(true);
        }

        if (isShiftUppercaseLetter) {
            // Issue #8: Shift + 大文字入力時は現在変換中のテキストを確定せず未確定のまま保持し、
            // 一時英語入力モードへ切り替える。
            enterTempAsciiWithUppercase(shiftUppercaseChar);
            return snapshot(true);
        }

        if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
            // 確定前の次文字入力時は現在変換中のテキストを強制確定し、新しい文字から新規 INPUTTING を開始する
            std::string committed = commitCurrentSelection();
            rawInput_ += ev.ascii;
            auto res = romajiConverter_.feedWithUnits(ev.ascii);
            if (!res.units.empty()) {
                insertUnitsAtCursor(res.units);
            }
            updateInputtingSuggestions();
            return snapshot(true, std::move(committed));
        }
    }

    return snapshot(false);
}

bool MokzSession::wouldConsume(const KeyEvent& ev) const noexcept {
    // 注意: handleKeyEvent の分岐構造を 1 対 1 で写した純粋判定。分岐を変更した場合は必ず同期すること
    // (tests/test_mokz_session.cpp の WouldConsumeMatchesHandleKeyEvent が全状態×全キーで整合を検証する)。
    const bool hasShift = ev.hasShift();
    const bool hasCtrl  = ev.hasCtrl();
    const bool hasAlt   = ev.hasAlt();
    const bool hasTab   = ev.hasTab();

    const bool isSpace     = (ev.code == KeyCode::Space);
    const bool isEnter     = (ev.code == KeyCode::Enter);
    const bool isTab       = (ev.code == KeyCode::Tab);
    const bool isEscape    = (ev.code == KeyCode::Escape);
    const bool isBackSpace = (ev.code == KeyCode::BackSpace);
    const bool isDelete    = (ev.code == KeyCode::Delete && !hasShift && !hasCtrl && !hasAlt);
    const bool isLeft      = (ev.code == KeyCode::Left);
    const bool isRight     = (ev.code == KeyCode::Right);
    const bool isUp        = (ev.code == KeyCode::Up);
    const bool isDown      = (ev.code == KeyCode::Down);
    const bool isPageUp    = (ev.code == KeyCode::PageUp);
    const bool isPageDown  = (ev.code == KeyCode::PageDown);
    const bool isFnKey     = (ev.toFnKey() != FnKey::None);
    const bool isPrintable = (ev.code == KeyCode::PrintableAscii &&
                              ev.ascii >= 0x20 && ev.ascii <= 0x7E);

    const bool isShiftUppercaseLetter =
        !hasCtrl && !hasAlt && isPrintable &&
        ((ev.ascii >= 'A' && ev.ascii <= 'Z') ||
         (hasShift && ev.ascii >= 'a' && ev.ascii <= 'z'));

    // Issue #14: 単体数字キーでの候補番号選択を廃止し、Tab+1..9 同時押し限定とする
    int digitSelectIndex = -1;
    if (hasTab && !hasCtrl && !hasAlt && !hasShift && isPrintable &&
        ev.ascii >= '1' && ev.ascii <= '9') {
        digitSelectIndex = static_cast<int>(ev.ascii - '1');
    }

    const bool isPurgeKey =
        (hasShift && ev.code == KeyCode::Delete) ||
        (hasShift && isBackSpace) ||
        (hasCtrl && isPrintable && (ev.ascii == 'd' || ev.ascii == 'D'));

    const bool hasText        = !currentPreedit_.empty() || !romajiConverter_.pending().empty();
    const bool hasCandidates  = !currentSegmentCandidates_.empty();

    if (isFnKey && hasText) return true;

    if (currentMode_ == ImeMode::INPUTTING) {
        if (isPurgeKey && hasCandidates) return true;
        if (isBackSpace && !hasCtrl && !hasAlt) return hasText;
        if (isDelete) return hasText;
        if ((isLeft || isRight) && !hasCtrl && !hasAlt) return hasComposition();
        if (tempAsciiMode_ && hasText) {
            if (isSpace && !hasCtrl && !hasAlt) return true;
            if (isEnter) return true;
            if (isEscape) return true;
            if (isShiftUppercaseLetter) return true;
            if (!hasCtrl && !hasAlt && !hasTab && isPrintable) return true;
            return false;
        }
        if (showCandidatePopup_ && digitSelectIndex >= 0 && hasCandidates) return true;
        if (isTab && hasText) return true;
        if ((isDown || isPageDown) && hasCandidates) return true;
        if (isSpace && hasText) return true;
        if (isEnter && hasText) return true;
        if (isEscape) return hasText;
        if (isShiftUppercaseLetter) return true;
        if (!hasCtrl && !hasAlt && !hasTab && isPrintable) return true;
        return false;
    }

    if (currentMode_ == ImeMode::CONVERT_STAGE1) {
        if (isPurgeKey && hasCandidates) return true;
        if (digitSelectIndex >= 0 && hasCandidates) return true;
        if ((isPageDown || isPageUp) && hasCandidates) return true;
        if (isBackSpace && !hasShift && !hasCtrl && !hasAlt) return true;
        if (isSpace) return true;
        if ((isTab && !hasShift) || isDown) return true;
        if ((isTab && hasShift) || isUp) return true;
        if ((isLeft || isRight) && !hasShift && !hasCtrl && !hasAlt && isGridColumnNavigationActive()) return true;
        if (isEnter || isRight) return true;
        if (isEscape) return true;
        if (isShiftUppercaseLetter) return true;
        if (!hasCtrl && !hasAlt && !hasTab && isPrintable) return true;
        return false;
    }

    if (currentMode_ == ImeMode::CONVERT_STAGE2) {
        const bool hasSegments = !currentSegments_.empty();
        if (isPurgeKey && hasCandidates) return true;
        if (!tempAsciiMode_ && romajiConverter_.pending().empty() &&
            showCandidatePopup_ && digitSelectIndex >= 0 && hasCandidates) return true;
        if ((isPageDown || isPageUp) && hasCandidates) return true;
        if (isBackSpace && !hasShift && !hasCtrl && !hasAlt) return true;
        if (isDelete) return true;
        if ((isLeft || isRight) && hasShift && !hasCtrl && !hasAlt && hasSegments) return true;
        if ((isLeft || isRight) && !hasShift && !hasCtrl && !hasAlt && hasSegments) return true;
        if (isTab || isSpace || isDown) return true;
        if (isUp) return true;
        if (isEnter) return true;
        if (isEscape) return true;
        if (isShiftUppercaseLetter) return true;
        if (!hasCtrl && !hasAlt && !hasTab && isPrintable) return true;
    }

    return false;
}

} // namespace mokz
