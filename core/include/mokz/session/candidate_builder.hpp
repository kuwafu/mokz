#pragma once

#include "mokz/engine_runtime.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/number_converter.hpp"
#include "mokz/nlp/single_kanji_dict.hpp"
#include "mokz/nlp/symbol_dict.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/session/session_types.hpp"
#include <algorithm>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mokz {

class CandidateBuilder {
public:
    static constexpr size_t kMaxInputtingSuggestions = 50;
    static constexpr size_t kMaxConversionCandidates = 200;
    static constexpr size_t kNormalExactLookupLimit  = 36; // 通常変換候補の辞書展開上限（4列×9行=1グリッド）
    static constexpr size_t kExactFullDumpLimit      = 190;
    static constexpr size_t kNbestFullRankLimit      = 8;  // N-best 全体候補の上位採用枠
    static constexpr std::string_view kSingleKanjiTriggerLabel      = "単漢字...";
    static constexpr std::string_view kReconvertJapaneseTriggerLabel = "日本語で再変換...";

    // Issue #38: 同一プレフィックスの末尾差し替えクローン（例: 同仕様も+X, 2+X, きる+X）を
    // ゼロヒープで判定する（共通接頭辞が短い側の半分以上かつ末尾差分が maxTailDiffChars 文字以内）。
    static bool isTailReplacementClone(
        std::string_view a,
        std::string_view b,
        int maxTailDiffChars = hp_ime::kDefaultNodeScoringConfig.cand_tail_clone_max_diff_chars) noexcept
    {
        if (a.empty() || b.empty() || a == b || maxTailDiffChars <= 0) return false;
        size_t pa = 0;
        size_t pb = 0;
        int lenA = 0;
        int lenB = 0;
        int commonPref = 0;
        bool stillCommon = true;
        while (pa < a.size() || pb < b.size()) {
            uint32_t cpa = 0;
            uint32_t cpb = 0;
            const bool hasA = (pa < a.size());
            const bool hasB = (pb < b.size());
            if (hasA) {
                cpa = KanaUtils::decodeUtf8(a, pa);
                ++lenA;
            }
            if (hasB) {
                cpb = KanaUtils::decodeUtf8(b, pb);
                ++lenB;
            }
            if (stillCommon && hasA && hasB && cpa == cpb) {
                ++commonPref;
            } else {
                stillCommon = false;
            }
        }
        const int minLen = std::min(lenA, lenB);
        const int maxLen = std::max(lenA, lenB);
        return minLen >= 2 && commonPref >= 1 && (commonPref * 2 >= minLen) &&
               (maxLen - commonPref) <= maxTailDiffChars;
    }

    static bool isActionTriggerLabel(std::string_view label) noexcept {
        return label == kSingleKanjiTriggerLabel || label == kReconvertJapaneseTriggerLabel;
    }

    struct AltBoundaryCandidate {
        std::string word;
        int         charLen   = 0;
        int32_t     costDelta = 0;
    };

    // Issue #25: 状態 γ において seg[i].start_char 起点で終端を前後 (-2..+4 文字、最大で次文節末尾まで)
    // 伸縮させた代替区切りパスを探索し、デフォルト 1 位とのコスト差が閾値以内の自然な別区切り候補を収集する。
    static void collectAltBoundaryCandidates(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::string& currentPreedit,
        const std::vector<ViterbiSegment>& currentSegments,
        int focusedSegmentIndex,
        std::vector<AltBoundaryCandidate>& outAlts)
    {
        outAlts.clear();
        if (!runtime.enginesReady() || currentPreedit.empty() || currentSegments.empty()) return;
        if (focusedSegmentIndex < 0 || focusedSegmentIndex >= static_cast<int>(currentSegments.size())) {
            return;
        }

        const auto& cfg = hp_ime::kDefaultNodeScoringConfig;
        const int totalChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit));
        if (totalChars < 2) return;

        const auto& activeSeg = currentSegments[static_cast<size_t>(focusedSegmentIndex)];
        const int start   = std::clamp(activeSeg.startChar, 0, totalChars);
        const int origEnd = std::clamp(activeSeg.endChar, start, totalChars);
        const int origLen = origEnd - start;
        if (origLen <= 0) return;

        const int minEnd = std::max(start + 1, origEnd - cfg.alt_seg_shrink_max_chars);
        bool nextIsPunct = false;
        if (focusedSegmentIndex + 1 < static_cast<int>(currentSegments.size())) {
            const auto& nextSeg = currentSegments[static_cast<size_t>(focusedSegmentIndex + 1)];
            if (KanaUtils::countUtf8Chars(nextSeg.yomi) == 1) {
                size_t p = 0;
                const uint32_t cp = KanaUtils::decodeUtf8(nextSeg.yomi, p);
                nextIsPunct = KanaUtils::isJapanesePunctuationOrSymbol(cp) || cp == ' ';
            }
        }
        const int nextSegEnd =
            (!nextIsPunct && focusedSegmentIndex + 1 < static_cast<int>(currentSegments.size()))
                ? std::clamp(currentSegments[static_cast<size_t>(focusedSegmentIndex + 1)].endChar,
                             origEnd, totalChars)
                : origEnd;
        const int maxEnd = std::min(nextSegEnd, origEnd + cfg.alt_seg_extend_max_chars);
        if (minEnd >= origEnd && maxEnd <= origEnd) return;

        const int evalEnd   = nextSegEnd;
        const int windowLen = evalEnd - start;
        if (windowLen < 2 || windowLen > static_cast<int>(hp_ime::Stage1Engine::kMaxChars)) return;

        const std::string windowYomi = KanaUtils::substrByUtf8Char(currentPreedit, start, windowLen);
        if (windowYomi.empty()) return;

        // デフォルト区切り（origEnd）および代替区切り（altEnd）の双方を
        // 「prefix [start, cut) の単一文節」＋「suffix [cut, evalEnd) の非付属語開始パス」に
        // 分離評価することで、BOS 遷移コストを対称に揃えつつ真の文節境界を厳密に強制する。
        auto isFuncSegment = [](const hp_ime::WordSegment& s) -> bool {
            const std::string& surf = s.surface.empty() ? s.yomi : s.surface;
            const POS pos = PosClassifier::classify(surf, s.yomi);
            return pos == POS_PARTICLE || pos == POS_AUX ||
                   (hp_ime::isPureHiragana(surf) &&
                    s.left_pos_id >= 29u && s.left_pos_id <= 433u);
        };

        // Issue #38: 短縮分割後の残余先頭が人名・助数詞・不自然な単漢字名詞にしかならない場合は抑止
        auto isUnnaturalShrinkSuffixHead = [&](const hp_ime::WordSegment& s) -> bool {
            const std::string& surf = s.surface.empty() ? s.yomi : s.surface;
            if (s.left_pos_id >= cfg.mozc_pos_person_general &&
                s.left_pos_id <= cfg.mozc_pos_person_surname) {
                return true;
            }
            if (hp_ime::isMozcCounterPos(s.left_pos_id, cfg)) {
                return true;
            }
            if (hp_ime::isSingleCjkKanji(surf)) {
                return true;
            }
            return false;
        };

        auto isNumeralCounterSegPair = [&](const hp_ime::WordSegment& prev,
                                           const hp_ime::WordSegment& cur) -> bool {
            return hp_ime::isMozcNumeralPos(prev.right_pos_id, cfg) &&
                   hp_ime::isMozcCounterPos(cur.left_pos_id, cfg);
        };

        auto isNumeralCounterPath = [&](const std::vector<hp_ime::WordSegment>& segs,
                                        int expectedLen) -> bool {
            if (segs.empty() || expectedLen <= 0) return false;
            int covered = 0;
            bool hasPair = false;
            for (size_t idx = 0; idx < segs.size(); ++idx) {
                if (segs[idx].start_char != covered) return false;
                covered += segs[idx].char_length;
                if (idx > 0u && isNumeralCounterSegPair(segs[idx - 1u], segs[idx])) {
                    hasPair = true;
                }
            }
            if (covered != expectedLen) return false;
            if (hasPair) return true;
            return segs.size() == 1u &&
                   hp_ime::isMozcNumeralPos(segs[0].left_pos_id, cfg) &&
                   hp_ime::isMozcCounterPos(segs[0].right_pos_id, cfg);
        };

        auto extractSingleBunsetsu = [&](const std::vector<hp_ime::WordSegment>& segs,
                                         int expectedLen,
                                         std::string& outWord) -> bool {
            outWord.clear();
            if (segs.empty() || expectedLen <= 0) return false;
            int covered = 0;
            int bunsetsuCount = 0;
            POS prevPos = POS_NOUN;
            uint16_t prevRightPos = 0u;
            bool prevHasSuffix = false;
            for (const auto& s : segs) {
                if (s.start_char != covered) return false;
                const int sEnd = s.start_char + s.char_length;
                if (sEnd > expectedLen) return false;
                const std::string& surf = s.surface.empty() ? s.yomi : s.surface;
                const POS pos = PosClassifier::classify(surf, s.yomi);
                const bool isFunc = isFuncSegment(s);
                if (bunsetsuCount == 0) {
                    if (isFunc) return false;
                    bunsetsuCount = 1;
                    prevPos = pos;
                    prevHasSuffix = false;
                } else {
                    const bool isNumCounter =
                        hp_ime::isMozcNumeralPos(prevRightPos, cfg) &&
                        hp_ime::isMozcCounterPos(s.left_pos_id, cfg);
                    const size_t leadBytes = ViterbiEngine::leadingProlongedMarkBytes(surf);
                    const bool canAbsorbLead =
                        !prevHasSuffix &&
                        leadBytes > 0u &&
                        ViterbiEngine::canAbsorbProlongedMarkAfter(outWord, {});
                    const bool mergeProlongedFull = canAbsorbLead && (leadBytes == surf.size());
                    bool mergeProlongedWithFuncTail = false;
                    if (canAbsorbLead && leadBytes < surf.size() &&
                        s.yomi.size() >= leadBytes &&
                        s.yomi.compare(0u, leadBytes, surf, 0u, leadBytes) == 0) {
                        const std::string_view remSurf(surf.data() + leadBytes, surf.size() - leadBytes);
                        const std::string_view remYomi(s.yomi.data() + leadBytes, s.yomi.size() - leadBytes);
                        const POS remPos = PosClassifier::classify(remSurf, remYomi);
                        mergeProlongedWithFuncTail =
                            remPos == POS_PARTICLE || remPos == POS_AUX ||
                            (hp_ime::isPureHiragana(remSurf) &&
                             s.left_pos_id >= 29u && s.left_pos_id <= 433u);
                    }
                    const bool mergeKatakanaFrag =
                        !prevHasSuffix &&
                        ViterbiEngine::shouldMergeKatakanaFragment(outWord, {}, surf);
                    const bool merges =
                        isFunc ||
                        isNumCounter ||
                        mergeProlongedFull ||
                        mergeProlongedWithFuncTail ||
                        mergeKatakanaFrag ||
                        (prevPos == POS_PREFIX) ||
                        (prevPos == POS_VERB && pos == POS_AUX);
                    if (!merges) {
                        ++bunsetsuCount;
                        if (bunsetsuCount > 1) return false;
                    }
                    if (isFunc || mergeProlongedWithFuncTail) {
                        prevHasSuffix = true;
                    }
                    if (prevPos == POS_PREFIX) {
                        prevPos = pos;
                    }
                }
                outWord += surf;
                covered = sEnd;
                prevRightPos = s.right_pos_id;
            }
            return covered == expectedLen && bunsetsuCount == 1 && !outWord.empty();
        };

        auto evalBestSuffixCost = [&](const std::string& suffixYomi,
                                      bool requireNonFuncStart,
                                      bool forbidUnnaturalHead,
                                      std::string_view preferredWord,
                                      int32_t& outCost) -> bool {
            if (suffixYomi.empty()) {
                outCost = 0;
                return true;
            }
            std::vector<std::string> sufCands;
            std::vector<int32_t>     sufCosts;
            std::vector<std::vector<hp_ime::WordSegment>> sufSegLists;
            try {
                runtime.stage1().decodeTopN(
                    ws.stage1(), suffixYomi, cfg.alt_seg_top_n_probe, sufCands, &sufCosts,
                    nullptr, &sufSegLists, nullptr, /*suppress_english=*/false);
            } catch (...) {
                return false;
            }
            const size_t nPaths = std::min({sufCands.size(), sufCosts.size(), sufSegLists.size()});
            // Issue #38: 単一文節・1文字短縮の残余最有力解釈自体が付属語（例: 「ない」「か」「も」）である場合、
            // 2番手以降の同音漢字（例: 「無い」「化」）を無理に拾って不自然な短縮片を昇格させない
            if (requireNonFuncStart && forbidUnnaturalHead && nPaths > 0 &&
                !sufSegLists[0].empty() && isFuncSegment(sufSegLists[0][0])) {
                return false;
            }
            bool foundFallback = false;
            int32_t fallbackCost = 0;
            for (size_t k = 0; k < nPaths; ++k) {
                if (sufSegLists[k].empty()) continue;
                if (requireNonFuncStart && isFuncSegment(sufSegLists[k][0])) {
                    continue;
                }
                if (forbidUnnaturalHead && isUnnaturalShrinkSuffixHead(sufSegLists[k][0])) {
                    continue;
                }
                if (!preferredWord.empty() && sufCands[k] == preferredWord) {
                    outCost = sufCosts[k];
                    return true;
                }
                if (!foundFallback) {
                    fallbackCost  = sufCosts[k];
                    foundFallback = true;
                    if (preferredWord.empty()) {
                        outCost = fallbackCost;
                        return true;
                    }
                }
            }
            if (foundFallback) {
                outCost = fallbackCost;
                return true;
            }
            return false;
        };

        // デフォルト区切り（origEnd）における基準コストを RerankerV2 選出 1 位（activeSeg.word）と整合させて算出
        const std::string origPrefixYomi = KanaUtils::substrByUtf8Char(windowYomi, 0, origLen);
        const std::string origSuffixYomi =
            (origLen < windowLen) ? KanaUtils::substrByUtf8Char(windowYomi, origLen, windowLen - origLen)
                                  : std::string{};
        int32_t origPrefixCost = 0;
        {
            std::vector<std::string> pCands;
            std::vector<int32_t>     pCosts;
            try {
                runtime.stage1().decodeTopN(
                    ws.stage1(), origPrefixYomi, cfg.alt_seg_top_n_probe, pCands, &pCosts,
                    nullptr, nullptr, nullptr, /*suppress_english=*/false);
            } catch (...) {
                return;
            }
            if (pCosts.empty()) return;
            origPrefixCost = pCosts[0];
            const size_t nPre = std::min(pCands.size(), pCosts.size());
            for (size_t m = 0; m < nPre; ++m) {
                if (pCands[m] == activeSeg.word) {
                    origPrefixCost = pCosts[m];
                    break;
                }
            }
        }
        std::string_view preferredOrigSuffix;
        if (!nextIsPunct && focusedSegmentIndex + 1 < static_cast<int>(currentSegments.size()) &&
            currentSegments[static_cast<size_t>(focusedSegmentIndex + 1)].yomi == origSuffixYomi) {
            preferredOrigSuffix = currentSegments[static_cast<size_t>(focusedSegmentIndex + 1)].word;
        }
        int32_t origSuffixCost = 0;
        if (!evalBestSuffixCost(origSuffixYomi, /*requireNonFuncStart=*/false,
                                /*forbidUnnaturalHead=*/false, preferredOrigSuffix, origSuffixCost)) {
            return;
        }
        const int32_t baseCost = origPrefixCost + origSuffixCost;
        const bool isSingleSeg = (currentSegments.size() == 1);

        std::vector<AltBoundaryCandidate> discovered;
        for (int altEnd = minEnd; altEnd <= maxEnd; ++altEnd) {
            if (altEnd == origEnd) continue;
            const int altLen = altEnd - start;
            if (altLen <= 0 || altLen > windowLen) continue;

            const bool isShrink = (altLen < origLen);
            // Issue #38: 単一文節かつ短い読み（origLen <= 3 等）での 1 文字短縮片（き, 2, 3 等）を探索除外
            if (isShrink && altLen <= 1 && isSingleSeg &&
                origLen < cfg.alt_seg_min_orig_len_for_single_char_shrink) {
                continue;
            }

            const std::string prefixYomi = KanaUtils::substrByUtf8Char(windowYomi, 0, altLen);
            const std::string suffixYomi =
                (altLen < windowLen) ? KanaUtils::substrByUtf8Char(windowYomi, altLen, windowLen - altLen)
                                     : std::string{};

            const bool forbidUnnaturalHead = isShrink && (altLen <= 1 || isSingleSeg);
            int32_t suffixCost = 0;
            if (!evalBestSuffixCost(suffixYomi, /*requireNonFuncStart=*/true,
                                    forbidUnnaturalHead, std::string_view{}, suffixCost)) {
                continue;
            }

            std::vector<std::string> preCands;
            std::vector<int32_t>     preCosts;
            std::vector<std::vector<hp_ime::WordSegment>> preSegLists;
            try {
                runtime.stage1().decodeTopN(
                    ws.stage1(), prefixYomi, cfg.alt_seg_top_n_probe, preCands, &preCosts,
                    nullptr, &preSegLists, nullptr, /*suppress_english=*/false);
            } catch (...) {
                continue;
            }

            const size_t nPaths = std::min(preCosts.size(), preSegLists.size());
            const bool isMergeToNextEnd =
                (focusedSegmentIndex == 0 && altEnd == nextSegEnd && nextSegEnd > origEnd);
            bool pickedBest = false;
            bool pickedNumCounter = false;
            int32_t lastPickedDelta = 0;
            for (size_t k = 0; k < nPaths; ++k) {
                const int32_t delta = (preCosts[k] + suffixCost) - baseCost;
                const bool isNumCounter =
                    isMergeToNextEnd && isNumeralCounterPath(preSegLists[k], altLen);
                if (!pickedBest) {
                    if (delta > cfg.alt_seg_max_cost_delta) continue;
                    std::string altWord;
                    if (!extractSingleBunsetsu(preSegLists[k], altLen, altWord)) {
                        continue;
                    }
                    if (altWord == activeSeg.word) continue;
                    discovered.push_back(AltBoundaryCandidate{std::move(altWord), altLen, delta});
                    pickedBest = true;
                    lastPickedDelta = delta;
                    if (isNumCounter) {
                        pickedNumCounter = true;
                    }
                    if (!isMergeToNextEnd || pickedNumCounter) {
                        break; // この altEnd における最良パスを採用（先頭結合時のみ数詞＋助数詞を 1 件補完）
                    }
                } else if (!pickedNumCounter && isNumCounter) {
                    std::string altWord;
                    if (!extractSingleBunsetsu(preSegLists[k], altLen, altWord)) {
                        continue;
                    }
                    if (altWord == activeSeg.word) continue;
                    const int32_t ncDelta =
                        (delta <= cfg.alt_seg_max_cost_delta)
                            ? delta
                            : std::max<int32_t>(lastPickedDelta + 1, cfg.alt_seg_max_cost_delta);
                    discovered.push_back(AltBoundaryCandidate{std::move(altWord), altLen, ncDelta});
                    pickedNumCounter = true;
                    lastPickedDelta = ncDelta;
                    break;
                }
            }

            // v2.3.1: 2 文節誤分割（例: [に][こ]）で先頭結合候補が拾えた場合、
            //         完全一致トークンの数詞＋助数詞語（例: 二個）も補完する
            if (isMergeToNextEnd && currentSegments.size() == 2u &&
                altLen >= 2 && altLen <= 4 && (pickedBest || pickedNumCounter)) {
                std::vector<hp_ime::ExactTokenEntry> exactEntries;
                runtime.stage1().exactLookupTokens(
                    prefixYomi, 8, exactEntries, hp_ime::kNormalNodePenaltyOptions);
                for (const auto& entry : exactEntries) {
                    if (entry.surface.empty() || entry.surface == activeSeg.word) continue;
                    if (hp_ime::isMozcNumeralPos(entry.left_pos_id, cfg) &&
                        hp_ime::isMozcCounterPos(entry.right_pos_id, cfg)) {
                        const int32_t exactDelta = std::max<int32_t>(
                            lastPickedDelta + 1, cfg.alt_seg_max_cost_delta);
                        discovered.push_back(AltBoundaryCandidate{entry.surface, altLen, exactDelta});
                        break;
                    }
                }
            }
        }

        if (discovered.empty()) return;
        std::stable_sort(discovered.begin(), discovered.end(), [&](const AltBoundaryCandidate& a,
                                                                     const AltBoundaryCandidate& b) {
            if (a.costDelta != b.costDelta) return a.costDelta < b.costDelta;
            return std::abs(a.charLen - origLen) < std::abs(b.charLen - origLen);
        });

        std::unordered_set<std::string> seenWords;
        for (auto& cand : discovered) {
            if (outAlts.size() >= cfg.alt_seg_promote_max_count) break;
            if (seenWords.insert(cand.word).second) {
                outAlts.push_back(std::move(cand));
            }
        }
    }

    // Issue #20: 英語判定文節の DualBufferView 生 ASCII 区間から、固定長ワークスペース上で
    // ゼロヒープにローマ字→かな変換文字列を生成する。
    static std::string_view buildForcedKanaForSegmentFixed(
        const ViterbiSegment& activeSeg,
        const DualBufferView* dualView,
        EngineWorkspace& ws) noexcept
    {
        auto& scratch = ws.fallback();
        std::string_view rawSlice;
        if (dualView != nullptr && activeSeg.startChar >= 0 &&
            activeSeg.endChar > activeSeg.startChar &&
            static_cast<size_t>(activeSeg.endChar) <= dualView->kanaCharCount()) {
            rawSlice = dualView->rawSliceForKanaRange(
                static_cast<size_t>(activeSeg.startChar),
                static_cast<size_t>(activeSeg.endChar));
        }
        if (!rawSlice.empty() && KanaUtils::hasAsciiAlpha(rawSlice)) {
            bool truncated = false;
            const size_t len = RomajiConverter::convertAsciiToKanaFixed(
                rawSlice, scratch.kanaBuf, FallbackScratch::kBufCap, &truncated);
            if (!truncated && len > 0) {
                return std::string_view(scratch.kanaBuf, len);
            }
            if (truncated) {
                return activeSeg.yomi;
            }
        }
        if (KanaUtils::hasAsciiAlpha(activeSeg.yomi)) {
            bool truncated = false;
            const size_t len = RomajiConverter::convertAsciiToKanaFixed(
                activeSeg.yomi, scratch.kanaBuf, FallbackScratch::kBufCap, &truncated);
            if (!truncated && len > 0) {
                return std::string_view(scratch.kanaBuf, len);
            }
        }
        return activeSeg.yomi;
    }

    static void buildInputtingSuggestions(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::string& evalYomi,
        const std::vector<std::string>& expandedPendingPrefixes,
        const std::string& rawInput,
        const std::set<int>& forcedBoundaries,
        std::vector<CandidateEntry>& outEntries,
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr)
    {
        outEntries.clear();

        const bool hasPending = !(expandedPendingPrefixes.empty() ||
                                  (expandedPendingPrefixes.size() == 1 && expandedPendingPrefixes[0].empty()));
        if (evalYomi.empty() && !hasPending) return;

        const auto& history = runtime.history();
        std::unordered_set<std::string> seen;
        seen.reserve(kMaxInputtingSuggestions * 2);

        auto pushCandidate = [&](const std::string& w) {
            if (outEntries.size() >= kMaxInputtingSuggestions) return;
            if (!w.empty() && seen.insert(w).second) {
                outEntries.push_back(CandidateEntry{w, CandidateKind::Normal, 0, true});
            }
        };

        std::vector<std::string> searchPrefixes;
        if (!hasPending) {
            if (!evalYomi.empty()) {
                searchPrefixes.push_back(evalYomi);
            }
        } else {
            searchPrefixes.reserve(expandedPendingPrefixes.size());
            for (const auto& p : expandedPendingPrefixes) {
                if (!p.empty()) {
                    searchPrefixes.push_back(evalYomi + p);
                }
            }
            if (searchPrefixes.empty() && !evalYomi.empty()) {
                searchPrefixes.push_back(evalYomi);
            }
        }

        // 1. 学習履歴（完全一致）および手動ユーザー辞書（完全一致）の強制先頭差し込みは
        //    !enginesReady() 時の後方互換フォールバックのみ。本番推論経路では Stage 2 後段の
        //    統一対数オッズ再計算フック（applyUnifiedLogOddsRescore）に一本化する。
        const auto udSnap = runtime.userDict().snapshot();
        if (!runtime.enginesReady()) {
            for (const auto& prefix : searchPrefixes) {
                for (const auto& hw : history.getExact(prefix)) {
                    pushCandidate(hw);
                }
                if (udSnap) {
                    for (const auto& uw : udSnap->getExact(prefix)) {
                        pushCandidate(uw);
                    }
                }
            }
        }

        // 2. 未確定ローマ字が無い場合はリアルタイム Viterbi + リランク上位候補・数詞/記号候補を積む
        if (!hasPending && !evalYomi.empty()) {
            std::vector<std::string> numCands;
            bool isPureMultiDigit = false;
            NumberConverter::generateCandidates(evalYomi, numCands, isPureMultiDigit, 10);
            const SymbolDict::LookupView symView = SymbolDict::lookupView(evalYomi);

            if (isPureMultiDigit) {
                for (const auto& nc : numCands) {
                    pushCandidate(nc);
                }
            }

            auto liveSegments = ViterbiEngine::convertToSegments(
                runtime, ws, evalYomi, forcedBoundaries, dualView, leftCtx);
            std::string fullViterbi;
            for (const auto& seg : liveSegments) {
                fullViterbi += seg.word;
            }
            if (!fullViterbi.empty()) {
                pushCandidate(fullViterbi);
            }

            if (symView.count > 0 && symView.highPriority) {
                const size_t limit = std::min<size_t>(symView.count, 8);
                for (size_t i = 0; i < limit; ++i) {
                    pushCandidate(std::string(symView.items[i]));
                }
            }

            std::vector<std::string> ranked;
            if (runtime.enginesReady()) {
                ViterbiEngine::rankTopCandidates(runtime, ws, evalYomi, 8, ranked, dualView, leftCtx);
            }

            size_t pushedRanked = 0;
            for (; pushedRanked < ranked.size() && pushedRanked < 2; ++pushedRanked) {
                pushCandidate(ranked[pushedRanked]);
            }

            if (!isPureMultiDigit && !numCands.empty()) {
                for (const auto& nc : numCands) {
                    pushCandidate(nc);
                }
            }

            if (symView.count > 0 && !symView.highPriority) {
                const size_t limit = std::min<size_t>(symView.count, 4);
                for (size_t i = 0; i < limit; ++i) {
                    pushCandidate(std::string(symView.items[i]));
                }
            }

            for (; pushedRanked < ranked.size(); ++pushedRanked) {
                pushCandidate(ranked[pushedRanked]);
            }
        } else if (hasPending && !evalYomi.empty()) {
            // 末尾 'n' の場合は "ん" を繋げたリアルタイム変換も候補に入れる
            for (const auto& p : expandedPendingPrefixes) {
                if (p == "ん") {
                    const std::string withN = evalYomi + "ん";
                    auto liveSegments = ViterbiEngine::convertToSegments(
                        runtime, ws, withN, forcedBoundaries, nullptr, leftCtx);
                    std::string fullViterbi;
                    for (const auto& seg : liveSegments) fullViterbi += seg.word;
                    if (!fullViterbi.empty()) pushCandidate(fullViterbi);
                    break;
                }
            }
        }

        // 3. 前方一致予測補完（Viterbi / リランク上位の後ろに配置するため 1 位強奪しない）
        //    学習履歴の前方一致強制補完は !enginesReady() 互換経路のみに限定し、
        //    手動ユーザー辞書の未確定読み前方一致 Recall は後尾に維持する。
        for (const auto& prefix : searchPrefixes) {
            if (!runtime.enginesReady()) {
                for (const auto& hw : history.getPrefix(prefix)) {
                    pushCandidate(hw);
                }
            }
            if (udSnap) {
                for (const auto& uw : udSnap->getPrefix(prefix, kMaxInputtingSuggestions)) {
                    pushCandidate(uw);
                }
            }
        }

        // 4. MARISA-Trie 前方一致予測（1文字目未確定子音にも対応、最大 40〜50 件）
        if (runtime.enginesReady() && !searchPrefixes.empty() &&
            outEntries.size() < kMaxInputtingSuggestions) {
            std::vector<hp_ime::PredictiveEntry> predEntries;
            runtime.stage1().predictiveSearch(searchPrefixes, kMaxInputtingSuggestions, predEntries);
            for (const auto& pe : predEntries) {
                pushCandidate(pe.surface);
                if (outEntries.size() >= kMaxInputtingSuggestions) break;
            }
        }

        // 5. 確定済みひらがなのカタカナ／そのまま表記／生 ASCII フォールバック
        if (!hasPending && !evalYomi.empty()) {
            pushCandidate(KanaUtils::applyFnConversion(evalYomi, rawInput, FnKey::F7));
            pushCandidate(evalYomi);
            if (dualView != nullptr && runtime.stage1().hasEnDict() && !dualView->rawAscii().empty()) {
                pushCandidate(std::string(dualView->rawAscii()));
            }
        }
    }

    // 既存テスト・呼び出し元互換オーバーロード
    static void buildInputtingSuggestions(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::string& evalYomi,
        const std::vector<std::string>& expandedPendingPrefixes,
        const std::string& rawInput,
        const std::set<int>& forcedBoundaries,
        std::vector<std::string>& outCandidates,
        std::vector<bool>& outIsWhole,
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr)
    {
        std::vector<CandidateEntry> entries;
        buildInputtingSuggestions(
            runtime, ws, evalYomi, expandedPendingPrefixes, rawInput, forcedBoundaries,
            entries, dualView, leftCtx);
        outCandidates.clear();
        outIsWhole.clear();
        outCandidates.reserve(entries.size());
        outIsWhole.reserve(entries.size());
        for (auto& e : entries) {
            outCandidates.push_back(std::move(e.text));
            outIsWhole.push_back(e.isWhole);
        }
    }

    static void buildConversionCandidatesDynamic(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::string& currentPreedit,
        const std::string& rawInput,
        const std::vector<ViterbiSegment>& currentSegments,
        int focusedSegmentIndex,
        std::vector<CandidateEntry>& outEntries,
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr)
    {
        (void)currentPreedit;
        (void)rawInput;
        outEntries.clear();
        if (currentSegments.empty()) return;

        if (focusedSegmentIndex < 0 || focusedSegmentIndex >= static_cast<int>(currentSegments.size())) {
            return;
        }

        const auto& activeSeg  = currentSegments[static_cast<size_t>(focusedSegmentIndex)];
        const bool segIsWhole  = (currentSegments.size() <= 1);
        const int  segLen      = std::max(1, activeSeg.endChar - activeSeg.startChar);

        std::unordered_set<std::string> seen;
        seen.reserve(kMaxConversionCandidates * 2);

        auto pushCandidate = [&](const std::string& w) {
            if (outEntries.size() >= kMaxConversionCandidates) return;
            if (!w.empty() && seen.insert(w).second) {
                outEntries.push_back(CandidateEntry{w, CandidateKind::Normal, segLen, segIsWhole});
            }
        };

        auto pushActionCandidate = [&](std::string_view label, CandidateKind kind) {
            if (outEntries.size() >= kMaxConversionCandidates) return;
            if (!label.empty()) {
                outEntries.push_back(CandidateEntry{std::string(label), kind, segLen, segIsWhole});
            }
        };

        // 1. 現在アクティブな文節の最良候補
        pushCandidate(activeSeg.word);

        const std::string& suffixWord = activeSeg.suffixWord;
        const std::string& stemYomi   = activeSeg.stemYomi.empty() ? activeSeg.yomi : activeSeg.stemYomi;

        // 2. 学習履歴（完全一致）および手動ユーザー辞書（完全一致）のスコア無視強制差し込みは
        //    !enginesReady() 互換経路のみ。本番推論経路では Stage 2 後段の統一再計算フックで順位付けする。
        if (!runtime.enginesReady()) {
            const auto& history = runtime.history();
            const auto udSnap   = runtime.userDict().snapshot();
            for (const auto& hw : history.getExact(activeSeg.yomi)) {
                pushCandidate(hw);
            }
            if (udSnap) {
                for (const auto& uw : udSnap->getExact(activeSeg.yomi)) {
                    pushCandidate(uw);
                }
            }

            if (!suffixWord.empty() && stemYomi != activeSeg.yomi) {
                for (const auto& hw : history.getExact(stemYomi)) {
                    pushCandidate(hw + suffixWord);
                }
                if (udSnap) {
                    for (const auto& uw : udSnap->getExact(stemYomi)) {
                        pushCandidate(uw + suffixWord);
                    }
                }
            }
        }

        // 3. 句読点・記号トークン専用候補（Issue #11: 「→『【〈《〔 等を含む展開）
        if (KanaUtils::countUtf8Chars(activeSeg.yomi) == 1) {
            size_t pos = 0;
            const uint32_t cp = KanaUtils::decodeUtf8(activeSeg.yomi, pos);
            if (KanaUtils::isJapanesePunctuationOrSymbol(cp)) {
                pushCandidate(activeSeg.yomi);
                if (!SymbolDict::forEachSymbol(activeSeg.yomi, 24, [&](std::string_view sym) {
                        pushCandidate(std::string(sym));
                    })) {
                    if (activeSeg.yomi == "。") pushCandidate(".");
                    else if (activeSeg.yomi == "、") pushCandidate(",");
                    else if (activeSeg.yomi == "？") pushCandidate("?");
                    else if (activeSeg.yomi == "！") pushCandidate("!");
                    else if (activeSeg.yomi == "・") pushCandidate("/");
                    else if (activeSeg.yomi == "〜") pushCandidate("~");
                }
                return;
            }
        }

        // 4. ASCII トークン専用候補（純粋な算用数字列は複数桁漢数字・カンマ区切り等へ展開）
        bool isPureAscii = !activeSeg.yomi.empty();
        for (unsigned char c : activeSeg.yomi) {
            if (c >= 0x80) {
                isPureAscii = false;
                break;
            }
        }
        const bool isEnglishSeg =
            activeSeg.isEnglishNode ||
            (KanaUtils::hasAsciiAlpha(activeSeg.word) &&
             ((dualView != nullptr && activeSeg.startChar >= 0 &&
               activeSeg.endChar > activeSeg.startChar &&
               static_cast<size_t>(activeSeg.endChar) <= dualView->kanaCharCount() &&
               !dualView->rawSliceForKanaRange(static_cast<size_t>(activeSeg.startChar),
                                               static_cast<size_t>(activeSeg.endChar)).empty()) ||
              KanaUtils::hasAsciiAlpha(activeSeg.yomi)));

        // Issue #20: 英語判定文節（en_dict / BIO Tagger / Shift+大文字）に対して
        // ゼロヒープ固定長スクラッチで生 ASCII -> 強制かな化 -> 漢字候補・ひらがな・カタカナを注入するヘルパー
        std::string_view forcedKanaView;
        auto pushEnglishJapaneseFallback = [&]() {
            if (!isEnglishSeg) return;
            forcedKanaView = buildForcedKanaForSegmentFixed(activeSeg, dualView, ws);
            if (forcedKanaView.empty() || !KanaUtils::hasJapaneseKana(forcedKanaView)) {
                return;
            }
            auto& scratch = ws.fallback();
            if (runtime.enginesReady()) {
                // 1) 強制かな文字列に対する MARISA-Trie 単文節完全一致の上位漢字候補（ゼロヒープ・統一ペナルティ適用）
                const size_t exactCnt = runtime.stage1().exactLookupTokensFixed(
                    ws.stage1(), forcedKanaView, scratch.exactSurfaces, 8,
                    hp_ime::kNormalNodePenaltyOptions);
                for (size_t i = 0; i < exactCnt; ++i) {
                    pushCandidate(std::string(scratch.exactSurfaces[i]));
                }
                // 2) 英語抑止モードの MARISA-Trie + KenLM 単文節/連文節上位候補（ゼロヒープ）
                const size_t jpCnt = runtime.stage1().decodeTopNJapaneseFixed(
                    ws.stage1(), forcedKanaView, 4, scratch.japaneseTopN);
                for (size_t i = 0; i < jpCnt; ++i) {
                    pushCandidate(std::string(scratch.japaneseTopN[i]));
                }
            }
            // 3) 強制かな化したひらがな（例: made -> まで, site -> して, mokz -> もkz）
            pushCandidate(std::string(forcedKanaView));
            // 4) 全角カタカナ（例: マデ, シテ, モkz）
            bool kataTruncated = false;
            const size_t kataLen = KanaUtils::toFullWidthKatakanaFixed(
                forcedKanaView, scratch.kataBuf, FallbackScratch::kBufCap, &kataTruncated);
            if (!kataTruncated && kataLen > 0) {
                pushCandidate(std::string(scratch.kataBuf, kataLen));
            }
        };

        if (isPureAscii && !KanaUtils::hasAsciiAlpha(activeSeg.yomi)) {
            pushCandidate(activeSeg.yomi);
            std::vector<std::string> numCands;
            bool isPureMultiDigit = false;
            if (NumberConverter::generateCandidates(activeSeg.yomi, numCands, isPureMultiDigit, 10)) {
                for (const auto& nc : numCands) {
                    pushCandidate(nc);
                }
            }
            pushCandidate(KanaUtils::applyFnConversion(activeSeg.yomi, activeSeg.yomi, FnKey::F9));
            return;
        }

        if (isPureAscii && isEnglishSeg) {
            pushCandidate(activeSeg.yomi);
            pushEnglishJapaneseFallback();
            pushCandidate(KanaUtils::applyFnConversion(activeSeg.yomi, activeSeg.yomi, FnKey::F9));
            if (!forcedKanaView.empty() && KanaUtils::hasJapaneseKana(forcedKanaView)) {
                pushActionCandidate(kReconvertJapaneseTriggerLabel, CandidateKind::ReconvertJapanese);
                if (!SingleKanjiDict::lookupRaw(forcedKanaView).empty()) {
                    pushActionCandidate(kSingleKanjiTriggerLabel, CandidateKind::ExpandSingleKanji);
                }
            }
            return;
        }

        // 4.5. Issue #10 / #11: 数詞・助数詞・複数桁漢数字 および 括弧・記号辞書候補の事前計算
        std::vector<std::string> numCands;
        bool isPureMultiDigit = false;
        const bool hasSuffixStem = (!suffixWord.empty() && stemYomi != activeSeg.yomi);
        if (!NumberConverter::generateCandidates(activeSeg.yomi, numCands, isPureMultiDigit, 12) &&
            hasSuffixStem) {
            std::vector<std::string> stemNums;
            if (NumberConverter::generateCandidates(stemYomi, stemNums, isPureMultiDigit, 12)) {
                numCands.reserve(stemNums.size());
                for (auto& s : stemNums) {
                    numCands.push_back(std::move(s) + suffixWord);
                }
            }
        }

        SymbolDict::LookupView symView = SymbolDict::lookupView(activeSeg.yomi);
        bool symFromStem = false;
        if (symView.count == 0 && hasSuffixStem) {
            symView = SymbolDict::lookupView(stemYomi);
            symFromStem = (symView.count > 0);
        }

        auto pushSymbolView = [&]() {
            if (symView.count == 0) return;
            // Issue #23: "ぎりしゃ" (49 件) など 32 件超の記号一括展開が途中欠落しないよう全件投入する
            // （総件数上限は pushCandidate 内の kMaxConversionCandidates で保護される）
            for (size_t i = 0; i < symView.count; ++i) {
                if (symFromStem) {
                    pushCandidate(std::string(symView.items[i]) + suffixWord);
                } else {
                    pushCandidate(std::string(symView.items[i]));
                }
            }
        };

        if (isPureMultiDigit && !numCands.empty()) {
            for (const auto& nc : numCands) {
                pushCandidate(nc);
            }
        }
        if (symView.count > 0 && symView.highPriority) {
            pushSymbolView();
        }

        // 5. N-best 上位分割パス候補（Viterbi + KenLM + Reranker）
        // Issue #38: 同一プレフィックス末尾差し替えクローン（同仕様も+X, 2+X 等）の連続上位枠を
        // cand_prefix_clone_max_consecutive 件までに制限し、溢れたクローンより先に数詞・nbestStem を差し込む。
        if (runtime.enginesReady()) {
            const auto& cfg = hp_ime::kDefaultNodeScoringConfig;
            const hp_ime::LeftContextView* segLeftCtx = (focusedSegmentIndex == 0) ? leftCtx : nullptr;
            std::vector<std::string> nbestFull;
            ViterbiEngine::rankTopCandidates(runtime, ws, activeSeg.yomi, 12, nbestFull, nullptr, segLeftCtx);

            std::vector<std::string> acceptedPrimary;
            acceptedPrimary.reserve(kNbestFullRankLimit + 1u);
            if (!activeSeg.word.empty()) {
                acceptedPrimary.push_back(activeSeg.word);
            }
            std::vector<std::string> primaryNbest;
            std::vector<std::string> deferredClones;
            primaryNbest.reserve(kNbestFullRankLimit);
            deferredClones.reserve(kNbestFullRankLimit);

            const size_t fullLimit = std::min(nbestFull.size(), kNbestFullRankLimit);
            for (size_t idx = 0; idx < fullLimit; ++idx) {
                const std::string& cand = nbestFull[idx];
                if (cand.empty() || seen.count(cand) > 0u) continue;
                size_t cloneMatches = 0;
                for (const auto& existing : acceptedPrimary) {
                    if (isTailReplacementClone(existing, cand, cfg.cand_tail_clone_max_diff_chars)) {
                        ++cloneMatches;
                    }
                }
                if (cloneMatches >= cfg.cand_prefix_clone_max_consecutive) {
                    deferredClones.push_back(cand);
                } else {
                    acceptedPrimary.push_back(cand);
                    primaryNbest.push_back(cand);
                }
            }

            size_t pushedPrimary = 0;
            for (; pushedPrimary < primaryNbest.size() && pushedPrimary < 2u; ++pushedPrimary) {
                pushCandidate(primaryNbest[pushedPrimary]);
            }

            // 数詞＋助数詞候補および一般記号候補を 1 ページ目（上位 9 件以内）へ確実に配置
            if (!isPureMultiDigit && !numCands.empty()) {
                for (const auto& nc : numCands) {
                    pushCandidate(nc);
                }
            }
            if (symView.count > 0 && !symView.highPriority) {
                pushSymbolView();
            }

            for (; pushedPrimary < primaryNbest.size(); ++pushedPrimary) {
                pushCandidate(primaryNbest[pushedPrimary]);
            }

            if (!suffixWord.empty() && stemYomi != activeSeg.yomi) {
                std::vector<std::string> nbestStem;
                ViterbiEngine::rankTopCandidates(runtime, ws, stemYomi, 8, nbestStem, nullptr, segLeftCtx);
                for (std::string c : nbestStem) {
                    if (c.size() < suffixWord.size() ||
                        c.compare(c.size() - suffixWord.size(), suffixWord.size(), suffixWord) != 0) {
                        c += suffixWord;
                    }
                    pushCandidate(c);
                }
            }

            // プレフィックス多様性制御で後置したクローン候補を語幹別解釈の後ろへ補完
            for (const auto& deferred : deferredClones) {
                pushCandidate(deferred);
            }

            // 6. 辞書完全一致 Recall 補完（Issue #15 / #21 / #65: 統一ノードペナルティを適用し
            //    最大 kNormalExactLookupLimit 件までに抑えて既存上位候補の後ろへ追加する。
            //    複数文節および助詞付き文節（stemYomi + suffixWord）でも欠落候補を復元し、
            //    接尾結合時は句読点 POS 除外および接続コスト相対マージンで非文法結合を弾く）
            static constexpr int32_t kMaxStemSuffixPosCostDelta = 2000;
            const std::string& exactLookupYomi = hasSuffixStem ? stemYomi : activeSeg.yomi;
            const int exactLookupLen =
                hasSuffixStem ? static_cast<int>(KanaUtils::countUtf8Chars(stemYomi)) : segLen;
            if (exactLookupLen >= 1 && exactLookupLen <= 6) {
                std::vector<hp_ime::ExactTokenEntry> exactEntries;
                runtime.stage1().exactLookupTokens(
                    exactLookupYomi, kNormalExactLookupLimit, exactEntries,
                    hp_ime::kNormalNodePenaltyOptions);
                const bool doHistRescore = runtime.effectiveLearningRescore();
                struct Step6HistCandidate {
                    std::string text;
                    float       delta;
                    size_t      order;
                };
                std::vector<Step6HistCandidate> histStep6;
                std::vector<std::string> plainStep6;
                if (doHistRescore) {
                    histStep6.reserve(4);
                    plainStep6.reserve(exactEntries.size());
                }
                for (size_t ei = 0; ei < exactEntries.size(); ++ei) {
                    const auto& entry = exactEntries[ei];
                    std::string candText;
                    if (hasSuffixStem) {
                        if (hp_ime::isJapanesePunctuationPos(entry.left_pos_id) ||
                            hp_ime::isJapanesePunctuationPos(entry.right_pos_id)) {
                            continue;
                        }
                        if (activeSeg.suffixLeftPosId != 0u &&
                            activeSeg.stemRightPosId != 0u &&
                            entry.right_pos_id != activeSeg.stemRightPosId) {
                            const int32_t basePosCost = runtime.stage1().getPosCost(
                                activeSeg.stemRightPosId, activeSeg.suffixLeftPosId);
                            const int32_t candPosCost = runtime.stage1().getPosCost(
                                entry.right_pos_id, activeSeg.suffixLeftPosId);
                            if (candPosCost > basePosCost + kMaxStemSuffixPosCostDelta) {
                                continue;
                            }
                        }
                        candText = entry.surface + suffixWord;
                    } else {
                        candText = entry.surface;
                    }
                    if (!doHistRescore) {
                        pushCandidate(candText);
                        continue;
                    }
                    if (candText.empty() || seen.count(candText) > 0u) {
                        continue;
                    }
                    float histDelta = ViterbiEngine::computeHistoryDeltaLogOdds(
                        runtime, activeSeg.yomi, candText);
                    if (hasSuffixStem) {
                        const float stemDelta = ViterbiEngine::computeHistoryDeltaLogOdds(
                            runtime, exactLookupYomi, entry.surface);
                        if (stemDelta > histDelta) {
                            histDelta = stemDelta;
                        }
                    }
                    if (histDelta > 0.0f) {
                        histStep6.push_back(Step6HistCandidate{std::move(candText), histDelta, ei});
                    } else {
                        plainStep6.push_back(std::move(candText));
                    }
                }
                if (!histStep6.empty()) {
                    std::stable_sort(histStep6.begin(), histStep6.end(),
                                     [](const Step6HistCandidate& a, const Step6HistCandidate& b) {
                                         if (a.delta != b.delta) return a.delta > b.delta;
                                         return a.order < b.order;
                                     });
                    // Issue #67: Step 1 の activeSeg.word (index 0) および高優先度記号・純多桁数詞先頭枠は壊さず、
                    // 既存の履歴スコア上位候補を追い越さない位置へ Step 6 復活候補を昇格させる。
                    const size_t minFloor =
                        (isPureMultiDigit || (symView.count > 0 && symView.highPriority))
                            ? outEntries.size()
                            : std::min<size_t>(1u, outEntries.size());
                    auto existingHistDelta = [&](const std::string& text) -> float {
                        float d = ViterbiEngine::computeHistoryDeltaLogOdds(
                            runtime, activeSeg.yomi, text);
                        if (hasSuffixStem && text.size() > suffixWord.size() &&
                            text.compare(text.size() - suffixWord.size(),
                                         suffixWord.size(), suffixWord) == 0) {
                            const std::string_view stemText(
                                text.data(), text.size() - suffixWord.size());
                            const float sd = ViterbiEngine::computeHistoryDeltaLogOdds(
                                runtime, exactLookupYomi, stemText);
                            if (sd > d) d = sd;
                        }
                        return d;
                    };
                    std::vector<float> existingDeltas(outEntries.size(), 0.0f);
                    for (size_t k = minFloor; k < outEntries.size(); ++k) {
                        if (outEntries[k].kind == CandidateKind::Normal) {
                            existingDeltas[k] = existingHistDelta(outEntries[k].text);
                        }
                    }
                    for (auto& hc : histStep6) {
                        if (outEntries.size() >= kMaxConversionCandidates) break;
                        if (!seen.insert(hc.text).second) continue;
                        size_t insertPos = minFloor;
                        while (insertPos < outEntries.size() &&
                               outEntries[insertPos].kind == CandidateKind::Normal &&
                               existingDeltas[insertPos] >= hc.delta) {
                            ++insertPos;
                        }
                        outEntries.insert(
                            outEntries.begin() + static_cast<std::ptrdiff_t>(insertPos),
                            CandidateEntry{std::move(hc.text), CandidateKind::Normal, segLen, segIsWhole});
                        existingDeltas.insert(
                            existingDeltas.begin() + static_cast<std::ptrdiff_t>(insertPos),
                            hc.delta);
                    }
                }
                if (doHistRescore) {
                    for (const auto& pc : plainStep6) {
                        pushCandidate(pc);
                    }
                }
            }

            // 6.5. 手動ユーザー辞書の未出候補 Recall 補完（強制先頭差し込みはせず、順位上位候補の後ろへ配置）
            if (const auto udSnap = runtime.userDict().snapshot()) {
                for (const auto& uw : udSnap->getExact(activeSeg.yomi)) {
                    pushCandidate(uw);
                }
                if (!suffixWord.empty() && stemYomi != activeSeg.yomi) {
                    for (const auto& uw : udSnap->getExact(stemYomi)) {
                        pushCandidate(uw + suffixWord);
                    }
                }
            }
        } else {
            if (!isPureMultiDigit && !numCands.empty()) {
                for (const auto& nc : numCands) {
                    pushCandidate(nc);
                }
            }
            if (symView.count > 0 && !symView.highPriority) {
                pushSymbolView();
            }
        }

        // 7. Issue #20: 英語判定文節の日本語フォールバック候補を必ず注入
        pushEnglishJapaneseFallback();

        // 7.5. ひらがな・カタカナ・生 ASCII 表記フォールバック
        pushCandidate(activeSeg.yomi);
        pushCandidate(KanaUtils::applyFnConversion(activeSeg.yomi, "", FnKey::F7));
        if (dualView != nullptr && runtime.stage1().hasEnDict() &&
            activeSeg.startChar >= 0 && activeSeg.endChar > activeSeg.startChar) {
            const std::string_view rawSlice = dualView->rawSliceForKanaRange(
                static_cast<size_t>(activeSeg.startChar), static_cast<size_t>(activeSeg.endChar));
            if (!rawSlice.empty()) {
                pushCandidate(std::string(rawSlice));
            }
        }

        // 7.6. Issue #25: 状態 γ の別区切り候補（seg[i].start_char 起点で -2..+4 文字伸縮）を
        //      デフォルト 1 位直後の 2〜4 位へ上位浮上させる（高優先度記号・複数桁数詞変換時は除外）。
        if (runtime.enginesReady() && !isPureMultiDigit && !(symView.count > 0 && symView.highPriority) &&
            !currentPreedit.empty()) {
            std::vector<AltBoundaryCandidate> altCands;
            collectAltBoundaryCandidates(
                runtime, ws, currentPreedit, currentSegments, focusedSegmentIndex, altCands);
            if (!altCands.empty()) {
                const auto& cfg = hp_ime::kDefaultNodeScoringConfig;
                const int totalPreChars = static_cast<int>(KanaUtils::countUtf8Chars(currentPreedit));
                size_t insertPos = std::min(cfg.alt_seg_promote_start_rank, outEntries.size());
                for (const auto& alt : altCands) {
                    if (outEntries.size() >= kMaxConversionCandidates) break;
                    if (!seen.insert(alt.word).second) continue;
                    const bool altIsWhole =
                        (activeSeg.startChar == 0 && alt.charLen >= totalPreChars);
                    outEntries.insert(
                        outEntries.begin() + static_cast<std::ptrdiff_t>(insertPos),
                        CandidateEntry{alt.word, CandidateKind::Normal, alt.charLen, altIsWhole});
                    ++insertPos;
                }
            }
        }

        // 7.8. Issue #20 / A-2: 英語判定文節では型付き「日本語で再変換...」アクションを「単漢字...」直前へ配置
        if (isEnglishSeg && !forcedKanaView.empty() && KanaUtils::hasJapaneseKana(forcedKanaView)) {
            pushActionCandidate(kReconvertJapaneseTriggerLabel, CandidateKind::ReconvertJapanese);
        }

        // 8. Issue #15 / A-2: 型付き単漢字専用枠「単漢字...」を末尾へ配置（展開は選択・決定時に遅延実行）
        {
            const bool hasDirectKanji = !SingleKanjiDict::lookupRaw(activeSeg.yomi).empty() ||
                                        (!forcedKanaView.empty() &&
                                         !SingleKanjiDict::lookupRaw(forcedKanaView).empty());
            const bool hasStemKanji   = (!suffixWord.empty() && stemYomi != activeSeg.yomi &&
                                         !SingleKanjiDict::lookupRaw(stemYomi).empty());
            if (hasDirectKanji || hasStemKanji) {
                pushActionCandidate(kSingleKanjiTriggerLabel, CandidateKind::ExpandSingleKanji);
            }
        }
    }

    // 既存テスト・呼び出し元互換オーバーロード
    static void buildConversionCandidatesDynamic(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::string& currentPreedit,
        const std::string& rawInput,
        const std::vector<ViterbiSegment>& currentSegments,
        int focusedSegmentIndex,
        bool segmentEdited,
        std::vector<std::string>& outCandidates,
        std::vector<int>& outCandidateCharLengths,
        std::vector<bool>& outIsWhole,
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr)
    {
        (void)segmentEdited;
        std::vector<CandidateEntry> entries;
        buildConversionCandidatesDynamic(
            runtime, ws, currentPreedit, rawInput, currentSegments,
            focusedSegmentIndex, entries, dualView, leftCtx);
        outCandidates.clear();
        outCandidateCharLengths.clear();
        outIsWhole.clear();
        outCandidates.reserve(entries.size());
        outCandidateCharLengths.reserve(entries.size());
        outIsWhole.reserve(entries.size());
        for (auto& e : entries) {
            outCandidates.push_back(std::move(e.text));
            outCandidateCharLengths.push_back(e.charLength);
            outIsWhole.push_back(e.isWhole);
        }
    }

    // Issue #15 / #20 / A-2: 「単漢字...」専用枠の選択時に展開する単漢字候補一覧を構築する
    static void buildSingleKanjiCandidates(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::vector<ViterbiSegment>& currentSegments,
        int focusedSegmentIndex,
        std::vector<CandidateEntry>& outEntries,
        const DualBufferView* dualView = nullptr)
    {
        outEntries.clear();
        if (currentSegments.empty()) return;
        if (focusedSegmentIndex < 0 || focusedSegmentIndex >= static_cast<int>(currentSegments.size())) {
            return;
        }

        const auto& activeSeg  = currentSegments[static_cast<size_t>(focusedSegmentIndex)];
        const bool segIsWhole  = (currentSegments.size() <= 1);
        const int  segLen      = std::max(1, activeSeg.endChar - activeSeg.startChar);
        const std::string& suffixWord = activeSeg.suffixWord;
        const std::string& stemYomi   = activeSeg.stemYomi.empty() ? activeSeg.yomi : activeSeg.stemYomi;
        const std::string_view lookupYomi =
            (activeSeg.isEnglishNode || KanaUtils::hasAsciiAlpha(activeSeg.yomi))
                ? buildForcedKanaForSegmentFixed(activeSeg, dualView, ws)
                : std::string_view(activeSeg.yomi);

        std::unordered_set<std::string> seen;
        seen.reserve(kMaxConversionCandidates * 2);

        auto pushCandidate = [&](const std::string& w) {
            if (outEntries.size() >= kMaxConversionCandidates) return;
            if (!w.empty() && seen.insert(w).second) {
                outEntries.push_back(CandidateEntry{w, CandidateKind::Normal, segLen, segIsWhole});
            }
        };

        // 1. 組み込み SingleKanjiDict から音訓単漢字を展開
        SingleKanjiDict::forEachKanji(lookupYomi, kMaxConversionCandidates, [&](std::string_view k) {
            pushCandidate(std::string(k));
        });

        // 2. 助詞・助動詞付き文節の語幹単漢字候補を補完
        if (!suffixWord.empty() && stemYomi != activeSeg.yomi) {
            SingleKanjiDict::forEachKanji(stemYomi, kMaxConversionCandidates, [&](std::string_view k) {
                std::string combined;
                combined.reserve(k.size() + suffixWord.size());
                combined.append(k);
                combined.append(suffixWord);
                pushCandidate(combined);
            });
        }

        // 3. 実辞書上の単漢字エントリも補完（Issue #21: 明示的単漢字展開は単体漢字ペナルティの対象外）
        if (runtime.enginesReady() && segLen >= 1 && segLen <= 6) {
            std::vector<hp_ime::ExactTokenEntry> exactEntries;
            runtime.stage1().exactLookupTokens(
                lookupYomi, kExactFullDumpLimit, exactEntries,
                hp_ime::kSingleKanjiExpansionPenaltyOptions);
            for (const auto& entry : exactEntries) {
                if (KanaUtils::countUtf8Chars(entry.surface) == 1) {
                    pushCandidate(entry.surface);
                }
            }
        }
    }

    // 既存テスト・呼び出し元互換オーバーロード
    static void buildSingleKanjiCandidates(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::vector<ViterbiSegment>& currentSegments,
        int focusedSegmentIndex,
        std::vector<std::string>& outCandidates,
        std::vector<int>& outCandidateCharLengths,
        std::vector<bool>& outIsWhole,
        const DualBufferView* dualView = nullptr)
    {
        std::vector<CandidateEntry> entries;
        buildSingleKanjiCandidates(runtime, ws, currentSegments, focusedSegmentIndex, entries, dualView);
        outCandidates.clear();
        outCandidateCharLengths.clear();
        outIsWhole.clear();
        outCandidates.reserve(entries.size());
        outCandidateCharLengths.reserve(entries.size());
        outIsWhole.reserve(entries.size());
        for (auto& e : entries) {
            outCandidates.push_back(std::move(e.text));
            outCandidateCharLengths.push_back(e.charLength);
            outIsWhole.push_back(e.isWhole);
        }
    }
};

} // namespace mokz
