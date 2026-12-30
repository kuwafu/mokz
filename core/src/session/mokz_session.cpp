#include "mokz/session/mokz_session.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/nlp/number_converter.hpp"
#include "mokz/session/candidate_builder.hpp"
#include <algorithm>
#include <array>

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
      capabilities_(capabilities.normalized()),
      profile_(runtime.config().profile),
      commitOnSegmentMove_(runtime.config().commitOnSegmentMove) {
    romajiConverter_.setMozcZSymbolsEnabled(profile_ == KeymapProfile::Mozc);
}

MokzSession::MokzSession(EngineRuntime& runtime,
                         EngineWorkspace& externalWorkspace,
                         FrontendCapabilities capabilities)
    : runtime_(runtime),
      ownedWorkspace_(),
      workspace_(externalWorkspace),
      capabilities_(capabilities.normalized()),
      profile_(runtime.config().profile),
      commitOnSegmentMove_(runtime.config().commitOnSegmentMove) {
    romajiConverter_.setMozcZSymbolsEnabled(profile_ == KeymapProfile::Mozc);
}

void MokzSession::setProfile(KeymapProfile profile) noexcept {
    profile_ = profile;
    romajiConverter_.setMozcZSymbolsEnabled(profile_ == KeymapProfile::Mozc);
    // mozc プロファイルでは ε (SEGMENT_EDITING) は到達不能。
    // 万一 ε 滞在中に mozc へ切り替えられた場合は安全に脱出する。
    if (profile_ == KeymapProfile::Mozc && state_ == SessionState::EPSILON) {
        rollbackSegmentEditing();
        if (state_ == SessionState::EPSILON) {
            resetInternal();
        }
    }
}

bool MokzSession::hasComposition() const noexcept {
    return state_ != SessionState::OFF && state_ != SessionState::IDLE;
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

int MokzSession::currentGridCols() const noexcept {
    const int count = static_cast<int>(currentCandidates_.size());
    if (count <= 0) {
        return 0;
    }
    if (state_ == SessionState::ALPHA) {
        return kSingleColumnGridMaxCols;
    }
    if (state_ != SessionState::GAMMA && state_ != SessionState::ETA) {
        return 0;
    }
    const bool forceExpanded =
        (state_ == SessionState::GAMMA && (singleKanjiExpanded_ || gammaGridExpanded_));
    return computeCandidateGridCols(
        count, selectedIndex_, capabilities_.pageSize, capabilities_, forceExpanded);
}

void MokzSession::latchGammaGridIfExpanded() noexcept {
    if (commitOnSegmentMove_ &&
        state_ == SessionState::GAMMA &&
        !gammaGridExpanded_ &&
        capabilities_.supportsGridNavigation &&
        capabilities_.maxGridCols > kSingleColumnGridMaxCols &&
        static_cast<int>(currentCandidates_.size()) > capabilities_.pageSize &&
        selectedIndex_ >= capabilities_.pageSize) {
        gammaGridExpanded_ = true;
    }
}

bool MokzSession::isGridColumnNavigationActive() const noexcept {
    // A-1: core 単一算出の currentGridCols() をそのまま参照し、判定と描画の食い違いを根絶する。
    return currentGridCols() >= 2;
}

bool MokzSession::expandSingleKanjiCandidates() {
    if (currentSegments_.empty()) return false;
    // AUD-05: 別区切り候補を通過した直後に単漢字展開を実行しても、
    // 元のフォーカス文節の読み・境界・後続文節の選択状態を保持して単漢字一覧を構築する。
    (void)restoreGammaBackup(/*clearBackup=*/false);
    std::vector<CandidateEntry> expanded;
    const DualBufferView dualView = dualBufferView();
    CandidateBuilder::buildSingleKanjiCandidates(
        runtime_, workspace_, currentSegments_, focusedSegmentIndex_,
        expanded, &dualView);
    if (expanded.empty()) return false;

    currentCandidates_   = std::move(expanded);
    singleKanjiExpanded_ = true;
    selectedIndex_       = 0;
    state_               = SessionState::GAMMA;
    if (focusedSegmentIndex_ >= 0 &&
        focusedSegmentIndex_ < static_cast<int>(currentSegments_.size())) {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word = currentCandidates_[0].text;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    }
    return true;
}

std::string_view MokzSession::buildForcedKanaForRangeFixed(int startChar,
                                                           int endChar,
                                                           bool* outTruncated) const noexcept {
    if (outTruncated != nullptr) *outTruncated = false;
    auto& scratch = workspace_.fallback();
    const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    const int s = std::clamp(startChar, 0, totalChars);
    const int e = std::clamp(endChar, s, totalChars);
    if (s >= e) return {};

    size_t outLen    = 0;
    bool   truncated = false;
    auto appendBytes = [&](std::string_view sv) noexcept -> bool {
        if (sv.empty()) return true;
        if (sv.size() > FallbackScratch::kBufCap - outLen) {
            truncated = true;
            return false;
        }
        std::memcpy(scratch.kanaBuf + outLen, sv.data(), sv.size());
        outLen += sv.size();
        return true;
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
                bool convTrunc = false;
                const size_t len = RomajiConverter::convertAsciiToKanaFixed(
                    rawSlice, scratch.kanaBuf, FallbackScratch::kBufCap, &convTrunc);
                if (convTrunc) {
                    if (outTruncated != nullptr) *outTruncated = true;
                    return {};
                }
                if (len > 0) {
                    return std::string_view(scratch.kanaBuf, len);
                }
            }
        } else {
            // 直接挿入された非 ASCII 文字と生 ASCII 区間が混在している場合は区間ごとにかな化
            int i = s;
            while (i < e && !truncated) {
                const auto& m = dualView.metaAt(static_cast<size_t>(i));
                if (m.raw_end <= m.raw_start) {
                    const size_t b0 = KanaUtils::charIndexToByteOffset(currentPreedit_, i);
                    const size_t b1 = KanaUtils::charIndexToByteOffset(currentPreedit_, i + 1);
                    if (!appendBytes(std::string_view(currentPreedit_.data() + b0, b1 - b0))) {
                        break;
                    }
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
                        bool runTrunc = false;
                        const size_t written = RomajiConverter::convertAsciiToKanaFixed(
                            rawRun, scratch.kanaBuf + outLen, FallbackScratch::kBufCap - outLen, &runTrunc);
                        if (runTrunc) {
                            truncated = true;
                            break;
                        }
                        outLen += written;
                    } else {
                        const size_t b0 = KanaUtils::charIndexToByteOffset(currentPreedit_, i);
                        const size_t b1 = KanaUtils::charIndexToByteOffset(currentPreedit_, j);
                        if (!appendBytes(std::string_view(currentPreedit_.data() + b0, b1 - b0))) {
                            break;
                        }
                    }
                    i = j;
                }
            }
            if (truncated) {
                if (outTruncated != nullptr) *outTruncated = true;
                return {};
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
        bool convTrunc = false;
        const size_t len = RomajiConverter::convertAsciiToKanaFixed(
            preSlice, scratch.kanaBuf, FallbackScratch::kBufCap, &convTrunc);
        if (convTrunc) {
            if (outTruncated != nullptr) *outTruncated = true;
            return {};
        }
        if (len > 0) {
            return std::string_view(scratch.kanaBuf, len);
        }
    }
    if (!appendBytes(preSlice)) {
        if (outTruncated != nullptr) *outTruncated = true;
        return {};
    }
    return std::string_view(scratch.kanaBuf, outLen);
}

bool MokzSession::reconvertFocusedSegmentAsJapanese() {
    if ((state_ != SessionState::BETA && state_ != SessionState::GAMMA) ||
        currentSegments_.empty()) {
        return false;
    }
    if (state_ == SessionState::GAMMA) {
        (void)restoreGammaBackup(/*clearBackup=*/false);
    }
    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);

    const int segIdx   = focusedSegmentIndex_;
    const int segStart = currentSegments_[static_cast<size_t>(segIdx)].startChar;
    int       segEnd   = currentSegments_[static_cast<size_t>(segIdx)].endChar;

    bool forcedTruncated = false;
    const std::string_view forcedView =
        buildForcedKanaForRangeFixed(segStart, segEnd, &forcedTruncated);
    if (forcedTruncated || forcedView.empty()) {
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
        if (!canReplacePreeditRange(currentPreedit_,
                                    oldBytes,
                                    static_cast<size_t>(oldChars),
                                    forcedKana.size(),
                                    static_cast<size_t>(newChars))) {
            return false;
        }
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

    const bool inGamma = (state_ == SessionState::GAMMA);
    selectedIndex_ = 0;
    buildSegmentCandidateList(inGamma);
    if (!currentCandidates_.empty() &&
        !isActionTriggerIndex(0)) {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word           = currentCandidates_[0].text;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    }
    if (!inGamma || currentCandidates_.empty()) {
        clearGammaTransientState();
        state_ = SessionState::BETA;
    } else {
        saveGammaBackup();
    }
    return true;
}

SessionOutput MokzSession::reconvertFocusedAsJapanese() {
    confirmUndoCommit();
    const bool ok = reconvertFocusedSegmentAsJapanese();
    return snapshot(ok);
}

bool MokzSession::tryAutoSplitTempAsciiToJapanese() {
    if (!tempAsciiMode_ || state_ != SessionState::ALPHA || charPos_ <= 0) {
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
    if (state_ != SessionState::ALPHA || tempAsciiMode_ || flatConvertedEdit_) {
        IntentEvaluation res{};
        res.displayText = rawDisplay;
        return res;
    }
    return InputIntentEvaluator::evaluate(
        runtime_, dualBufferView(), rawDisplay, charPos_, tempAsciiMode_);
}

InputIntent MokzSession::currentInputIntent() const {
    if (state_ == SessionState::EPSILON) {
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
    const auto histExact = runtime_.history().getExact(currentPreedit_);
    if (!histExact.empty()) {
        bestWord = histExact.front();
    } else {
        const auto udExact = runtime_.userDict().getExact(currentPreedit_);
        if (!udExact.empty()) {
            bestWord = udExact.front();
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

    if (state_ == SessionState::EPSILON) {
        flushPendingInSegmentEditing();
        return;
    }
    flushPendingAtCursor();
    if (state_ == SessionState::ALPHA && !tempAsciiMode_) {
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
    state_ = currentPreedit_.empty() ? SessionState::IDLE : SessionState::ALPHA;
    tempAsciiMode_ = false;
}

void MokzSession::exitTempAsciiMode() {
    if (!tempAsciiMode_) return;
    tempAsciiMode_ = false;
    romajiConverter_.clear();
    if (state_ == SessionState::ALPHA && hasComposition()) {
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

bool MokzSession::insertUnitsAtCursor(const std::vector<RomajiConverter::EmittedUnit>& units,
                                      uint8_t extraFlags) {
    if (units.empty()) return false;
    std::string combinedKana;
    for (const auto& u : units) {
        combinedKana += u.kana;
    }
    if (combinedKana.empty()) return false;
    const size_t addChars = KanaUtils::countUtf8Chars(combinedKana);
    if (!canAppendToPreedit(currentPreedit_, combinedKana.size(), addChars)) return false;
    dualBuffer_.insertUnitsAt(charPos_, units, extraFlags);
    insertConfirmedAtCursor(combinedKana);
    return true;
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

    if (state_ == SessionState::IDLE || state_ == SessionState::ALPHA) {
        display = makeInputtingDisplayText();
    } else if (state_ == SessionState::EPSILON) {
        display = makeSegmentEditingFullDisplay();
    } else if (state_ == SessionState::ETA) {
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
    out.consumed            = consumed;
    out.mode                = mode();
    out.hasComposition      = hasComposition();
    out.committedText       = std::move(committedText);
    out.tempAsciiMode       = tempAsciiMode_;
    out.singleKanjiExpanded = (state_ == SessionState::GAMMA) && singleKanjiExpanded_;
    out.canUndoLastCommit   = canUndoLastCommit();

    const std::string& pending = romajiConverter_.pending();

    if (state_ == SessionState::OFF || state_ == SessionState::IDLE) {
        out.charPos           = 0;
        out.preeditCursorByte = 0;
    } else if (state_ == SessionState::ALPHA) {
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
    } else if (state_ == SessionState::ETA) {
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
    } else if (state_ == SessionState::EPSILON) {
        // 状態 ε (SEGMENT_EDITING):
        // [leftSegments (Underline)] [editingSegment (Underline)] [rightSegments (Underline)]
        // MS-IME 準拠で編集中文節は太線フォーカス (Highlight) ではなく非強調 (Underline) とし、
        // TSF 側では mode == SegmentEditing && segIdx == activeSegmentIndex を点線入力属性 (atomInput_) で描画する。
        // 縦棒キャレットは編集中文節内の正確な文字位置 (charPos / preeditCursorByte) へ同期する。
        for (const auto& seg : segEdit_.leftSegments) {
            out.preeditSegments.push_back({seg.word, PreeditStyle::Underline});
        }
        out.activeSegmentIndex = static_cast<int>(segEdit_.leftSegments.size());
        const IntentEvaluation editIntent = evaluateSegmentEditIntent();
        const std::string editSegText = editIntent.displayText;
        out.preeditSegments.push_back({editSegText, PreeditStyle::Underline});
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
    // 変換候補窓は SSOT により state_ == GAMMA のみで表示し、
    // 予測候補 UI (α サジェスト / η) とは明確に分離する。
    // IDLE / BETA / EPSILON では常に visible = false, items 空, selectedIndex = 0。
    const bool showCandidates =
        (state_ == SessionState::GAMMA || state_ == SessionState::ETA ||
         state_ == SessionState::ALPHA) &&
        !currentCandidates_.empty();
    if (showCandidates) {
        out.candidates.visible       = true;
        out.candidates.selectedIndex = std::clamp(
            selectedIndex_, 0, static_cast<int>(currentCandidates_.size()) - 1);
        out.candidates.gridCols      = currentGridCols();
        out.candidates.items.reserve(currentCandidates_.size());
        out.candidates.itemKinds.reserve(currentCandidates_.size());
        for (const auto& entry : currentCandidates_) {
            out.candidates.items.push_back(entry.text);
            out.candidates.itemKinds.push_back(entry.kind);
        }
    } else {
        out.candidates.visible       = false;
        out.candidates.selectedIndex = 0;
        out.candidates.gridCols      = 0;
    }

    return out;
}

void MokzSession::updateInputtingSuggestions() {
    if (flatConvertedEdit_) {
        currentCandidates_.clear();
        selectedIndex_ = 0;
        return;
    }
    const std::string display = makeInputtingDisplayText();
    if (display.empty()) {
        currentCandidates_.clear();
        selectedIndex_ = 0;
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

    selectedIndex_ = 0;
}

int MokzSession::totalConvertedChars() const noexcept {
    int total = 0;
    for (const auto& seg : currentSegments_) {
        total += static_cast<int>(KanaUtils::countUtf8Chars(seg.word));
    }
    return total;
}

int MokzSession::cursorCharPos() const noexcept {
    if (state_ == SessionState::EPSILON) {
        int cp = 0;
        int cb = 0;
        computeSegmentEditingCaret(cp, cb);
        return cp;
    }
    if ((state_ != SessionState::BETA && state_ != SessionState::GAMMA) ||
        currentSegments_.empty()) {
        return 0;
    }
    return totalConvertedChars();
}

void MokzSession::clearGammaTransientState() noexcept {
    clearGammaBackup();
    currentCandidates_.clear();
    selectedIndex_       = 0;
    singleKanjiExpanded_ = false;
    gammaGridExpanded_   = false;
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

bool MokzSession::restoreGammaBackup(bool clearBackup) {
    if (!hasGammaBackup_ || gammaBackupSegments_.empty()) {
        if (clearBackup) {
            clearGammaBackup();
        }
        return false;
    }
    currentSegments_     = gammaBackupSegments_;
    focusedSegmentIndex_ = std::clamp(
        gammaBackupFocusedIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    if (clearBackup) {
        clearGammaBackup();
    }
    return true;
}

void MokzSession::applySelectedCandidateToFocused() {
    if (currentSegments_.empty() || currentCandidates_.empty()) return;
    if (selectedIndex_ < 0 ||
        selectedIndex_ >= static_cast<int>(currentCandidates_.size())) {
        return;
    }
    if (isActionTriggerIndex(selectedIndex_)) {
        // AUD-05: 別区切り候補を通過した後に「単漢字...」等のアクション項目へ移動した場合、
        // 別区切りプレビューによる文節境界の書き換えをバックアップから元へ戻す。
        (void)restoreGammaBackup(/*clearBackup=*/false);
        return;
    }

    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    const auto& chosen = currentCandidates_[static_cast<size_t>(selectedIndex_)];

    if (hasGammaBackup_ && !gammaBackupSegments_.empty()) {
        const int backupFocus = std::clamp(
            gammaBackupFocusedIndex_, 0, static_cast<int>(gammaBackupSegments_.size()) - 1);
        const auto& backupSeg = gammaBackupSegments_[static_cast<size_t>(backupFocus)];
        const int origCharLen = backupSeg.endChar - backupSeg.startChar;
        (void)restoreGammaBackup(/*clearBackup=*/false);
        if (chosen.charLength <= 0 || chosen.charLength == origCharLen) {
            // AUD-05: 元文節長の通常候補へ復帰した時はバックアップから元境界・stemYomi/suffixWord・
            // 後続文節の選択状態を復元し、フォーカス文節の表示語のみ更新する。
            auto& seg          = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
            seg.word           = chosen.text;
            seg.candidateIndex = selectedIndex_;
            return;
        }
    }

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
        clearGammaTransientState();
        state_ = SessionState::BETA;
        return;
    }
    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    saveGammaBackup();
    auto& targetSeg = currentSegments_[static_cast<size_t>(focusedSegmentIndex_)];
    const std::string savedWord = targetSeg.word;
    selectedIndex_ = 0;
    buildSegmentCandidateList(/*showPopup=*/true);
    if (currentCandidates_.empty()) {
        clearGammaTransientState();
        state_ = SessionState::BETA;
        return;
    }
    const int matchIdx = findNormalCandidateIndex(savedWord);
    if (matchIdx >= 0) {
        selectedIndex_ = matchIdx;
    } else {
        selectedIndex_ = std::clamp(
            targetSeg.candidateIndex, 0,
            static_cast<int>(currentCandidates_.size()) - 1);
    }
    targetSeg.candidateIndex = selectedIndex_;
    state_                   = SessionState::GAMMA;
    latchGammaGridIfExpanded();
}

void MokzSession::moveGammaCandidateByColumnOrPage(bool moveRight) {
    if (!currentCandidates_.empty()) {
        const int count = static_cast<int>(currentCandidates_.size());
        const int cur   = std::clamp(selectedIndex_, 0, count - 1);
        const int delta = moveRight ? capabilities_.pageSize : -capabilities_.pageSize;
        selectedIndex_  = std::clamp(cur + delta, 0, count - 1);
        applySelectedCandidateToFocused();
        state_ = SessionState::GAMMA;
        latchGammaGridIfExpanded();
    } else {
        clearGammaTransientState();
        state_ = SessionState::BETA;
    }
}

bool MokzSession::tryMoveGammaGridColumn(bool moveRight) {
    // Issue #29 / A-1: core 単一算出の currentGridCols() が 2 列以上のときのみグリッド列移動を行う。
    // commit_on_segment_move == true 時は誤確定を防ぐため、端列でもグリッド内に留まる。
    const int cols = currentGridCols();
    if (cols < 2) {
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
    const int localSel   = sel - gridStart;
    const int activeCol  = localSel / rowsPerCol;

    if (moveRight) {
        if (activeCol + 1 >= cols) {
            return commitOnSegmentMove_;
        }
        selectedIndex_ = std::min(sel + rowsPerCol, gridEnd - 1);
    } else {
        if (activeCol <= 0) {
            return commitOnSegmentMove_;
        }
        selectedIndex_ = std::max(sel - rowsPerCol, gridStart);
    }

    applySelectedCandidateToFocused();
    if (!currentCandidates_.empty()) {
        state_ = SessionState::GAMMA;
        latchGammaGridIfExpanded();
    } else {
        clearGammaTransientState();
        state_ = SessionState::BETA;
    }
    return true;
}

bool MokzSession::isSegmentEditEmpty() const noexcept {
    return segEdit_.editPreedit.empty() &&
           romajiConverter_.pending().empty();
}

void MokzSession::discardEmptySegmentAndRebuildToBeta(int landingMode) {
    const size_t oldLeftCount  = segEdit_.leftSegments.size();
    const size_t oldRightCount = segEdit_.rightSegments.size();
    if (oldLeftCount == 0u && oldRightCount == 0u) {
        resetInternal();
        return;
    }

    std::string newPreedit  = segEdit_.leftYomi;
    DualInputBuffer newDual = std::move(segEdit_.leftDual);
    const int rightOffset   = static_cast<int>(KanaUtils::countUtf8Chars(newPreedit));

    std::vector<ViterbiSegment> newSegments;
    newSegments.reserve(oldLeftCount + oldRightCount);
    for (auto& lseg : segEdit_.leftSegments) {
        newSegments.push_back(std::move(lseg));
    }
    newPreedit += segEdit_.rightYomi;
    appendDualBuffer(newDual, segEdit_.rightDual);
    for (auto& rseg : segEdit_.rightSegments) {
        rseg.startChar     += rightOffset;
        rseg.endChar       += rightOffset;
        rseg.candidateIndex = 0;
        newSegments.push_back(std::move(rseg));
    }

    int landingIdx = 0;
    if (landingMode > 0) {
        // →: 旧右先頭（なければ旧左末尾）
        landingIdx = (oldRightCount > 0u) ? static_cast<int>(oldLeftCount)
                                          : static_cast<int>(oldLeftCount - 1u);
    } else if (landingMode < 0) {
        // ←: 旧左末尾（なければ旧右先頭）
        landingIdx = (oldLeftCount > 0u) ? static_cast<int>(oldLeftCount - 1u) : 0;
    } else {
        landingIdx = (oldRightCount > 0u) ? static_cast<int>(oldLeftCount)
                                          : static_cast<int>(oldLeftCount - 1u);
    }

    currentPreedit_      = std::move(newPreedit);
    dualBuffer_          = std::move(newDual);
    rawInput_.assign(dualBuffer_.rawAscii().data(), dualBuffer_.rawAscii().size());
    currentSegments_     = std::move(newSegments);
    focusedSegmentIndex_ = std::clamp(landingIdx, 0, static_cast<int>(currentSegments_.size()) - 1);
    charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    tempAsciiMode_       = false;
    stage1FromPending_   = false;
    romajiConverter_.clear();
    clearGammaTransientState();
    segEdit_.clear();
    state_ = SessionState::BETA;
}

void MokzSession::enterFlatEditFromStage2Backspace() {
    // B2 フラット編集 (msime の β + BS):
    // ε (1 文節閉じ込め・0 文字待機壁) へ入らず、確定前全文を漢字混じりのまま 1 本のフラットバッファへ展開し、
    // 末尾 1 文字を削除してキャレット末尾で ALPHA へ遷移する。
    // 以後の BS は文節境界を突き抜けて全消し (IDLE) まで連続削除できる。
    // flatConvertedEdit_ = true により、漢字混じりバッファの不正学習と不要な予測ポップアップを防止する。
    std::string flattened = makeDisplayedTextForCommit();
    KanaUtils::popBackUtf8(flattened);

    currentSegments_.clear();
    clearGammaTransientState();
    focusedSegmentIndex_ = 0;
    stage1FromPending_   = false;
    segEdit_.clear();
    romajiConverter_.clear();
    tempAsciiMode_ = false;
    rawInput_.clear();

    if (flattened.empty()) {
        resetInternal();
        return;
    }

    currentPreedit_    = truncatePreeditToLimit(flattened);
    dualBuffer_.assignPlainText(currentPreedit_);
    charPos_           = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    flatConvertedEdit_ = true;
    state_             = SessionState::ALPHA;
}

void MokzSession::saveLastCommitForUndo(const std::string& committedText,
                                        SessionState restoreState,
                                        const std::string& preedit,
                                        const std::string& rawInput,
                                        const DualInputBuffer& dualBuffer,
                                        const std::vector<ViterbiSegment>& segments,
                                        int focusedSegment,
                                        bool flatConverted,
                                        bool tempAscii,
                                        std::vector<std::pair<std::string, std::string>> committedPairs) {
    lastCommit_.clear();
    if (committedText.empty()) {
        return;
    }
    const size_t u8Chars  = KanaUtils::countUtf8Chars(committedText);
    const size_t u16Units = KanaUtils::countUtf16CodeUnits(committedText);
    if (u8Chars == 0u || u16Units == 0u ||
        u8Chars > static_cast<size_t>(std::numeric_limits<std::uint32_t>::max()) ||
        u16Units > static_cast<size_t>(std::numeric_limits<std::uint32_t>::max())) {
        return;
    }
    lastCommit_.valid          = true;
    lastCommit_.committedText  = committedText;
    lastCommit_.utf8Chars      = static_cast<std::uint32_t>(u8Chars);
    lastCommit_.utf16Units     = static_cast<std::uint32_t>(u16Units);
    lastCommit_.restoreState   = restoreState;
    lastCommit_.preedit        = preedit;
    lastCommit_.rawInput       = rawInput;
    lastCommit_.dualBuffer     = dualBuffer;
    lastCommit_.segments       = segments;
    lastCommit_.committedPairs = std::move(committedPairs);
    lastCommit_.focusedSegment = focusedSegment;
    lastCommit_.flatConverted  = flatConverted;
    lastCommit_.tempAscii      = tempAscii;
}

void MokzSession::confirmUndoCommit() {
    if (pendingUndoPairs_.empty()) {
        return;
    }
    auto pairs = std::move(pendingUndoPairs_);
    pendingUndoPairs_.clear();
    for (const auto& [yomi, word] : pairs) {
        runtime_.history().recordUndo(yomi, word);
    }
}

void MokzSession::abortUndoCommit() {
    pendingUndoPairs_.clear();
    lastCommit_.clear();
    resetInternal();
}

SessionOutput MokzSession::performUndoLastCommit() {
    if (!canUndoLastCommit()) {
        return snapshot(false);
    }

    LastCommitRecord rec = std::move(lastCommit_);
    lastCommit_.clear();

    // #46: 周囲削除が成功した時点で confirmUndoCommit()（または次操作）から recordUndo() を反映する。
    // 周囲削除に失敗した場合は abortUndoCommit() / reset() で破棄し、負フィードバックを先行記録しない。
    pendingUndoPairs_ = std::move(rec.committedPairs);

    currentPreedit_ = truncatePreeditToLimit(rec.preedit);
    rawInput_       = std::move(rec.rawInput);
    dualBuffer_     = std::move(rec.dualBuffer);
    if (dualBuffer_.kanaCharCount() != KanaUtils::countUtf8Chars(currentPreedit_)) {
        dualBuffer_.assignPlainText(currentPreedit_);
    }
    romajiConverter_.clear();
    clearGammaTransientState();
    segEdit_.clear();
    stage1FromPending_ = false;
    flatConvertedEdit_ = rec.flatConverted;
    tempAsciiMode_     = rec.tempAscii;

    if (rec.restoreState == SessionState::BETA && !rec.segments.empty()) {
        currentSegments_     = std::move(rec.segments);
        focusedSegmentIndex_ = std::clamp(
            rec.focusedSegment, 0, static_cast<int>(currentSegments_.size()) - 1);
        charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        state_   = SessionState::BETA;
    } else {
        currentSegments_.clear();
        focusedSegmentIndex_ = 0;
        charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        state_               = currentPreedit_.empty() ? SessionState::IDLE : SessionState::ALPHA;
    }

    SessionOutput out           = snapshot(true);
    out.undoCommit.active       = true;
    out.undoCommit.utf8Chars    = rec.utf8Chars;
    out.undoCommit.utf16Units   = rec.utf16Units;
    out.undoCommit.expectedText = std::move(rec.committedText);
    return out;
}

void MokzSession::enterSegmentEditingFromStage2(SegmentEditEntryMode mode) {
    // Issue #39 / IME_SPEC_NEXT §3.3 (msime 専用):
    // 編集開始前の全状態をロールバック用に退避し、3 分割モデルで ε (SEGMENT_EDITING) へ移行する。
    // - Delete (案 A): フォーカス文節の全読みを editPreedit へ展開し、先頭 1 文字を削除して cursorInSeg = 0
    // - Revert: フォーカス文節の全読みを editPreedit へ展開し末尾へ配置
    if (currentSegments_.empty()) {
        clearGammaTransientState();
        state_ = SessionState::BETA;
        const int totalBefore = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        if (totalBefore > 0) {
            const int delIdx = (mode == SegmentEditEntryMode::Delete) ? 0 : (totalBefore - 1);
            KanaUtils::eraseUtf8CharAt(currentPreedit_, delIdx);
            dualBuffer_.eraseCharAt(delIdx);
            rawInput_.assign(dualBuffer_.rawAscii().data(), dualBuffer_.rawAscii().size());
        }
        if (currentPreedit_.empty()) {
            resetInternal();
        }
        return;
    }

    const int segCount = static_cast<int>(currentSegments_.size());
    const int origIdx  = std::clamp(focusedSegmentIndex_, 0, segCount - 1);
    const int idx      = origIdx;

    // 1. 削除開始前の元状態（β / γ および元のフォーカス文節 origIdx）を完全退避
    segEdit_.clear();
    segEdit_.hasRollback                     = true;
    segEdit_.rollbackPopup                   = (state_ == SessionState::GAMMA);
    segEdit_.rollbackSingleKanji             = singleKanjiExpanded_;
    segEdit_.rollbackFocused                 = origIdx;
    segEdit_.rollbackSelected                = selectedIndex_;
    segEdit_.rollbackPreedit                 = currentPreedit_;
    segEdit_.rollbackRawInput                = rawInput_;
    segEdit_.rollbackDual                    = dualBuffer_;
    segEdit_.rollbackSegments                = currentSegments_;
    segEdit_.rollbackCandidates              = currentCandidates_;
    segEdit_.rollbackHasGammaBackup          = hasGammaBackup_;
    segEdit_.rollbackGammaBackupFocusedIndex = gammaBackupFocusedIndex_;
    segEdit_.rollbackGammaBackupSegments     = gammaBackupSegments_;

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

    const int rightLen = totalPreChars - safeEnd;
    segEdit_.rightSegments.reserve(static_cast<size_t>(segCount - idx - 1));
    for (int i = idx + 1; i < segCount; ++i) {
        ViterbiSegment rseg = currentSegments_[static_cast<size_t>(i)];
        rseg.startChar = std::clamp(rseg.startChar - safeEnd, 0, rightLen);
        rseg.endChar   = std::clamp(rseg.endChar - safeEnd, rseg.startChar, rightLen);
        segEdit_.rightSegments.push_back(std::move(rseg));
    }
    segEdit_.rightYomi = (safeEnd < totalPreChars)
                             ? KanaUtils::substrByUtf8Char(currentPreedit_, safeEnd, totalPreChars - safeEnd)
                             : std::string();
    segEdit_.rightDual = sliceDualBuffer(dualBuffer_, safeEnd, totalPreChars);

    // 3. 進入モードに応じた編集バッファ初期化（Delete（案 A）/ Revert 共通: 全読みを editPreedit へ展開）
    segEdit_.editPreedit = focusedSeg.yomi;
    if (mode == SegmentEditEntryMode::Delete && !segEdit_.editPreedit.empty()) {
        KanaUtils::eraseUtf8CharAt(segEdit_.editPreedit, 0);
    }
    segEdit_.editRawInput.clear();
    segEdit_.editDual.assignPlainText(segEdit_.editPreedit);
    segEdit_.cursorInSeg =
        (mode == SegmentEditEntryMode::Delete)
            ? 0
            : static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));

    // 4. 候補窓を閉じ、0 文字化した場合も含め専用モード ε (SEGMENT_EDITING) へ移行（§3.3 案 2）
    clearGammaTransientState();
    tempAsciiMode_       = false;
    romajiConverter_.clear();
    focusedSegmentIndex_ = idx;
    state_               = SessionState::EPSILON;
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
    const bool restoreGamma  = segEdit_.rollbackPopup && !currentCandidates_.empty();
    if (restoreGamma) {
        selectedIndex_           = std::clamp(segEdit_.rollbackSelected, 0,
                                              static_cast<int>(currentCandidates_.size()) - 1);
        singleKanjiExpanded_     = segEdit_.rollbackSingleKanji;
        hasGammaBackup_          = segEdit_.rollbackHasGammaBackup;
        gammaBackupFocusedIndex_ = segEdit_.rollbackGammaBackupFocusedIndex;
        gammaBackupSegments_     = std::move(segEdit_.rollbackGammaBackupSegments);
        state_                   = SessionState::GAMMA;
    } else {
        clearGammaTransientState();
        state_ = SessionState::BETA;
    }

    romajiConverter_.clear();
    tempAsciiMode_ = false;
    charPos_       = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    segEdit_.clear();
}

void MokzSession::flushPendingInSegmentEditing() {
    const auto units = romajiConverter_.flushWithUnits();
    if (!units.empty()) {
        insertUnitsInSegmentEditing(units);
    }
}

bool MokzSession::canAppendInSegmentEditing(size_t addBytes, size_t addChars) const noexcept {
    size_t totalBytes = segEdit_.editPreedit.size();
    size_t totalChars = KanaUtils::countUtf8Chars(segEdit_.editPreedit);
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

    const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int editPos    = std::clamp(segEdit_.cursorInSeg, 0, editChars);

    segEdit_.editDual.insertUnitsAt(editPos, units, extraFlags);
    segEdit_.editPreedit = KanaUtils::insertAtUtf8Char(segEdit_.editPreedit, editPos, combinedKana);
    segEdit_.cursorInSeg = editPos + static_cast<int>(addChars);
}

void MokzSession::insertExplicitAsciiInSegmentEditing(char c) {
    if (!canAppendInSegmentEditing(1u, 1u)) return;
    const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int editPos    = std::clamp(segEdit_.cursorInSeg, 0, editChars);

    segEdit_.editDual.insertExplicitAsciiAt(editPos, c);
    const char buf[2] = {c, '\0'};
    segEdit_.editPreedit = KanaUtils::insertAtUtf8Char(segEdit_.editPreedit, editPos, std::string_view(buf, 1));
    segEdit_.cursorInSeg = editPos + 1;
}

bool MokzSession::tryPromotePunctuationInSegmentEditing(char nextAscii) {
    const bool nextIsAlphaNum = InputIntentEvaluator::isAsciiAlphaNum(nextAscii);
    const bool nextIsDigit    = (nextAscii >= '0' && nextAscii <= '9');
    const int editPos         = segEdit_.cursorInSeg;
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
    const int editPos    = segEdit_.cursorInSeg;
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
    const int editPos    = segEdit_.cursorInSeg;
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
    segEdit_.cursorInSeg = std::max(0, editPos - removedChars + addedChars);
    tempAsciiMode_       = false;
    romajiConverter_.clear();
    return true;
}

std::string MokzSession::makeSegmentEditRawDisplay() const {
    const std::string& pending = romajiConverter_.pending();
    if (pending.empty()) return segEdit_.editPreedit;
    const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int editPos    = std::clamp(segEdit_.cursorInSeg, 0, editChars);
    return KanaUtils::insertAtUtf8Char(segEdit_.editPreedit, editPos, pending);
}

IntentEvaluation MokzSession::evaluateSegmentEditIntent() const {
    const std::string rawDisplay = makeSegmentEditRawDisplay();
    if (rawDisplay.empty() || tempAsciiMode_) {
        IntentEvaluation res{};
        res.displayText = rawDisplay;
        return res;
    }
    const int editChars  = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int editPos    = std::clamp(segEdit_.cursorInSeg, 0, editChars);
    const DualBufferView editDv =
        segEdit_.editDual.view(romajiConverter_.pending(), romajiConverter_.pendingRaw());
    return InputIntentEvaluator::evaluate(runtime_, editDv, rawDisplay, editPos, tempAsciiMode_);
}

std::string MokzSession::makeSegmentEditingFullDisplay() const {
    std::string full;
    for (const auto& seg : segEdit_.leftSegments) {
        full += seg.word;
    }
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

    const int editChars         = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
    const int clampedCursor     = std::clamp(segEdit_.cursorInSeg, 0, editChars);
    const IntentEvaluation eval = evaluateSegmentEditIntent();

    int caretInSegChars    = 0;
    size_t caretInSegBytes = 0;
    if ((eval.intent == InputIntent::LikelyEnglish ||
         eval.intent == InputIntent::MixedEnJaPreview) &&
        !eval.displayText.empty()) {
        caretInSegChars = static_cast<int>(KanaUtils::countUtf8Chars(eval.displayText));
        caretInSegBytes = eval.displayText.size();
    } else {
        const std::string& pending = romajiConverter_.pending();
        caretInSegChars = clampedCursor + static_cast<int>(KanaUtils::countUtf8Chars(pending));
        caretInSegBytes = KanaUtils::charIndexToByteOffset(segEdit_.editPreedit, clampedCursor) +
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
    commitStr += editCommitted;
    for (const auto& seg : segEdit_.rightSegments) {
        commitStr += seg.word;
    }

    leftContext_.appendCommitted(commitStr, &runtime_.stage1());
    saveLastCommitForUndo(
        commitStr, SessionState::ALPHA, commitStr, "", DualInputBuffer{}, {}, 0, true, false);
    resetInternal();
    return commitStr;
}

void MokzSession::reconvertSegmentEditingToBeta() {
    // §3.3 / Table B: 状態 ε での Space / Shift+Space / Tab 再変換 (ε -> β、空文節なら破棄して β/IDLE)。
    if (isSegmentEditEmpty()) {
        discardEmptySegmentAndRebuildToBeta(+1);
        return;
    }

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

    if (hasAddedOrRight) {
        reconvYomi = segEdit_.editPreedit + segEdit_.rightYomi;
        reconvDual = segEdit_.editDual;
        appendDualBuffer(reconvDual, segEdit_.rightDual);
    } else if (!segEdit_.leftSegments.empty()) {
        discardEmptySegmentAndRebuildToBeta(+1);
        return;
    } else {
        resetInternal();
        return;
    }

    // 3. LeftContext を既存文脈＋leftSegments で合成して Viterbi + RerankerV2 へ渡す
    LeftContextBuffer reconvLeftCtx = leftContext_;
    for (const auto& seg : segEdit_.leftSegments) {
        reconvLeftCtx.appendCommitted(seg.word, &runtime_.stage1());
    }
    const hp_ime::LeftContextView reconvLeftCtxView = reconvLeftCtx.makeView(&runtime_.stage1());
    const DualBufferView reconvDualView             = reconvDual.view();

    auto reconvSegs = ViterbiEngine::convertToSegments(
        runtime_, workspace_, reconvYomi, emptyIntSet(), &reconvDualView, &reconvLeftCtxView);
    if (reconvSegs.empty()) {
        const int reconvChars = static_cast<int>(KanaUtils::countUtf8Chars(reconvYomi));
        if (reconvChars > 0) {
            std::string bestWord = reconvYomi;
            const auto histExact = runtime_.history().getExact(reconvYomi);
            if (!histExact.empty()) {
                bestWord = histExact.front();
            } else {
                const auto udExact = runtime_.userDict().getExact(reconvYomi);
                if (!udExact.empty()) {
                    bestWord = udExact.front();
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

    // 4. [leftSegments] + [reconvSegs] を新しい STAGE2 (β) 文節配列へ結合
    std::string newPreedit     = segEdit_.leftYomi;
    DualInputBuffer newDual    = std::move(segEdit_.leftDual);
    std::vector<ViterbiSegment> newSegments;
    newSegments.reserve(segEdit_.leftSegments.size() + reconvSegs.size());
    for (auto& lseg : segEdit_.leftSegments) {
        newSegments.push_back(std::move(lseg));
    }

    int curOffset = static_cast<int>(KanaUtils::countUtf8Chars(newPreedit));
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
    clearGammaTransientState();
    segEdit_.clear();

    state_ = currentSegments_.empty() ? SessionState::IDLE : SessionState::BETA;
}

void MokzSession::closeGammaPopupToBeta(int segmentDelta) {
    if (currentSegments_.empty()) {
        clearGammaTransientState();
        state_ = SessionState::IDLE;
        return;
    }

    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_, 0, static_cast<int>(currentSegments_.size()) - 1);
    if (state_ == SessionState::GAMMA &&
        selectedIndex_ >= 0 &&
        selectedIndex_ < static_cast<int>(currentCandidates_.size())) {
        applySelectedCandidateToFocused();
    }

    // γ 離脱時に候補リスト・選択インデックス・単漢字展開・バックアップを完全破棄（非残留不変条件）
    clearGammaTransientState();
    state_ = SessionState::BETA;

    focusedSegmentIndex_ = std::clamp(
        focusedSegmentIndex_ + segmentDelta,
        0,
        static_cast<int>(currentSegments_.size()) - 1);
    charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
}

void MokzSession::moveSegmentFocusFromStage2(int segmentDelta) {
    if (currentSegments_.empty()) {
        clearGammaTransientState();
        state_ = SessionState::IDLE;
        return;
    }
    if (state_ == SessionState::GAMMA && kKeepGammaPopupOnSegmentMove) {
        const int curIdx    = std::clamp(focusedSegmentIndex_, 0,
                                         static_cast<int>(currentSegments_.size()) - 1);
        const int rawTarget = curIdx + segmentDelta;
        if (rawTarget < 0 || rawTarget >= static_cast<int>(currentSegments_.size())) {
            return;
        }
        if (selectedIndex_ >= 0 &&
            selectedIndex_ < static_cast<int>(currentCandidates_.size())) {
            applySelectedCandidateToFocused();
        }
        clearGammaTransientState();
        focusedSegmentIndex_ = std::clamp(
            rawTarget, 0, static_cast<int>(currentSegments_.size()) - 1);
        enterGammaPopup();
        charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        return;
    }
    closeGammaPopupToBeta(segmentDelta);
}

void MokzSession::moveSegmentFocusTo(int targetIndex) {
    if (currentSegments_.empty()) {
        clearGammaTransientState();
        state_ = SessionState::IDLE;
        return;
    }
    const int clamped = std::clamp(
        targetIndex, 0, static_cast<int>(currentSegments_.size()) - 1);
    if (state_ == SessionState::GAMMA) {
        if (selectedIndex_ >= 0 &&
            selectedIndex_ < static_cast<int>(currentCandidates_.size())) {
            applySelectedCandidateToFocused();
        }
        clearGammaTransientState();
        focusedSegmentIndex_ = clamped;
        enterGammaPopup();
    } else {
        focusedSegmentIndex_ = clamped;
        state_               = SessionState::BETA;
    }
    charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
}

std::string MokzSession::commitOnlyFirstSegment() {
    if (currentSegments_.empty()) {
        return {};
    }

    if (state_ == SessionState::GAMMA &&
        selectedIndex_ >= 0 &&
        selectedIndex_ < static_cast<int>(currentCandidates_.size())) {
        applySelectedCandidateToFocused();
    }

    const ViterbiSegment seg0 = currentSegments_[0];
    const std::string commitStr = seg0.word;

    lastCommit_.clear();
    if (!flatConvertedEdit_) {
        const bool hasValidSuffix =
            !seg0.stemYomi.empty() && !seg0.suffixWord.empty() &&
            seg0.word.size() > seg0.suffixWord.size() &&
            seg0.word.compare(seg0.word.size() - seg0.suffixWord.size(),
                              seg0.suffixWord.size(), seg0.suffixWord) == 0;
        if (hasValidSuffix) {
            const std::string stemWord = seg0.word.substr(0, seg0.word.size() - seg0.suffixWord.size());
            runtime_.history().recordCommit(seg0.stemYomi, stemWord);
        } else {
            runtime_.history().recordCommit(seg0.yomi, seg0.word);
        }
    }
    leftContext_.appendCommitted(commitStr, &runtime_.stage1());

    if (currentSegments_.size() == 1u) {
        resetInternal();
        return commitStr;
    }

    const int totalPreChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    const int cutChars      = std::clamp(seg0.endChar, 0, totalPreChars);
    if (cutChars > 0) {
        const size_t cutBytes = KanaUtils::charIndexToByteOffset(currentPreedit_, cutChars);
        currentPreedit_.erase(0, cutBytes);
        dualBuffer_.eraseCharRange(0, cutChars);
        rawInput_.assign(dualBuffer_.rawAscii().data(), dualBuffer_.rawAscii().size());
    }

    currentSegments_.erase(currentSegments_.begin());
    for (auto& seg : currentSegments_) {
        seg.startChar = std::max(0, seg.startChar - cutChars);
        seg.endChar   = std::max(seg.startChar, seg.endChar - cutChars);
    }

    focusedSegmentIndex_ = 0;
    charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
    clearGammaTransientState();
    state_               = SessionState::BETA;
    return commitStr;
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
    (void)showPopup;
    if (currentSegments_.empty()) {
        currentCandidates_.clear();
        return;
    }
    const DualBufferView dualView = dualBufferView();
    const hp_ime::LeftContextView leftCtx = leftContextView();
    CandidateBuilder::buildConversionCandidatesDynamic(
        runtime_, workspace_, currentPreedit_, rawInput_, currentSegments_,
        focusedSegmentIndex_, currentCandidates_, &dualView, &leftCtx);
}

void MokzSession::cancelConversionToInputting() {
    currentSegments_.clear();
    clearGammaTransientState();
    focusedSegmentIndex_ = 0;
    stage1FromPending_   = false;
    segEdit_.clear();
    if (currentPreedit_.empty() && romajiConverter_.pending().empty()) {
        state_   = SessionState::IDLE;
        charPos_ = 0;
        return;
    }
    state_               = SessionState::ALPHA;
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
    clearGammaTransientState();
    focusedSegmentIndex_ = 0;
    charPos_             = 0;
    tempAsciiMode_       = false;
    flatConvertedEdit_   = false;
    stage1FromPending_   = false;
    segEdit_.clear();
    pendingUndoPairs_.clear();
    clearFnCycleState();
    state_               = SessionState::IDLE;
}

void MokzSession::clearFnCycleState() noexcept {
    lastCycleFnKey_   = FnKey::None;
    fnCycleStep_      = 0;
    fnCycleIsNonConv_ = false;
    fnCycleSegment_   = -1;
}

void MokzSession::enterTempAsciiWithUppercase(char c) {
    // Issue #8 (MS-IME 準拠):
    // Shift + 大文字入力時は直前の日本語文を確定せず未確定のまま保持し、
    // 確定・キャンセルされるまで一時英語入力モード（tempAsciiMode_ = true）へ完全に切り替える。
    if (state_ == SessionState::ETA || state_ == SessionState::BETA ||
        state_ == SessionState::GAMMA) {
        std::string preserved = makeDisplayedTextForCommit();
        currentSegments_.clear();
        clearGammaTransientState();
        focusedSegmentIndex_ = 0;
        stage1FromPending_   = false;
        segEdit_.clear();
        romajiConverter_.clear();

        state_          = SessionState::ALPHA;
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
        selectedIndex_ = 0;
    }

    if (canAppendToPreedit(currentPreedit_, 1u, 1u)) {
        insertExplicitAsciiAtCursor(c);
        appendRawInputBounded(rawInput_, c);
    }
    tempAsciiMode_ = true;
    state_         = (!currentPreedit_.empty() || !romajiConverter_.pending().empty())
                         ? SessionState::ALPHA
                         : SessionState::IDLE;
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
    clearGammaTransientState();
    focusedSegmentIndex_ = 0;
    stage1FromPending_   = false;
    segEdit_.clear();

    currentSegments_ = segmentCurrentPreedit();
    if (!currentSegments_.empty()) {
        // 全セグメントの候補選択インデックスを必ず 0（1番目の最良候補）へ初期化する
        for (auto& seg : currentSegments_) {
            seg.candidateIndex = 0;
        }
        // 状態 β: 一括変換フェーズ (SSOT: state_ == BETA, 変換候補窓 閉・候補リスト空)
        // 初回 Space 押下直後は候補ウィンドウを開かず、先頭文節 (index = 0) を強調表示し、
        // 縦棒キャレットをコンポジション全体末尾へ配置する。
        charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        focusedSegmentIndex_ = 0;
        stage1FromPending_   = false;
        state_               = SessionState::BETA;
        buildSegmentCandidateList(/*showPopup=*/false);
        if (!currentCandidates_.empty() && !isActionTriggerIndex(0)) {
            currentSegments_[0].word           = currentCandidates_[0].text;
            currentSegments_[0].candidateIndex = 0;
        }
        clearGammaTransientState();
    } else {
        state_ = SessionState::IDLE;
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
    std::vector<std::pair<std::string, std::string>> committedPairs;
    if (!wasPending && !flatConvertedEdit_) {
        runtime_.history().recordCommit(yomi, chosen);
        committedPairs.emplace_back(yomi, chosen);
    }
    leftContext_.appendCommitted(chosen, &runtime_.stage1());
    saveLastCommitForUndo(
        chosen, SessionState::ALPHA, currentPreedit_, rawInput_, dualBuffer_,
        {}, 0, flatConvertedEdit_, tempAsciiMode_, std::move(committedPairs));
    resetInternal();
    return chosen;
}

std::string MokzSession::commitCurrentSelection() {
    if (state_ == SessionState::ETA) {
        return commitStage1Selection();
    }
    if (currentSegments_.empty()) return {};

    const std::string chosen = (state_ == SessionState::GAMMA &&
                                !currentCandidates_.empty() && selectedIndex_ >= 0 &&
                                selectedIndex_ < static_cast<int>(currentCandidates_.size()) &&
                                !currentCandidates_[static_cast<size_t>(selectedIndex_)].isAction())
                                   ? currentCandidates_[static_cast<size_t>(selectedIndex_)].text
                                   : currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word;

    std::vector<std::pair<std::string, std::string>> committedPairs;
    auto learnSegment = [&](const ViterbiSegment& seg) {
        if (flatConvertedEdit_) return;
        const bool hasValidSuffix =
            !seg.stemYomi.empty() && !seg.suffixWord.empty() &&
            seg.word.size() > seg.suffixWord.size() &&
            seg.word.compare(seg.word.size() - seg.suffixWord.size(),
                             seg.suffixWord.size(), seg.suffixWord) == 0;
        if (hasValidSuffix) {
            const std::string stemWord = seg.word.substr(0, seg.word.size() - seg.suffixWord.size());
            runtime_.history().recordCommit(seg.stemYomi, stemWord);
            committedPairs.emplace_back(seg.stemYomi, stemWord);
        } else {
            runtime_.history().recordCommit(seg.yomi, seg.word);
            committedPairs.emplace_back(seg.yomi, seg.word);
        }
    };

    // Issue #67: GAMMA 単文節全体確定も BETA と同様に learnSegment へ統一し、
    // 助詞付き文節の記録キー非対称（GAMMA 全体 vs BETA 語幹）を解消する。
    // 既存の (yomi, chosen) 履歴も読取側の whole + seg 両引きで引き続き参照される。
    if (state_ == SessionState::GAMMA && isCurrentSelectionWhole() && currentSegments_.size() == 1) {
        currentSegments_[0].word = chosen;
        learnSegment(currentSegments_[0]);
        leftContext_.appendCommitted(chosen, &runtime_.stage1());
        saveLastCommitForUndo(
            chosen, SessionState::BETA, currentPreedit_, rawInput_, dualBuffer_,
            currentSegments_, 0, flatConvertedEdit_, false, std::move(committedPairs));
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
    saveLastCommitForUndo(
        commitStr, SessionState::BETA, currentPreedit_, rawInput_, dualBuffer_,
        currentSegments_, focusedSegmentIndex_, flatConvertedEdit_, false, std::move(committedPairs));
    resetInternal();
    return commitStr;
}

SessionOutput MokzSession::selectCandidate(int index) {
    confirmUndoCommit();
    if (state_ != SessionState::ALPHA && state_ != SessionState::ETA &&
        state_ != SessionState::GAMMA) {
        return snapshot(false);
    }
    if (index < 0 || index >= static_cast<int>(currentCandidates_.size())) {
        return snapshot(false);
    }
    if (state_ == SessionState::GAMMA && isSingleKanjiTriggerIndex(index)) {
        (void)expandSingleKanjiCandidates();
        return snapshot(true);
    }
    if (state_ == SessionState::GAMMA && isReconvertJapaneseTriggerIndex(index)) {
        (void)reconvertFocusedSegmentAsJapanese();
        return snapshot(true);
    }
    selectedIndex_ = index;
    std::string committed;
    if (state_ == SessionState::ALPHA || state_ == SessionState::ETA) {
        committed = commitStage1Selection();
    } else {
        // S-1: GAMMA で別区切り候補（文節長違い）をマウスクリック確定した際も
        // resegmentFromFocused() を確実に適用し、後続文節の文字重複・誤学習を防ぐ。
        if (!isActionTriggerIndex(selectedIndex_)) {
            applySelectedCandidateToFocused();
        }
        committed = commitCurrentSelection();
    }
    return snapshot(true, std::move(committed));
}

SessionOutput MokzSession::commitOnDeactivate() {
    confirmUndoCommit();
    std::string committed;
    if (state_ == SessionState::ALPHA && !tempAsciiMode_ && !flatConvertedEdit_) {
        const IntentEvaluation intentEval = evaluateCurrentIntent();
        if ((intentEval.intent == InputIntent::LikelyEnglish ||
             intentEval.intent == InputIntent::MixedEnJaPreview) &&
            !intentEval.displayText.empty()) {
            committed = intentEval.displayText;
        } else {
            flushPendingAtCursor();
            committed = currentPreedit_;
        }
    } else {
        committed = makeDisplayedTextForCommit();
    }
    resetInternal();
    lastCommit_.clear();
    leftContext_.clear();
    return snapshot(!committed.empty(), std::move(committed));
}

SessionOutput MokzSession::reset() {
    resetInternal();
    lastCommit_.clear();
    leftContext_.clear();
    return snapshot(false);
}

namespace {

constexpr std::size_t kTableStateCount = 6; // IDLE, ALPHA, BETA, GAMMA, EPSILON, ETA

constexpr std::size_t tableStateIndex(SessionState s) noexcept {
    switch (s) {
    case SessionState::IDLE:    return 0;
    case SessionState::ALPHA:   return 1;
    case SessionState::BETA:    return 2;
    case SessionState::GAMMA:   return 3;
    case SessionState::EPSILON: return 4;
    case SessionState::ETA:     return 5;
    case SessionState::OFF:     return 0;
    }
    return 0;
}

template <class CommandEnum, class KeyIdEnum>
constexpr std::array<std::array<CommandEnum, static_cast<std::size_t>(KeyIdEnum::Count)>, kTableStateCount>
makeEmptyTable(CommandEnum fallback) noexcept {
    std::array<std::array<CommandEnum, static_cast<std::size_t>(KeyIdEnum::Count)>, kTableStateCount> t{};
    for (auto& row : t) {
        for (auto& cell : row) {
            cell = fallback;
        }
    }
    return t;
}

} // namespace

MokzSession::KeyId MokzSession::classifyKeyId(const KeyEvent& ev,
                                              char& outUpper,
                                              int& outDigit,
                                              FnKey& outFn) noexcept {
    outUpper = 0;
    outDigit = -1;
    outFn    = FnKey::None;

    const bool hasShift = ev.hasShift();
    const bool hasCtrl  = ev.hasCtrl();
    const bool hasAlt   = ev.hasAlt();
    const bool hasTab   = ev.hasTab();

    // Alt 修飾および Ctrl+Shift 併用ショートカットは常に透過する
    if (hasAlt || (hasCtrl && hasShift)) {
        return KeyId::Unknown;
    }

    const bool isPrintable = (ev.code == KeyCode::PrintableAscii &&
                              ev.ascii >= 0x20 && ev.ascii <= 0x7E);

    // Issue #14: Tab+1..9 同時押し限定
    if (hasTab) {
        if (!hasCtrl && !hasShift && isPrintable && ev.ascii >= '1' && ev.ascii <= '9') {
            outDigit = static_cast<int>(ev.ascii - '1');
            return KeyId::TabDigit;
        }
        return KeyId::Unknown;
    }

    if (hasCtrl) {
        if (isPrintable) {
            const char lc = (ev.ascii >= 'A' && ev.ascii <= 'Z')
                                ? static_cast<char>(ev.ascii - 'A' + 'a')
                                : ev.ascii;
            switch (lc) {
            case 'z': return KeyId::CtrlZ;
            case 'n': return KeyId::CtrlN;
            case 'd': return KeyId::CtrlD;
            case 'h': return KeyId::CtrlH;
            case 'm': return KeyId::CtrlM;
            case 'g': return KeyId::CtrlG;
            case 'u': outFn = FnKey::F6;  return KeyId::FnKey;
            case 'i': outFn = FnKey::F7;  return KeyId::FnKey;
            case 'o': outFn = FnKey::F8;  return KeyId::FnKey;
            case 'p': outFn = FnKey::F9;  return KeyId::FnKey;
            case 't': outFn = FnKey::F10; return KeyId::FnKey;
            default:  break;
            }
        }
        switch (ev.code) {
        case KeyCode::Enter:     return KeyId::CtrlEnter;
        case KeyCode::BackSpace: return KeyId::CtrlBackSpace;
        case KeyCode::Delete:    return KeyId::CtrlDelete;
        case KeyCode::Left:      return KeyId::CtrlLeft;
        case KeyCode::Right:     return KeyId::CtrlRight;
        case KeyCode::Down:      return KeyId::CtrlDown;
        default:                 return KeyId::Unknown;
        }
    }

    const FnKey fn = ev.toFnKey();
    if (fn != FnKey::None) {
        outFn = fn;
        return KeyId::FnKey;
    }

    switch (ev.code) {
    case KeyCode::Space:      return hasShift ? KeyId::ShiftSpace : KeyId::Space;
    case KeyCode::Enter:      return KeyId::Enter;
    case KeyCode::Tab:        return hasShift ? KeyId::ShiftTab : KeyId::Tab;
    case KeyCode::Escape:     return hasShift ? KeyId::ShiftEscape : KeyId::Escape;
    case KeyCode::BackSpace:  return hasShift ? KeyId::ShiftBackSpace : KeyId::BackSpace;
    case KeyCode::Delete:     return hasShift ? KeyId::Unknown : KeyId::Delete;
    case KeyCode::Left:       return hasShift ? KeyId::ShiftLeft : KeyId::Left;
    case KeyCode::Right:      return hasShift ? KeyId::ShiftRight : KeyId::Right;
    case KeyCode::Up:         return hasShift ? KeyId::ShiftUp : KeyId::Up;
    case KeyCode::Down:       return hasShift ? KeyId::ShiftDown : KeyId::Down;
    case KeyCode::PageUp:     return KeyId::PageUp;
    case KeyCode::PageDown:   return KeyId::PageDown;
    case KeyCode::Home:       return KeyId::Home;
    case KeyCode::End:        return KeyId::End;
    case KeyCode::Convert:    return hasShift ? KeyId::Unknown : KeyId::Convert;
    case KeyCode::NonConvert: return hasShift ? KeyId::Unknown : KeyId::NonConvert;
    case KeyCode::PrintableAscii:
        if (!isPrintable) return KeyId::Unknown;
        // #55 (AUD-06): PrintableAscii 経由の ' ' も Space / Shift+Space として統一処理する
        if (ev.ascii == ' ') {
            return hasShift ? KeyId::ShiftSpace : KeyId::Space;
        }
        // #55 (AUD-06): ShiftUpper は Shift 押下ありの英字のみに限定し、
        // CapsLock ON 由来（!hasShift の 'A'..'Z'）は通常ローマ字入力 (Printable) として扱う。
        if (hasShift &&
            ((ev.ascii >= 'A' && ev.ascii <= 'Z') ||
             (ev.ascii >= 'a' && ev.ascii <= 'z'))) {
            outUpper = static_cast<char>(
                (ev.ascii >= 'a' && ev.ascii <= 'z') ? (ev.ascii - 'a' + 'A') : ev.ascii);
            return KeyId::ShiftUpper;
        }
        return KeyId::Printable;
    default:
        return KeyId::Unknown;
    }
}

MokzSession::SessionCommand MokzSession::lookupCommand(KeymapProfile profile,
                                                       SessionState state,
                                                       KeyId keyId) noexcept {
    if (state == SessionState::OFF || keyId == KeyId::Unknown || keyId == KeyId::Count) {
        return SessionCommand::PassThrough;
    }

    using C = SessionCommand;
    using K = KeyId;
    using S = SessionState;

    // Table A: mozc プロファイル（ε 到達不能）
    static constexpr auto kMozcTable = []() constexpr {
        auto t = makeEmptyTable<C, K>(C::PassThrough);
        auto set = [&](S st, K k, C cmd) constexpr {
            t[tableStateIndex(st)][static_cast<std::size_t>(k)] = cmd;
        };

        // IDLE
        set(S::IDLE, K::Printable,      C::InsertChar);
        set(S::IDLE, K::ShiftUpper,     C::InsertShiftUpper);
        set(S::IDLE, K::Space,          C::InsertSpace);
        set(S::IDLE, K::ShiftSpace,     C::InsertAltSpace);
        set(S::IDLE, K::Enter,          C::IdleEnterClearContext);
        set(S::IDLE, K::BackSpace,      C::Revert);
        set(S::IDLE, K::CtrlBackSpace,  C::Undo);

        // ALPHA
        set(S::ALPHA, K::Printable,      C::InsertChar);
        set(S::ALPHA, K::ShiftUpper,     C::InsertShiftUpper);
        set(S::ALPHA, K::Space,          C::Convert);
        set(S::ALPHA, K::ShiftSpace,     C::Convert);
        set(S::ALPHA, K::Enter,          C::Commit);
        set(S::ALPHA, K::CtrlEnter,      C::Commit);
        set(S::ALPHA, K::Tab,            C::EnterPredictTab);
        set(S::ALPHA, K::ShiftTab,       C::EnterPredictTab);
        set(S::ALPHA, K::TabDigit,       C::DigitSelectIfSuggest);
        set(S::ALPHA, K::Escape,         C::ClearComposition);
        set(S::ALPHA, K::ShiftEscape,    C::ClearComposition);
        set(S::ALPHA, K::CtrlZ,          C::ClearComposition);
        set(S::ALPHA, K::BackSpace,      C::BackspaceChar);
        set(S::ALPHA, K::ShiftBackSpace, C::BackspaceChar);
        set(S::ALPHA, K::CtrlBackSpace,  C::BackspaceChar);
        set(S::ALPHA, K::Delete,         C::DeleteChar);
        set(S::ALPHA, K::Left,           C::MoveCursorLeft);
        set(S::ALPHA, K::Right,          C::MoveCursorRight);
        set(S::ALPHA, K::ShiftLeft,      C::MoveCursorLeft);
        set(S::ALPHA, K::ShiftRight,     C::MoveCursorRight);
        set(S::ALPHA, K::Up,             C::NoOp);
        set(S::ALPHA, K::Down,           C::EnterPredictDownOrNoOp);
        set(S::ALPHA, K::ShiftUp,        C::NoOp);
        set(S::ALPHA, K::ShiftDown,      C::NoOp);
        set(S::ALPHA, K::PageUp,         C::NoOp);
        set(S::ALPHA, K::PageDown,       C::EnterPredictPageDownOrNoOp);
        set(S::ALPHA, K::Home,           C::MoveCursorHome);
        set(S::ALPHA, K::End,            C::MoveCursorEnd);
        set(S::ALPHA, K::CtrlLeft,       C::MoveCursorHome);
        set(S::ALPHA, K::CtrlRight,      C::MoveCursorEnd);
        set(S::ALPHA, K::CtrlDown,       C::MoveCursorEnd);
        set(S::ALPHA, K::CtrlN,          C::MoveCursorEnd);
        set(S::ALPHA, K::CtrlH,          C::BackspaceChar);
        set(S::ALPHA, K::CtrlM,          C::Commit);
        set(S::ALPHA, K::CtrlG,          C::ClearComposition);
        set(S::ALPHA, K::Convert,        C::Convert);
        set(S::ALPHA, K::NonConvert,     C::CycleNonConvert);
        set(S::ALPHA, K::FnKey,          C::ConvertToFn);

        // BETA (CONVERTING_HIDDEN)
        set(S::BETA, K::Printable,      C::CommitAndInsertChar);
        set(S::BETA, K::ShiftUpper,     C::InsertShiftUpper);
        set(S::BETA, K::Space,          C::ConvertNext);
        set(S::BETA, K::ShiftSpace,     C::ConvertPrev);
        set(S::BETA, K::Enter,          C::Commit);
        set(S::BETA, K::CtrlEnter,      C::Commit);
        set(S::BETA, K::Tab,            C::ConvertNext);
        set(S::BETA, K::ShiftTab,       C::ConvertPrev);
        set(S::BETA, K::Escape,         C::CancelToComposition);
        set(S::BETA, K::ShiftEscape,    C::CancelToComposition);
        set(S::BETA, K::CtrlZ,          C::CancelToComposition);
        set(S::BETA, K::BackSpace,      C::CancelToComposition);
        set(S::BETA, K::ShiftBackSpace, C::CancelToComposition);
        set(S::BETA, K::CtrlBackSpace,  C::CancelToComposition);
        set(S::BETA, K::Delete,         C::CancelToComposition);
        set(S::BETA, K::Left,           C::SegmentFocusLeft);
        set(S::BETA, K::Right,          C::SegmentFocusRight);
        set(S::BETA, K::ShiftLeft,      C::SegmentWidthShrink);
        set(S::BETA, K::ShiftRight,     C::SegmentWidthExpand);
        set(S::BETA, K::Up,             C::ConvertPrev);
        set(S::BETA, K::Down,           C::ConvertNext);
        set(S::BETA, K::ShiftUp,        C::ConvertPrevPage);
        set(S::BETA, K::ShiftDown,      C::ConvertNextPage);
        set(S::BETA, K::PageUp,         C::ConvertPrevPage);
        set(S::BETA, K::PageDown,       C::ConvertNextPage);
        set(S::BETA, K::Home,           C::SegmentFocusFirst);
        set(S::BETA, K::End,            C::SegmentFocusLast);
        set(S::BETA, K::CtrlLeft,       C::SegmentFocusFirst);
        set(S::BETA, K::CtrlRight,      C::SegmentFocusLast);
        set(S::BETA, K::CtrlDown,       C::CommitOnlyFirstSegment);
        set(S::BETA, K::CtrlN,          C::CommitOnlyFirstSegment);
        set(S::BETA, K::CtrlH,          C::CancelToComposition);
        set(S::BETA, K::CtrlM,          C::Commit);
        set(S::BETA, K::CtrlG,          C::CancelToComposition);
        set(S::BETA, K::Convert,        C::ConvertNext);
        set(S::BETA, K::NonConvert,     C::CycleNonConvert);
        set(S::BETA, K::FnKey,          C::ConvertToFn);

        // GAMMA (CONVERTING_POPUP)
        set(S::GAMMA, K::Printable,      C::CommitAndInsertChar);
        set(S::GAMMA, K::ShiftUpper,     C::InsertShiftUpper);
        set(S::GAMMA, K::Space,          C::ConvertNext);
        set(S::GAMMA, K::ShiftSpace,     C::ConvertPrev);
        set(S::GAMMA, K::Enter,          C::CommitOrAction);
        set(S::GAMMA, K::CtrlEnter,      C::CommitOrAction);
        set(S::GAMMA, K::Tab,            C::ConvertNext);
        set(S::GAMMA, K::ShiftTab,       C::ConvertPrev);
        set(S::GAMMA, K::TabDigit,       C::DigitSelect);
        set(S::GAMMA, K::Escape,         C::CancelToComposition);
        set(S::GAMMA, K::ShiftEscape,    C::CancelToComposition);
        set(S::GAMMA, K::CtrlZ,          C::CancelToComposition);
        set(S::GAMMA, K::BackSpace,      C::CancelToComposition);
        set(S::GAMMA, K::ShiftBackSpace, C::CancelToComposition);
        set(S::GAMMA, K::CtrlBackSpace,  C::CancelToComposition);
        set(S::GAMMA, K::Delete,         C::CancelToComposition);
        set(S::GAMMA, K::CtrlD,          C::PurgeCandidate);
        set(S::GAMMA, K::CtrlDelete,     C::PurgeCandidate);
        set(S::GAMMA, K::Left,           C::SegmentFocusLeft);
        set(S::GAMMA, K::Right,          C::SegmentFocusRight);
        set(S::GAMMA, K::ShiftLeft,      C::SegmentWidthShrink);
        set(S::GAMMA, K::ShiftRight,     C::SegmentWidthExpand);
        set(S::GAMMA, K::Up,             C::ConvertPrev);
        set(S::GAMMA, K::Down,           C::ConvertNext);
        set(S::GAMMA, K::ShiftUp,        C::ConvertPrevPage);
        set(S::GAMMA, K::ShiftDown,      C::ConvertNextPage);
        set(S::GAMMA, K::PageUp,         C::ConvertPrevPage);
        set(S::GAMMA, K::PageDown,       C::ConvertNextPage);
        set(S::GAMMA, K::Home,           C::SegmentFocusFirst);
        set(S::GAMMA, K::End,            C::SegmentFocusLast);
        set(S::GAMMA, K::CtrlLeft,       C::SegmentFocusFirst);
        set(S::GAMMA, K::CtrlRight,      C::SegmentFocusLast);
        set(S::GAMMA, K::CtrlDown,       C::CommitOnlyFirstSegment);
        set(S::GAMMA, K::CtrlN,          C::CommitOnlyFirstSegment);
        set(S::GAMMA, K::CtrlH,          C::CancelToComposition);
        set(S::GAMMA, K::CtrlM,          C::CommitOrAction);
        set(S::GAMMA, K::CtrlG,          C::CancelToComposition);
        set(S::GAMMA, K::Convert,        C::ConvertNext);
        set(S::GAMMA, K::NonConvert,     C::CycleNonConvert);
        set(S::GAMMA, K::FnKey,          C::ConvertToFn);

        // ETA (隔離予測サブ状態 CONVERT_STAGE1)
        set(S::ETA, K::Printable,      C::CommitAndInsertChar);
        set(S::ETA, K::ShiftUpper,     C::InsertShiftUpper);
        set(S::ETA, K::Space,          C::Convert);
        set(S::ETA, K::ShiftSpace,     C::Convert);
        set(S::ETA, K::Enter,          C::PredictEnterCommit);
        set(S::ETA, K::CtrlEnter,      C::PredictEnterCommit);
        set(S::ETA, K::Tab,            C::PredictNext);
        set(S::ETA, K::ShiftTab,       C::PredictPrev);
        set(S::ETA, K::TabDigit,       C::DigitSelect);
        set(S::ETA, K::Escape,         C::PredictEscape);
        set(S::ETA, K::ShiftEscape,    C::PredictEscape);
        set(S::ETA, K::CtrlZ,          C::PredictEscape);
        set(S::ETA, K::BackSpace,      C::PredictEscape);
        set(S::ETA, K::ShiftBackSpace, C::PredictEscape);
        set(S::ETA, K::CtrlBackSpace,  C::PredictEscape);
        set(S::ETA, K::Delete,         C::NoOp);
        set(S::ETA, K::CtrlD,          C::PurgeCandidate);
        set(S::ETA, K::CtrlDelete,     C::PurgeCandidate);
        set(S::ETA, K::Left,           C::PredictGridMove);
        set(S::ETA, K::Right,          C::PredictGridMove);
        set(S::ETA, K::ShiftLeft,      C::NoOp);
        set(S::ETA, K::ShiftRight,     C::NoOp);
        set(S::ETA, K::CtrlLeft,       C::CandidateFirst);
        set(S::ETA, K::CtrlRight,      C::CandidateLast);
        set(S::ETA, K::Up,             C::PredictPrev);
        set(S::ETA, K::Down,           C::PredictNext);
        set(S::ETA, K::CtrlDown,       C::PredictNext);
        set(S::ETA, K::CtrlN,          C::PredictNext);
        set(S::ETA, K::PageUp,         C::PredictPageMove);
        set(S::ETA, K::PageDown,       C::PredictPageMove);
        set(S::ETA, K::CtrlH,          C::PredictEscape);
        set(S::ETA, K::CtrlM,          C::PredictEnterCommit);
        set(S::ETA, K::CtrlG,          C::PredictEscape);
        set(S::ETA, K::Convert,        C::Convert);
        set(S::ETA, K::NonConvert,     C::CycleNonConvert);
        set(S::ETA, K::FnKey,          C::ConvertToFn);

        return t;
    }();

    // コンパイル時保証: mozc テーブルからは ε (SEGMENT_EDITING) へ一切到達不能
    static_assert([&]() constexpr {
        for (const auto& row : kMozcTable) {
            for (const C cmd : row) {
                if (cmd == C::EnterFlatEditBackspace ||
                    cmd == C::EnterSegmentEditDelete ||
                    cmd == C::RevertSegmentToEdit ||
                    cmd == C::SegmentEditBackspace ||
                    cmd == C::SegmentEditDelete ||
                    cmd == C::SegmentEditMoveLeft ||
                    cmd == C::SegmentEditMoveRight ||
                    cmd == C::SegmentEditCursorHome ||
                    cmd == C::SegmentEditCursorEnd ||
                    cmd == C::SegmentEditCommitFirst ||
                    cmd == C::SegmentEditReconvert ||
                    cmd == C::SegmentEditEnter ||
                    cmd == C::SegmentEditRollback ||
                    cmd == C::SegmentEditShiftUpper ||
                    cmd == C::SegmentEditPrintable) {
                    return false;
                }
            }
        }
        return true;
    }(), "mozc keymap must never reach EPSILON (SEGMENT_EDITING)");

    // Table B: msime プロファイル（ε 隔離サブ状態あり / §3.3 0 文字待機脱出対応）
    static constexpr auto kMsImeTable = []() constexpr {
        auto t = kMozcTable;
        auto set = [&](S st, K k, C cmd) constexpr {
            t[tableStateIndex(st)][static_cast<std::size_t>(k)] = cmd;
        };

        // IDLE
        set(S::IDLE, K::BackSpace, C::PassThrough);

        // ALPHA (msime では Ctrl+Z 非割当)
        set(S::ALPHA, K::CtrlZ, C::PassThrough);

        // BETA
        set(S::BETA, K::Escape,         C::RevertSegmentToEdit);
        set(S::BETA, K::CtrlZ,          C::PassThrough);
        set(S::BETA, K::BackSpace,      C::EnterFlatEditBackspace);
        set(S::BETA, K::CtrlH,          C::EnterFlatEditBackspace);
        set(S::BETA, K::CtrlG,          C::RevertSegmentToEdit);
        set(S::BETA, K::CtrlBackSpace,  C::RevertSegmentToEdit);
        set(S::BETA, K::ShiftBackSpace, C::RevertSegmentToEdit);
        set(S::BETA, K::Delete,         C::EnterSegmentEditDelete);
        set(S::BETA, K::Up,             C::NoOp);
        set(S::BETA, K::Down,           C::NoOp);
        set(S::BETA, K::ShiftUp,        C::NoOp);
        set(S::BETA, K::ShiftDown,      C::NoOp);
        set(S::BETA, K::PageUp,         C::NoOp);
        set(S::BETA, K::PageDown,       C::NoOp);

        // GAMMA
        set(S::GAMMA, K::Escape,         C::ClosePopup);
        set(S::GAMMA, K::Enter,          C::MsImeEnterInGamma);
        set(S::GAMMA, K::CtrlEnter,      C::MsImeEnterInGamma);
        set(S::GAMMA, K::CtrlM,          C::MsImeEnterInGamma);
        set(S::GAMMA, K::CtrlG,          C::ClosePopup);
        set(S::GAMMA, K::CtrlH,          C::ClosePopup);
        set(S::GAMMA, K::CtrlZ,          C::PassThrough);
        set(S::GAMMA, K::BackSpace,      C::ClosePopup);
        set(S::GAMMA, K::CtrlBackSpace,  C::RevertSegmentToEdit);
        set(S::GAMMA, K::ShiftBackSpace, C::RevertSegmentToEdit);
        set(S::GAMMA, K::Delete,         C::ClosePopup);
        set(S::GAMMA, K::Home,           C::CandidateFirst);
        set(S::GAMMA, K::End,            C::CandidateLast);
        set(S::GAMMA, K::CtrlLeft,       C::CandidateFirst);
        set(S::GAMMA, K::CtrlRight,      C::CandidateLast);

        // ETA (msime では他状態と統一して Ctrl+Z は非割当・透過)
        set(S::ETA, K::CtrlZ,            C::PassThrough);

        // EPSILON (msime 専用隔離サブ状態)
        set(S::EPSILON, K::Printable,      C::SegmentEditPrintable);
        set(S::EPSILON, K::ShiftUpper,     C::SegmentEditShiftUpper);
        set(S::EPSILON, K::Space,          C::SegmentEditReconvert);
        set(S::EPSILON, K::ShiftSpace,     C::SegmentEditReconvert);
        set(S::EPSILON, K::Tab,            C::SegmentEditReconvert);
        set(S::EPSILON, K::ShiftTab,       C::SegmentEditReconvert);
        set(S::EPSILON, K::Enter,          C::SegmentEditEnter);
        set(S::EPSILON, K::CtrlEnter,      C::SegmentEditEnter);
        set(S::EPSILON, K::Escape,         C::SegmentEditRollback);
        set(S::EPSILON, K::ShiftEscape,    C::CancelToComposition);
        set(S::EPSILON, K::BackSpace,      C::SegmentEditBackspace);
        set(S::EPSILON, K::ShiftBackSpace, C::SegmentEditBackspace);
        set(S::EPSILON, K::CtrlBackSpace,  C::SegmentEditBackspace);
        set(S::EPSILON, K::Delete,         C::SegmentEditDelete);
        set(S::EPSILON, K::Left,           C::SegmentEditMoveLeft);
        set(S::EPSILON, K::Right,          C::SegmentEditMoveRight);
        set(S::EPSILON, K::ShiftLeft,      C::SegmentEditMoveLeft);
        set(S::EPSILON, K::ShiftRight,     C::SegmentEditMoveRight);
        set(S::EPSILON, K::CtrlLeft,       C::SegmentEditCursorHome);
        set(S::EPSILON, K::CtrlRight,      C::SegmentEditCursorEnd);
        set(S::EPSILON, K::CtrlDown,       C::SegmentEditCommitFirst);
        set(S::EPSILON, K::CtrlN,          C::SegmentEditCommitFirst);
        set(S::EPSILON, K::Home,           C::NoOp);
        set(S::EPSILON, K::End,            C::NoOp);
        set(S::EPSILON, K::Up,             C::NoOp);
        set(S::EPSILON, K::Down,           C::NoOp);
        set(S::EPSILON, K::ShiftUp,        C::NoOp);
        set(S::EPSILON, K::ShiftDown,      C::NoOp);
        set(S::EPSILON, K::PageUp,         C::NoOp);
        set(S::EPSILON, K::PageDown,       C::NoOp);
        set(S::EPSILON, K::CtrlH,          C::SegmentEditBackspace);
        set(S::EPSILON, K::CtrlM,          C::SegmentEditEnter);
        set(S::EPSILON, K::CtrlG,          C::SegmentEditRollback);
        set(S::EPSILON, K::Convert,        C::SegmentEditReconvert);
        set(S::EPSILON, K::NonConvert,     C::CycleNonConvert);
        set(S::EPSILON, K::FnKey,          C::ConvertToFn);

        return t;
    }();

    const std::size_t si = tableStateIndex(state);
    const std::size_t ki = static_cast<std::size_t>(keyId);
    return (profile == KeymapProfile::MsIme) ? kMsImeTable[si][ki] : kMozcTable[si][ki];
}

MokzSession::ResolvedKeyAction MokzSession::resolveKeyAction(const KeyEvent& ev) const noexcept {
    ResolvedKeyAction res{};
    res.keyId = classifyKeyId(ev, res.shiftUppercaseChar, res.digitSelectIndex, res.fnKey);
    res.command = lookupCommand(profile_, state_, res.keyId);

    const bool hasText       = !currentPreedit_.empty() || !romajiConverter_.pending().empty();
    const bool hasCandidates = !currentCandidates_.empty();
    const bool hasSegments   = !currentSegments_.empty();

    // 状態依存の成立条件をここで厳密化し、wouldConsume() と handleKeyEvent() の完全一致を保証する
    if ((res.command == SessionCommand::ConvertToFn ||
         res.command == SessionCommand::CycleNonConvert) &&
        !hasText && state_ != SessionState::EPSILON) {
        res.command = SessionCommand::PassThrough;
        return res;
    }

    if (state_ == SessionState::ALPHA && tempAsciiMode_) {
        switch (res.command) {
        case SessionCommand::EnterPredictTab:
        case SessionCommand::EnterPredictDownOrNoOp:
        case SessionCommand::EnterPredictPageDownOrNoOp:
        case SessionCommand::NoOp:
            res.command = SessionCommand::NoOp;
            return res;
        case SessionCommand::DigitSelectIfSuggest:
            res.command = SessionCommand::PassThrough;
            return res;
        default:
            break;
        }
    }

    switch (res.command) {
    case SessionCommand::DigitSelectIfSuggest:
        res.command = hasCandidates ? SessionCommand::DigitSelect : SessionCommand::PassThrough;
        break;
    case SessionCommand::DigitSelect:
        if (!hasCandidates) res.command = SessionCommand::PassThrough;
        break;
    case SessionCommand::EnterPredictTab:
        if (!hasText) res.command = SessionCommand::PassThrough;
        break;
    case SessionCommand::EnterPredictDownOrNoOp:
    case SessionCommand::EnterPredictPageDownOrNoOp:
        if (!hasCandidates) res.command = SessionCommand::PassThrough;
        break;
    case SessionCommand::PurgeCandidate:
        if (!hasCandidates) res.command = SessionCommand::PassThrough;
        break;
    case SessionCommand::ConvertNextPage:
    case SessionCommand::ConvertPrevPage:
        if (state_ == SessionState::GAMMA && !hasCandidates) {
            res.command = SessionCommand::PassThrough;
        } else if (state_ == SessionState::BETA && !hasSegments) {
            res.command = SessionCommand::PassThrough;
        }
        break;
    case SessionCommand::PredictPageMove:
        if (!hasCandidates) res.command = SessionCommand::PassThrough;
        break;
    case SessionCommand::PredictGridMove:
        if (!isGridColumnNavigationActive()) {
            res.command = (res.keyId == KeyId::Right)
                              ? SessionCommand::PredictEnterCommit
                              : SessionCommand::NoOp;
        }
        break;
    case SessionCommand::SegmentFocusLeft:
    case SessionCommand::SegmentFocusRight:
    case SessionCommand::SegmentFocusFirst:
    case SessionCommand::SegmentFocusLast:
    case SessionCommand::SegmentWidthShrink:
    case SessionCommand::SegmentWidthExpand:
    case SessionCommand::CommitOnlyFirstSegment:
        if (!hasSegments) res.command = SessionCommand::PassThrough;
        break;
    case SessionCommand::CandidateFirst:
    case SessionCommand::CandidateLast:
        if (!hasCandidates) res.command = SessionCommand::PassThrough;
        break;
    case SessionCommand::Undo:
        if (!canUndoLastCommit()) res.command = SessionCommand::PassThrough;
        break;
    default:
        break;
    }

    return res;
}

bool MokzSession::wouldConsume(const KeyEvent& ev) const noexcept {
    return resolveKeyAction(ev).consumed();
}

SessionOutput MokzSession::handleFnKey(FnKey fnKey, bool fromNonConvert) {
    tempAsciiMode_ = false;
    FnKey effectiveFn = fnKey;
    KanaUtils::AlphaCaseCycle alphaCase = KanaUtils::AlphaCaseCycle::Default;
    if (fromNonConvert) {
        const uint8_t nextStep =
            (fnCycleIsNonConv_ && fnCycleSegment_ == focusedSegmentIndex_)
                ? static_cast<uint8_t>((fnCycleStep_ + 1u) % 3u)
                : 0u;
        fnCycleStep_      = nextStep;
        fnCycleIsNonConv_ = true;
        lastCycleFnKey_   = FnKey::None;
        fnCycleSegment_   = focusedSegmentIndex_;
        effectiveFn       = (nextStep == 0u) ? FnKey::F6
                                             : (nextStep == 1u ? FnKey::F7 : FnKey::F8);
    } else if (fnKey == FnKey::F9 || fnKey == FnKey::F10) {
        const uint8_t nextStep =
            (!fnCycleIsNonConv_ && lastCycleFnKey_ == fnKey && fnCycleSegment_ == focusedSegmentIndex_)
                ? static_cast<uint8_t>((fnCycleStep_ + 1u) % 3u)
                : 0u;
        fnCycleStep_      = nextStep;
        fnCycleIsNonConv_ = false;
        lastCycleFnKey_   = fnKey;
        fnCycleSegment_   = focusedSegmentIndex_;
        alphaCase         = static_cast<KanaUtils::AlphaCaseCycle>(nextStep);
    } else {
        clearFnCycleState();
    }
    fnKey = effectiveFn;

    if (state_ == SessionState::EPSILON) {
        if (isSegmentEditEmpty()) {
            // §3.3: 0 文字待機中の F6〜F10 は空文節を破棄し、残りがあれば β へ文字種変換（全空なら IDLE）
            discardEmptySegmentAndRebuildToBeta(+1);
            if (state_ == SessionState::IDLE || currentSegments_.empty()) {
                clearFnCycleState();
                return snapshot(true);
            }
            // 下の通常 BETA 文字種変換へフォールスルー
        } else {
            flushPendingInSegmentEditing();
            const bool isKanaFn = (fnKey == FnKey::F6 || fnKey == FnKey::F7 || fnKey == FnKey::F8);
            auto convertFnText = [&](const std::string& srcText, const std::string& srcRaw) -> std::string {
                auto& scratch = workspace_.fallback();
                std::string base = srcText;
                if (isKanaFn && KanaUtils::hasAsciiAlpha(srcText)) {
                    bool convTrunc = false;
                    const size_t n = RomajiConverter::convertAsciiToKanaFixed(
                        srcText, scratch.kanaBuf, FallbackScratch::kBufCap, &convTrunc);
                    if (convTrunc) return srcText;
                    if (n > 0) base.assign(scratch.kanaBuf, n);
                }
                if (fnKey == FnKey::F6) return base;
                if (fnKey == FnKey::F7) {
                    bool convTrunc = false;
                    const size_t n = KanaUtils::toFullWidthKatakanaFixed(
                        base, scratch.kataBuf, FallbackScratch::kBufCap, &convTrunc);
                    if (convTrunc) return srcText;
                    return std::string(scratch.kataBuf, n);
                }
                if (fnKey == FnKey::F8) {
                    bool convTrunc = false;
                    const size_t n = KanaUtils::toHalfWidthKanaFixed(
                        base, scratch.halfKataBuf, FallbackScratch::kBufCap, &convTrunc);
                    if (convTrunc) return srcText;
                    return std::string(scratch.halfKataBuf, n);
                }
                return KanaUtils::applyFnConversion(base, srcRaw, fnKey, alphaCase);
            };

            if (segEdit_.editPreedit.empty()) {
                discardEmptySegmentAndRebuildToBeta(+1);
                return snapshot(true);
            }
            const std::string srcRaw = !segEdit_.editDual.rawAscii().empty()
                                           ? segEdit_.editDual.rawAscii()
                                           : segEdit_.editRawInput;
            const std::string segYomi = segEdit_.editPreedit;
            std::string segWord       = convertFnText(segEdit_.editPreedit, srcRaw);

            if (segWord.empty()) {
                discardEmptySegmentAndRebuildToBeta(+1);
                return snapshot(true);
            }

            std::string newPreedit  = segEdit_.leftYomi;
            DualInputBuffer newDual = std::move(segEdit_.leftDual);
            std::vector<ViterbiSegment> newSegments;
            newSegments.reserve(segEdit_.leftSegments.size() + 1u + segEdit_.rightSegments.size());
            for (auto& lseg : segEdit_.leftSegments) {
                newSegments.push_back(std::move(lseg));
            }
            const int midIdx   = static_cast<int>(newSegments.size());
            const int midStart = static_cast<int>(KanaUtils::countUtf8Chars(newPreedit));
            const int midChars = static_cast<int>(KanaUtils::countUtf8Chars(segYomi));
            newPreedit += segYomi;
            insertPlainUtf8IntoDual(newDual, midStart, segYomi);
            newSegments.push_back(ViterbiSegment{
                midStart, midStart + midChars, std::move(segWord), segYomi, segYomi, "", 0, false
            });
            const int rightOffset = static_cast<int>(KanaUtils::countUtf8Chars(newPreedit));
            newPreedit += segEdit_.rightYomi;
            appendDualBuffer(newDual, segEdit_.rightDual);
            for (auto& rseg : segEdit_.rightSegments) {
                rseg.startChar     += rightOffset;
                rseg.endChar       += rightOffset;
                rseg.candidateIndex = 0;
                newSegments.push_back(std::move(rseg));
            }

            currentPreedit_      = std::move(newPreedit);
            dualBuffer_          = std::move(newDual);
            rawInput_.assign(dualBuffer_.rawAscii().data(), dualBuffer_.rawAscii().size());
            currentSegments_     = std::move(newSegments);
            focusedSegmentIndex_ = midIdx;
            if (fromNonConvert || fnKey == FnKey::F9 || fnKey == FnKey::F10) {
                fnCycleSegment_ = midIdx;
            }
            charPos_             = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
            stage1FromPending_   = false;
            clearGammaTransientState();
            segEdit_.clear();
            state_ = SessionState::BETA;
            return snapshot(true);
        }
    }
    flushPendingAtCursor();

    auto applyKanaFnFixed = [&](std::string_view baseKana,
                                const std::string& rawAscii,
                                FnKey key,
                                std::string_view originalFallback,
                                bool& outTruncated) -> std::string {
        outTruncated = false;
        auto& scratch = workspace_.fallback();
        if (key == FnKey::F6) {
            return std::string(baseKana);
        }
        if (key == FnKey::F7) {
            const size_t n = KanaUtils::toFullWidthKatakanaFixed(
                baseKana, scratch.kataBuf, FallbackScratch::kBufCap, &outTruncated);
            if (outTruncated) return std::string(originalFallback);
            return std::string(scratch.kataBuf, n);
        }
        if (key == FnKey::F8) {
            const size_t n = KanaUtils::toHalfWidthKanaFixed(
                baseKana, scratch.halfKataBuf, FallbackScratch::kBufCap, &outTruncated);
            if (outTruncated) return std::string(originalFallback);
            return std::string(scratch.halfKataBuf, n);
        }
        return KanaUtils::applyFnConversion(std::string(baseKana), rawAscii, key, alphaCase);
    };

    const bool isKanaFn = (fnKey == FnKey::F6 || fnKey == FnKey::F7 || fnKey == FnKey::F8);

    if (state_ == SessionState::ALPHA || state_ == SessionState::ETA || currentSegments_.empty()) {
        const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        bool forcedTruncated = false;
        const bool needForced =
            isKanaFn && (KanaUtils::hasAsciiAlpha(currentPreedit_) ||
                         KanaUtils::hasAsciiAlpha(dualBuffer_.rawAscii()));
        const std::string_view baseKana =
            needForced
                ? buildForcedKanaForRangeFixed(0, totalChars, &forcedTruncated)
                : std::string_view(currentPreedit_);
        const std::string rawForFull =
            !dualBuffer_.rawAscii().empty() ? dualBuffer_.rawAscii() : rawInput_;
        bool convTruncated = false;
        const std::string converted =
            forcedTruncated
                ? currentPreedit_
                : applyKanaFnFixed(baseKana, rawForFull, fnKey, currentPreedit_, convTruncated);
        const std::string segYomi =
            (isKanaFn && !forcedTruncated && !convTruncated)
                ? std::string(baseKana)
                : currentPreedit_;

        currentSegments_.clear();
        currentSegments_.push_back({0, totalChars, converted, segYomi, segYomi, "", 0, false});
        focusedSegmentIndex_ = 0;
        if (fromNonConvert || fnKey == FnKey::F9 || fnKey == FnKey::F10) {
            fnCycleSegment_ = 0;
        }
        charPos_             = totalChars;
        stage1FromPending_   = false;
        clearGammaTransientState();
        state_               = SessionState::BETA;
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

    // Issue #20 / AUD-03: F6/F7/F8 は英語判定文節に対しても生 ASCII からローマ字→かな変換を貫通実行する。
    // 万一スクラッチ容量超過が起きた場合は末尾切り捨てを行わず元の seg.word / seg.yomi を保持する。
    const bool needForcedKana =
        isKanaFn && (seg.isEnglishNode ||
                     KanaUtils::hasAsciiAlpha(seg.yomi) ||
                     KanaUtils::hasAsciiAlpha(seg.word));
    bool forcedTruncated = false;
    const std::string_view baseKana =
        needForcedKana
            ? buildForcedKanaForRangeFixed(seg.startChar, seg.endChar, &forcedTruncated)
            : std::string_view(seg.yomi);
    bool convTruncated = false;
    if (!forcedTruncated && !(needForcedKana && baseKana.empty())) {
        const std::string converted =
            applyKanaFnFixed(baseKana, rawForSeg, fnKey, seg.word, convTruncated);
        if (!convTruncated) {
            seg.word = converted;
            if (isKanaFn) {
                seg.isEnglishNode = false;
                if (KanaUtils::hasAsciiAlpha(seg.yomi) && !baseKana.empty()) {
                    seg.yomi     = std::string(baseKana);
                    seg.stemYomi = seg.yomi;
                }
            }
        }
    }
    // F6〜F10 は Table A / B 共通で ConvertTo* -> β（γ の候補窓・単漢字展開・バックアップを完全解除）
    seg.candidateIndex = 0;
    if (fromNonConvert || fnKey == FnKey::F9 || fnKey == FnKey::F10) {
        fnCycleSegment_ = focusedSegmentIndex_;
    }
    clearGammaTransientState();
    state_ = SessionState::BETA;
    return snapshot(true);
}

SessionOutput MokzSession::handleTempAsciiKey(const KeyEvent& ev, const ResolvedKeyAction& action) {
    switch (action.command) {
    case SessionCommand::Convert:
        startViterbiConversion();
        return snapshot(true);

    case SessionCommand::Commit: {
        flushPendingAtCursor();
        std::string commitStr = currentPreedit_;
        leftContext_.appendCommitted(commitStr, &runtime_.stage1());
        saveLastCommitForUndo(
            commitStr, SessionState::ALPHA, currentPreedit_, rawInput_, dualBuffer_,
            {}, 0, flatConvertedEdit_, true);
        resetInternal();
        return snapshot(true, std::move(commitStr));
    }

    case SessionCommand::ClearComposition:
        resetInternal();
        return snapshot(true);

    case SessionCommand::InsertShiftUpper:
        if (canAppendToPreedit(currentPreedit_, 1u, 1u)) {
            insertExplicitAsciiAtCursor(action.shiftUppercaseChar);
            appendRawInputBounded(rawInput_, action.shiftUppercaseChar);
        }
        return snapshot(true);

    case SessionCommand::InsertChar: {
        if (!canAppendToPreedit(currentPreedit_, 1u, 1u)) {
            return snapshot(true);
        }
        if (ev.ascii == '.') {
            appendRawInputBounded(rawInput_, ev.ascii);
            insertUnitsAtCursor({{"。", ".", false}}, FLAG_NONE);
            return snapshot(true);
        }
        if (ev.ascii == ',') {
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
            (void)tryAutoSplitTempAsciiToJapanese();
        }
        return snapshot(true);
    }

    case SessionCommand::BackspaceChar:
    case SessionCommand::DeleteChar:
    case SessionCommand::MoveCursorLeft:
    case SessionCommand::MoveCursorRight:
    case SessionCommand::MoveCursorHome:
    case SessionCommand::MoveCursorEnd:
        return handleInputtingKey(ev, action);

    case SessionCommand::NoOp:
        return snapshot(true);

    default:
        return snapshot(false);
    }
}

SessionOutput MokzSession::handleInputtingKey(const KeyEvent& ev, const ResolvedKeyAction& action) {
    if (tempAsciiMode_ && currentPreedit_.empty() && romajiConverter_.pending().empty()) {
        tempAsciiMode_ = false;
    }

    switch (action.command) {
    case SessionCommand::BackspaceChar:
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

    case SessionCommand::DeleteChar: {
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

    case SessionCommand::MoveCursorLeft:
    case SessionCommand::MoveCursorRight:
    case SessionCommand::MoveCursorHome:
    case SessionCommand::MoveCursorEnd: {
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
        if (action.command == SessionCommand::MoveCursorHome) {
            charPos_ = 0;
        } else if (action.command == SessionCommand::MoveCursorEnd) {
            charPos_ = totalChars;
        } else {
            charPos_ = std::clamp(
                charPos_ + (action.command == SessionCommand::MoveCursorRight ? 1 : -1),
                0, totalChars);
        }
        if (!tempAsciiMode_) {
            updateInputtingSuggestions();
        }
        return snapshot(true);
    }

    case SessionCommand::DigitSelect: {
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

    case SessionCommand::EnterPredictTab:
        if (flatConvertedEdit_) {
            return snapshot(true);
        }
        tempAsciiMode_     = false;
        stage1FromPending_ = !romajiConverter_.pending().empty() && romajiConverter_.pending() != "n";
        if (currentCandidates_.empty()) {
            flushPendingAtCursor();
            updateInputtingSuggestions();
        } else if (!romajiConverter_.pending().empty() && !stage1FromPending_) {
            flushPendingAtCursor();
        }
        if (!currentCandidates_.empty()) {
            state_         = SessionState::ETA;
            const int n    = static_cast<int>(currentCandidates_.size());
            selectedIndex_ = ev.hasShift() ? (n - 1) : 0;
        }
        return snapshot(true);

    case SessionCommand::EnterPredictDownOrNoOp:
    case SessionCommand::EnterPredictPageDownOrNoOp: {
        tempAsciiMode_     = false;
        stage1FromPending_ = !romajiConverter_.pending().empty() && romajiConverter_.pending() != "n";
        if (!romajiConverter_.pending().empty() && !stage1FromPending_) {
            flushPendingAtCursor();
        }
        state_ = SessionState::ETA;
        const int n = static_cast<int>(currentCandidates_.size());
        selectedIndex_ = (action.command == SessionCommand::EnterPredictDownOrNoOp)
                             ? ((n > 1) ? 1 : 0)
                             : std::min(capabilities_.pageSize, n - 1);
        return snapshot(true);
    }

    case SessionCommand::InsertSpace:
    case SessionCommand::InsertAltSpace: {
        lastCommit_.clear();
        std::string spaceStr = (action.command == SessionCommand::InsertAltSpace)
                                   ? std::string(" ")
                                   : std::string("\xE3\x80\x80");
        leftContext_.appendCommitted(spaceStr, &runtime_.stage1());
        return snapshot(true, std::move(spaceStr));
    }

    case SessionCommand::Convert:
        startViterbiConversion();
        return snapshot(true);

    case SessionCommand::Commit: {
        const IntentEvaluation intentEval = evaluateCurrentIntent();
        tempAsciiMode_ = false;
        if ((intentEval.intent == InputIntent::LikelyEnglish ||
             intentEval.intent == InputIntent::MixedEnJaPreview) &&
            !intentEval.displayText.empty()) {
            std::string commitStr = intentEval.displayText;
            leftContext_.appendCommitted(commitStr, &runtime_.stage1());
            saveLastCommitForUndo(
                commitStr, SessionState::ALPHA, currentPreedit_, rawInput_, dualBuffer_,
                {}, 0, flatConvertedEdit_, false);
            resetInternal();
            return snapshot(true, std::move(commitStr));
        }
        flushPendingAtCursor();
        std::string commitStr = currentPreedit_;
        std::vector<std::pair<std::string, std::string>> committedPairs;
        if (!flatConvertedEdit_) {
            runtime_.history().recordCommit(commitStr, commitStr);
            committedPairs.emplace_back(commitStr, commitStr);
        }
        leftContext_.appendCommitted(commitStr, &runtime_.stage1());
        saveLastCommitForUndo(
            commitStr, SessionState::ALPHA, currentPreedit_, rawInput_, dualBuffer_,
            {}, 0, flatConvertedEdit_, false, std::move(committedPairs));
        resetInternal();
        return snapshot(true, std::move(commitStr));
    }

    case SessionCommand::ClearComposition:
        resetInternal();
        return snapshot(true);

    case SessionCommand::InsertShiftUpper:
        enterTempAsciiWithUppercase(action.shiftUppercaseChar);
        return snapshot(true);

    case SessionCommand::InsertChar: {
        if (!canAppendToPreedit(currentPreedit_, 1u, 1u)) {
            return snapshot(true);
        }
        (void)tryPromotePrecedingAsciiPunctuation(ev.ascii);

        const bool isCodeSymbol =
            (ev.ascii == '/' || ev.ascii == '_' || ev.ascii == '-' ||
             ev.ascii == '(' || ev.ascii == ')' || ev.ascii == ':');
        if (isCodeSymbol && (!currentPreedit_.empty() || !romajiConverter_.pending().empty())) {
            const IntentEvaluation curIntent = evaluateCurrentIntent();
            if (curIntent.intent == InputIntent::LikelyEnglish) {
                flushPendingAtCursor();
                const std::string sym(1, ev.ascii);
                if (insertUnitsAtCursor({{sym, sym, false}}, FLAG_NONE)) {
                    appendRawInputBounded(rawInput_, ev.ascii);
                }
                state_ = (!currentPreedit_.empty() || !romajiConverter_.pending().empty())
                             ? SessionState::ALPHA
                             : SessionState::IDLE;
                updateInputtingSuggestions();
                return snapshot(true);
            }
        }
        const RomajiConverter prevRomaji = romajiConverter_;
        auto res = romajiConverter_.feedWithUnits(ev.ascii);
        if (!res.units.empty()) {
            if (insertUnitsAtCursor(res.units)) {
                appendRawInputBounded(rawInput_, ev.ascii);
            } else {
                // 上限超過でかなが破棄された場合、rawInput_ と pending を進めず整合を保つ
                romajiConverter_ = prevRomaji;
            }
        } else {
            appendRawInputBounded(rawInput_, ev.ascii);
        }
        state_ = (!currentPreedit_.empty() || !romajiConverter_.pending().empty())
                     ? SessionState::ALPHA
                     : SessionState::IDLE;
        updateInputtingSuggestions();
        return snapshot(true);
    }

    case SessionCommand::NoOp:
        return snapshot(true);

    default:
        return snapshot(false);
    }
}

SessionOutput MokzSession::handleStage1Key(const KeyEvent& ev, const ResolvedKeyAction& action) {
    switch (action.command) {
    case SessionCommand::PurgeCandidate: {
        if (!runtime_.learningEnabled()) {
            return snapshot(true);
        }
        const int delIdx = std::clamp(selectedIndex_, 0, static_cast<int>(currentCandidates_.size()) - 1);
        if (!currentCandidates_[static_cast<size_t>(delIdx)].isAction()) {
            runtime_.history().purgeWord(currentCandidates_[static_cast<size_t>(delIdx)].text);
            currentCandidates_.erase(currentCandidates_.begin() + delIdx);
        }
        if (currentCandidates_.empty()) {
            state_             = SessionState::ALPHA;
            stage1FromPending_ = false;
            updateInputtingSuggestions();
        } else {
            selectedIndex_ = std::clamp(delIdx, 0, static_cast<int>(currentCandidates_.size()) - 1);
        }
        return snapshot(true);
    }

    case SessionCommand::DigitSelect: {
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

    case SessionCommand::PredictPageMove: {
        const int delta = (ev.code == KeyCode::PageDown) ? capabilities_.pageSize : -capabilities_.pageSize;
        selectedIndex_  = std::clamp(
            selectedIndex_ + delta, 0, static_cast<int>(currentCandidates_.size()) - 1);
        return snapshot(true);
    }

    case SessionCommand::CandidateFirst:
    case SessionCommand::CandidateLast:
        if (!currentCandidates_.empty()) {
            selectedIndex_ = (action.command == SessionCommand::CandidateFirst)
                                 ? 0
                                 : (static_cast<int>(currentCandidates_.size()) - 1);
        }
        return snapshot(true);

    case SessionCommand::Convert:
        startViterbiConversion();
        return snapshot(true);

    case SessionCommand::PredictNext:
        if (!currentCandidates_.empty()) {
            selectedIndex_ = (selectedIndex_ + 1) % static_cast<int>(currentCandidates_.size());
        }
        return snapshot(true);

    case SessionCommand::PredictPrev:
        if (!currentCandidates_.empty()) {
            const int n    = static_cast<int>(currentCandidates_.size());
            selectedIndex_ = (selectedIndex_ - 1 + n) % n;
        }
        return snapshot(true);

    case SessionCommand::PredictGridMove: {
        const int count = static_cast<int>(currentCandidates_.size());
        const int delta = (ev.code == KeyCode::Right) ? capabilities_.pageSize : -capabilities_.pageSize;
        selectedIndex_  = std::clamp(selectedIndex_ + delta, 0, count - 1);
        return snapshot(true);
    }

    case SessionCommand::PredictEnterCommit:
        return snapshot(true, commitStage1Selection());

    case SessionCommand::PredictEscape:
        cancelConversionToInputting();
        return snapshot(true);

    case SessionCommand::InsertShiftUpper:
        enterTempAsciiWithUppercase(action.shiftUppercaseChar);
        return snapshot(true);

    case SessionCommand::CommitAndInsertChar: {
        std::string committed = commitStage1Selection();
        lastCommit_.clear();
        rawInput_ += ev.ascii;
        auto res = romajiConverter_.feedWithUnits(ev.ascii);
        if (!res.units.empty()) {
            insertUnitsAtCursor(res.units);
        }
        state_ = (!currentPreedit_.empty() || !romajiConverter_.pending().empty())
                     ? SessionState::ALPHA
                     : SessionState::IDLE;
        updateInputtingSuggestions();
        return snapshot(true, std::move(committed));
    }

    case SessionCommand::NoOp:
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

    // S-4: 伸縮不成立の端操作では singleKanjiExpanded_ / 候補一覧を破壊しない
    if (newEnd <= seg.startChar || newEnd > totalChars) {
        return;
    }

    const bool keepGamma = (state_ == SessionState::GAMMA);
    singleKanjiExpanded_ = false;
    gammaGridExpanded_   = false;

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
    buildSegmentCandidateList(keepGamma);

    if (!currentCandidates_.empty() && !isActionTriggerIndex(0)) {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word           = currentCandidates_[0].text;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    } else {
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].word =
            currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].yomi;
        currentSegments_[static_cast<size_t>(focusedSegmentIndex_)].candidateIndex = 0;
    }

    if (keepGamma && !currentCandidates_.empty()) {
        state_ = SessionState::GAMMA;
        saveGammaBackup();
    } else {
        clearGammaTransientState();
        state_ = SessionState::BETA;
    }
    charPos_ = totalChars;
}

SessionOutput MokzSession::handleStage2Key(const KeyEvent& ev, const ResolvedKeyAction& action) {
    switch (action.command) {
    case SessionCommand::PurgeCandidate: {
        if (state_ != SessionState::GAMMA || currentCandidates_.empty()) {
            return snapshot(false);
        }
        if (!runtime_.learningEnabled()) {
            return snapshot(true);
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
            (void)restoreGammaBackup(/*clearBackup=*/false);
            clearGammaTransientState();
            state_ = SessionState::BETA;
        } else {
            selectedIndex_ = nextNormalIdx;
            applySelectedCandidateToFocused();
        }
        return snapshot(true);
    }

    case SessionCommand::DigitSelect: {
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
            latchGammaGridIfExpanded();
        }
        return snapshot(true);
    }

    case SessionCommand::ConvertNextPage:
    case SessionCommand::ConvertPrevPage:
        if (state_ != SessionState::GAMMA) {
            enterGammaPopup();
        }
        if (state_ == SessionState::GAMMA) {
            moveGammaCandidateByColumnOrPage(action.command == SessionCommand::ConvertNextPage);
        }
        return snapshot(true);

    case SessionCommand::EnterFlatEditBackspace:
        enterFlatEditFromStage2Backspace();
        return snapshot(true);

    case SessionCommand::EnterSegmentEditDelete:
        enterSegmentEditingFromStage2(SegmentEditEntryMode::Delete);
        return snapshot(true);

    case SessionCommand::RevertSegmentToEdit:
        enterSegmentEditingFromStage2(SegmentEditEntryMode::Revert);
        return snapshot(true);

    case SessionCommand::CancelToComposition:
        charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        cancelConversionToInputting();
        return snapshot(true);

    case SessionCommand::SegmentWidthShrink:
    case SessionCommand::SegmentWidthExpand:
        resizeFocusedSegmentInStage2(action.command == SessionCommand::SegmentWidthExpand);
        return snapshot(true);

    case SessionCommand::SegmentFocusLeft:
    case SessionCommand::SegmentFocusRight: {
        const bool isRight = (action.command == SessionCommand::SegmentFocusRight);
        if (state_ == SessionState::GAMMA && tryMoveGammaGridColumn(isRight)) {
            return snapshot(true);
        }
        if (commitOnSegmentMove_) {
            if (isRight) {
                return snapshot(true, commitOnlyFirstSegment());
            }
            return snapshot(true);
        }
        moveSegmentFocusFromStage2(isRight ? 1 : -1);
        return snapshot(true);
    }

    case SessionCommand::SegmentFocusFirst:
        if (commitOnSegmentMove_) {
            return snapshot(true);
        }
        moveSegmentFocusTo(0);
        return snapshot(true);

    case SessionCommand::SegmentFocusLast:
        moveSegmentFocusTo(static_cast<int>(currentSegments_.size()) - 1);
        return snapshot(true);

    case SessionCommand::CandidateFirst:
    case SessionCommand::CandidateLast:
        if (state_ == SessionState::GAMMA && !currentCandidates_.empty()) {
            selectedIndex_ = (action.command == SessionCommand::CandidateFirst)
                                 ? 0
                                 : (static_cast<int>(currentCandidates_.size()) - 1);
            applySelectedCandidateToFocused();
            latchGammaGridIfExpanded();
        }
        return snapshot(true);

    case SessionCommand::ConvertNext:
    case SessionCommand::ConvertPrev: {
        if (!currentSegments_.empty()) {
            if (state_ != SessionState::GAMMA) {
                enterGammaPopup();
            }
            if (state_ == SessionState::GAMMA && !currentCandidates_.empty()) {
                const int n = static_cast<int>(currentCandidates_.size());
                selectedIndex_ = (action.command == SessionCommand::ConvertNext)
                                     ? ((selectedIndex_ + 1) % n)
                                     : ((selectedIndex_ - 1 + n) % n);
                applySelectedCandidateToFocused();
                latchGammaGridIfExpanded();
            }
        }
        return snapshot(true);
    }

    case SessionCommand::CommitOnlyFirstSegment:
        return snapshot(true, commitOnlyFirstSegment());

    case SessionCommand::CommitOrAction:
        if (state_ == SessionState::GAMMA && isSingleKanjiTriggerIndex(selectedIndex_)) {
            (void)expandSingleKanjiCandidates();
            return snapshot(true);
        }
        if (state_ == SessionState::GAMMA && isReconvertJapaneseTriggerIndex(selectedIndex_)) {
            (void)reconvertFocusedSegmentAsJapanese();
            return snapshot(true);
        }
        return snapshot(true, commitCurrentSelection());

    case SessionCommand::MsImeEnterInGamma:
        if (state_ == SessionState::GAMMA && isSingleKanjiTriggerIndex(selectedIndex_)) {
            (void)expandSingleKanjiCandidates();
            return snapshot(true);
        }
        if (state_ == SessionState::GAMMA && isReconvertJapaneseTriggerIndex(selectedIndex_)) {
            (void)reconvertFocusedSegmentAsJapanese();
            return snapshot(true);
        }
        closeGammaPopupToBeta(/*segmentDelta=*/0);
        return snapshot(true);

    case SessionCommand::Commit:
        return snapshot(true, commitCurrentSelection());

    case SessionCommand::ClosePopup:
        // §4 / Table B: ClosePopup は選択候補を保持して β へ閉じる（ロールバック巻き戻しなし）
        closeGammaPopupToBeta(/*segmentDelta=*/0);
        return snapshot(true);

    case SessionCommand::InsertShiftUpper:
        enterTempAsciiWithUppercase(action.shiftUppercaseChar);
        return snapshot(true);

    case SessionCommand::CommitAndInsertChar: {
        std::string committed = commitCurrentSelection();
        lastCommit_.clear();
        rawInput_ += ev.ascii;
        auto res = romajiConverter_.feedWithUnits(ev.ascii);
        if (!res.units.empty()) {
            insertUnitsAtCursor(res.units);
        }
        state_ = (!currentPreedit_.empty() || !romajiConverter_.pending().empty())
                     ? SessionState::ALPHA
                     : SessionState::IDLE;
        updateInputtingSuggestions();
        return snapshot(true, std::move(committed));
    }

    case SessionCommand::NoOp:
        return snapshot(true);

    default:
        return snapshot(false);
    }
}

SessionOutput MokzSession::handleSegmentEditingKey(const KeyEvent& ev, const ResolvedKeyAction& action) {
    if (tempAsciiMode_ && segEdit_.editPreedit.empty() && romajiConverter_.pending().empty()) {
        tempAsciiMode_ = false;
    }

    switch (action.command) {
    case SessionCommand::SegmentEditBackspace: {
        if (isSegmentEditEmpty()) {
            // §3.3: 0 文字待機中の BS は無反応（隣接文節を削らない）
            return snapshot(true);
        }
        if (!romajiConverter_.pending().empty()) {
            if (!segEdit_.editRawInput.empty()) segEdit_.editRawInput.pop_back();
            romajiConverter_.backspace();
        } else if (segEdit_.cursorInSeg > 0) {
            if (!segEdit_.editRawInput.empty()) segEdit_.editRawInput.pop_back();
            const int editDelIdx = segEdit_.cursorInSeg - 1;
            KanaUtils::eraseUtf8CharAt(segEdit_.editPreedit, editDelIdx);
            segEdit_.editDual.eraseCharAt(editDelIdx);
            --segEdit_.cursorInSeg;
            if (!tempAsciiMode_) {
                reabsorbTrailingRomajiInSegmentEditing();
            }
        }
        // §3.3 (案 2): 0 文字化しても ε のまま待機
        if (isSegmentEditEmpty()) {
            segEdit_.cursorInSeg = 0;
        }
        return snapshot(true);
    }

    case SessionCommand::SegmentEditDelete: {
        if (isSegmentEditEmpty()) {
            // §3.3: 0 文字待機中の Delete は無反応（隣接文節を削らない）
            return snapshot(true);
        }
        const int editChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
        if (!romajiConverter_.pending().empty()) {
            const std::string& pending = romajiConverter_.pending();
            if (segEdit_.editRawInput.size() >= pending.size() &&
                segEdit_.editRawInput.compare(segEdit_.editRawInput.size() - pending.size(),
                                              pending.size(),
                                              pending) == 0) {
                segEdit_.editRawInput.resize(segEdit_.editRawInput.size() - pending.size());
            }
            romajiConverter_.clear();
        } else if (segEdit_.cursorInSeg < editChars) {
            const int editDelIdx = segEdit_.cursorInSeg;
            KanaUtils::eraseUtf8CharAt(segEdit_.editPreedit, editDelIdx);
            segEdit_.editDual.eraseCharAt(editDelIdx);
            if (!tempAsciiMode_) {
                reabsorbTrailingRomajiInSegmentEditing();
            }
        }
        // §3.3 (案 2): 0 文字化しても ε のまま待機
        if (isSegmentEditEmpty()) {
            segEdit_.cursorInSeg = 0;
        }
        return snapshot(true);
    }

    case SessionCommand::SegmentEditMoveLeft:
    case SessionCommand::SegmentEditMoveRight: {
        const bool isRight = (action.command == SessionCommand::SegmentEditMoveRight);
        if (isSegmentEditEmpty()) {
            // §3.3: 空文節を破棄して β（全空なら IDLE）へ脱出
            discardEmptySegmentAndRebuildToBeta(isRight ? 1 : -1);
            return snapshot(true);
        }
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
                segEdit_.cursorInSeg = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
            }
        }
        flushPendingInSegmentEditing();
        const int totalSegChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
        segEdit_.cursorInSeg =
            std::clamp(segEdit_.cursorInSeg + (isRight ? 1 : -1), 0, totalSegChars);
        return snapshot(true);
    }

    case SessionCommand::SegmentEditCursorHome:
    case SessionCommand::SegmentEditCursorEnd: {
        if (isSegmentEditEmpty()) {
            return snapshot(true);
        }
        const bool toStart = (action.command == SessionCommand::SegmentEditCursorHome);
        flushPendingInSegmentEditing();
        const int totalSegChars = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
        segEdit_.cursorInSeg = toStart ? 0 : totalSegChars;
        return snapshot(true);
    }

    case SessionCommand::SegmentEditCommitFirst:
        if (isSegmentEditEmpty()) {
            discardEmptySegmentAndRebuildToBeta(0);
        } else {
            reconvertSegmentEditingToBeta();
        }
        if (state_ == SessionState::BETA && !currentSegments_.empty()) {
            return snapshot(true, commitOnlyFirstSegment());
        }
        return snapshot(true);

    case SessionCommand::SegmentEditReconvert:
        reconvertSegmentEditingToBeta();
        return snapshot(true);

    case SessionCommand::SegmentEditEnter:
        return snapshot(true, commitSegmentEditing());

    case SessionCommand::SegmentEditRollback:
        rollbackSegmentEditing();
        return snapshot(true);

    case SessionCommand::CancelToComposition:
        rollbackSegmentEditing();
        charPos_ = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit_));
        cancelConversionToInputting();
        return snapshot(true);

    case SessionCommand::SegmentEditShiftUpper:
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
                segEdit_.cursorInSeg = static_cast<int>(KanaUtils::countUtf8Chars(segEdit_.editPreedit));
            }
        }
        flushPendingInSegmentEditing();
        if (canAppendInSegmentEditing(1u, 1u)) {
            insertExplicitAsciiInSegmentEditing(action.shiftUppercaseChar);
            appendRawInputBounded(segEdit_.editRawInput, action.shiftUppercaseChar);
        }
        tempAsciiMode_ = true;
        return snapshot(true);

    case SessionCommand::SegmentEditPrintable: {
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
                const int editPos = segEdit_.cursorInSeg;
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

    case SessionCommand::NoOp:
        return snapshot(true);

    default:
        return snapshot(false);
    }
}

SessionOutput MokzSession::handleKeyEvent(const KeyEvent& ev) {
    // #46: 直前 Undo の周囲削除が成功した状態で次キーが到達した場合、未確定の負フィードバックを確定する
    confirmUndoCommit();

    // #55 (AUD-06): CapsLock ON 由来（!hasShift の 'A'..'Z'）は小文字へ正規化して通常ローマ字入力とする
    KeyEvent normalizedEv = ev;
    if (normalizedEv.code == KeyCode::PrintableAscii &&
        !normalizedEv.hasShift() && !normalizedEv.hasCtrl() && !normalizedEv.hasAlt() &&
        normalizedEv.ascii >= 'A' && normalizedEv.ascii <= 'Z') {
        normalizedEv.ascii = static_cast<char>(normalizedEv.ascii - 'A' + 'a');
    }

    const ResolvedKeyAction action = resolveKeyAction(normalizedEv);
    if (state_ == SessionState::IDLE && action.command == SessionCommand::Undo) {
        return performUndoLastCommit();
    }
    // #47: Windows TSF / Fcitx5 / IBus で IDLE 時の Undo 失効条件を統一する。
    //      純粋修飾キーを除く非 Undo キー（Ctrl+C / Ctrl+A / Ctrl+V 等を含む）で lastCommit_ をクリアする。
    if (state_ == SessionState::IDLE && normalizedEv.code != KeyCode::Unknown) {
        lastCommit_.clear();
    }
    if (action.command != SessionCommand::ConvertToFn &&
        action.command != SessionCommand::CycleNonConvert &&
        action.command != SessionCommand::PassThrough) {
        clearFnCycleState();
    }
    switch (action.command) {
    case SessionCommand::PassThrough:
    case SessionCommand::Revert:
    case SessionCommand::Undo:
        return snapshot(false);

    case SessionCommand::IdleEnterClearContext:
        leftContext_.clear();
        return snapshot(false);

    case SessionCommand::ConvertToFn:
        return handleFnKey(action.fnKey, false);

    case SessionCommand::CycleNonConvert:
        return handleFnKey(FnKey::F6, true);

    default:
        break;
    }

    if (state_ == SessionState::ALPHA && tempAsciiMode_) {
        return handleTempAsciiKey(normalizedEv, action);
    }
    if (state_ == SessionState::IDLE || state_ == SessionState::ALPHA) {
        return handleInputtingKey(normalizedEv, action);
    }
    if (state_ == SessionState::ETA) {
        return handleStage1Key(normalizedEv, action);
    }
    if (state_ == SessionState::EPSILON) {
        return handleSegmentEditingKey(normalizedEv, action);
    }
    return handleStage2Key(normalizedEv, action);
}

} // namespace mokz
