#include "mokz/session/mokz_session.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/nlp/number_converter.hpp"
#include "mokz/session/candidate_builder.hpp"
#include <algorithm>

namespace mokz {

namespace {

// I-4: rawInput_ の無制限増加もプレエディット上限に連動して制限する
constexpr size_t kMaxRawInputBytes = kMaxPreeditBytes * 2u;

bool canAppendToPreedit(const std::string& cur, size_t addBytes, size_t addChars) noexcept {
    if (addBytes > kMaxPreeditBytes || cur.size() > kMaxPreeditBytes - addBytes) {
        return false;
    }
    const size_t curChars = KanaUtils::countUtf8Chars(cur);
    if (addChars > kMaxPreeditChars || curChars > kMaxPreeditChars - addChars) {
        return false;
    }
    return true;
}

bool canReplacePreeditRange(const std::string& cur,
                            size_t removedBytes,
                            size_t removedChars,
                            size_t addedBytes,
                            size_t addedChars) noexcept {
    const size_t baseBytes = (removedBytes <= cur.size()) ? (cur.size() - removedBytes) : 0u;
    if (addedBytes > kMaxPreeditBytes || baseBytes > kMaxPreeditBytes - addedBytes) {
        return false;
    }
    const size_t curChars  = KanaUtils::countUtf8Chars(cur);
    const size_t baseChars = (removedChars <= curChars) ? (curChars - removedChars) : 0u;
    if (addedChars > kMaxPreeditChars || baseChars > kMaxPreeditChars - addedChars) {
        return false;
    }
    return true;
}

std::string truncatePreeditToLimit(std::string_view text) {
    size_t pos   = 0;
    size_t chars = 0;
    while (pos < text.size() && chars < kMaxPreeditChars) {
        const size_t step = KanaUtils::nextUtf8Step(text, pos);
        if (step == 0u || pos + step > kMaxPreeditBytes) break;
        pos += step;
        ++chars;
    }
    return std::string(text.substr(0, pos));
}

void appendRawInputBounded(std::string& rawInput, char c) {
    if (rawInput.size() < kMaxRawInputBytes) {
        rawInput += c;
    }
}

DualInputBuffer sliceDualBuffer(const DualInputBuffer& src, int startChar, int endChar) {
    DualInputBuffer out = src;
    const int n = static_cast<int>(out.kanaCharCount());
    const int s = std::clamp(startChar, 0, n);
    const int e = std::clamp(endChar, s, n);
    if (e < n) out.eraseCharRange(e, n);
    if (s > 0) out.eraseCharRange(0, s);
    return out;
}

void appendDualBuffer(DualInputBuffer& dst, const DualInputBuffer& src) {
    const size_t n = src.kanaCharCount();
    if (n == 0u) return;
    const std::string& kana = src.kanaText();
    const std::string& raw  = src.rawAscii();
    const auto& meta        = src.meta();
    size_t i = 0;
    while (i < n) {
        size_t j = i + 1u;
        while (j < n && (meta[j].flags & FLAG_MULTI_CHAR_CONT) != 0u) {
            ++j;
        }
        const size_t kb0 = KanaUtils::charIndexToByteOffset(kana, static_cast<int>(i));
        const size_t kb1 = KanaUtils::charIndexToByteOffset(kana, static_cast<int>(j));
        const std::string unitKana = kana.substr(kb0, kb1 - kb0);
        const size_t rs = meta[i].raw_start;
        const size_t re = meta[i].raw_end;
        std::string unitRaw;
        if (rs <= re && re <= raw.size()) {
            unitRaw = raw.substr(rs, re - rs);
        }
        const bool isBroken = (meta[i].flags & FLAG_ROMAJI_BROKEN) != 0u;
        const uint8_t extraFlags = (meta[i].flags & FLAG_EXPLICIT_ASCII) != 0u
                                       ? FLAG_EXPLICIT_ASCII
                                       : FLAG_NONE;
        dst.insertUnitsAt(static_cast<int>(dst.kanaCharCount()),
                          {{unitKana, unitRaw, isBroken}}, extraFlags);
        i = j;
    }
}

void insertPlainUtf8IntoDual(DualInputBuffer& dst, int charIndex, std::string_view text) {
    if (text.empty()) return;
    std::vector<RomajiConverter::EmittedUnit> units;
    for (size_t pos = 0; pos < text.size();) {
        const size_t step = KanaUtils::nextUtf8Step(text, pos);
        if (step == 0u) break;
        units.push_back({std::string(text.substr(pos, step)), "", false});
        pos += step;
    }
    if (!units.empty()) {
        dst.insertUnitsAt(charIndex, units, FLAG_NONE);
    }
}

} // namespace

MokzSession::MokzSession(EngineRuntime& runtime, FrontendCapabilities capabilities)
    : runtime_(runtime),
      ownedWorkspace_(std::make_unique<EngineWorkspace>()),
      workspace_(*ownedWorkspace_),
      capabilities_(capabilities.normalized()) {}

MokzSession::MokzSession(EngineRuntime& runtime,
                         EngineWorkspace& externalWorkspace,
                         FrontendCapabilities capabilities)
    : runtime_(runtime),
      ownedWorkspace_(),
      workspace_(externalWorkspace),
      capabilities_(capabilities.normalized()) {}

bool MokzSession::hasComposition() const noexcept {
    return currentMode_ == ImeMode::SEGMENT_EDITING ||
           !currentPreedit_.empty() || !romajiConverter_.pending().empty() || !currentSegments_.empty();
}

bool MokzSession::isCurrentSelectionWhole() const noexcept {
    if (selectedIndex_ >= 0 && selectedIndex_ < static_cast<int>(currentCandidates_.size())) {
        return currentCandidates_[static_cast<size_t>(selectedIndex_)].isWhole;
    }
    return false;
}

bool MokzSession::isSingleKanjiTriggerIndex(int idx) const noexcept {
    if (singleKanjiExpanded_) return false;
    if (idx < 0 || idx >= static_cast<int>(currentCandidates_.size())) return false;
    return currentCandidates_[static_cast<size_t>(idx)].kind == CandidateKind::ExpandSingleKanji;
}

bool MokzSession::isReconvertJapaneseTriggerIndex(int idx) const noexcept {
    if (idx < 0 || idx >= static_cast<int>(currentCandidates_.size())) return false;
    return currentCandidates_[static_cast<size_t>(idx)].kind == CandidateKind::ReconvertJapanese;
}

bool MokzSession::isActionTriggerIndex(int idx) const noexcept {
    if (idx < 0 || idx >= static_cast<int>(currentCandidates_.size())) return false;
    return currentCandidates_[static_cast<size_t>(idx)].isAction();
}

int MokzSession::findNormalCandidateIndex(std::string_view text) const noexcept {
    for (size_t i = 0; i < currentCandidates_.size(); ++i) {
        if (currentCandidates_[i].kind == CandidateKind::Normal &&
            currentCandidates_[i].text == text) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool MokzSession::isGridColumnNavigationActive() const noexcept {
    // A-1: フロントエンド能力 (supportsGridNavigation / pageSize / maxGridCols) に基づき判定する。
    // Fcitx5 / IBus などの 1 列リスト UI では常に false とし、Left/Right で即前後文節へ直接移行する。
    if (!capabilities_.supportsGridNavigation || capabilities_.maxGridCols <= kSingleColumnGridMaxCols) {
        return false;
    }
    const int count = static_cast<int>(currentCandidates_.size());
    if (!showCandidatePopup_ || count <= capabilities_.pageSize) {
        return false;
    }
    if (singleKanjiExpanded_) {
        return true;
    }
    const int sel = std::clamp(selectedIndex_, 0, count - 1);
    return sel >= capabilities_.pageSize;
}

bool MokzSession::expandSingleKanjiCandidates() {
    if (currentSegments_.empty()) return false;
    std::vector<CandidateEntry> expanded;
    const DualBufferView dualView = dualBufferView();
    CandidateBuilder::buildSingleKanjiCandidates(
        runtime_, workspace_, currentSegments_, focusedSegmentIndex_,
        expanded, &dualView);
    if (expanded.empty()) return false;

    currentCandidates_   = std::move(expanded);
    singleKanjiExpanded_ = true;
    selectedIndex_       = 0;
    showCandidatePopup_  = true;
    if (focusedSegmentIndex_ >= 0 &&
        focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
        preSingleKanjiWord_ = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = currentCandidates_[0].text;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    }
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
        const size_t oldBytes = bEnd - bStart;
        const int    oldChars = clampedEnd - clampedStart;
        const int    newChars = static_cast<int>(KanaUtils::countUtf8Chars(forcedKana));
        if (canReplacePreeditRange(currentPreedit_,
                                   oldBytes,
                                   static_cast<size_t>(oldChars),
                                   forcedKana.size(),
                                   static_cast<size_t>(newChars))) {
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
            currentPreedit_.replace(bStart, oldBytes, forcedKana);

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
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();

    selectedIndex_ = 0;
    buildSegmentCandidateList(showCandidatePopup_);
    if (!currentCandidates_.empty() &&
        !isActionTriggerIndex(0)) {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word           = currentCandidates_[0].text;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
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

    const int addedChars = static_cast<int>(KanaUtils::countUtf8Chars(splitRes.kanaPart));
    if (!canReplacePreeditRange(currentPreedit_,
                                romajiByteLen,
                                static_cast<size_t>(removedChars),
                                splitRes.kanaPart.size(),
                                static_cast<size_t>(addedChars))) {
        return false;
    }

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
    charPos_ = std::max(0, charPos_ - removedChars + addedChars);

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
        runtime_, dualBufferView(), rawDisplay, charPos_, tempAsciiMode_);
}

InputIntent MokzSession::currentInputIntent() const {
    if (currentMode_ == ImeMode::SEGMENT_EDITING) {
        return evaluateSegmentEditIntent().intent;
    }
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
        runtime_, workspace_, currentPreedit_, emptyIntSet(), &dualView, &leftCtx);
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

    if (currentMode_ == ImeMode::SEGMENT_EDITING) {
        flushPendingInSegmentEditing();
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
    currentPreedit_ = truncatePreeditToLimit(preedit);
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
    const size_t addChars = KanaUtils::countUtf8Chars(s);
    if (!canAppendToPreedit(currentPreedit_, s.size(), addChars)) return;
    currentPreedit_ = KanaUtils::insertAtUtf8Char(currentPreedit_, charPos_, s);
    charPos_ += static_cast<int>(addChars);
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
    const size_t addChars = KanaUtils::countUtf8Chars(combinedKana);
    if (!canAppendToPreedit(currentPreedit_, combinedKana.size(), addChars)) return;
    dualBuffer_.insertUnitsAt(charPos_, units, extraFlags);
    insertConfirmedAtCursor(combinedKana);
}

void MokzSession::insertExplicitAsciiAtCursor(char c) {
    if (!canAppendToPreedit(currentPreedit_, 1u, 1u)) return;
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
        !currentCandidates_.empty() && selectedIndex_ >= 0 &&
        selectedIndex_ < static_cast<int>(currentCandidates_.size()) &&
        !currentCandidates_[static_cast<size_t>(selectedIndex_)].isAction();
    const std::string& chosen =
        hasSelectedCandidate ? currentCandidates_[static_cast<size_t>(selectedIndex_)].text : std::string();

    if (currentMode_ == ImeMode::INPUTTING) {
        display = makeInputtingDisplayText();
    } else if (currentMode_ == ImeMode::SEGMENT_EDITING) {
        display = makeSegmentEditingFullDisplay();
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
        if (!currentCandidates_.empty()) {
            const int idx = std::clamp(selectedIndex_, 0, static_cast<int>(currentCandidates_.size()) - 1);
            const std::string& chosen = currentCandidates_[static_cast<size_t>(idx)].text;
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
    } else if (currentMode_ == ImeMode::SEGMENT_EDITING) {
        // 状態 ε (SEGMENT_EDITING):
        // [leftSegments (Underline)] [editingSegment (Highlight)] [rightSegments (Underline)]
        // 縦棒キャレットは編集中文節内の正確な文字位置 (charPos / preeditCursorByte) へ同期する。
        for (const auto& seg : segEdit_.leftSegments) {
            out.preeditSegments.push_back({seg.word, PreeditStyle::Underline});
        }
        out.activeSegmentIndex = static_cast<int>(segEdit_.leftSegments.size());
        const IntentEvaluation editIntent = evaluateSegmentEditIntent();
        const std::string editSegText = segEdit_.fixedPrefix + editIntent.displayText;
        out.preeditSegments.push_back({editSegText, PreeditStyle::Highlight});
        for (const auto& seg : segEdit_.rightSegments) {
            out.preeditSegments.push_back({seg.word, PreeditStyle::Underline});
        }
        computeSegmentEditingCaret(out.charPos, out.preeditCursorByte);
    } else {
        // 状態 β・γ (CONVERT_STAGE2) 共通キャレット描画規則:
        // 長さ 0 の縦棒キャレット位置 (charPos / preeditCursorByte) は、
        // 状態 β（候補窓非表示）・状態 γ（候補窓表示）の双方で常にコンポジション全体の末尾（一番右端）へ配置する。
        // 選択中の文節 (focusedSegmentIndex_) は Highlight 属性のみで強調表示する。
        std::string chosen;
        if (!currentCandidates_.empty() &&
            selectedIndex_ >= 0 &&
            selectedIndex_ < static_cast<int>(currentCandidates_.size()) &&
            !currentCandidates_[static_cast<size_t>(selectedIndex_)].isAction()) {
            chosen = currentCandidates_[static_cast<size_t>(selectedIndex_)].text;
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

        out.charPos           = static_cast<int>(KanaUtils::countUtf8Chars(fullConverted));
        out.preeditCursorByte = static_cast<int>(fullConverted.size());
    }

    out.candidates.pageSize = capabilities_.pageSize;
    if (showCandidatePopup_ && !currentCandidates_.empty()) {
        out.candidates.visible       = true;
        out.candidates.selectedIndex = std::clamp(
            selectedIndex_, 0, static_cast<int>(currentCandidates_.size()) - 1);
        out.candidates.items.reserve(currentCandidates_.size());
        out.candidates.itemKinds.reserve(currentCandidates_.size());
        for (const auto& entry : currentCandidates_) {
            out.candidates.items.push_back(entry.text);
            out.candidates.itemKinds.push_back(entry.kind);
        }
    } else {
        out.candidates.visible       = false;
        out.candidates.selectedIndex = 0;
    }

    return out;
}

void MokzSession::updateInputtingSuggestions() {
    const std::string display = makeInputtingDisplayText();
    if (display.empty()) {
        currentCandidates_.clear();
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
        runtime_, workspace_, evalYomi, expandedPrefixes, rawInput_, emptyIntSet(),
        currentCandidates_, dualPtr, &leftCtx);

    selectedIndex_      = 0;
    showCandidatePopup_ = !currentCandidates_.empty();
}

int MokzSession::totalConvertedChars() const noexcept {
    int total = 0;
    for (const auto& seg : currentSegments_) {
        total += static_cast<int>(KanaUtils::countUtf8Chars(seg.word));
    }
    return total;
}

int MokzSession::cursorCharPos() const noexcept {
    if (currentMode_ == ImeMode::SEGMENT_EDITING) {
        int cp = 0;
        int cb = 0;
        computeSegmentEditingCaret(cp, cb);
        return cp;
    }
    if (currentMode_ != ImeMode::CONVERT_STAGE2 || currentSegments_.empty()) {
        return 0;
    }
    return totalConvertedChars();
}

void MokzSession::saveGammaBackup() {
    hasGammaBackup_          = true;
    gammaBackupFocusedIndex_ = focusedSegmentIndex_;
    gammaBackupSegments_     = currentSegments_;
}

void MokzSession::clearGammaBackup() {
    hasGammaBackup_          = false;
    gammaBackupFocusedIndex_ = 0;
    gammaBackupSegments_.clear();
}

bool MokzSession::restoreGammaBackup() {
    if (!hasGammaBackup_ || gammaBackupSegments_.empty()) {
        clearGammaBackup();
        return false;
    }
    currentSegments_     = gammaBackupSegments_;
    focusedSegmentIndex_ = std::clamp(
        gammaBackupFocusedIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    clearGammaBackup();
    return true;
}

void MokzSession::applySelectedCandidateToFocused() {
    if (currentSegments_.empty() || currentCandidates_.empty()) return;
    if (selectedIndex_ < 0 ||
        selectedIndex_ >= static_cast<int>(currentCandidates_.size())) {
        return;
    }
    if (isActionTriggerIndex(selectedIndex_)) return;

    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    const auto& chosen = currentCandidates_[static_cast<size_t>(selectedIndex_)];
    if (chosen.charLength > 0) {
        resegmentFromFocused(chosen.charLength, chosen.text);
    } else {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = chosen.text;
    }
    if (focusedSegmentIndex_ >= 0 &&
        focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = selectedIndex_;
    }
}

void MokzSession::enterGammaPopup() {
    if (currentSegments_.empty()) {
        focusedSegmentIndex_ = 0;
        showCandidatePopup_  = false;
        return;
    }
    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    saveGammaBackup();
    auto& targetSeg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
    const std::string savedWord = targetSeg.word;
    selectedIndex_ = 0;
    buildSegmentCandidateList(/*showPopup=*/true);
    const int matchIdx = findNormalCandidateIndex(savedWord);
    if (matchIdx >= 0) {
        selectedIndex_ = matchIdx;
    } else if (!currentCandidates_.empty()) {
        selectedIndex_ = std::clamp(
            targetSeg.candidateIndex, 0,
            static_cast<int>(currentCandidates_.size()) - 1);
    }
    targetSeg.candidateIndex = selectedIndex_;
    showCandidatePopup_      = !currentCandidates_.empty();
}

void MokzSession::moveGammaCandidateByColumnOrPage(bool moveRight) {
    if (!currentCandidates_.empty()) {
        const int count = static_cast<int>(currentCandidates_.size());
        const int cur   = std::clamp(selectedIndex_, 0, count - 1);
        const int delta = moveRight ? capabilities_.pageSize : -capabilities_.pageSize;
        selectedIndex_  = std::clamp(cur + delta, 0, count - 1);
        if (!isActionTriggerIndex(selectedIndex_)) {
            applySelectedCandidateToFocused();
        }
    }
    showCandidatePopup_ = !currentCandidates_.empty();
}

bool MokzSession::tryMoveGammaGridColumn(bool moveRight) {
    // Issue #29 / A-1: フロントエンドが複数列グリッドをサポートし実際に展開中である場合に限り
    // グリッド内の左右列移動を行う。1列リスト時および左端列での Left / 右端列での Right は false を返し、
    // 呼び出し側で選択候補反映＋前／次文節への直接移行 (γ -> β) を行う。
    if (!isGridColumnNavigationActive()) {
        return false;
    }
    const int count = static_cast<int>(currentCandidates_.size());
    const int sel   = std::clamp(selectedIndex_, 0, count - 1);

    const int rowsPerCol = capabilities_.pageSize;
    const int maxCols    = capabilities_.maxGridCols;
    const int gridCap    = rowsPerCol * maxCols;
    const int gridIndex  = sel / gridCap;
    const int gridStart  = gridIndex * gridCap;
    const int gridEnd    = std::min(gridStart + gridCap, count);
    const int pageCount  = gridEnd - gridStart;
    const int cols       = std::min(maxCols, (pageCount + rowsPerCol - 1) / rowsPerCol);
    const int localSel   = sel - gridStart;
    const int activeCol  = localSel / rowsPerCol;

    if (moveRight) {
        if (activeCol + 1 >= cols) {
            return false;
        }
        selectedIndex_ = std::min(sel + rowsPerCol, gridEnd - 1);
    } else {
        if (activeCol <= 0) {
            return false;
        }
        selectedIndex_ = std::max(sel - rowsPerCol, gridStart);
    }

    if (!isActionTriggerIndex(selectedIndex_)) {
        applySelectedCandidateToFocused();
    }
    showCandidatePopup_ = !currentCandidates_.empty();
    return true;
}

void MokzSession::enterSegmentEditingFromStage2() {
    // Issue #39: 状態 β / γ で選択中の文節に対し BackSpace が押された場合、
    // γ なら候補窓を閉じ、削除開始前の全状態をロールバック用に退避した上で、
    // 選択中文節の表示文字列から末尾 1 文字を直接削除して専用状態 ε (SEGMENT_EDITING) へ移行する。
    // 単一文節で全文字削除してコンポジション全体が空になった場合のみ IDLE へ戻る。
    if (currentSegments_.empty()) {
        showCandidatePopup_  = false;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        clearGammaBackup();
        const int totalBefore = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        if (totalBefore > 0) {
            KanaUtils::eraseUtf8CharAt(currentPreedit_, totalBefore - 1);
            dualBuffer_.eraseCharAt(totalBefore - 1);
            rawInput_.assign(dualBuffer_.rawAscii().data(), dualBuffer_.rawAscii().size());
        }
        if (currentPreedit_.empty()) {
            resetInternal();
        }
        return;
    }

    const int segCount = static_cast<int>(currentSegments_.size());
    const int idx      = std::clamp(focusedSegmentIndex_, 0, segCount - 1);

    // 1. 削除開始前の元状態（β / γ）を完全退避
    segEdit_.clear();
    segEdit_.hasRollback                     = true;
    segEdit_.rollbackPopup                   = showCandidatePopup_;
    segEdit_.rollbackSingleKanji             = singleKanjiExpanded_;
    segEdit_.rollbackFocused                 = idx;
    segEdit_.rollbackSelected                = selectedIndex_;
    segEdit_.rollbackPreedit                 = currentPreedit_;
    segEdit_.rollbackRawInput                = rawInput_;
    segEdit_.rollbackDual                    = dualBuffer_;
    segEdit_.rollbackSegments                = currentSegments_;
    segEdit_.rollbackCandidates              = currentCandidates_;
    segEdit_.rollbackPreSingleKanjiWord      = preSingleKanjiWord_;
    segEdit_.rollbackHasGammaBackup          = hasGammaBackup_;
    segEdit_.rollbackGammaBackupFocusedIndex = gammaBackupFocusedIndex_;
    segEdit_.rollbackGammaBackupSegments     = gammaBackupSegments_;

    // 現在画面に表示されている選択文節の確定表記を取得
    std::string displayedWord = currentSegments_[static_cast<size_t>(idx)].word;
    if (!currentCandidates_.empty() &&
        selectedIndex_ >= 0 &&
        selectedIndex_ < static_cast<int>(currentCandidates_.size()) &&
        !currentCandidates_[static_cast<size_t>(selectedIndex_)].isAction()) {
        displayedWord = currentCandidates_[static_cast<size_t>(selectedIndex_)].text;
    }

    // 2. 3 分割モデルの構築（leftSegments / editingSegment / rightSegments）
    const int totalPreChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    const auto& focusedSeg  = currentSegments_[static_cast<size_t>(idx)];
    const int safeStart     = std::clamp(focusedSeg.startChar, 0, totalPreChars);
    const int safeEnd       = std::clamp(focusedSeg.endChar, safeStart, totalPreChars);

    segEdit_.leftSegments.reserve(static_cast<size_t>(idx));
    for (int i = 0; i < idx; ++i) {
        segEdit_.leftSegments.push_back(currentSegments_[static_cast<size_t>(i)]);
    }
    segEdit_.leftYomi = KanaUtils::substrByUtf8Char(currentPreedit_, 0, safeStart);
    segEdit_.leftDual = sliceDualBuffer(dualBuffer_, 0, safeStart);

    segEdit_.rightSegments.reserve(static_cast<size_t>(segCount - idx - 1));
    for (int i = idx + 1; i < segCount; ++i) {
        segEdit_.rightSegments.push_back(currentSegments_[static_cast<size_t>(i)]);
    }
    segEdit_.rightYomi = (safeEnd < totalPreChars)
                             ? KanaUtils::substrByUtf8Char(currentPreedit_, safeEnd, totalPreChars - safeEnd)
                             : std::string();
    segEdit_.rightDual = sliceDualBuffer(dualBuffer_, safeEnd, totalPreChars);

    // 3. 選択文節の表示文字列から末尾 1 文字を直接削除（ひらがな読みへ戻さず・一括全消ししない）
    const int oldWordChars = static_cast<int>(KanaUtils::countUtf8Chars(displayedWord));
    segEdit_.fixedPrefix   = displayedWord;
    if (oldWordChars > 0) {
        KanaUtils::eraseUtf8CharAt(segEdit_.fixedPrefix, oldWordChars - 1);
    }

    segEdit_.remainingPrefixYomi = focusedSeg.yomi;
    const int oldYomiChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.remainingPrefixYomi));
    if (oldWordChars <= 1) {
        segEdit_.remainingPrefixYomi.clear();
    } else if (oldYomiChars > 1) {
        KanaUtils::eraseUtf8CharAt(segEdit_.remainingPrefixYomi, oldYomiChars - 1);
    }

    segEdit_.editPreedit.clear();
    segEdit_.editRawInput.clear();
    segEdit_.editDual.clear();
    segEdit_.cursorInSeg = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));

    // 単一文節で全文字削除してコンポジション全体が空になった場合のみ IDLE へ戻る
    if (segEdit_.leftSegments.empty() && segEdit_.rightSegments.empty() &&
        segEdit_.fixedPrefix.empty()) {
        resetInternal();
        return;
    }

    // 4. 候補窓を閉じ、専用モード ε (SEGMENT_EDITING) へ移行
    showCandidatePopup_  = false;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();
    clearGammaBackup();
    currentCandidates_.clear();
    selectedIndex_       = 0;
    tempAsciiMode_       = false;
    romajiConverter_.clear();
    focusedSegmentIndex_ = idx;
    currentMode_         = ImeMode::SEGMENT_EDITING;
}

void MokzSession::rollbackSegmentEditing() {
    if (!segEdit_.hasRollback || segEdit_.rollbackSegments.empty()) {
        resetInternal();
        return;
    }

    currentPreedit_          = std::move(segEdit_.rollbackPreedit);
    rawInput_                = std::move(segEdit_.rollbackRawInput);
    dualBuffer_              = std::move(segEdit_.rollbackDual);
    currentSegments_         = std::move(segEdit_.rollbackSegments);
    currentCandidates_       = std::move(segEdit_.rollbackCandidates);
    focusedSegmentIndex_     = std::clamp(segEdit_.rollbackFocused, 0,
                                          static_cast<int>(currentSegments_.size()) - 1);
    selectedIndex_           = currentCandidates_.empty()
                                   ? 0
                                   : std::clamp(segEdit_.rollbackSelected, 0,
                                                static_cast<int>(currentCandidates_.size()) - 1);
    showCandidatePopup_      = segEdit_.rollbackPopup && !currentCandidates_.empty();
    singleKanjiExpanded_     = segEdit_.rollbackSingleKanji && showCandidatePopup_;
    preSingleKanjiWord_      = std::move(segEdit_.rollbackPreSingleKanjiWord);
    hasGammaBackup_          = segEdit_.rollbackHasGammaBackup;
    gammaBackupFocusedIndex_ = segEdit_.rollbackGammaBackupFocusedIndex;
    gammaBackupSegments_     = std::move(segEdit_.rollbackGammaBackupSegments);

    romajiConverter_.clear();
    tempAsciiMode_ = false;
    charPos_       = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    currentMode_   = ImeMode::CONVERT_STAGE2;
    segEdit_.clear();
}

void MokzSession::flushPendingInSegmentEditing() {
    const auto units = romajiConverter_.flushWithUnits();
    if (!units.empty()) {
        insertUnitsInSegmentEditing(units);
    }
}

void MokzSession::ensureEditInsertionBoundary() {
    const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    if (segEdit_.cursorInSeg >= fixedChars) {
        return;
    }
    const int splitPos   = std::clamp(segEdit_.cursorInSeg, 0, fixedChars);
    const size_t splitByte = KanaUtils::charIndexToByteOffset(segEdit_.fixedPrefix, splitPos);
    const std::string tail = segEdit_.fixedPrefix.substr(splitByte);
    segEdit_.fixedPrefix.resize(splitByte);
    if (!tail.empty()) {
        segEdit_.editPreedit.insert(0, tail);
        insertPlainUtf8IntoDual(segEdit_.editDual, 0, tail);
    }
    segEdit_.remainingPrefixYomi.clear();
    segEdit_.cursorInSeg = splitPos;
}

bool MokzSession::canAppendInSegmentEditing(size_t addBytes, size_t addChars) const noexcept {
    size_t totalBytes = segEdit_.fixedPrefix.size() + segEdit_.editPreedit.size();
    size_t totalChars = KanaUtils::countUtf8Chars(segEdit_.fixedPrefix) +
                        KanaUtils::countUtf8Chars(segEdit_.editPreedit);
    for (const auto& s : segEdit_.leftSegments) {
        totalBytes += s.word.size();
        totalChars += KanaUtils::countUtf8Chars(s.word);
    }
    for (const auto& s : segEdit_.rightSegments) {
        totalBytes += s.word.size();
        totalChars += KanaUtils::countUtf8Chars(s.word);
    }
    if (addBytes > kMaxPreeditBytes || totalBytes > kMaxPreeditBytes - addBytes) {
        return false;
    }
    if (addChars > kMaxPreeditChars || totalChars > kMaxPreeditChars - addChars) {
        return false;
    }
    return true;
}

void MokzSession::insertUnitsInSegmentEditing(const std::vector<RomajiConverter::EmittedUnit>& units,
                                              uint8_t extraFlags) {
    if (units.empty()) return;
    std::string combinedKana;
    for (const auto& u : units) {
        combinedKana += u.kana;
    }
    if (combinedKana.empty()) return;
    const size_t addChars = KanaUtils::countUtf8Chars(combinedKana);
    if (!canAppendInSegmentEditing(combinedKana.size(), addChars)) return;

    ensureEditInsertionBoundary();
    const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int editPos    = std::clamp(segEdit_.cursorInSeg - fixedChars, 0, editChars);

    segEdit_.editDual.insertUnitsAt(editPos, units, extraFlags);
    segEdit_.editPreedit = KanaUtils::insertAtUtf8Char(segEdit_.editPreedit, editPos, combinedKana);
    segEdit_.cursorInSeg = fixedChars + editPos + static_cast<int>(addChars);
}

void MokzSession::insertExplicitAsciiInSegmentEditing(char c) {
    if (!canAppendInSegmentEditing(1u, 1u)) return;
    ensureEditInsertionBoundary();
    const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int editPos    = std::clamp(segEdit_.cursorInSeg - fixedChars, 0, editChars);

    segEdit_.editDual.insertExplicitAsciiAt(editPos, c);
    const char buf[2] = {c, '\0'};
    segEdit_.editPreedit = KanaUtils::insertAtUtf8Char(segEdit_.editPreedit, editPos, std::string_view(buf, 1));
    segEdit_.cursorInSeg = fixedChars + editPos + 1;
}

bool MokzSession::tryPromotePunctuationInSegmentEditing(char nextAscii) {
    const bool nextIsAlphaNum = InputIntentEvaluator::isAsciiAlphaNum(nextAscii);
    const bool nextIsDigit    = (nextAscii >= '0' && nextAscii <= '9');
    const int fixedChars      = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    const int editPos         = segEdit_.cursorInSeg - fixedChars;
    if (!nextIsAlphaNum || !romajiConverter_.pending().empty() || editPos < 2) {
        return false;
    }

    const int punctIdx = editPos - 1;
    const int prevIdx  = editPos - 2;
    const std::string punctChar = KanaUtils::substrByUtf8Char(segEdit_.editPreedit, punctIdx, 1);
    char promoted = 0;
    if (punctChar == "。" &&
        segEdit_.editDual.rawSliceForKanaRange(static_cast<size_t>(punctIdx), static_cast<size_t>(editPos)) == ".") {
        promoted = '.';
    } else if (punctChar == "、" &&
               nextIsDigit &&
               segEdit_.editDual.rawSliceForKanaRange(static_cast<size_t>(punctIdx), static_cast<size_t>(editPos)) == ",") {
        promoted = ',';
    } else {
        return false;
    }

    const std::string prevChar = KanaUtils::substrByUtf8Char(segEdit_.editPreedit, prevIdx, 1);
    if (prevChar.size() != 1) return false;
    const bool prevOk = (promoted == '.')
                            ? InputIntentEvaluator::isAsciiAlphaNum(prevChar[0])
                            : (prevChar[0] >= '0' && prevChar[0] <= '9');
    if (!prevOk) return false;

    const size_t byteStart = KanaUtils::charIndexToByteOffset(segEdit_.editPreedit, punctIdx);
    const size_t byteEnd   = KanaUtils::charIndexToByteOffset(segEdit_.editPreedit, editPos);
    const std::string sym(1, promoted);
    segEdit_.editPreedit.replace(byteStart, byteEnd - byteStart, sym);
    segEdit_.editDual.replaceCharRange(punctIdx, editPos, {{sym, sym, false}});
    return true;
}

void MokzSession::reabsorbTrailingRomajiInSegmentEditing() {
    const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    const int editPos    = segEdit_.cursorInSeg - fixedChars;
    if (tempAsciiMode_ || !romajiConverter_.pending().empty() || editPos <= 0) {
        return;
    }
    const size_t cursorByte = KanaUtils::charIndexToByteOffset(segEdit_.editPreedit, editPos);
    if (cursorByte == 0) return;

    size_t maxAscii = 0;
    while (maxAscii < 3 && maxAscii < cursorByte) {
        const char ch = segEdit_.editPreedit[cursorByte - 1 - maxAscii];
        if (ch >= 'a' && ch <= 'z') {
            ++maxAscii;
        } else {
            break;
        }
    }
    if (maxAscii == 0) return;

    for (size_t len = maxAscii; len >= 1; --len) {
        const size_t startByte = cursorByte - len;
        if (startByte > 0) {
            const unsigned char before = static_cast<unsigned char>(segEdit_.editPreedit[startByte - 1]);
            if ((before & 0x80u) == 0u) continue;
        }
        const std::string_view candidate(segEdit_.editPreedit.data() + startByte, len);
        if (romajiConverter_.isValidPendingPrefix(candidate)) {
            const int eraseStart = editPos - static_cast<int>(len);
            const std::string rawCand(
                segEdit_.editDual.rawSliceForKanaRange(static_cast<size_t>(eraseStart),
                                                       static_cast<size_t>(editPos)));
            romajiConverter_.setPending(candidate, rawCand);
            segEdit_.editDual.eraseCharRange(eraseStart, editPos);
            segEdit_.editPreedit.erase(startByte, len);
            segEdit_.cursorInSeg -= static_cast<int>(len);
            return;
        }
    }
}

bool MokzSession::tryAutoSplitTempAsciiInSegmentEditing() {
    const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    const int editPos    = segEdit_.cursorInSeg - fixedChars;
    if (!tempAsciiMode_ || editPos <= 0) {
        return false;
    }
    const size_t cursorByte = KanaUtils::charIndexToByteOffset(segEdit_.editPreedit, editPos);
    if (cursorByte < 4 || cursorByte > segEdit_.editPreedit.size()) {
        return false;
    }

    size_t tokenStart = cursorByte;
    while (tokenStart > 0) {
        const unsigned char c = static_cast<unsigned char>(segEdit_.editPreedit[tokenStart - 1]);
        if (c >= 0x21u && c <= 0x7Eu) {
            --tokenStart;
        } else {
            break;
        }
    }
    const std::string_view token(segEdit_.editPreedit.data() + tokenStart, cursorByte - tokenStart);
    if (token.size() < 4) return false;

    EnglishJapaneseSplitter::SplitResult splitRes;
    if (!EnglishJapaneseSplitter::splitMixedToken(token, runtime_, workspace_, splitRes, true)) {
        return false;
    }

    const size_t romajiByteStart = tokenStart + splitRes.splitByteOffset;
    const size_t romajiByteLen   = cursorByte - romajiByteStart;
    if (romajiByteLen == 0) return false;

    const std::string romajiSlice(token.substr(splitRes.splitByteOffset));
    const int removedChars     = static_cast<int>(romajiByteLen);
    const int replaceStartChar = std::max(0, editPos - removedChars);
    const int replaceEndChar   = editPos;
    const int addedChars       = static_cast<int>(KanaUtils::countUtf8Chars(splitRes.kanaPart));

    if (splitRes.kanaPart.size() > romajiByteLen || addedChars > removedChars) {
        const size_t extraBytes = splitRes.kanaPart.size() > romajiByteLen
                                      ? (splitRes.kanaPart.size() - romajiByteLen)
                                      : 0u;
        const size_t extraChars = addedChars > removedChars
                                      ? static_cast<size_t>(addedChars - removedChars)
                                      : 0u;
        if (!canAppendInSegmentEditing(extraBytes, extraChars)) {
            return false;
        }
    }

    auto splitUnits = DualInputBuffer::convertAsciiToUnits(romajiSlice);
    std::string rebuiltKana;
    for (const auto& u : splitUnits) rebuiltKana += u.kana;
    if (rebuiltKana != splitRes.kanaPart) {
        splitUnits.clear();
        splitUnits.push_back({splitRes.kanaPart, romajiSlice, false});
    }
    segEdit_.editDual.replaceCharRange(replaceStartChar, replaceEndChar, splitUnits);
    segEdit_.editPreedit.replace(romajiByteStart, romajiByteLen, splitRes.kanaPart);
    segEdit_.cursorInSeg = fixedChars + std::max(0, editPos - removedChars + addedChars);
    tempAsciiMode_       = false;
    romajiConverter_.clear();
    return true;
}

std::string MokzSession::makeSegmentEditRawDisplay() const {
    const std::string& pending = romajiConverter_.pending();
    if (pending.empty()) return segEdit_.editPreedit;
    const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int editPos    = std::clamp(segEdit_.cursorInSeg - fixedChars, 0, editChars);
    return KanaUtils::insertAtUtf8Char(segEdit_.editPreedit, editPos, pending);
}

IntentEvaluation MokzSession::evaluateSegmentEditIntent() const {
    const std::string rawDisplay = makeSegmentEditRawDisplay();
    if (rawDisplay.empty() || tempAsciiMode_) {
        IntentEvaluation res{};
        res.displayText = rawDisplay;
        return res;
    }
    const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int editPos    = std::clamp(segEdit_.cursorInSeg - fixedChars, 0, editChars);
    const DualBufferView editDv =
        segEdit_.editDual.view(romajiConverter_.pending(), romajiConverter_.pendingRaw());
    return InputIntentEvaluator::evaluate(runtime_, editDv, rawDisplay, editPos, tempAsciiMode_);
}

std::string MokzSession::makeSegmentEditingFullDisplay() const {
    std::string full;
    for (const auto& seg : segEdit_.leftSegments) {
        full += seg.word;
    }
    full += segEdit_.fixedPrefix;
    full += evaluateSegmentEditIntent().displayText;
    for (const auto& seg : segEdit_.rightSegments) {
        full += seg.word;
    }
    return full;
}

void MokzSession::computeSegmentEditingCaret(int& outCharPos, int& outCursorByte) const {
    int leftChars    = 0;
    size_t leftBytes = 0;
    for (const auto& seg : segEdit_.leftSegments) {
        leftChars += static_cast<int>(KanaUtils::countUtf8Chars(seg.word));
        leftBytes += seg.word.size();
    }

    const int fixedChars        = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
    const int editChars         = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int clampedCursor     = std::clamp(segEdit_.cursorInSeg, 0, fixedChars + editChars);
    const IntentEvaluation eval = evaluateSegmentEditIntent();

    int caretInSegChars    = 0;
    size_t caretInSegBytes = 0;
    if ((eval.intent == InputIntent::LikelyEnglish ||
         eval.intent == InputIntent::MixedEnJaPreview) &&
        !eval.displayText.empty()) {
        caretInSegChars = fixedChars + static_cast<int>(KanaUtils::countUtf8Chars(eval.displayText));
        caretInSegBytes = segEdit_.fixedPrefix.size() + eval.displayText.size();
    } else if (clampedCursor <= fixedChars) {
        caretInSegChars = clampedCursor;
        caretInSegBytes = KanaUtils::charIndexToByteOffset(segEdit_.fixedPrefix, clampedCursor);
    } else {
        const int editPos          = clampedCursor - fixedChars;
        const std::string& pending = romajiConverter_.pending();
        caretInSegChars = fixedChars + editPos + static_cast<int>(KanaUtils::countUtf8Chars(pending));
        caretInSegBytes = segEdit_.fixedPrefix.size() +
                          KanaUtils::charIndexToByteOffset(segEdit_.editPreedit, editPos) +
                          pending.size();
    }

    outCharPos    = leftChars + caretInSegChars;
    outCursorByte = static_cast<int>(leftBytes + caretInSegBytes);
}

std::string MokzSession::commitSegmentEditing() {
    const IntentEvaluation editIntent = evaluateSegmentEditIntent();
    std::string editCommitted;
    if (!tempAsciiMode_ &&
        (editIntent.intent == InputIntent::LikelyEnglish ||
         editIntent.intent == InputIntent::MixedEnJaPreview) &&
        !editIntent.displayText.empty()) {
        editCommitted = editIntent.displayText;
        romajiConverter_.clear();
    } else {
        flushPendingInSegmentEditing();
        editCommitted = segEdit_.editPreedit;
    }

    std::string commitStr;
    for (const auto& seg : segEdit_.leftSegments) {
        commitStr += seg.word;
    }
    commitStr += segEdit_.fixedPrefix;
    commitStr += editCommitted;
    for (const auto& seg : segEdit_.rightSegments) {
        commitStr += seg.word;
    }

    leftContext_.appendCommitted(commitStr, &runtime_.stage1());
    resetInternal();
    return commitStr;
}

void MokzSession::reconvertSegmentEditingToGamma() {
    // Issue #39: 状態 ε での Space / Tab 再変換 (ε -> γ)。
    // 1. 未確定ローマ字フラッシュ（単独識別子保護含む）
    if (!tempAsciiMode_ && (!segEdit_.editPreedit.empty() || !romajiConverter_.pending().empty())) {
        const DualBufferView dv =
            segEdit_.editDual.view(romajiConverter_.pending(), romajiConverter_.pendingRaw());
        bool allFromRaw = (dv.kanaCharCount() > 0 || !dv.pendingRawAscii().empty());
        for (size_t i = 0; i < dv.kanaCharCount(); ++i) {
            if (dv.metaAt(i).raw_start == dv.metaAt(i).raw_end) {
                allFromRaw = false;
                break;
            }
        }
        if (allFromRaw) {
            std::string fullRaw;
            fullRaw.reserve(dv.rawAscii().size() + dv.pendingRawAscii().size());
            fullRaw.append(dv.rawAscii());
            fullRaw.append(dv.pendingRawAscii());
            if (InputIntentEvaluator::isPureAsciiPrintable(fullRaw) &&
                !InputIntentEvaluator::hasUnenclosedAsciiPunct(fullRaw) &&
                InputIntentEvaluator::isIdentifierLike(fullRaw) &&
                !InputIntentEvaluator::hasTrailingJapaneseRomajiRoom(runtime_, fullRaw)) {
                romajiConverter_.clear();
                segEdit_.editPreedit = std::move(fullRaw);
                segEdit_.editDual.assignPlainText(segEdit_.editPreedit);
            }
        }
    }
    tempAsciiMode_ = false;
    flushPendingInSegmentEditing();

    // 2. 再変換対象（新規追記分 + rightSegments）の構築
    const bool hasAddedOrRight = !segEdit_.editPreedit.empty() || !segEdit_.rightYomi.empty();

    std::string     reconvYomi;
    DualInputBuffer reconvDual;
    bool            keepFixedPrefixSeg = !segEdit_.fixedPrefix.empty();

    if (hasAddedOrRight) {
        reconvYomi = segEdit_.editPreedit + segEdit_.rightYomi;
        reconvDual = segEdit_.editDual;
        appendDualBuffer(reconvDual, segEdit_.rightDual);
    } else if (!segEdit_.remainingPrefixYomi.empty()) {
        // 追記ゼロ＆右文節空（例: 「今日は」-> BS -> 「今日」-> Space）: 削り残り読みを再変換して γ 展開 (#28 互換)
        reconvYomi = segEdit_.remainingPrefixYomi;
        reconvDual.assignPlainText(reconvYomi);
        keepFixedPrefixSeg = false;
    } else if (!segEdit_.leftSegments.empty()) {
        // 右文節空かつ編集中文節も空: leftSegments のみで状態 γ へ復帰
        currentPreedit_      = segEdit_.leftYomi;
        dualBuffer_          = std::move(segEdit_.leftDual);
        rawInput_.assign(dualBuffer_.rawAscii().data(), dualBuffer_.rawAscii().size());
        currentSegments_     = std::move(segEdit_.leftSegments);
        focusedSegmentIndex_ = static_cast<int>(currentSegments_.size()) - 1;
        charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        selectedIndex_       = 0;
        stage1FromPending_   = false;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        clearGammaBackup();
        currentMode_         = ImeMode::CONVERT_STAGE2;
        segEdit_.clear();
        enterGammaPopup();
        return;
    } else {
        resetInternal();
        return;
    }

    // 3. LeftContext を既存文脈＋leftSegments＋固定プレフィックスで合成して Viterbi + RerankerV2 へ渡す
    LeftContextBuffer reconvLeftCtx = leftContext_;
    for (const auto& seg : segEdit_.leftSegments) {
        reconvLeftCtx.appendCommitted(seg.word, &runtime_.stage1());
    }
    if (keepFixedPrefixSeg) {
        reconvLeftCtx.appendCommitted(segEdit_.fixedPrefix, &runtime_.stage1());
    }
    const hp_ime::LeftContextView reconvLeftCtxView = reconvLeftCtx.makeView(&runtime_.stage1());
    const DualBufferView reconvDualView             = reconvDual.view();

    auto reconvSegs = ViterbiEngine::convertToSegments(
        runtime_, workspace_, reconvYomi, emptyIntSet(), &reconvDualView, &reconvLeftCtxView);
    if (reconvSegs.empty()) {
        const int reconvChars = static_cast<int>(KanaUtils::countUtf8Chars(reconvYomi));
        if (reconvChars > 0) {
            std::string bestWord = reconvYomi;
            const auto decayExact = runtime_.history().getDecayExact(reconvYomi);
            if (!decayExact.empty()) {
                bestWord = decayExact.front();
            } else {
                const auto commitExact = runtime_.history().getCommitExact(reconvYomi);
                if (!commitExact.empty()) {
                    bestWord = commitExact.front();
                } else {
                    std::string primaryNum = NumberConverter::primarySurfaceForSegment(reconvYomi);
                    if (!primaryNum.empty()) {
                        bestWord = std::move(primaryNum);
                    }
                }
            }
            reconvSegs.push_back(ViterbiSegment{
                0, reconvChars, std::move(bestWord), reconvYomi, reconvYomi, ""
            });
        }
    }

    // 4. [leftSegments] + [fixedPrefix(任意)] + [reconvSegs] を新しい STAGE2 文節配列へ結合
    std::string newPreedit     = segEdit_.leftYomi;
    DualInputBuffer newDual    = std::move(segEdit_.leftDual);
    std::vector<ViterbiSegment> newSegments;
    newSegments.reserve(segEdit_.leftSegments.size() + (keepFixedPrefixSeg ? 1u : 0u) + reconvSegs.size());
    for (auto& lseg : segEdit_.leftSegments) {
        newSegments.push_back(std::move(lseg));
    }

    int curOffset = static_cast<int>(KanaUtils::countUtf8Chars(newPreedit));
    if (keepFixedPrefixSeg) {
        const int prefChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
        newPreedit += segEdit_.fixedPrefix;
        insertPlainUtf8IntoDual(newDual, static_cast<int>(newDual.kanaCharCount()), segEdit_.fixedPrefix);
        newSegments.push_back(ViterbiSegment{
            curOffset, curOffset + prefChars,
            segEdit_.fixedPrefix, segEdit_.fixedPrefix, segEdit_.fixedPrefix, "", 0, false
        });
        curOffset += prefChars;
    }

    const int firstReconvIdx = static_cast<int>(newSegments.size());
    newPreedit += reconvYomi;
    appendDualBuffer(newDual, reconvDual);
    for (auto& rseg : reconvSegs) {
        rseg.startChar     += curOffset;
        rseg.endChar       += curOffset;
        rseg.candidateIndex = 0;
        newSegments.push_back(std::move(rseg));
    }

    currentPreedit_      = std::move(newPreedit);
    dualBuffer_          = std::move(newDual);
    rawInput_.assign(dualBuffer_.rawAscii().data(), dualBuffer_.rawAscii().size());
    currentSegments_     = std::move(newSegments);
    focusedSegmentIndex_ = currentSegments_.empty()
                               ? 0
                               : std::clamp(firstReconvIdx, 0, static_cast<int>(currentSegments_.size()) - 1);
    charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    selectedIndex_       = 0;
    stage1FromPending_   = false;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();
    clearGammaBackup();
    segEdit_.clear();

    currentMode_ = ImeMode::CONVERT_STAGE2;
    enterGammaPopup();
}

void MokzSession::closeGammaPopupToBeta(int segmentDelta) {
    if (currentSegments_.empty()) {
        showCandidatePopup_  = false;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        clearGammaBackup();
        return;
    }

    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    if (selectedIndex_ >= 0 &&
        selectedIndex_ < static_cast<int>(currentCandidates_.size()) &&
        !isActionTriggerIndex(selectedIndex_)) {
        applySelectedCandidateToFocused();
    }

    showCandidatePopup_  = false;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();
    clearGammaBackup();

    const int newFocused = std::clamp(
        focusedSegmentIndex_ + segmentDelta,
        0,
        static_cast<int>(currentSegments_.size()) - 1);
    const bool moved = (newFocused != focusedSegmentIndex_);
    focusedSegmentIndex_ = newFocused;

    auto& targetSeg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
    const std::string savedWord = targetSeg.word;
    if (moved || currentCandidates_.empty()) {
        selectedIndex_ = 0;
        buildSegmentCandidateList(/*showPopup=*/false);
    }
    const int matchIdx = findNormalCandidateIndex(savedWord);
    if (matchIdx >= 0) {
        selectedIndex_ = matchIdx;
    } else if (!currentCandidates_.empty()) {
        selectedIndex_ = std::clamp(
            targetSeg.candidateIndex, 0,
            static_cast<int>(currentCandidates_.size()) - 1);
    }
    targetSeg.candidateIndex = selectedIndex_;
    charPos_                 = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
}

void MokzSession::reconvertInStage2() {
    if (currentPreedit_.empty()) {
        resetInternal();
        return;
    }

    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    charPos_ = totalChars;

    currentSegments_ = segmentCurrentPreedit();
    if (currentSegments_.empty()) {
        currentCandidates_.clear();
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
    buildSegmentCandidateList(showCandidatePopup_);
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
        return;
    }

    if (chosenCharLen <= 0) {
        activeSeg.startChar = segStart;
        activeSeg.endChar   = std::clamp(activeSeg.endChar, segStart, totalChars);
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
    activeSeg.yomi      = KanaUtils::substrByUtf8Char(currentPreedit_, segStart, safeLen);
    activeSeg.stemYomi  = activeSeg.yomi;
    activeSeg.suffixWord.clear();

    if (newEnd >= totalChars) {
        if (static_cast<int>(currentSegments_.size()) > focusedSegmentIndex_ + 1) {
            currentSegments_.resize(static_cast<size_t>(focusedSegmentIndex_ + 1));
        }
        return;
    }

    // Issue #25: [0, newEnd) は確定済みのため、残余 [newEnd, totalChars) のみを
    // BOS 起点で独立再分割し、新文節境界（newEnd）で前の文節と再合流したり
    // 境界文字が脱落したりするのを防ぐ（英語 DualBufferView のスライスも維持）。
    std::vector<ViterbiSegment> updated;
    updated.reserve(currentSegments_.size() + 2);
    for (int i = 0; i <= focusedSegmentIndex_; ++i) {
        updated.push_back(currentSegments_[static_cast<size_t>(i)]);
    }

    const int tailChars = totalChars - newEnd;
    const std::string tailYomi =
        KanaUtils::substrByUtf8Char(currentPreedit_, newEnd, tailChars);
    const DualBufferView fullDual = dualBufferView();
    DualBufferView tailDualView;
    const DualBufferView* tailDualPtr = nullptr;
    if (fullDual.metaData() != nullptr &&
        fullDual.kanaCharCount() == static_cast<size_t>(totalChars) &&
        newEnd < totalChars) {
        tailDualView = DualBufferView(
            tailYomi,
            fullDual.rawAscii(),
            fullDual.metaData() + static_cast<size_t>(newEnd),
            static_cast<size_t>(tailChars));
        tailDualPtr = &tailDualView;
    }

    auto tailSegments = ViterbiEngine::convertToSegments(
        runtime_, workspace_, tailYomi, emptyIntSet(), tailDualPtr, nullptr);
    if (tailSegments.empty()) {
        updated.push_back({newEnd, totalChars, tailYomi, tailYomi, tailYomi, ""});
    } else {
        int coveredEnd = newEnd;
        for (auto& tseg : tailSegments) {
            tseg.startChar += newEnd;
            tseg.endChar   += newEnd;
            coveredEnd = std::max(coveredEnd, tseg.endChar);
            updated.push_back(std::move(tseg));
        }
        if (coveredEnd < totalChars) {
            const std::string restYomi =
                KanaUtils::substrByUtf8Char(currentPreedit_, coveredEnd, totalChars - coveredEnd);
            updated.push_back({coveredEnd, totalChars, restYomi, restYomi, restYomi, ""});
        }
    }
    currentSegments_ = std::move(updated);
}

void MokzSession::buildSegmentCandidateList(bool showPopup) {
    if (currentSegments_.empty()) return;
    const DualBufferView dualView = dualBufferView();
    const hp_ime::LeftContextView leftCtx = leftContextView();
    CandidateBuilder::buildConversionCandidatesDynamic(
        runtime_, workspace_, currentPreedit_, rawInput_, currentSegments_,
        focusedSegmentIndex_, currentCandidates_, &dualView, &leftCtx);
    showCandidatePopup_ = showPopup && !currentCandidates_.empty();
}

void MokzSession::cancelConversionToInputting() {
    currentSegments_.clear();
    currentCandidates_.clear();
    clearGammaBackup();
    focusedSegmentIndex_ = 0;
    selectedIndex_       = 0;
    stage1FromPending_   = false;
    singleKanjiExpanded_ = false;
    showCandidatePopup_  = false;
    preSingleKanjiWord_.clear();
    segEdit_.clear();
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
    currentCandidates_.clear();
    clearGammaBackup();
    focusedSegmentIndex_ = 0;
    selectedIndex_       = 0;
    charPos_             = 0;
    showCandidatePopup_  = false;
    tempAsciiMode_       = false;
    stage1FromPending_   = false;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();
    segEdit_.clear();
    currentMode_         = ImeMode::INPUTTING;
}

void MokzSession::enterTempAsciiWithUppercase(char c) {
    // Issue #8 (MS-IME 準拠):
    // Shift + 大文字入力時は直前の日本語文を確定せず未確定のまま保持し、
    // 確定・キャンセルされるまで一時英語入力モード（tempAsciiMode_ = true）へ完全に切り替える。
    if (currentMode_ == ImeMode::CONVERT_STAGE1 || currentMode_ == ImeMode::CONVERT_STAGE2) {
        std::string preserved = makeDisplayedTextForCommit();
        currentSegments_.clear();
        currentCandidates_.clear();
        clearGammaBackup();
        focusedSegmentIndex_ = 0;
        selectedIndex_       = 0;
        stage1FromPending_   = false;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        segEdit_.clear();
        showCandidatePopup_  = false;
        romajiConverter_.clear();

        currentMode_    = ImeMode::INPUTTING;
        currentPreedit_ = truncatePreeditToLimit(preserved);
        dualBuffer_.assignPlainText(currentPreedit_);
        charPos_        = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    } else {
        // S-5: INPUTTING 英語プレビュー中（例: "linux" + Shift+P）は flushPendingAtCursor() の前に
        // 現在の英語表示テキストを実体化し、"りぬxP" へ巻き戻らないよう保護する。
        if (!tempAsciiMode_ && (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
            const IntentEvaluation curIntent = evaluateCurrentIntent();
            const std::string rawDisplay     = makeRawInputtingDisplayText();
            if ((curIntent.intent == InputIntent::LikelyEnglish ||
                 curIntent.intent == InputIntent::MixedEnJaPreview) &&
                !curIntent.displayText.empty() &&
                curIntent.displayText != rawDisplay) {
                romajiConverter_.clear();
                currentPreedit_ = truncatePreeditToLimit(curIntent.displayText);
                dualBuffer_.assignPlainText(currentPreedit_);
                charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
            }
        }
        flushPendingAtCursor();
        currentCandidates_.clear();
        showCandidatePopup_ = false;
        selectedIndex_      = 0;
    }

    if (canAppendToPreedit(currentPreedit_, 1u, 1u)) {
        insertExplicitAsciiAtCursor(c);
        appendRawInputBounded(rawInput_, c);
    }
    tempAsciiMode_ = true;
}

void MokzSession::startViterbiConversion() {
    // Issue #24: 単独識別子（main.cpp / mokz_core 等、末尾日本語戻り目余地なし）を
    // Space で α -> β 変換する際は、句読点 '.' で分断されないよう生識別子表記を保持してから変換する。
    if (!tempAsciiMode_) {
        const DualBufferView dv = dualBufferView();
        bool allFromRaw = (dv.kanaCharCount() > 0 || !dv.pendingRawAscii().empty());
        for (size_t i = 0; i < dv.kanaCharCount(); ++i) {
            if (dv.metaAt(i).raw_start == dv.metaAt(i).raw_end) {
                allFromRaw = false;
                break;
            }
        }
        if (allFromRaw) {
            std::string fullRaw;
            fullRaw.reserve(dv.rawAscii().size() + dv.pendingRawAscii().size());
            fullRaw.append(dv.rawAscii());
            fullRaw.append(dv.pendingRawAscii());
            if (InputIntentEvaluator::isPureAsciiPrintable(fullRaw) &&
                !InputIntentEvaluator::hasUnenclosedAsciiPunct(fullRaw) &&
                InputIntentEvaluator::isIdentifierLike(fullRaw) &&
                !InputIntentEvaluator::hasTrailingJapaneseRomajiRoom(runtime_, fullRaw)) {
                romajiConverter_.clear();
                currentPreedit_ = std::move(fullRaw);
                dualBuffer_.assignPlainText(currentPreedit_);
                charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
            }
        }
    }
    tempAsciiMode_ = false;
    flushPendingAtCursor();
    currentSegments_.clear();
    currentCandidates_.clear();
    focusedSegmentIndex_ = 0;
    selectedIndex_       = 0;
    stage1FromPending_   = false;
    singleKanjiExpanded_ = false;
    showCandidatePopup_  = false;
    preSingleKanjiWord_.clear();
    segEdit_.clear();

    currentSegments_ = segmentCurrentPreedit();
    if (!currentSegments_.empty()) {
        // 全セグメントの候補選択インデックスを必ず 0（1番目の最良候補）へ初期化する
        for (auto& seg : currentSegments_) {
            seg.candidateIndex = 0;
        }
        // 状態 β: 一括変換フェーズ:
        // 初回 Space 押下直後は候補ウィンドウを開かず (showCandidatePopup_ = false)、
        // 先頭文節 (index = 0) を強調表示し、縦棒キャレットをコンポジション全体末尾へ配置する。
        charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        focusedSegmentIndex_ = 0;
        selectedIndex_       = 0;
        stage1FromPending_   = false;
        clearGammaBackup();
        currentMode_         = ImeMode::CONVERT_STAGE2;
        buildSegmentCandidateList(/*showPopup=*/false);
        selectedIndex_ = 0;
        if (!currentCandidates_.empty() && !isActionTriggerIndex(0)) {
            currentSegments_[0].word           = currentCandidates_[0].text;
            currentSegments_[0].candidateIndex = 0;
        }
        showCandidatePopup_  = false;
    }
}

std::string MokzSession::commitStage1Selection() {
    const bool wasPending = stage1FromPending_ || !romajiConverter_.pending().empty();
    flushPendingAtCursor();
    std::string yomi = currentPreedit_;
    std::string chosen = (!currentCandidates_.empty() && selectedIndex_ >= 0 &&
                          selectedIndex_ < static_cast<int>(currentCandidates_.size()) &&
                          !currentCandidates_[static_cast<size_t>(selectedIndex_)].isAction())
                             ? currentCandidates_[static_cast<size_t>(selectedIndex_)].text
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

    const std::string chosen = (!currentCandidates_.empty() && selectedIndex_ >= 0 &&
                                selectedIndex_ < static_cast<int>(currentCandidates_.size()) &&
                                !currentCandidates_[static_cast<size_t>(selectedIndex_)].isAction())
                                   ? currentCandidates_[static_cast<size_t>(selectedIndex_)].text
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
        runtime_.history().recordCommit(currentPreedit_, chosen);
        leftContext_.appendCommitted(chosen, &runtime_.stage1());
        resetInternal();
        return chosen;
    }

    currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = chosen;
    std::string commitStr;
    for (size_t i = 0; i < currentSegments_.size(); ++i) {
        const auto& seg = currentSegments_[i];
        commitStr += seg.word;
        learnSegment(seg);
    }
    leftContext_.appendCommitted(commitStr, &runtime_.stage1());
    resetInternal();
    return commitStr;
}

SessionOutput MokzSession::selectCandidate(int index) {
    if (index < 0 || index >= static_cast<int>(currentCandidates_.size())) {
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
        // S-1: CONVERT_STAGE2 で別区切り候補（文節長違い）をマウスクリック確定した際も
        // resegmentFromFocused() を確実に適用し、後続文節の文字重複・誤学習を防ぐ。
        if (currentMode_ == ImeMode::CONVERT_STAGE2 && !isActionTriggerIndex(selectedIndex_)) {
            applySelectedCandidateToFocused();
        }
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

MokzSession::ResolvedKeyAction MokzSession::resolveKeyAction(const KeyEvent& ev) const noexcept {
    ResolvedKeyAction res{};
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
    if (isShiftUppercaseLetter) {
        res.shiftUppercaseChar = static_cast<char>(
            (ev.ascii >= 'a' && ev.ascii <= 'z') ? (ev.ascii - 'a' + 'A') : ev.ascii);
    }

    // Issue #14: 単体数字キーでの候補番号選択を廃止し、Tab+1..9 同時押し限定とする
    if (hasTab && !hasCtrl && !hasAlt && !hasShift && isPrintable &&
        ev.ascii >= '1' && ev.ascii <= '9') {
        res.digitSelectIndex = static_cast<int>(ev.ascii - '1');
    }

    const bool isPurgeKey    = isPurgeKeyEvent(ev);
    const bool hasText       = !currentPreedit_.empty() || !romajiConverter_.pending().empty();
    const bool hasCandidates = !currentCandidates_.empty();

    if (isFnKey && !hasCtrl && !hasAlt && (hasText || currentMode_ == ImeMode::SEGMENT_EDITING)) {
        res.kind  = KeyActionKind::FnConvert;
        res.fnKey = fnKey;
        return res;
    }

    if (currentMode_ == ImeMode::INPUTTING) {
        if (isPurgeKey && hasCandidates) {
            res.kind = KeyActionKind::InputtingPurge;
            return res;
        }
        if (isBackSpace && !hasCtrl && !hasAlt) {
            res.kind = hasText ? KeyActionKind::InputtingBackSpace : KeyActionKind::PassThrough;
            return res;
        }
        if (isDelete) {
            res.kind = hasText ? KeyActionKind::InputtingDelete : KeyActionKind::PassThrough;
            return res;
        }
        if ((isLeft || isRight) && !hasCtrl && !hasAlt) {
            res.kind = hasComposition() ? KeyActionKind::InputtingMoveCaret : KeyActionKind::PassThrough;
            return res;
        }
        if (tempAsciiMode_ && hasText) {
            if (isSpace && !hasCtrl && !hasAlt) {
                res.kind = KeyActionKind::InputtingTempAsciiSpace;
            } else if (isEnter && !hasCtrl && !hasAlt) {
                res.kind = KeyActionKind::InputtingTempAsciiEnter;
            } else if (isEscape && !hasCtrl && !hasAlt) {
                res.kind = KeyActionKind::InputtingTempAsciiEscape;
            } else if (isShiftUppercaseLetter) {
                res.kind = KeyActionKind::InputtingTempAsciiShiftUpper;
            } else if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
                res.kind = KeyActionKind::InputtingTempAsciiPrintable;
            } else if ((isTab || isUp || isDown || isPageUp || isPageDown) &&
                       !hasCtrl && !hasAlt) {
                // S-5: 一時英数入力中の Tab / 上下 / PageUp / PageDown のホストアプリ漏洩を防止
                res.kind = KeyActionKind::InputtingTempAsciiNoOp;
            }
            return res;
        }
        if (res.digitSelectIndex >= 0 && showCandidatePopup_ && hasCandidates) {
            res.kind = KeyActionKind::InputtingDigitSelect;
            return res;
        }
        if (isTab && !hasCtrl && !hasAlt && hasText) {
            res.kind = KeyActionKind::InputtingEnterStage1Tab;
            return res;
        }
        if ((isDown || isPageDown) && !hasCtrl && !hasAlt && hasCandidates) {
            res.kind = KeyActionKind::InputtingEnterStage1DownOrPageDown;
            return res;
        }
        if (isSpace && !hasCtrl && !hasAlt && !hasText) {
            res.kind = KeyActionKind::IdleSpace;
            return res;
        }
        if (isSpace && !hasCtrl && !hasAlt && hasText) {
            res.kind = KeyActionKind::InputtingStartConversion;
            return res;
        }
        if (isEnter && !hasCtrl && !hasAlt) {
            res.kind = hasText ? KeyActionKind::InputtingEnter : KeyActionKind::IdleEnterClearContext;
            return res;
        }
        if (isEscape && !hasCtrl && !hasAlt) {
            res.kind = hasText ? KeyActionKind::InputtingEscape : KeyActionKind::PassThrough;
            return res;
        }
        if (isShiftUppercaseLetter) {
            res.kind = KeyActionKind::InputtingShiftUpper;
            return res;
        }
        if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
            res.kind = KeyActionKind::InputtingPrintable;
            return res;
        }
        return res;
    }

    if (currentMode_ == ImeMode::CONVERT_STAGE1) {
        if (isPurgeKey && hasCandidates) {
            res.kind = KeyActionKind::Stage1Purge;
        } else if (res.digitSelectIndex >= 0 && hasCandidates) {
            res.kind = KeyActionKind::Stage1DigitSelect;
        } else if ((isPageDown || isPageUp) && !hasCtrl && !hasAlt && hasCandidates) {
            res.kind = KeyActionKind::Stage1PageMove;
        } else if (isBackSpace && !hasShift && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage1BackSpace;
        } else if (isSpace && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage1StartConversion;
        } else if (((isTab && !hasShift) || isDown) && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage1NextCandidate;
        } else if (((isTab && hasShift) || isUp) && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage1PrevCandidate;
        } else if ((isLeft || isRight) && !hasShift && !hasCtrl && !hasAlt &&
                   isGridColumnNavigationActive()) {
            res.kind = KeyActionKind::Stage1GridMove;
        } else if ((isEnter || (isRight && !hasShift)) && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage1Commit;
        } else if (isEscape && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage1Escape;
        } else if (isShiftUppercaseLetter) {
            res.kind = KeyActionKind::Stage1ShiftUpper;
        } else if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
            res.kind = KeyActionKind::Stage1PrintableCommitAndStart;
        } else if ((isLeft || isRight || isDelete) && !hasCtrl && !hasAlt) {
            // S-5: STAGE1 非グリッド時の Left / Delete / Shift+矢印のホストアプリ漏洩を防止
            res.kind = KeyActionKind::Stage1NoOp;
        }
        return res;
    }

    if (currentMode_ == ImeMode::CONVERT_STAGE2) {
        const bool hasSegments = !currentSegments_.empty();
        // S-3: 候補窓表示中（状態 γ）でのみ履歴パージを許可し、状態 β での誤パージを防ぐ
        if (showCandidatePopup_ && isPurgeKey && hasCandidates) {
            res.kind = KeyActionKind::Stage2Purge;
        } else if (showCandidatePopup_ && res.digitSelectIndex >= 0 && hasCandidates) {
            res.kind = KeyActionKind::Stage2DigitSelect;
        } else if ((isPageDown || isPageUp) && !hasCtrl && !hasAlt && hasCandidates) {
            res.kind = KeyActionKind::Stage2PageMove;
        } else if (isBackSpace && !hasShift && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage2BackSpace;
        } else if (isDelete) {
            res.kind = KeyActionKind::Stage2Delete;
        } else if ((isLeft || isRight) && hasShift && !hasCtrl && !hasAlt && hasSegments) {
            res.kind = KeyActionKind::Stage2ResizeSegment;
        } else if ((isLeft || isRight) && !hasShift && !hasCtrl && !hasAlt && hasSegments) {
            res.kind = KeyActionKind::Stage2HorizontalMove;
        } else if (((isTab && !hasShift) || isSpace || isDown) && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage2NextCandidate;
        } else if (((isTab && hasShift) || isUp) && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage2PrevCandidate;
        } else if (isEnter && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage2Enter;
        } else if (isEscape && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::Stage2Escape;
        } else if (isShiftUppercaseLetter) {
            res.kind = KeyActionKind::Stage2ShiftUpper;
        } else if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
            res.kind = KeyActionKind::Stage2PrintableCommitAndStart;
        }
        return res;
    }

    if (currentMode_ == ImeMode::SEGMENT_EDITING) {
        // Issue #39: 状態 ε (SEGMENT_EDITING) の純粋キー判定。
        // wouldConsume() と handleSegmentEditingKey() が単一ソースを共有し、未処理キー漏洩を防ぐ。
        if (isBackSpace && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::SegmentEditingBackSpace;
        } else if (isDelete) {
            res.kind = KeyActionKind::SegmentEditingDelete;
        } else if ((isLeft || isRight) && !hasShift && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::SegmentEditingMoveCaret;
        } else if ((isSpace || isTab) && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::SegmentEditingReconvert;
        } else if (isEnter && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::SegmentEditingEnter;
        } else if (isEscape && !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::SegmentEditingEscape;
        } else if (isShiftUppercaseLetter) {
            res.kind = KeyActionKind::SegmentEditingShiftUpper;
        } else if (!hasCtrl && !hasAlt && !hasTab && isPrintable) {
            res.kind = KeyActionKind::SegmentEditingPrintable;
        } else if ((isUp || isDown || isPageUp || isPageDown || isLeft || isRight) &&
                   !hasCtrl && !hasAlt) {
            res.kind = KeyActionKind::SegmentEditingNoOp;
        }
        return res;
    }

    return res;
}

bool MokzSession::wouldConsume(const KeyEvent& ev) const noexcept {
    return resolveKeyAction(ev).consumed();
}

SessionOutput MokzSession::handleFnKey(FnKey fnKey) {
    tempAsciiMode_ = false;
    if (currentMode_ == ImeMode::SEGMENT_EDITING) {
        flushPendingInSegmentEditing();
        const bool isKanaFn = (fnKey == FnKey::F6 || fnKey == FnKey::F7 || fnKey == FnKey::F8);
        auto convertFnText = [&](const std::string& srcText, const std::string& srcRaw) -> std::string {
            auto& scratch = workspace_.fallback();
            std::string base = srcText;
            if (isKanaFn && KanaUtils::hasAsciiAlpha(srcText)) {
                const size_t n = RomajiConverter::convertAsciiToKanaFixed(
                    srcText, scratch.kanaBuf, FallbackScratch::kBufCap);
                if (n > 0) base.assign(scratch.kanaBuf, n);
            }
            if (fnKey == FnKey::F6) return base;
            if (fnKey == FnKey::F7) {
                const size_t n = KanaUtils::toFullWidthKatakanaFixed(
                    base, scratch.kataBuf, FallbackScratch::kBufCap);
                return std::string(scratch.kataBuf, n);
            }
            if (fnKey == FnKey::F8) {
                const size_t n = KanaUtils::toHalfWidthKanaFixed(
                    base, scratch.halfKataBuf, FallbackScratch::kBufCap);
                return std::string(scratch.halfKataBuf, n);
            }
            return KanaUtils::applyFnConversion(base, srcRaw, fnKey);
        };
        if (!segEdit_.editPreedit.empty()) {
            const std::string srcRaw = !segEdit_.editDual.rawAscii().empty()
                                           ? segEdit_.editDual.rawAscii()
                                           : segEdit_.editRawInput;
            segEdit_.editPreedit = convertFnText(segEdit_.editPreedit, srcRaw);
            segEdit_.editDual.assignPlainText(segEdit_.editPreedit);
        } else if (!segEdit_.remainingPrefixYomi.empty()) {
            segEdit_.fixedPrefix = convertFnText(
                segEdit_.remainingPrefixYomi, KanaUtils::kanaToRomaji(segEdit_.remainingPrefixYomi));
        }
        segEdit_.cursorInSeg = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix) +
                                                KanaUtils::countUtf8Chars(segEdit_.editPreedit));
        return snapshot(true);
    }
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
        charPos_             = totalChars;

        currentCandidates_.clear();
        currentCandidates_.push_back(CandidateEntry{converted, CandidateKind::Normal, totalChars, true});
        selectedIndex_       = 0;
        stage1FromPending_   = false;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        showCandidatePopup_  = false;
        currentMode_         = ImeMode::CONVERT_STAGE2;
        return snapshot(true);
    }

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
    const bool keepPopup              = showCandidatePopup_;
    const bool wasSingleKanjiExpanded = singleKanjiExpanded_;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();

    if (wasSingleKanjiExpanded) {
        // 単漢字展開中に F6..F10 が押された場合、単漢字一覧の残留を防ぎ通常候補一覧へ戻す
        buildSegmentCandidateList(keepPopup);
    }

    const int  segLen      = std::max(1, seg.endChar - seg.startChar);
    const bool isWhole     = (currentSegments_.size() <= 1);
    const int  existingIdx = findNormalCandidateIndex(converted);
    if (existingIdx >= 0) {
        currentCandidates_.erase(currentCandidates_.begin() + existingIdx);
    }
    // S-2: 既存候補（別区切り候補等）の charLength / isWhole を上書き破壊せず、
    // 先頭挿入する Fn 変換結果にのみ現在文節長を付与する。
    currentCandidates_.insert(
        currentCandidates_.begin(),
        CandidateEntry{converted, CandidateKind::Normal, segLen, isWhole});
    selectedIndex_      = 0;
    showCandidatePopup_ = keepPopup && !currentCandidates_.empty();
    return snapshot(true);
}

SessionOutput MokzSession::handleTempAsciiKey(const KeyEvent& ev, const ResolvedKeyAction& action) {
    // 一時英語入力モード（Issue #8 / #9 / #24）:
    // Shift+大文字押下中の一時英数モードでは未確定文字列として英数字・記号を保持し、
    // Enter 確定・Esc キャンセル・日英境界検出（UIwo -> UIを 等）で日本語へ自動復帰する。
    // Space 押下時は Issue #24 に従い半角スペース確定にせず、必ず α -> β（一括変換）へ遷移する。
    switch (action.kind) {
    case KeyActionKind::InputtingTempAsciiSpace:
        startViterbiConversion();
        return snapshot(true);

    case KeyActionKind::InputtingTempAsciiEnter: {
        flushPendingAtCursor();
        std::string commitStr = currentPreedit_;
        leftContext_.appendCommitted(commitStr, &runtime_.stage1());
        resetInternal(); // 確定と同時に tempAsciiMode_ = false で日本語へ自動復帰
        return snapshot(true, std::move(commitStr));
    }

    case KeyActionKind::InputtingTempAsciiEscape:
        resetInternal();
        return snapshot(true);

    case KeyActionKind::InputtingTempAsciiShiftUpper:
        if (canAppendToPreedit(currentPreedit_, 1u, 1u)) {
            insertExplicitAsciiAtCursor(action.shiftUppercaseChar);
            appendRawInputBounded(rawInput_, action.shiftUppercaseChar);
        }
        return snapshot(true);

    case KeyActionKind::InputtingTempAsciiPrintable: {
        if (!canAppendToPreedit(currentPreedit_, 1u, 1u)) {
            return snapshot(true);
        }
        if (ev.ascii == '.') {
            // Issue #17: '.' は一旦 '。' として保持し、直後に英数字が続いた場合のみ半角 '.' へ昇格する
            appendRawInputBounded(rawInput_, ev.ascii);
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
            appendRawInputBounded(rawInput_, ev.ascii);
            insertUnitsAtCursor({{"、", ",", false}}, FLAG_NONE);
            if (!prevIsDigit) {
                tempAsciiMode_ = false;
                updateInputtingSuggestions();
            }
            return snapshot(true);
        }
        (void)tryPromotePrecedingAsciiPunctuation(ev.ascii);
        insertExplicitAsciiAtCursor(ev.ascii);
        appendRawInputBounded(rawInput_, ev.ascii);
        if (ev.ascii >= 'a' && ev.ascii <= 'z') {
            // Issue #9: Shift+大文字起点の英語部分＋後続日本語ローマ字の境界を自動判別
            (void)tryAutoSplitTempAsciiToJapanese();
        }
        return snapshot(true);
    }

    case KeyActionKind::InputtingTempAsciiNoOp:
        return snapshot(true);

    default:
        return snapshot(false);
    }
}

SessionOutput MokzSession::handleInputtingKey(const KeyEvent& ev, const ResolvedKeyAction& action) {
    if (tempAsciiMode_ && currentPreedit_.empty() && romajiConverter_.pending().empty()) {
        tempAsciiMode_ = false;
    }

    switch (action.kind) {
    case KeyActionKind::InputtingPurge:
        if (!currentCandidates_[0].isAction()) {
            runtime_.history().purgeWord(currentCandidates_[0].text);
        }
        updateInputtingSuggestions();
        return snapshot(true);

    case KeyActionKind::InputtingBackSpace:
        if (!romajiConverter_.pending().empty()) {
            if (!rawInput_.empty()) rawInput_.pop_back();
            romajiConverter_.backspace();
        } else if (!currentPreedit_.empty()) {
            if (!rawInput_.empty()) rawInput_.pop_back();
            if (charPos_ > 0) {
                KanaUtils::eraseUtf8CharAt(currentPreedit_, charPos_ - 1);
                dualBuffer_.eraseCharAt(charPos_ - 1);
                --charPos_;
                if (!tempAsciiMode_) {
                    reabsorbTrailingRomajiPrefix();
                }
            }
        }
        if (currentPreedit_.empty() && romajiConverter_.pending().empty()) {
            resetInternal();
        } else if (!tempAsciiMode_) {
            updateInputtingSuggestions();
        }
        return snapshot(true);

    case KeyActionKind::InputtingDelete: {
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

    case KeyActionKind::InputtingMoveCaret: {
        // Issue #24: 局所英語プレビュー表示中（"Linux" / "Linuxを" / "きょうLinux" 等）に
        // Left/Right で 1 文字キャレット移動した際も表示文字列が崩れないよう実体化してから移動する
        if (!tempAsciiMode_) {
            const IntentEvaluation intentEval = evaluateCurrentIntent();
            const std::string rawDisp = makeRawInputtingDisplayText();
            if ((intentEval.intent == InputIntent::LikelyEnglish ||
                 intentEval.intent == InputIntent::MixedEnJaPreview) &&
                !intentEval.displayText.empty() &&
                intentEval.displayText != rawDisp) {
                romajiConverter_.clear();
                currentPreedit_ = intentEval.displayText;
                dualBuffer_.assignPlainText(currentPreedit_);
                charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
            }
        }
        flushPendingAtCursor();
        const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        charPos_ = std::clamp(charPos_ + (ev.code == KeyCode::Right ? 1 : -1), 0, totalChars);
        if (!tempAsciiMode_) {
            updateInputtingSuggestions();
        }
        return snapshot(true);
    }

    case KeyActionKind::InputtingDigitSelect: {
        const int pageSize   = capabilities_.pageSize;
        const int pageOffset = (selectedIndex_ / pageSize) * pageSize;
        const int targetIdx  = pageOffset + action.digitSelectIndex;
        if (action.digitSelectIndex < pageSize &&
            targetIdx < static_cast<int>(currentCandidates_.size())) {
            selectedIndex_ = targetIdx;
            return snapshot(true, commitStage1Selection());
        }
        return snapshot(true);
    }

    case KeyActionKind::InputtingEnterStage1Tab:
        tempAsciiMode_     = false;
        stage1FromPending_ = !romajiConverter_.pending().empty() && romajiConverter_.pending() != "n";
        if (currentCandidates_.empty()) {
            flushPendingAtCursor();
            updateInputtingSuggestions();
        } else if (!romajiConverter_.pending().empty() && !stage1FromPending_) {
            flushPendingAtCursor();
        }
        if (!currentCandidates_.empty()) {
            currentMode_        = ImeMode::CONVERT_STAGE1;
            const int n         = static_cast<int>(currentCandidates_.size());
            selectedIndex_      = ev.hasShift() ? (n - 1) : 0;
            showCandidatePopup_ = true;
        }
        return snapshot(true);

    case KeyActionKind::InputtingEnterStage1DownOrPageDown: {
        tempAsciiMode_     = false;
        stage1FromPending_ = !romajiConverter_.pending().empty() && romajiConverter_.pending() != "n";
        if (!romajiConverter_.pending().empty() && !stage1FromPending_) {
            flushPendingAtCursor();
        }
        currentMode_        = ImeMode::CONVERT_STAGE1;
        showCandidatePopup_ = true;
        const int n = static_cast<int>(currentCandidates_.size());
        selectedIndex_ = (ev.code == KeyCode::Down)
                             ? ((n > 1) ? 1 : 0)
                             : std::min(capabilities_.pageSize, n - 1);
        return snapshot(true);
    }

    case KeyActionKind::IdleSpace: {
        // Issue #23: JSIME（MS-IME）モード未確定なし（IDLE）状態の Space 処理
        std::string spaceStr = ev.hasShift() ? std::string(" ") : std::string("\xE3\x80\x80");
        leftContext_.appendCommitted(spaceStr, &runtime_.stage1());
        return snapshot(true, std::move(spaceStr));
    }

    case KeyActionKind::InputtingStartConversion:
        // Issue #24 (状態 α -> β 遷移)
        startViterbiConversion();
        return snapshot(true);

    case KeyActionKind::InputtingEnter: {
        const IntentEvaluation intentEval = evaluateCurrentIntent();
        tempAsciiMode_ = false;
        if ((intentEval.intent == InputIntent::LikelyEnglish ||
             intentEval.intent == InputIntent::MixedEnJaPreview) &&
            !intentEval.displayText.empty()) {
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

    case KeyActionKind::InputtingEscape:
        resetInternal();
        return snapshot(true);

    case KeyActionKind::InputtingShiftUpper:
        enterTempAsciiWithUppercase(action.shiftUppercaseChar);
        return snapshot(true);

    case KeyActionKind::InputtingPrintable: {
        // I-4: 未確定バッファ上限到達時は入力を安全に拒否し、メモリ無制限増加を防止する
        if (!canAppendToPreedit(currentPreedit_, 1u, 1u)) {
            return snapshot(true);
        }
        // Issue #17: 直前が '。' / '、' かつ前後が英数字で挟まれる場合は半角 '.' / ',' へ昇格
        (void)tryPromotePrecedingAsciiPunctuation(ev.ascii);

        // 記号保護ルール: LikelyEnglish 状態でのコード記号 (/ _ - ( ) :) は半角 ASCII のまま連結
        const bool isCodeSymbol =
            (ev.ascii == '/' || ev.ascii == '_' || ev.ascii == '-' ||
             ev.ascii == '(' || ev.ascii == ')' || ev.ascii == ':');
        if (isCodeSymbol && (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
            const IntentEvaluation curIntent = evaluateCurrentIntent();
            if (curIntent.intent == InputIntent::LikelyEnglish) {
                flushPendingAtCursor();
                appendRawInputBounded(rawInput_, ev.ascii);
                const std::string sym(1, ev.ascii);
                insertUnitsAtCursor({{sym, sym, false}}, FLAG_NONE);
                updateInputtingSuggestions();
                return snapshot(true);
            }
        }
        appendRawInputBounded(rawInput_, ev.ascii);
        auto res = romajiConverter_.feedWithUnits(ev.ascii);
        if (!res.units.empty()) {
            insertUnitsAtCursor(res.units);
        }
        updateInputtingSuggestions();
        return snapshot(true);
    }

    default:
        return snapshot(false);
    }
}

SessionOutput MokzSession::handleStage1Key(const KeyEvent& ev, const ResolvedKeyAction& action) {
    switch (action.kind) {
    case KeyActionKind::Stage1Purge: {
        const int delIdx = std::clamp(selectedIndex_, 0, static_cast<int>(currentCandidates_.size()) - 1);
        if (!currentCandidates_[static_cast<size_t>(delIdx)].isAction()) {
            runtime_.history().purgeWord(currentCandidates_[static_cast<size_t>(delIdx)].text);
            currentCandidates_.erase(currentCandidates_.begin() + delIdx);
        }
        if (currentCandidates_.empty()) {
            currentMode_       = ImeMode::INPUTTING;
            stage1FromPending_ = false;
            updateInputtingSuggestions();
        } else {
            selectedIndex_ = std::clamp(delIdx, 0, static_cast<int>(currentCandidates_.size()) - 1);
        }
        return snapshot(true);
    }

    case KeyActionKind::Stage1DigitSelect: {
        const int pageSize   = capabilities_.pageSize;
        const int pageOffset = (selectedIndex_ / pageSize) * pageSize;
        const int targetIdx  = pageOffset + action.digitSelectIndex;
        if (action.digitSelectIndex < pageSize &&
            targetIdx < static_cast<int>(currentCandidates_.size())) {
            selectedIndex_ = targetIdx;
            return snapshot(true, commitStage1Selection());
        }
        return snapshot(true);
    }

    case KeyActionKind::Stage1PageMove: {
        const int delta = (ev.code == KeyCode::PageDown) ? capabilities_.pageSize : -capabilities_.pageSize;
        selectedIndex_  = std::clamp(
            selectedIndex_ + delta, 0, static_cast<int>(currentCandidates_.size()) - 1);
        return snapshot(true);
    }

    case KeyActionKind::Stage1BackSpace: {
        // 予測候補選択中の確定前 BackSpace: 表示中の選択文字列の末尾 1 文字を削除してその場で確定する
        std::string committed = makeDisplayedTextForCommit();
        KanaUtils::popBackUtf8(committed);
        leftContext_.appendCommitted(committed, &runtime_.stage1());
        resetInternal();
        return snapshot(true, std::move(committed));
    }

    case KeyActionKind::Stage1StartConversion:
        startViterbiConversion();
        return snapshot(true);

    case KeyActionKind::Stage1NextCandidate:
        if (!currentCandidates_.empty()) {
            selectedIndex_ = (selectedIndex_ + 1) % static_cast<int>(currentCandidates_.size());
        }
        return snapshot(true);

    case KeyActionKind::Stage1PrevCandidate:
        if (!currentCandidates_.empty()) {
            const int n    = static_cast<int>(currentCandidates_.size());
            selectedIndex_ = (selectedIndex_ - 1 + n) % n;
        }
        return snapshot(true);

    case KeyActionKind::Stage1GridMove: {
        const int count = static_cast<int>(currentCandidates_.size());
        const int delta = (ev.code == KeyCode::Right) ? capabilities_.pageSize : -capabilities_.pageSize;
        selectedIndex_  = std::clamp(selectedIndex_ + delta, 0, count - 1);
        return snapshot(true);
    }

    case KeyActionKind::Stage1Commit:
        return snapshot(true, commitStage1Selection());

    case KeyActionKind::Stage1Escape:
        cancelConversionToInputting();
        return snapshot(true);

    case KeyActionKind::Stage1ShiftUpper:
        enterTempAsciiWithUppercase(action.shiftUppercaseChar);
        return snapshot(true);

    case KeyActionKind::Stage1PrintableCommitAndStart: {
        std::string committed = commitStage1Selection();
        rawInput_ += ev.ascii;
        auto res = romajiConverter_.feedWithUnits(ev.ascii);
        if (!res.units.empty()) {
            insertUnitsAtCursor(res.units);
        }
        updateInputtingSuggestions();
        return snapshot(true, std::move(committed));
    }

    case KeyActionKind::Stage1NoOp:
        return snapshot(true);

    default:
        return snapshot(false);
    }
}

void MokzSession::resizeFocusedSegmentInStage2(bool expand) {
    if (currentSegments_.empty()) return;

    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    auto& seg            = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    const int newEnd     = seg.endChar + (expand ? 1 : -1);

    // S-4: 伸縮不成立の端操作では singleKanjiExpanded_ / preSingleKanjiWord_ / 候補一覧を破壊しない
    if (newEnd <= seg.startChar || newEnd > totalChars) {
        return;
    }

    const bool keepPopup = showCandidatePopup_;
    singleKanjiExpanded_ = false;
    preSingleKanjiWord_.clear();

    seg.endChar       = newEnd;
    seg.yomi          = KanaUtils::substrByUtf8Char(currentPreedit_, seg.startChar, newEnd - seg.startChar);
    seg.stemYomi      = seg.yomi;
    seg.suffixWord.clear();
    seg.word.clear();
    seg.isEnglishNode = false;

    currentSegments_.resize(static_cast<size_t>(focusedSegmentIndex_ + 1));
    if (newEnd < totalChars) {
        const int tailChars = totalChars - newEnd;
        const std::string restYomi =
            KanaUtils::substrByUtf8Char(currentPreedit_, newEnd, tailChars);
        // S-4: 後続再分割でも英語生 ASCII 情報 (tailDualPtr) を欠落させず引き継ぐ
        const DualBufferView fullDual = dualBufferView();
        DualBufferView tailDualView;
        const DualBufferView* tailDualPtr = nullptr;
        if (fullDual.metaData() != nullptr &&
            fullDual.kanaCharCount() == static_cast<size_t>(totalChars)) {
            tailDualView = DualBufferView(
                restYomi,
                fullDual.rawAscii(),
                fullDual.metaData() + static_cast<size_t>(newEnd),
                static_cast<size_t>(tailChars));
            tailDualPtr = &tailDualView;
        }
        auto restSegments = ViterbiEngine::convertToSegments(
            runtime_, workspace_, restYomi, emptyIntSet(), tailDualPtr, nullptr);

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

    selectedIndex_ = 0;
    buildSegmentCandidateList(keepPopup);

    if (!currentCandidates_.empty() && !isActionTriggerIndex(0)) {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word           = currentCandidates_[0].text;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    } else {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word =
            currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].yomi;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    }
    showCandidatePopup_ = keepPopup && !currentCandidates_.empty();
    if (showCandidatePopup_) {
        saveGammaBackup();
    } else {
        clearGammaBackup();
    }
    charPos_ = totalChars;
}

void MokzSession::cancelSingleKanjiOrGammaInStage2() {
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
        if (!currentCandidates_.empty() &&
            focusedSegmentIndex_ >= 0 &&
            focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
            auto& seg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
            const int matchIdx = findNormalCandidateIndex(seg.word);
            selectedIndex_ = (matchIdx >= 0) ? matchIdx : 0;
            if (!isActionTriggerIndex(selectedIndex_)) {
                seg.word           = currentCandidates_[static_cast<size_t>(selectedIndex_)].text;
                seg.candidateIndex = selectedIndex_;
            }
        }
        return;
    }

    // 状態 γ (showCandidatePopup_): 候補変更（別区切り再分割含む）を取り消してポップを閉じ β へ戻る（γ -> β）
    if (showCandidatePopup_) {
        (void)restoreGammaBackup();
        showCandidatePopup_  = false;
        singleKanjiExpanded_ = false;
        preSingleKanjiWord_.clear();
        if (!currentSegments_.empty()) {
            focusedSegmentIndex_ = std::clamp(
                focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
            auto& seg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
            const std::string restoredWord = seg.word;
            selectedIndex_ = 0;
            buildSegmentCandidateList(/*showPopup=*/false);
            const int matchIdx = findNormalCandidateIndex(restoredWord);
            if (matchIdx >= 0) {
                selectedIndex_ = matchIdx;
            } else if (!currentCandidates_.empty()) {
                selectedIndex_ = std::clamp(
                    seg.candidateIndex, 0, static_cast<int>(currentCandidates_.size()) - 1);
            }
            seg.candidateIndex = selectedIndex_;
        }
        return;
    }

    // 状態 β (!showCandidatePopup_): 変換を解いて未変換状態 α へ戻る（β -> α）
    charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    cancelConversionToInputting();
}

SessionOutput MokzSession::handleStage2Key(const KeyEvent& ev, const ResolvedKeyAction& action) {
    switch (action.kind) {
    case KeyActionKind::Stage2Purge: {
        // S-3: 候補窓表示中（状態 γ）かつ通常候補のみをパージ対象とし、
        // 削除後もアクション項目（単漢字... 等）が本文へ反映されないよう最寄りの通常候補へ安全移動する。
        if (!showCandidatePopup_ || currentCandidates_.empty()) {
            return snapshot(false);
        }
        const int delIdx = std::clamp(selectedIndex_, 0, static_cast<int>(currentCandidates_.size()) - 1);
        if (currentCandidates_[static_cast<size_t>(delIdx)].isAction()) {
            return snapshot(true);
        }
        runtime_.history().purgeWord(currentCandidates_[static_cast<size_t>(delIdx)].text);
        currentCandidates_.erase(currentCandidates_.begin() + delIdx);

        int nextNormalIdx = -1;
        for (int i = std::min(delIdx, static_cast<int>(currentCandidates_.size()) - 1);
             i >= 0 && i < static_cast<int>(currentCandidates_.size()); ++i) {
            if (!currentCandidates_[static_cast<size_t>(i)].isAction()) {
                nextNormalIdx = i;
                break;
            }
        }
        if (nextNormalIdx < 0) {
            for (int i = std::min(delIdx - 1, static_cast<int>(currentCandidates_.size()) - 1);
                 i >= 0; --i) {
                if (!currentCandidates_[static_cast<size_t>(i)].isAction()) {
                    nextNormalIdx = i;
                    break;
                }
            }
        }
        if (nextNormalIdx < 0) {
            currentCandidates_.clear();
            selectedIndex_      = 0;
            showCandidatePopup_ = false;
        } else {
            selectedIndex_ = nextNormalIdx;
            applySelectedCandidateToFocused();
        }
        return snapshot(true);
    }

    case KeyActionKind::Stage2DigitSelect: {
        const int pageSize   = capabilities_.pageSize;
        const int pageOffset = (selectedIndex_ / pageSize) * pageSize;
        const int targetIdx  = pageOffset + action.digitSelectIndex;
        if (action.digitSelectIndex < pageSize &&
            targetIdx < static_cast<int>(currentCandidates_.size())) {
            if (isSingleKanjiTriggerIndex(targetIdx)) {
                (void)expandSingleKanjiCandidates();
                return snapshot(true);
            }
            if (isReconvertJapaneseTriggerIndex(targetIdx)) {
                (void)reconvertFocusedSegmentAsJapanese();
                return snapshot(true);
            }
            selectedIndex_ = targetIdx;
            applySelectedCandidateToFocused();
        }
        return snapshot(true);
    }

    case KeyActionKind::Stage2PageMove:
        if (!showCandidatePopup_) {
            enterGammaPopup();
        }
        moveGammaCandidateByColumnOrPage(ev.code == KeyCode::PageDown);
        return snapshot(true);

    case KeyActionKind::Stage2BackSpace:
        enterSegmentEditingFromStage2();
        return snapshot(true);

    case KeyActionKind::Stage2Delete:
        charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        return snapshot(true);

    case KeyActionKind::Stage2ResizeSegment:
        resizeFocusedSegmentInStage2(ev.code == KeyCode::Right);
        return snapshot(true);

    case KeyActionKind::Stage2HorizontalMove: {
        const bool isRight = (ev.code == KeyCode::Right);
        if (showCandidatePopup_) {
            if (tryMoveGammaGridColumn(isRight)) {
                return snapshot(true);
            }
            closeGammaPopupToBeta(isRight ? 1 : -1);
            return snapshot(true);
        }
        closeGammaPopupToBeta(isRight ? 1 : -1);
        return snapshot(true);
    }

    case KeyActionKind::Stage2NextCandidate:
    case KeyActionKind::Stage2PrevCandidate: {
        if (!currentCandidates_.empty() || !currentSegments_.empty()) {
            if (!showCandidatePopup_) {
                enterGammaPopup();
            }
            if (!currentCandidates_.empty()) {
                const int n = static_cast<int>(currentCandidates_.size());
                selectedIndex_ = (action.kind == KeyActionKind::Stage2NextCandidate)
                                     ? ((selectedIndex_ + 1) % n)
                                     : ((selectedIndex_ - 1 + n) % n);
                if (!isActionTriggerIndex(selectedIndex_)) {
                    applySelectedCandidateToFocused();
                }
            }
            showCandidatePopup_ = !currentCandidates_.empty();
        }
        return snapshot(true);
    }

    case KeyActionKind::Stage2Enter:
        if (isSingleKanjiTriggerIndex(selectedIndex_)) {
            (void)expandSingleKanjiCandidates();
            return snapshot(true);
        }
        if (isReconvertJapaneseTriggerIndex(selectedIndex_)) {
            (void)reconvertFocusedSegmentAsJapanese();
            return snapshot(true);
        }
        // Issue #25: γ では β へ戻り、β では全文確定（Δ）
        if (showCandidatePopup_) {
            closeGammaPopupToBeta(/*segmentDelta=*/0);
            return snapshot(true);
        }
        return snapshot(true, commitCurrentSelection());

    case KeyActionKind::Stage2Escape:
        cancelSingleKanjiOrGammaInStage2();
        return snapshot(true);

    case KeyActionKind::Stage2ShiftUpper:
        enterTempAsciiWithUppercase(action.shiftUppercaseChar);
        return snapshot(true);

    case KeyActionKind::Stage2PrintableCommitAndStart: {
        std::string committed = commitCurrentSelection();
        rawInput_ += ev.ascii;
        auto res = romajiConverter_.feedWithUnits(ev.ascii);
        if (!res.units.empty()) {
            insertUnitsAtCursor(res.units);
        }
        updateInputtingSuggestions();
        return snapshot(true, std::move(committed));
    }

    default:
        return snapshot(false);
    }
}

SessionOutput MokzSession::handleSegmentEditingKey(const KeyEvent& ev, const ResolvedKeyAction& action) {
    if (tempAsciiMode_ && segEdit_.editPreedit.empty() && romajiConverter_.pending().empty()) {
        tempAsciiMode_ = false;
    }

    switch (action.kind) {
    case KeyActionKind::SegmentEditingBackSpace: {
        const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
        if (!romajiConverter_.pending().empty()) {
            if (!segEdit_.editRawInput.empty()) segEdit_.editRawInput.pop_back();
            romajiConverter_.backspace();
        } else if (segEdit_.cursorInSeg > fixedChars) {
            if (!segEdit_.editRawInput.empty()) segEdit_.editRawInput.pop_back();
            const int editDelIdx = segEdit_.cursorInSeg - fixedChars - 1;
            KanaUtils::eraseUtf8CharAt(segEdit_.editPreedit, editDelIdx);
            segEdit_.editDual.eraseCharAt(editDelIdx);
            --segEdit_.cursorInSeg;
            if (!tempAsciiMode_) {
                reabsorbTrailingRomajiInSegmentEditing();
            }
        } else if (segEdit_.cursorInSeg > 0) {
            const bool deletingAtEnd = (segEdit_.cursorInSeg == fixedChars);
            KanaUtils::eraseUtf8CharAt(segEdit_.fixedPrefix, segEdit_.cursorInSeg - 1);
            --segEdit_.cursorInSeg;
            if (segEdit_.fixedPrefix.empty()) {
                segEdit_.remainingPrefixYomi.clear();
            } else if (deletingAtEnd) {
                const int remYomiChars =
                    static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.remainingPrefixYomi));
                if (remYomiChars > 1) {
                    KanaUtils::eraseUtf8CharAt(segEdit_.remainingPrefixYomi, remYomiChars - 1);
                }
            } else {
                segEdit_.remainingPrefixYomi.clear();
            }
        }
        // 単一文節で全文字削除してコンポジション全体が空になった場合のみ IDLE へ戻る。
        // 複数文節時は編集中文節が空になっても ε に留まり、追加 BS は左固定文節を保護して安全無操作とする。
        if (segEdit_.leftSegments.empty() && segEdit_.rightSegments.empty() &&
            segEdit_.fixedPrefix.empty() && segEdit_.editPreedit.empty() &&
            romajiConverter_.pending().empty()) {
            resetInternal();
        }
        return snapshot(true);
    }

    case KeyActionKind::SegmentEditingDelete: {
        const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
        const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
        if (!romajiConverter_.pending().empty()) {
            romajiConverter_.clear();
        } else if (segEdit_.cursorInSeg < fixedChars) {
            KanaUtils::eraseUtf8CharAt(segEdit_.fixedPrefix, segEdit_.cursorInSeg);
            segEdit_.remainingPrefixYomi.clear();
        } else if (segEdit_.cursorInSeg - fixedChars < editChars) {
            const int editDelIdx = segEdit_.cursorInSeg - fixedChars;
            KanaUtils::eraseUtf8CharAt(segEdit_.editPreedit, editDelIdx);
            segEdit_.editDual.eraseCharAt(editDelIdx);
            if (!tempAsciiMode_) {
                reabsorbTrailingRomajiInSegmentEditing();
            }
        }
        if (segEdit_.leftSegments.empty() && segEdit_.rightSegments.empty() &&
            segEdit_.fixedPrefix.empty() && segEdit_.editPreedit.empty() &&
            romajiConverter_.pending().empty()) {
            resetInternal();
        }
        return snapshot(true);
    }

    case KeyActionKind::SegmentEditingMoveCaret: {
        if (!tempAsciiMode_ && (!segEdit_.editPreedit.empty() || !romajiConverter_.pending().empty())) {
            const IntentEvaluation editIntent = evaluateSegmentEditIntent();
            const std::string rawDisp         = makeSegmentEditRawDisplay();
            if ((editIntent.intent == InputIntent::LikelyEnglish ||
                 editIntent.intent == InputIntent::MixedEnJaPreview) &&
                !editIntent.displayText.empty() &&
                editIntent.displayText != rawDisp) {
                romajiConverter_.clear();
                segEdit_.editPreedit = editIntent.displayText;
                segEdit_.editDual.assignPlainText(segEdit_.editPreedit);
                const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
                segEdit_.cursorInSeg = fixedChars +
                                       static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
            }
        }
        flushPendingInSegmentEditing();
        const int totalSegChars =
            static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix) +
                             KanaUtils::countUtf8Chars(segEdit_.editPreedit));
        segEdit_.cursorInSeg =
            std::clamp(segEdit_.cursorInSeg + (ev.code == KeyCode::Right ? 1 : -1), 0, totalSegChars);
        return snapshot(true);
    }

    case KeyActionKind::SegmentEditingReconvert:
        reconvertSegmentEditingToGamma();
        return snapshot(true);

    case KeyActionKind::SegmentEditingEnter:
        return snapshot(true, commitSegmentEditing());

    case KeyActionKind::SegmentEditingEscape:
        rollbackSegmentEditing();
        return snapshot(true);

    case KeyActionKind::SegmentEditingShiftUpper:
        if (!tempAsciiMode_ && (!segEdit_.editPreedit.empty() || !romajiConverter_.pending().empty())) {
            const IntentEvaluation editIntent = evaluateSegmentEditIntent();
            const std::string rawDisp         = makeSegmentEditRawDisplay();
            if ((editIntent.intent == InputIntent::LikelyEnglish ||
                 editIntent.intent == InputIntent::MixedEnJaPreview) &&
                !editIntent.displayText.empty() &&
                editIntent.displayText != rawDisp) {
                romajiConverter_.clear();
                segEdit_.editPreedit = editIntent.displayText;
                segEdit_.editDual.assignPlainText(segEdit_.editPreedit);
                const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
                segEdit_.cursorInSeg = fixedChars +
                                       static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
            }
        }
        flushPendingInSegmentEditing();
        if (canAppendInSegmentEditing(1u, 1u)) {
            insertExplicitAsciiInSegmentEditing(action.shiftUppercaseChar);
            appendRawInputBounded(segEdit_.editRawInput, action.shiftUppercaseChar);
        }
        tempAsciiMode_ = true;
        return snapshot(true);

    case KeyActionKind::SegmentEditingPrintable: {
        if (!canAppendInSegmentEditing(1u, 1u)) {
            return snapshot(true);
        }
        if (tempAsciiMode_) {
            if (ev.ascii == '.') {
                appendRawInputBounded(segEdit_.editRawInput, ev.ascii);
                insertUnitsInSegmentEditing({{"。", ".", false}}, FLAG_NONE);
                return snapshot(true);
            }
            if (ev.ascii == ',') {
                bool prevIsDigit = false;
                const int fixedChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.fixedPrefix));
                const int editPos    = segEdit_.cursorInSeg - fixedChars;
                if (editPos > 0) {
                    const std::string prevCh =
                        KanaUtils::substrByUtf8Char(segEdit_.editPreedit, editPos - 1, 1);
                    prevIsDigit = (prevCh.size() == 1 && prevCh[0] >= '0' && prevCh[0] <= '9');
                }
                appendRawInputBounded(segEdit_.editRawInput, ev.ascii);
                insertUnitsInSegmentEditing({{"、", ",", false}}, FLAG_NONE);
                if (!prevIsDigit) {
                    tempAsciiMode_ = false;
                }
                return snapshot(true);
            }
            (void)tryPromotePunctuationInSegmentEditing(ev.ascii);
            insertExplicitAsciiInSegmentEditing(ev.ascii);
            appendRawInputBounded(segEdit_.editRawInput, ev.ascii);
            if (ev.ascii >= 'a' && ev.ascii <= 'z') {
                (void)tryAutoSplitTempAsciiInSegmentEditing();
            }
            return snapshot(true);
        }

        // 通常日本語・英日混在追記パス（α の既存部品を流用）
        ensureEditInsertionBoundary();
        (void)tryPromotePunctuationInSegmentEditing(ev.ascii);
        const bool isCodeSymbol =
            (ev.ascii == '/' || ev.ascii == '_' || ev.ascii == '-' ||
             ev.ascii == '(' || ev.ascii == ')' || ev.ascii == ':');
        if (isCodeSymbol && (!segEdit_.editPreedit.empty() || !romajiConverter_.pending().empty())) {
            const IntentEvaluation curIntent = evaluateSegmentEditIntent();
            if (curIntent.intent == InputIntent::LikelyEnglish) {
                flushPendingInSegmentEditing();
                appendRawInputBounded(segEdit_.editRawInput, ev.ascii);
                const std::string sym(1, ev.ascii);
                insertUnitsInSegmentEditing({{sym, sym, false}}, FLAG_NONE);
                return snapshot(true);
            }
        }
        appendRawInputBounded(segEdit_.editRawInput, ev.ascii);
        auto res = romajiConverter_.feedWithUnits(ev.ascii);
        if (!res.units.empty()) {
            insertUnitsInSegmentEditing(res.units);
        }
        return snapshot(true);
    }

    case KeyActionKind::SegmentEditingNoOp:
        return snapshot(true);

    default:
        return snapshot(false);
    }
}

SessionOutput MokzSession::handleKeyEvent(const KeyEvent& ev) {
    const ResolvedKeyAction action = resolveKeyAction(ev);
    switch (action.kind) {
    case KeyActionKind::PassThrough:
        return snapshot(false);

    case KeyActionKind::IdleEnterClearContext:
        // 未確定文字なしでの Enter（アプリ側改行）時は左文脈をクリア
        leftContext_.clear();
        return snapshot(false);

    case KeyActionKind::FnConvert:
        return handleFnKey(action.fnKey);

    case KeyActionKind::InputtingTempAsciiSpace:
    case KeyActionKind::InputtingTempAsciiEnter:
    case KeyActionKind::InputtingTempAsciiEscape:
    case KeyActionKind::InputtingTempAsciiShiftUpper:
    case KeyActionKind::InputtingTempAsciiPrintable:
    case KeyActionKind::InputtingTempAsciiNoOp:
        return handleTempAsciiKey(ev, action);

    default:
        break;
    }

    if (currentMode_ == ImeMode::INPUTTING) {
        return handleInputtingKey(ev, action);
    }
    if (currentMode_ == ImeMode::CONVERT_STAGE1) {
        return handleStage1Key(ev, action);
    }
    if (currentMode_ == ImeMode::SEGMENT_EDITING) {
        return handleSegmentEditingKey(ev, action);
    }
    return handleStage2Key(ev, action);
}

} // namespace mokz
