#pragma once

#include "mokz/engine_runtime.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/number_converter.hpp"
#include "mokz/nlp/single_kanji_dict.hpp"
#include "mokz/nlp/symbol_dict.hpp"
#include "mokz/nlp/viterbi.hpp"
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
    static constexpr std::string_view kSingleKanjiTriggerLabel      = "単漢字...";
    static constexpr std::string_view kReconvertJapaneseTriggerLabel = "日本語で再変換...";

    static bool isActionTriggerLabel(std::string_view label) noexcept {
        return label == kSingleKanjiTriggerLabel || label == kReconvertJapaneseTriggerLabel;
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
            const size_t len = RomajiConverter::convertAsciiToKanaFixed(
                rawSlice, scratch.kanaBuf, FallbackScratch::kBufCap);
            if (len > 0) {
                return std::string_view(scratch.kanaBuf, len);
            }
        }
        if (KanaUtils::hasAsciiAlpha(activeSeg.yomi)) {
            const size_t len = RomajiConverter::convertAsciiToKanaFixed(
                activeSeg.yomi, scratch.kanaBuf, FallbackScratch::kBufCap);
            if (len > 0) {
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
        std::vector<std::string>& outCandidates,
        std::vector<bool>& outIsWhole,
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr)
    {
        outCandidates.clear();
        outIsWhole.clear();

        const bool hasPending = !(expandedPendingPrefixes.empty() ||
                                  (expandedPendingPrefixes.size() == 1 && expandedPendingPrefixes[0].empty()));
        if (evalYomi.empty() && !hasPending) return;

        const auto& history = runtime.history();
        std::unordered_set<std::string> seen;
        seen.reserve(kMaxInputtingSuggestions * 2);

        auto pushCandidate = [&](const std::string& w) {
            if (outCandidates.size() >= kMaxInputtingSuggestions) return;
            if (!w.empty() && seen.insert(w).second) {
                outCandidates.push_back(w);
                outIsWhole.push_back(true);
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

        // 1. 最優先: 学習履歴（完全一致）
        for (const auto& prefix : searchPrefixes) {
            for (const auto& dw : history.getDecayExact(prefix)) {
                pushCandidate(dw);
            }
            for (const auto& cw : history.getCommitExact(prefix)) {
                pushCandidate(cw);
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

        // 3. 学習履歴（前方一致）
        for (const auto& prefix : searchPrefixes) {
            for (const auto& dw : history.getDecayPrefix(prefix)) {
                pushCandidate(dw);
            }
            for (const auto& cw : history.getCommitPrefix(prefix)) {
                pushCandidate(cw);
            }
        }

        // 4. MARISA-Trie 前方一致予測（1文字目未確定子音にも対応、最大 40〜50 件）
        if (runtime.enginesReady() && !searchPrefixes.empty() &&
            outCandidates.size() < kMaxInputtingSuggestions) {
            std::vector<hp_ime::PredictiveEntry> predEntries;
            runtime.stage1().predictiveSearch(searchPrefixes, kMaxInputtingSuggestions, predEntries);
            for (const auto& pe : predEntries) {
                pushCandidate(pe.surface);
                if (outCandidates.size() >= kMaxInputtingSuggestions) break;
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
        (void)currentPreedit;
        (void)rawInput;
        (void)segmentEdited;
        outCandidates.clear();
        outCandidateCharLengths.clear();
        outIsWhole.clear();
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
            if (outCandidates.size() >= kMaxConversionCandidates) return;
            if (!w.empty() && seen.insert(w).second) {
                outCandidates.push_back(w);
                outCandidateCharLengths.push_back(segLen);
                outIsWhole.push_back(segIsWhole);
            }
        };

        // 1. 現在アクティブな文節の最良候補
        pushCandidate(activeSeg.word);

        // 2. 学習履歴（完全一致）
        const auto& history = runtime.history();
        for (const auto& dw : history.getDecayExact(activeSeg.yomi)) {
            pushCandidate(dw);
        }
        for (const auto& cw : history.getCommitExact(activeSeg.yomi)) {
            pushCandidate(cw);
        }

        const std::string& suffixWord = activeSeg.suffixWord;
        const std::string& stemYomi   = activeSeg.stemYomi.empty() ? activeSeg.yomi : activeSeg.stemYomi;
        if (!suffixWord.empty() && stemYomi != activeSeg.yomi) {
            for (const auto& dw : history.getDecayExact(stemYomi)) {
                pushCandidate(dw + suffixWord);
            }
            for (const auto& cw : history.getCommitExact(stemYomi)) {
                pushCandidate(cw + suffixWord);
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
            const size_t kataLen = KanaUtils::toFullWidthKatakanaFixed(
                forcedKanaView, scratch.kataBuf, FallbackScratch::kBufCap);
            if (kataLen > 0) {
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
                pushCandidate(std::string(kReconvertJapaneseTriggerLabel));
                if (!SingleKanjiDict::lookupRaw(forcedKanaView).empty()) {
                    pushCandidate(std::string(kSingleKanjiTriggerLabel));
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
        if (runtime.enginesReady()) {
            const hp_ime::LeftContextView* segLeftCtx = (focusedSegmentIndex == 0) ? leftCtx : nullptr;
            std::vector<std::string> nbestFull;
            ViterbiEngine::rankTopCandidates(runtime, ws, activeSeg.yomi, 12, nbestFull, nullptr, segLeftCtx);
            size_t pushedNbest = 0;
            for (const auto& c : nbestFull) {
                pushCandidate(c);
                if (++pushedNbest >= 2) break;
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

            for (size_t idx = pushedNbest; idx < nbestFull.size() && idx < 8; ++idx) {
                pushCandidate(nbestFull[idx]);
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

            // 6. 単一文節時の辞書完全一致候補（Issue #15 / #21: 統一ノードペナルティで単体漢字・短単語・
            //    日本語読み由来アラビア数字を下方修正し、最大 kNormalExactLookupLimit 件までに抑える。
            //    大量の単漢字は末尾の「単漢字...」枠でペナルティ除外のうえ展開する）
            if (currentSegments.size() == 1 && segLen >= 1 && segLen <= 6) {
                std::vector<hp_ime::ExactTokenEntry> exactEntries;
                runtime.stage1().exactLookupTokens(
                    activeSeg.yomi, kNormalExactLookupLimit, exactEntries,
                    hp_ime::kNormalNodePenaltyOptions);
                for (const auto& entry : exactEntries) {
                    pushCandidate(entry.surface);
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

        // 7.8. Issue #20: 英語判定文節では「日本語で再変換...」アクションを「単漢字...」直前へ配置
        if (isEnglishSeg && !forcedKanaView.empty() && KanaUtils::hasJapaneseKana(forcedKanaView)) {
            pushCandidate(std::string(kReconvertJapaneseTriggerLabel));
        }

        // 8. Issue #15: 単漢字専用枠「単漢字...」を末尾へ配置（展開は選択・決定時に遅延実行）
        {
            const bool hasDirectKanji = !SingleKanjiDict::lookupRaw(activeSeg.yomi).empty() ||
                                        (!forcedKanaView.empty() &&
                                         !SingleKanjiDict::lookupRaw(forcedKanaView).empty());
            const bool hasStemKanji   = (!suffixWord.empty() && stemYomi != activeSeg.yomi &&
                                         !SingleKanjiDict::lookupRaw(stemYomi).empty());
            if (hasDirectKanji || hasStemKanji) {
                pushCandidate(std::string(kSingleKanjiTriggerLabel));
            }
        }
    }

    // Issue #15 / #20: 「単漢字...」専用枠の選択時に展開する単漢字候補一覧を構築する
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
        outCandidates.clear();
        outCandidateCharLengths.clear();
        outIsWhole.clear();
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
            if (outCandidates.size() >= kMaxConversionCandidates) return;
            if (!w.empty() && seen.insert(w).second) {
                outCandidates.push_back(w);
                outCandidateCharLengths.push_back(segLen);
                outIsWhole.push_back(segIsWhole);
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
};

} // namespace mokz
