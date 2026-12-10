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

bool MokzSession::isReconvertJapaneseTriggerIndex(int idx) const noexcept {
    if (idx < 0 || idx >= static_cast<int>(currentSegmentCandidates_.size())) return false;
    return currentSegmentCandidates_[static_cast<size_t>(idx)] == CandidateBuilder::kReconvertJapaneseTriggerLabel;
}

bool MokzSession::isActionTriggerIndex(int idx) const noexcept {
    return isSingleKanjiTriggerIndex(idx) || isReconvertJapaneseTriggerIndex(idx);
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
    const DualBufferView dualView = dualBufferView();
    CandidateBuilder::buildSingleKanjiCandidates(
        runtime_, workspace_, currentSegments_, focusedSegmentIndex_,
        expanded, lengths, wholes, &dualView);
    if (expanded.empty()) return false;

    currentSegmentCandidates_ = std::move(expanded);
    candidateCharLengths_     = std::move(lengths);
    currentCandidateIsWhole_  = std::move(wholes);
    singleKanjiExpanded_      = true;
    selectedIndex_            = 0;
    showCandidatePopup_       = true;
    charCaretMode_            = true;
    if (focusedSegmentIndex_ >= 0 &&
        focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
        preSingleKanjiWord_ = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = currentSegmentCandidates_[0];
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    }
    clampCursorToFocusedSegment();
    return true;
}

std::string_view MokzSession::buildForcedKanaForRangeFixed(int startChar, int endChar) const noexcept {
    auto& scratch = workspace_.fallback();
    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    const int s = std::clamp(startChar, 0, totalChars);
    const int e = std::clamp(endChar, s, totalChars);
    if (s >= e) return {};

    size_t outLen = 0;
    auto appendBytes = [&](std::string_view sv) noexcept {
        if (sv.empty() || outLen >= FallbackScratch::kBufCap) return;
        const size_t n = std::min(sv.size(), FallbackScratch::kBufCap - outLen);
        std::memcpy(scratch.kanaBuf + outLen, sv.data(), n);
        outLen += n;
    };

    const DualBufferView dualView = dualBufferView();
    if (dualView.kanaCharCount() == static_cast<size_t>(totalChars)) {
        bool allHaveRaw = true;
        for (int i = s; i < e; ++i) {
            const auto& m = dualView.metaAt(static_cast<size_t>(i));
            if (m.raw_end <= m.raw_start) {
                allHaveRaw = false;
                break;
            }
        }
        if (allHaveRaw) {
            const std::string_view rawSlice = dualView.rawSliceForKanaRange(
                static_cast<size_t>(s), static_cast<size_t>(e));
            if (!rawSlice.empty() && KanaUtils::hasAsciiAlpha(rawSlice)) {
                const size_t len = RomajiConverter::convertAsciiToKanaFixed(
                    rawSlice, scratch.kanaBuf, FallbackScratch::kBufCap);
                if (len > 0) {
                    return std::string_view(scratch.kanaBuf, len);
                }
            }
        } else {
            // 直接挿入された非 ASCII 文字と生 ASCII 区間が混在している場合は区間ごとにかな化
            int i = s;
            while (i < e && outLen < FallbackScratch::kBufCap) {
                const auto& m = dualView.metaAt(static_cast<size_t>(i));
                if (m.raw_end <= m.raw_start) {
                    const size_t b0 = KanaUtils::charIndexToByteOffset(currentPreedit_, i);
                    const size_t b1 = KanaUtils::charIndexToByteOffset(currentPreedit_, i + 1);
                    appendBytes(std::string_view(currentPreedit_.data() + b0, b1 - b0));
                    ++i;
                } else {
                    int j = i + 1;
                    while (j < e) {
                        const auto& mj = dualView.metaAt(static_cast<size_t>(j));
                        if (mj.raw_end <= mj.raw_start) break;
                        ++j;
                    }
                    const std::string_view rawRun = dualView.rawSliceForKanaRange(
                        static_cast<size_t>(i), static_cast<size_t>(j));
                    if (!rawRun.empty() && KanaUtils::hasAsciiAlpha(rawRun)) {
                        const size_t written = RomajiConverter::convertAsciiToKanaFixed(
                            rawRun, scratch.kanaBuf + outLen, FallbackScratch::kBufCap - outLen);
                        outLen += written;
                    } else {
                        const size_t b0 = KanaUtils::charIndexToByteOffset(currentPreedit_, i);
                        const size_t b1 = KanaUtils::charIndexToByteOffset(currentPreedit_, j);
                        appendBytes(std::string_view(currentPreedit_.data() + b0, b1 - b0));
                    }
                    i = j;
                }
            }
            if (outLen > 0) {
                return std::string_view(scratch.kanaBuf, outLen);
            }
        }
    }

    const size_t bStart = KanaUtils::charIndexToByteOffset(currentPreedit_, s);
    const size_t bEnd   = KanaUtils::charIndexToByteOffset(currentPreedit_, e);
    const std::string_view preSlice(currentPreedit_.data() + bStart, bEnd - bStart);
    if (KanaUtils::hasAsciiAlpha(preSlice)) {
        const size_t len = RomajiConverter::convertAsciiToKanaFixed(
            preSlice, scratch.kanaBuf, FallbackScratch::kBufCap);
        if (len > 0) {
            return std::string_view(scratch.kanaBuf, len);
        }
    }
    appendBytes(preSlice);
    return std::string_view(scratch.kanaBuf, outLen);
}

bool MokzSession::reconvertFocusedSegmentAsJapanese() {
    if (currentMode_ != ImeMode::CONVERT_STAGE2 || currentSegments_.empty()) {
        return false;
    }
    tempAsciiMode_ = false;
    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);

    const int segIdx   = focusedSegmentIndex_;
    const int segStart = currentSegments_[static_cast<size_t>(segIdx)].startChar;
    int       segEnd   = currentSegments_[static_cast<size_t>(segIdx)].endChar;

    const std::string_view forcedView = buildForcedKanaForRangeFixed(segStart, segEnd);
    if (forcedView.empty()) {
        return false;
    }
    const std::string forcedKana(forcedView);

    const int totalBefore = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    const int clampedStart = std::clamp(segStart, 0, totalBefore);
    const int clampedEnd   = std::clamp(segEnd, clampedStart, totalBefore);
    const size_t bStart = KanaUtils::charIndexToByteOffset(currentPreedit_, clampedStart);
    const size_t bEnd   = KanaUtils::charIndexToByteOffset(currentPreedit_, clampedEnd);
    const std::string_view oldSlice(currentPreedit_.data() + bStart, bEnd - bStart);

    // tempAsciiMode_ 由来の生 ASCII スパン ("Made" -> "まで" 等) は preedit / dualBuffer 側もかなへ更新する
    if (oldSlice != forcedKana) {
        std::string origRaw(dualBuffer_.rawSliceForKanaRange(
            static_cast<size_t>(clampedStart), static_cast<size_t>(clampedEnd)));
        if (origRaw.empty()) {
            origRaw.assign(oldSlice.data(), oldSlice.size());
        }
        auto units = DualInputBuffer::convertAsciiToUnits(origRaw);
        std::string rebuilt;
        for (const auto& u : units) rebuilt += u.kana;
        if (rebuilt != forcedKana) {
            units.clear();
            units.push_back({forcedKana, origRaw, false});
        }
        dualBuffer_.replaceCharRange(clampedStart, clampedEnd, units);
        currentPreedit_.replace(bStart, bEnd - bStart, forcedKana);

        const int oldChars   = clampedEnd - clampedStart;
        const int newChars   = static_cast<int>(KanaUtils::countUtf8Chars(forcedKana));
        const int deltaChars = newChars - oldChars;
        segEnd = clampedStart + newChars;
        if (deltaChars != 0) {
            for (size_t i = static_cast<size_t>(segIdx) + 1; i < currentSegments_.size(); ++i) {
                currentSegments_[i].startChar += deltaChars;
                currentSegments_[i].endChar   += deltaChars;
            }
        }
        charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    }

    // 英語ノード注入を完全抑止して MARISA-Trie + KenLM のみで再変換（文節切り直し含む）
    const hp_ime::LeftContextView leftCtx = leftContextView();
    const hp_ime::LeftContextView* segLeftCtx = (segIdx == 0) ? &leftCtx : nullptr;
    auto jpSegs = ViterbiEngine::convertToSegments(
        runtime_, workspace_, forcedKana, emptyIntSet(), nullptr, segLeftCtx, /*suppressEnglish=*/true);

    const int forcedChars = static_cast<int>(KanaUtils::countUtf8Chars(forcedKana));
    if (jpSegs.empty()) {
        jpSegs.push_back(ViterbiSegment{
            0, forcedChars, forcedKana, forcedKana, forcedKana, "", 0, false
        });
    }
    for (auto& s : jpSegs) {
        s.startChar     += clampedStart;
        s.endChar       += clampedStart;
        s.isEnglishNode  = false;
        s.candidateIndex = 0;
    }

    std::vector<ViterbiSegment> updated;
    updated.reserve(currentSegments_.size() - 1 + jpSegs.size());
    for (int i = 0; i < segIdx; ++i) {
        updated.push_back(std::move(currentSegments_[static_cast<size_t>(i)]));
    }
    for (auto& s : jpSegs) {
        updated.push_back(std::move(s));
    }
    for (size_t i = static_cast<size_t>(segIdx) + 1; i < currentSegments_.size(); ++i) {
        updated.push_back(std::move(currentSegments_[i]));
    }
    currentSegments_     = std::move(updated);
    focusedSegmentIndex_ = std::clamp(segIdx, 0, static_cast<int>(currentSegments_.size()) - 1);
    segmentEdited_       = true;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();
    syncForcedBoundaries();

    selectedIndex_ = 0;
    buildSegmentCandidateList(charCaretMode_);
    if (!currentSegmentCandidates_.empty() &&
        !isActionTriggerIndex(0)) {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word           = currentSegmentCandidates_[0];
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    }
    if (charCaretMode_) {
        clampCursorToFocusedSegment();
    } else {
        cursor_char_pos_ = totalConvertedChars();
    }
    return true;
}

SessionOutput MokzSession::reconvertFocusedAsJapanese() {
    const bool ok = reconvertFocusedSegmentAsJapanese();
    return snapshot(ok);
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

bool MokzSession::tryPromotePrecedingAsciiPunctuation(char nextAscii) {
    // Issue #17: '.' / ',' は「直前と直後の両方が英数字で挟まれる場合」のみ半角を維持する。
    // 入力時点では一旦全角句読点（。 / 、）として保持しておき、直後に英数字が入力された瞬間に
    // 直前文字も英数字（',' は桁区切り等の数字挟み）であれば半角 '.' / ',' へ昇格させる。
    const bool nextIsAlphaNum = InputIntentEvaluator::isAsciiAlphaNum(nextAscii);
    const bool nextIsDigit    = (nextAscii >= '0' && nextAscii <= '9');
    if (!nextIsAlphaNum || !romajiConverter_.pending().empty() || charPos_ < 2) {
        return false;
    }

    const int punctIdx = charPos_ - 1;
    const int prevIdx  = charPos_ - 2;
    const std::string punctChar = KanaUtils::substrByUtf8Char(currentPreedit_, punctIdx, 1);
    char promoted = 0;
    if (punctChar == "。" &&
        dualBuffer_.rawSliceForKanaRange(static_cast<size_t>(punctIdx), static_cast<size_t>(charPos_)) == ".") {
        promoted = '.';
    } else if (punctChar == "、" &&
               nextIsDigit &&
               dualBuffer_.rawSliceForKanaRange(static_cast<size_t>(punctIdx), static_cast<size_t>(charPos_)) == ",") {
        promoted = ',';
    } else {
        return false;
    }

    const std::string prevChar = KanaUtils::substrByUtf8Char(currentPreedit_, prevIdx, 1);
    if (prevChar.size() != 1) {
        return false;
    }
    const bool prevOk = (promoted == '.')
                            ? InputIntentEvaluator::isAsciiAlphaNum(prevChar[0])
                            : (prevChar[0] >= '0' && prevChar[0] <= '9');
    if (!prevOk) {
        return false;
    }

    const size_t byteStart = KanaUtils::charIndexToByteOffset(currentPreedit_, punctIdx);
    const size_t byteEnd   = KanaUtils::charIndexToByteOffset(currentPreedit_, charPos_);
    const std::string sym(1, promoted);
    currentPreedit_.replace(byteStart, byteEnd - byteStart, sym);
    dualBuffer_.replaceCharRange(punctIdx, charPos_, {{sym, sym, false}});
    return true;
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
    if (CandidateBuilder::isActionTriggerLabel(chosen)) {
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
        // Issue #19 精緻化 (CONVERT_STAGE2):
        // - フェーズ 2 (!charCaretMode_): 一括変換フェーズ（候補窓非表示・縦棒キャレット非表示・選択文節のみ Highlight）
        // - フェーズ 3 (charCaretMode_):  個別変換フェーズ（候補窓表示・文字単位縦棒キャレット位置 cursor_char_pos_ 同期）
        std::string chosen;
        if (!currentSegmentCandidates_.empty() &&
            selectedIndex_ >= 0 &&
            selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size())) {
            chosen = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
            if (CandidateBuilder::isActionTriggerLabel(chosen)) {
                chosen.clear();
            }
        }

        out.activeSegmentIndex = currentSegments_.empty()
                                     ? 0
                                     : std::clamp(focusedSegmentIndex_, 0,
                                                  static_cast<int>(currentSegments_.size()) - 1);

        std::string fullConverted;
        if (!currentSegments_.empty()) {
            for (size_t i = 0; i < currentSegments_.size(); ++i) {
                const auto& seg = currentSegments_[i];
                const bool isFocused = (static_cast<int>(i) == out.activeSegmentIndex);
                std::string w = (isFocused && !chosen.empty()) ? chosen : seg.word;

                fullConverted += w;
                out.preeditSegments.push_back({
                    std::move(w),
                    isFocused ? PreeditStyle::Highlight : PreeditStyle::Underline
                });
            }
        }
        if (!pending.empty()) {
            fullConverted += pending;
            out.preeditSegments.push_back({pending, PreeditStyle::Underline});
        }

        const int totalConvChars = static_cast<int>(KanaUtils::countUtf8Chars(fullConverted));
        const int clampedCursor  = charCaretMode_
                                       ? std::clamp(cursor_char_pos_, 0, totalConvChars)
                                       : totalConvChars;
        out.charPos              = clampedCursor;
        out.preeditCursorByte    = static_cast<int>(
            KanaUtils::charIndexToByteOffset(fullConverted, clampedCursor));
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

int MokzSession::totalConvertedChars() const noexcept {
    int total = 0;
    for (const auto& seg : currentSegments_) {
        total += static_cast<int>(KanaUtils::countUtf8Chars(seg.word));
    }
    return total;
}

int MokzSession::segmentIndexForCursorPos(int cursorPos) const noexcept {
    if (currentSegments_.empty()) return 0;
    const int clamped = std::max(0, cursorPos);
    int running = 0;
    for (size_t i = 0; i < currentSegments_.size(); ++i) {
        const int segLen = static_cast<int>(KanaUtils::countUtf8Chars(currentSegments_[i].word));
        running += segLen;
        if (clamped < running) {
            return static_cast<int>(i);
        }
    }
    return static_cast<int>(currentSegments_.size()) - 1;
}

void MokzSession::clampCursorToFocusedSegment() noexcept {
    if (currentSegments_.empty()) {
        cursor_char_pos_ = 0;
        return;
    }
    const int segIdx = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    int segStart = 0;
    for (int i = 0; i < segIdx; ++i) {
        segStart += static_cast<int>(KanaUtils::countUtf8Chars(currentSegments_[static_cast<size_t>(i)].word));
    }
    const int segLen     = static_cast<int>(KanaUtils::countUtf8Chars(currentSegments_[static_cast<size_t>(segIdx)].word));
    const int segEnd     = segStart + segLen;
    const bool isLastSeg = (segIdx + 1 == static_cast<int>(currentSegments_.size()));
    const int maxPos     = isLastSeg ? segEnd : std::max(segStart, segEnd - 1);
    cursor_char_pos_     = std::clamp(cursor_char_pos_, segStart, maxPos);
}

void MokzSession::syncFocusedSegmentFromCursor(bool rebuildCandidates) {
    if (currentSegments_.empty()) {
        focusedSegmentIndex_ = 0;
        cursor_char_pos_     = 0;
        return;
    }
    const int totalConv  = totalConvertedChars();
    cursor_char_pos_     = std::clamp(cursor_char_pos_, 0, totalConv);
    const int newFocused = segmentIndexForCursorPos(cursor_char_pos_);
    if (newFocused != focusedSegmentIndex_) {
        focusedSegmentIndex_ = newFocused;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        if (rebuildCandidates) {
            auto& targetSeg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
            const std::string savedWord = targetSeg.word;
            selectedIndex_ = 0;
            buildSegmentCandidateList(charCaretMode_);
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
    }
}

void MokzSession::prepareEnterPhase3AtEnd() {
    // Issue #19 (フェーズ 2 -> フェーズ 3 突入時の厳密初期化):
    // どの文節を選択していたかにかかわらず、選択文節を最終文節 (segments.size() - 1) へ同期し、
    // 最終文節の候補リストを構築した上で cursor_char_pos_ を末尾 (totalConvertedChars()) へセットする。
    charCaretMode_      = true;
    showCandidatePopup_ = true;
    if (currentSegments_.empty()) {
        focusedSegmentIndex_ = 0;
        cursor_char_pos_     = 0;
        return;
    }

    const int lastIdx = static_cast<int>(currentSegments_.size()) - 1;
    if (focusedSegmentIndex_ != lastIdx) {
        if (focusedSegmentIndex_ >= 0 &&
            focusedSegmentIndex_ < static_cast<int>(currentSegments_.size()) &&
            selectedIndex_ >= 0 &&
            selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size()) &&
            !isActionTriggerIndex(selectedIndex_)) {
            auto& curSeg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
            curSeg.word           = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
            curSeg.candidateIndex = selectedIndex_;
        }
        focusedSegmentIndex_ = lastIdx;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        auto& targetSeg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
        const std::string savedWord = targetSeg.word;
        selectedIndex_ = 0;
        buildSegmentCandidateList(/*showPopup=*/true);
        auto it = std::find(currentSegmentCandidates_.begin(), currentSegmentCandidates_.end(), savedWord);
        if (it != currentSegmentCandidates_.end()) {
            selectedIndex_ = static_cast<int>(it - currentSegmentCandidates_.begin());
        } else if (!currentSegmentCandidates_.empty()) {
            selectedIndex_ = std::clamp(
                targetSeg.candidateIndex, 0,
                static_cast<int>(currentSegmentCandidates_.size()) - 1);
        }
        targetSeg.candidateIndex = selectedIndex_;
    } else if (currentSegmentCandidates_.empty()) {
        selectedIndex_ = 0;
        buildSegmentCandidateList(/*showPopup=*/true);
    }
    cursor_char_pos_ = totalConvertedChars();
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
    buildSegmentCandidateList(charCaretMode_);
    if (charCaretMode_) {
        clampCursorToFocusedSegment();
    } else {
        cursor_char_pos_ = totalConvertedChars();
    }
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

void MokzSession::buildSegmentCandidateList(bool showPopup) {
    if (currentSegments_.empty()) return;
    const DualBufferView dualView = dualBufferView();
    const hp_ime::LeftContextView leftCtx = leftContextView();
    CandidateBuilder::buildConversionCandidatesDynamic(
        runtime_, workspace_, currentPreedit_, rawInput_, currentSegments_,
        focusedSegmentIndex_, segmentEdited_,
        currentSegmentCandidates_, candidateCharLengths_, currentCandidateIsWhole_, &dualView, &leftCtx);
    showCandidatePopup_ = showPopup && !currentSegmentCandidates_.empty();
}

void MokzSession::cancelConversionToInputting() {
    currentSegments_.clear();
    currentSegmentCandidates_.clear();
    currentCandidateIsWhole_.clear();
    candidateCharLengths_.clear();
    forcedBoundaries_.clear();
    focusedSegmentIndex_ = 0;
    cursor_char_pos_     = 0;
    selectedIndex_       = 0;
    segmentEdited_       = false;
    stage1FromPending_   = false;
    singleKanjiExpanded_ = false;
    charCaretMode_       = false;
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
    cursor_char_pos_     = 0;
    selectedIndex_       = 0;
    charPos_             = 0;
    segmentEdited_           = false;
    showCandidatePopup_      = false;
    charCaretMode_           = false;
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
        cursor_char_pos_     = 0;
        selectedIndex_       = 0;
        segmentEdited_       = false;
        stage1FromPending_   = false;
        singleKanjiExpanded_ = false;
        charCaretMode_       = false;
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
    charCaretMode_       = false;
    showCandidatePopup_  = false;
    preSingleKanjiWord_.clear();

    currentSegments_ = segmentCurrentPreedit();
    if (!currentSegments_.empty()) {
        // 全セグメントの候補選択インデックスを必ず 0（1番目の最良候補）へ初期化する
        for (auto& seg : currentSegments_) {
            seg.candidateIndex = 0;
        }
        // Issue #19 精緻化 (MS-IME 準拠フェーズ 2: 一括変換フェーズ):
        // 初回 Space 押下直後は候補ウィンドウを開かず (showCandidatePopup_ = false)、
        // 縦棒キャレット非表示の文節選択モード (charCaretMode_ = false) で先頭文節 (index = 0) のみ強調表示する。
        charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        focusedSegmentIndex_ = 0;
        selectedIndex_       = 0;
        segmentEdited_       = false;
        stage1FromPending_   = false;
        currentMode_         = ImeMode::CONVERT_STAGE2;
        buildSegmentCandidateList(/*showPopup=*/false);
        selectedIndex_ = 0;
        if (!currentSegmentCandidates_.empty() && !isActionTriggerIndex(0)) {
            currentSegments_[0].word           = currentSegmentCandidates_[0];
            currentSegments_[0].candidateIndex = 0;
        }
        cursor_char_pos_     = totalConvertedChars();
        showCandidatePopup_  = false;
        charCaretMode_       = false;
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
                                !CandidateBuilder::isActionTriggerLabel(
                                    currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)]))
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
    if (currentMode_ == ImeMode::CONVERT_STAGE2 && isReconvertJapaneseTriggerIndex(index)) {
        (void)reconvertFocusedSegmentAsJapanese();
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

        auto applyKanaFnFixed = [&](std::string_view baseKana,
                                    const std::string& rawAscii,
                                    FnKey key) -> std::string {
            auto& scratch = workspace_.fallback();
            if (key == FnKey::F6) {
                return std::string(baseKana);
            }
            if (key == FnKey::F7) {
                const size_t n = KanaUtils::toFullWidthKatakanaFixed(
                    baseKana, scratch.kataBuf, FallbackScratch::kBufCap);
                return std::string(scratch.kataBuf, n);
            }
            if (key == FnKey::F8) {
                const size_t n = KanaUtils::toHalfWidthKanaFixed(
                    baseKana, scratch.halfKataBuf, FallbackScratch::kBufCap);
                return std::string(scratch.halfKataBuf, n);
            }
            return KanaUtils::applyFnConversion(std::string(baseKana), rawAscii, key);
        };

        const bool isKanaFn = (fnKey == FnKey::F6 || fnKey == FnKey::F7 || fnKey == FnKey::F8);

        if (currentMode_ == ImeMode::INPUTTING || currentSegments_.empty()) {
            const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
            const std::string_view baseKana =
                (isKanaFn && (KanaUtils::hasAsciiAlpha(currentPreedit_) ||
                              KanaUtils::hasAsciiAlpha(dualBuffer_.rawAscii())))
                    ? buildForcedKanaForRangeFixed(0, totalChars)
                    : std::string_view(currentPreedit_);
            const std::string rawForFull =
                !dualBuffer_.rawAscii().empty() ? dualBuffer_.rawAscii() : rawInput_;
            const std::string converted = applyKanaFnFixed(baseKana, rawForFull, fnKey);
            const std::string segYomi   = isKanaFn ? std::string(baseKana) : currentPreedit_;

            currentSegments_.clear();
            currentSegments_.push_back({0, totalChars, converted, segYomi, segYomi, "", 0, false});
            focusedSegmentIndex_ = 0;
            cursor_char_pos_     = static_cast<int>(KanaUtils::countUtf8Chars(converted));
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
            charCaretMode_      = false;
            currentMode_        = ImeMode::CONVERT_STAGE2;
        } else if (!currentSegments_.empty()) {
            focusedSegmentIndex_ = std::clamp(
                focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
            auto& seg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
            std::string rawForSeg;
            if (seg.startChar >= 0 && seg.endChar > seg.startChar &&
                static_cast<size_t>(seg.endChar) <= dualBuffer_.kanaCharCount()) {
                rawForSeg.assign(dualBuffer_.rawSliceForKanaRange(
                    static_cast<size_t>(seg.startChar), static_cast<size_t>(seg.endChar)));
            }
            if (rawForSeg.empty()) {
                rawForSeg = (currentSegments_.size() == 1 && !rawInput_.empty())
                                ? rawInput_
                                : KanaUtils::kanaToRomaji(seg.yomi);
            }

            // Issue #20: F6/F7/F8 は英語判定文節に対しても生 ASCII からローマ字→かな変換を貫通実行する
            const bool needForcedKana =
                isKanaFn && (seg.isEnglishNode ||
                             KanaUtils::hasAsciiAlpha(seg.yomi) ||
                             KanaUtils::hasAsciiAlpha(seg.word));
            const std::string_view baseKana =
                needForcedKana
                    ? buildForcedKanaForRangeFixed(seg.startChar, seg.endChar)
                    : std::string_view(seg.yomi);
            const std::string converted = applyKanaFnFixed(baseKana, rawForSeg, fnKey);
            seg.word = converted;
            if (isKanaFn) {
                seg.isEnglishNode = false;
                if (KanaUtils::hasAsciiAlpha(seg.yomi) && !baseKana.empty()) {
                    seg.yomi     = std::string(baseKana);
                    seg.stemYomi = seg.yomi;
                }
            }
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
            showCandidatePopup_ = charCaretMode_ && !currentSegmentCandidates_.empty();
            if (charCaretMode_) {
                clampCursorToFocusedSegment();
            } else {
                cursor_char_pos_ = totalConvertedChars();
            }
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
                if (ev.ascii == '.') {
                    // Issue #17: '.' は一旦 '。' として保持し、直後に英数字が続いた場合のみ半角 '.' へ昇格する
                    rawInput_ += ev.ascii;
                    insertUnitsAtCursor({{"。", ".", false}}, FLAG_NONE);
                    return snapshot(true);
                }
                if (ev.ascii == ',') {
                    // Issue #17: ',' は一旦 '、' として保持する。直前が数字でない場合（例: "Python,"）は
                    // 日本語読点として tempAsciiMode_ を解除し、後続の日本語入力へ自然に接続する。
                    bool prevIsDigit = false;
                    if (charPos_ > 0) {
                        const std::string prevCh = KanaUtils::substrByUtf8Char(currentPreedit_, charPos_ - 1, 1);
                        prevIsDigit = (prevCh.size() == 1 && prevCh[0] >= '0' && prevCh[0] <= '9');
                    }
                    rawInput_ += ev.ascii;
                    insertUnitsAtCursor({{"、", ",", false}}, FLAG_NONE);
                    if (!prevIsDigit) {
                        tempAsciiMode_ = false;
                        updateInputtingSuggestions();
                    }
                    return snapshot(true);
                }
                (void)tryPromotePrecedingAsciiPunctuation(ev.ascii);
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

        // Issue #18: 未確定なし（IDLE）状態の Space 処理
        //   - 単体 Space: 半角スペース (" ") を確定出力
        //   - Shift + Space: 全角スペース ("\u3000") を確定出力
        if (isSpace && !hasCtrl && !hasAlt && currentPreedit_.empty() && romajiConverter_.pending().empty()) {
            std::string spaceStr = hasShift ? std::string("\xE3\x80\x80") : std::string(" ");
            leftContext_.appendCommitted(spaceStr, &runtime_.stage1());
            lastCommitWasAsciiSpace_ = false;
            return snapshot(true, std::move(spaceStr));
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
            // Issue #17: 直前が '。' / '、' かつ前後が英数字で挟まれる場合は半角 '.' / ',' へ昇格
            (void)tryPromotePrecedingAsciiPunctuation(ev.ascii);

            // 記号保護ルール:
            // LikelyEnglish 状態でのコード記号 (/ _ - ( ) :) は半角 ASCII のまま連結する。
            // '.' と ',' は前後英数字挟み込み時のみ半角昇格させるため RomajiConverter へ通す。
            const bool isCodeSymbol =
                (ev.ascii == '/' || ev.ascii == '_' || ev.ascii == '-' ||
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
                charCaretMode_      = false;
            } else {
                selectedIndex_ = std::clamp(delIdx, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
                if (selectedIndex_ < static_cast<int>(candidateCharLengths_.size())) {
                    segmentEdited_ = true;
                    resegmentFromFocused(
                        candidateCharLengths_[static_cast<size_t>(selectedIndex_)],
                        currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)]);
                }
                if (charCaretMode_) {
                    clampCursorToFocusedSegment();
                } else {
                    cursor_char_pos_ = totalConvertedChars();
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
                if (isReconvertJapaneseTriggerIndex(targetIdx)) {
                    (void)reconvertFocusedSegmentAsJapanese();
                    return snapshot(true);
                }
                selectedIndex_ = targetIdx;
                return snapshot(true, commitCurrentSelection());
            }
            return snapshot(true);
        }

        if ((isPageDown || isPageUp) && !currentSegmentCandidates_.empty()) {
            tempAsciiMode_ = false;
            const bool enteringPhase3 = !charCaretMode_;
            if (enteringPhase3) {
                prepareEnterPhase3AtEnd();
            }
            if (!currentSegmentCandidates_.empty()) {
                const int delta = isPageDown ? CANDIDATE_PAGE_SIZE : -CANDIDATE_PAGE_SIZE;
                selectedIndex_  = std::clamp(
                    selectedIndex_ + delta, 0, static_cast<int>(currentSegmentCandidates_.size()) - 1);
                if (!currentSegments_.empty() && !isActionTriggerIndex(selectedIndex_)) {
                    segmentEdited_ = true;
                    auto& seg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                    seg.word           = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
                    seg.candidateIndex = selectedIndex_;
                }
            }
            showCandidatePopup_ = !currentSegmentCandidates_.empty();
            charCaretMode_      = true;
            if (enteringPhase3) {
                cursor_char_pos_ = totalConvertedChars();
                syncFocusedSegmentFromCursor(/*rebuildCandidates=*/true);
            } else if (!currentSegments_.empty() && !isActionTriggerIndex(selectedIndex_)) {
                clampCursorToFocusedSegment();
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
                buildSegmentCandidateList(charCaretMode_);

                if (!currentSegmentCandidates_.empty()) {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word           = currentSegmentCandidates_[0];
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
                } else {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word =
                        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].yomi;
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
                }
                charPos_ = totalChars;
                if (charCaretMode_) {
                    clampCursorToFocusedSegment();
                } else {
                    cursor_char_pos_ = totalConvertedChars();
                }
            }
            return snapshot(true);
        }

        // 左右:
        // - フェーズ 2 (!charCaretMode_: 一括変換・候補窓非表示): 文節単位のフォーカス移動 (focusedSegmentIndex_ ± 1)。
        // - フェーズ 3 (charCaretMode_: 個別変換・候補窓表示):
        //   - 複数列グリッド表示中は次の列 / 前の列の同じ行 (selectedIndex ± 9、先頭/末尾クランプ) へ移動。
        //   - 通常時は変換後文字列上を 1 文字ずつ縦棒キャレット (cursor_char_pos_) で移動し、
        //     キャレットが属する文節 (focusedSegmentIndex_) と候補リストを自動追従させる。
        if ((isLeft || isRight) && !hasShift && !hasCtrl && !hasAlt && !currentSegments_.empty()) {
            tempAsciiMode_ = false;
            if (!romajiConverter_.pending().empty()) {
                charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                flushPendingAtCursor();
                reconvertInStage2();
                return snapshot(true);
            }

            if (!charCaretMode_) {
                if (selectedIndex_ >= 0 && selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size()) &&
                    !isActionTriggerIndex(selectedIndex_)) {
                    auto& curSeg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                    curSeg.word           = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
                    curSeg.candidateIndex = selectedIndex_;
                }
                const int newFocused = std::clamp(
                    focusedSegmentIndex_ + (isRight ? 1 : -1),
                    0,
                    static_cast<int>(currentSegments_.size()) - 1);
                if (newFocused != focusedSegmentIndex_) {
                    focusedSegmentIndex_ = newFocused;
                    singleKanjiExpanded_ = false;
                    preSingleKanjiWord_.clear();
                    auto& targetSeg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                    const std::string savedWord = targetSeg.word;
                    selectedIndex_ = 0;
                    buildSegmentCandidateList(/*showPopup=*/false);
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
                cursor_char_pos_ = totalConvertedChars();
                charPos_         = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
                return snapshot(true);
            }

            if (isGridColumnNavigationActive()) {
                const int count = static_cast<int>(currentSegmentCandidates_.size());
                const int delta = isRight ? CANDIDATE_PAGE_SIZE : -CANDIDATE_PAGE_SIZE;
                selectedIndex_  = std::clamp(selectedIndex_ + delta, 0, count - 1);
                if (!isActionTriggerIndex(selectedIndex_)) {
                    segmentEdited_     = true;
                    auto& seg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                    seg.word           = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
                    seg.candidateIndex = selectedIndex_;
                    clampCursorToFocusedSegment();
                }
                return snapshot(true);
            }

            focusedSegmentIndex_ = std::clamp(
                focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
            if (selectedIndex_ >= 0 && selectedIndex_ < static_cast<int>(currentSegmentCandidates_.size()) &&
                !isActionTriggerIndex(selectedIndex_)) {
                auto& curSeg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
                curSeg.word           = currentSegmentCandidates_[static_cast<size_t>(selectedIndex_)];
                curSeg.candidateIndex = selectedIndex_;
            }

            // Issue #19: フェーズ 3 の単体 Left / Right は無条件に cursor_char_pos_ を ±1 し、
            // 元の文節範囲への押し戻しを行わず cursor_char_pos_ から選択文節を片方向導出する。
            const int totalConv = totalConvertedChars();
            cursor_char_pos_    = std::clamp(cursor_char_pos_ + (isRight ? 1 : -1), 0, totalConv);
            charPos_            = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
            syncFocusedSegmentFromCursor(/*rebuildCandidates=*/true);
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
            if (!currentSegmentCandidates_.empty() || !currentSegments_.empty()) {
                const bool enteringPhase3 = !charCaretMode_;
                if (enteringPhase3) {
                    prepareEnterPhase3AtEnd();
                }
                if (!currentSegmentCandidates_.empty()) {
                    selectedIndex_ = (selectedIndex_ + 1) % static_cast<int>(currentSegmentCandidates_.size());
                    if (!isActionTriggerIndex(selectedIndex_)) {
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
                }
                showCandidatePopup_ = !currentSegmentCandidates_.empty();
                charCaretMode_      = true;
                if (enteringPhase3) {
                    // Issue #19 (フェーズ 2 -> フェーズ 3):
                    // 候補リスト展開と同時に末尾 (totalConvertedChars()) ＆最終文節へ完全同期する
                    cursor_char_pos_ = totalConvertedChars();
                    syncFocusedSegmentFromCursor(/*rebuildCandidates=*/true);
                } else if (!isActionTriggerIndex(selectedIndex_)) {
                    clampCursorToFocusedSegment();
                }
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
            if (!currentSegmentCandidates_.empty() || !currentSegments_.empty()) {
                const bool enteringPhase3 = !charCaretMode_;
                if (enteringPhase3) {
                    prepareEnterPhase3AtEnd();
                }
                if (!currentSegmentCandidates_.empty()) {
                    const int n    = static_cast<int>(currentSegmentCandidates_.size());
                    selectedIndex_ = (selectedIndex_ - 1 + n) % n;
                    if (!isActionTriggerIndex(selectedIndex_)) {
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
                }
                showCandidatePopup_ = !currentSegmentCandidates_.empty();
                charCaretMode_      = true;
                if (enteringPhase3) {
                    cursor_char_pos_ = totalConvertedChars();
                    syncFocusedSegmentFromCursor(/*rebuildCandidates=*/true);
                } else if (!isActionTriggerIndex(selectedIndex_)) {
                    clampCursorToFocusedSegment();
                }
            }
            return snapshot(true);
        }

        if (isEnter) {
            if (isSingleKanjiTriggerIndex(selectedIndex_)) {
                (void)expandSingleKanjiCandidates();
                return snapshot(true);
            }
            if (isReconvertJapaneseTriggerIndex(selectedIndex_)) {
                (void)reconvertFocusedSegmentAsJapanese();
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
                buildSegmentCandidateList(/*showPopup=*/true);
                if (!currentSegmentCandidates_.empty() &&
                    focusedSegmentIndex_ >= 0 &&
                    focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = currentSegmentCandidates_[0];
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
                }
                clampCursorToFocusedSegment();
                return snapshot(true);
            }
            if (selectedIndex_ > 0) {
                selectedIndex_ = 0;
                if (focusedSegmentIndex_ >= 0 &&
                    focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
                    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
                }
                buildSegmentCandidateList(charCaretMode_);
                if (charCaretMode_) {
                    clampCursorToFocusedSegment();
                } else {
                    cursor_char_pos_ = totalConvertedChars();
                }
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
        if (isSpace && !hasCtrl && !hasAlt && !hasText) return true;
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
