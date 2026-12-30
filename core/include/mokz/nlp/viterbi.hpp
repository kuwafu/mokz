#pragma once

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/nlp/number_converter.hpp"
#include "mokz/nlp/pos_matrix.hpp"
#include "mokz/nlp/symbol_dict.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace mokz {

inline const std::set<int>& emptyIntSet() {
    static const std::set<int> empty;
    return empty;
}

struct ViterbiSegment {
    int         startChar       = 0;
    int         endChar         = 0;
    std::string word;
    std::string yomi;
    std::string stemYomi;
    std::string suffixWord;
    int         candidateIndex  = 0;
    bool        isEnglishNode   = false;
    uint16_t    stemRightPosId  = 0;
    uint16_t    suffixLeftPosId = 0;
};

class ViterbiEngine {
public:
    static constexpr int   INF_COST                = 100000000;
    static constexpr float kNonFiniteScoreFallback = -1e30f;

    // Step 3-B: 統一対数オッズ再計算パラメータ（RerankerV2 ロジット単位 / 1.0 ≈ 833 Stage1 コスト）
    static constexpr float kUserDictBaseBoostLogOdds = 0.85f;
    static constexpr float kUserDictMaxBoostLogOdds  = 4.0f;
    static constexpr float kHistLogOddsWeight        = 0.85f;
    static constexpr float kHistMaxBoostLogOdds      = 2.4f;

    // P-4: 非有限値（NaN / ±Inf）と signed int32 オーバーフローを防ぐ飽和スコア合成
    static inline int32_t saturateCombineGruCost(int32_t stage1Cost, float lmScore, float gruWeight) noexcept {
        int32_t lmTerm = 0;
        if (std::isfinite(lmScore) && std::isfinite(gruWeight)) {
            const double scaled = static_cast<double>(lmScore) * static_cast<double>(gruWeight);
            if (std::isfinite(scaled)) {
                const double lo = -static_cast<double>(INF_COST);
                const double hi = static_cast<double>(INF_COST);
                lmTerm = static_cast<int32_t>(std::clamp(scaled, lo, hi));
            }
        }
        const int64_t combined = static_cast<int64_t>(stage1Cost) - static_cast<int64_t>(lmTerm);
        return static_cast<int32_t>(
            std::clamp<int64_t>(combined, -static_cast<int64_t>(INF_COST), static_cast<int64_t>(INF_COST)));
    }

    static inline float sanitizeRankScore(float score) noexcept {
        return std::isfinite(score) ? score : kNonFiniteScoreFallback;
    }

    // Issue #38: RerankerV2 への構造ガードペナルティ適用を一元化（二重計上防止済みの cand_node_penalties のみ減算）
    // v2.3.1: 短文単発入力（読み文字数 <= reranker_v2_guard_max_yomi_chars）のみガードを維持し、
    //         文脈を持つ長めの節・文では RerankerV2 学習済みスコアを尊重して後段二重罰則を無効化する
    static inline void applyRerankerV2NodePenalties(
        const hp_ime::Stage1Workspace& s1ws,
        std::vector<float>& scores,
        const hp_ime::NodeScoringConfig& scoringCfg,
        size_t scoredCount = hp_ime::kMaxRankCandidates) noexcept
    {
        const size_t penLimit = std::min({scores.size(), hp_ime::kMaxRankCandidates, scoredCount});
        const float yomiChars = (s1ws.cand_feature_count > 0u)
                                    ? s1ws.cand_features[0].v[hp_ime::S1F_YOMI_CHARS]
                                    : 0.0f;
        const float penScale =
            (yomiChars <= static_cast<float>(scoringCfg.reranker_v2_guard_max_yomi_chars))
                ? scoringCfg.reranker_v2_penalty_scale
                : 0.0f;
        for (size_t i = 0; i < penLimit; ++i) {
            const int32_t guardPen = s1ws.cand_node_penalties[i];
            const float pen = (guardPen > 0 && penScale > 0.0f)
                                  ? static_cast<float>(guardPen) * penScale
                                  : 0.0f;
            scores[i] = sanitizeRankScore(sanitizeRankScore(scores[i]) - (std::isfinite(pen) ? pen : 0.0f));
        }
        for (size_t i = penLimit; i < scores.size(); ++i) {
            scores[i] = sanitizeRankScore(scores[i]);
        }
    }

    static inline float computeUserDictDeltaLogOdds(
        const UserDictSnapshot* udSnap,
        std::string_view yomi,
        std::string_view cand,
        const std::vector<hp_ime::WordSegment>* segs) noexcept
    {
        if (udSnap == nullptr || udSnap->empty()) {
            return 0.0f;
        }
        if (!yomi.empty() && !cand.empty() && udSnap->contains(yomi, cand)) {
            return std::clamp(kUserDictBaseBoostLogOdds,
                              -kUserDictMaxBoostLogOdds, kUserDictMaxBoostLogOdds);
        }
        if (segs != nullptr) {
            float totalDelta = 0.0f;
            bool matched = false;
            for (const auto& seg : *segs) {
                if ((seg.flags & hp_ime::kBeamFlagUserDict) == 0u) continue;
                const std::string_view segYomi(seg.yomi);
                const std::string_view segSurf =
                    seg.surface.empty() ? segYomi : std::string_view(seg.surface);
                if (!segYomi.empty() && !segSurf.empty() &&
                    udSnap->contains(segYomi, segSurf)) {
                    totalDelta += kUserDictBaseBoostLogOdds;
                    matched = true;
                }
            }
            if (matched) {
                return std::clamp(totalDelta, -kUserDictMaxBoostLogOdds, kUserDictMaxBoostLogOdds);
            }
        }
        return 0.0f;
    }

    static inline float lookupSingleHistoryDeltaLogOdds(
        const EngineRuntime& runtime,
        std::string_view yomi,
        std::string_view cand) noexcept
    {
        if (yomi.empty() || cand.empty()) {
            return 0.0f;
        }
        const HistoryLookupResult h = runtime.history().lookupHistoryBin(yomi, cand);
        if (!h.found || h.effectiveScore <= 0.0f || !std::isfinite(h.effectiveScore)) {
            return 0.0f;
        }
        const float delta = kHistLogOddsWeight * std::log1p(h.effectiveScore);
        if (!std::isfinite(delta)) {
            return 0.0f;
        }
        return std::clamp(delta, 0.0f, kHistMaxBoostLogOdds);
    }

    // Issue #67: UserDict と同様に segLists を文節統合して走査し、
    // 複数文節確定時および BETA 語幹確定（stemYomi, stemWord）の履歴を照合する。
    // 全文一致と文節一致・同一文節の全体/語幹の二重加算を避け、合計は現行上限 kHistMaxBoostLogOdds (2.4f) にクランプする。
    static inline float computeHistoryDeltaLogOdds(
        const EngineRuntime& runtime,
        std::string_view yomi,
        std::string_view cand,
        const std::vector<hp_ime::WordSegment>* segs = nullptr) noexcept
    {
        const float wholeDelta = lookupSingleHistoryDeltaLogOdds(runtime, yomi, cand);
        if (segs == nullptr || segs->empty()) {
            return wholeDelta;
        }
        try {
            const std::vector<RawSegment> chunks =
                buildMergedRawSegments(yomi, *segs, emptyIntSet());
            if (chunks.empty()) {
                return wholeDelta;
            }
            float totalSegDelta = 0.0f;
            for (const auto& chunk : chunks) {
                // 複数文節中の単独付属語自己写像（例: "は"->"は"）の誤ブーストを抑止
                if (chunks.size() >= 2u && isFunctionPos(chunk.pos) && chunk.word == chunk.yomi) {
                    continue;
                }
                const bool sameAsWhole = (chunk.yomi == yomi && chunk.word == cand);
                float chunkDelta = sameAsWhole
                                       ? wholeDelta
                                       : lookupSingleHistoryDeltaLogOdds(runtime, chunk.yomi, chunk.word);
                if (!chunk.stemYomi.empty() && !chunk.suffixWord.empty() &&
                    chunk.word.size() > chunk.suffixWord.size() &&
                    endsWith(chunk.word, chunk.suffixWord)) {
                    const std::string_view stemWord(
                        chunk.word.data(), chunk.word.size() - chunk.suffixWord.size());
                    if (chunk.stemYomi != chunk.yomi || stemWord != chunk.word) {
                        const float stemDelta =
                            lookupSingleHistoryDeltaLogOdds(runtime, chunk.stemYomi, stemWord);
                        if (stemDelta > chunkDelta) {
                            chunkDelta = stemDelta;
                        }
                    }
                }
                totalSegDelta += chunkDelta;
            }
            const float best = (wholeDelta > totalSegDelta) ? wholeDelta : totalSegDelta;
            return std::isfinite(best) ? std::clamp(best, 0.0f, kHistMaxBoostLogOdds) : wholeDelta;
        } catch (...) {
            return wholeDelta;
        }
    }

    // Step 3-B: Stage 2 後段（RerankerV2 / スケール正規化済み GruV1 共通）の統一対数オッズ再計算フック
    //   S = S_base + Delta_user + Delta_hist
    static inline void applyUnifiedLogOddsRescore(
        const EngineRuntime& runtime,
        std::string_view yomi,
        const std::vector<std::string>& cands,
        const std::vector<std::vector<hp_ime::WordSegment>>* segLists,
        std::vector<float>& scores) noexcept
    {
        const size_t n = std::min(cands.size(), scores.size());
        if (n == 0u) return;

        const bool doUser = runtime.effectiveUserDictRescore();
        const bool doHist = runtime.effectiveLearningRescore();
        const auto udSnap = doUser ? runtime.userDict().snapshot() : nullptr;
        const UserDictSnapshot* udPtr = (udSnap && !udSnap->empty()) ? udSnap.get() : nullptr;

        for (size_t i = 0; i < n; ++i) {
            const float base = sanitizeRankScore(scores[i]);
            float deltaUser = 0.0f;
            if (doUser && udPtr != nullptr) {
                const std::vector<hp_ime::WordSegment>* segs =
                    (segLists != nullptr && i < segLists->size()) ? &(*segLists)[i] : nullptr;
                deltaUser = computeUserDictDeltaLogOdds(udPtr, yomi, cands[i], segs);
            }
            float deltaHist = 0.0f;
            if (doHist) {
                const std::vector<hp_ime::WordSegment>* segs =
                    (segLists != nullptr && i < segLists->size()) ? &(*segLists)[i] : nullptr;
                deltaHist = computeHistoryDeltaLogOdds(runtime, yomi, cands[i], segs);
            }
            scores[i] = sanitizeRankScore(base + deltaUser + deltaHist);
        }
    }

    static std::vector<ViterbiSegment> convertToSegments(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::string& preedit,
        const std::set<int>& forcedBoundaries = emptyIntSet(),
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr,
        bool suppressEnglish = false)
    {
        if (preedit.empty() || !runtime.enginesReady()) {
            return {};
        }

        std::vector<size_t> charOffsets;
        std::vector<uint32_t> codepoints;
        for (size_t i = 0; i < preedit.size();) {
            charOffsets.push_back(i);
            const uint32_t cp = KanaUtils::decodeUtf8(preedit, i);
            codepoints.push_back(cp);
        }
        charOffsets.push_back(preedit.size());

        const int numChars = static_cast<int>(codepoints.size());
        if (numChars == 0) return {};

        const bool hasValidDual = (dualView != nullptr &&
                                   dualView->kanaCharCount() == static_cast<size_t>(numChars));

        enum class SpanKind : uint8_t { Kana = 0, Ascii = 1, Punct = 2 };
        struct InputSpan {
            SpanKind kind;
            int      startChar;
            int      endChar;
        };

        auto isAsciiTokenChar = [](uint32_t cp) noexcept {
            return (cp >= 0x21 && cp <= 0x7E);
        };
        auto isAsciiAlphaOrSymbol = [](uint32_t cp) noexcept {
            return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
                   (cp >= 0x21 && cp <= 0x7E && !(cp >= '0' && cp <= '9'));
        };
        // 第4段重要規則（ハード分割の禁止）:
        // DualBufferView がある場合、FLAG_ROMAJI_BROKEN によるリテラル ASCII（例: githubni の b）を
        // SpanKind::Ascii として途中分断せず、明示的 FLAG_EXPLICIT_ASCII（Shift 一時英字等）のみ
        // SpanKind::Ascii として扱う。
        auto isHardAsciiChar = [&](int idx) noexcept {
            if (suppressEnglish) return false;
            const uint32_t cp = codepoints[static_cast<size_t>(idx)];
            if (!isAsciiTokenChar(cp)) return false;
            if (hasValidDual) {
                return (dualView->metaAt(static_cast<size_t>(idx)).flags & FLAG_EXPLICIT_ASCII) != 0u;
            }
            return true;
        };

        std::vector<InputSpan> spans;
        for (int i = 0; i < numChars;) {
            const uint32_t cp = codepoints[static_cast<size_t>(i)];
            if (KanaUtils::isJapanesePunctuationOrSymbol(cp) || cp == ' ') {
                spans.push_back({SpanKind::Punct, i, i + 1});
                ++i;
                continue;
            }
            if (isHardAsciiChar(i)) {
                int j = i;
                bool hasNonDigit = false;
                while (j < numChars && isHardAsciiChar(j)) {
                    if (isAsciiAlphaOrSymbol(codepoints[static_cast<size_t>(j)])) {
                        hasNonDigit = true;
                    }
                    ++j;
                }
                if (hasNonDigit) {
                    spans.push_back({SpanKind::Ascii, i, j});
                    i = j;
                    continue;
                }
            }
            // Kana / pure digits / romaji-broken chars stay in ONE unbroken span for Stage 1 lattice
            int j = i + 1;
            while (j < numChars) {
                const uint32_t ncp = codepoints[static_cast<size_t>(j)];
                if (KanaUtils::isJapanesePunctuationOrSymbol(ncp) || ncp == ' ') break;
                if (isHardAsciiChar(j)) {
                    int k = j;
                    bool hasNonDigit = false;
                    while (k < numChars && isHardAsciiChar(k)) {
                        if (isAsciiAlphaOrSymbol(codepoints[static_cast<size_t>(k)])) {
                            hasNonDigit = true;
                            break;
                        }
                        ++k;
                    }
                    if (hasNonDigit) break;
                }
                ++j;
            }
            spans.push_back({SpanKind::Kana, i, j});
            i = j;
        }

        std::vector<ViterbiSegment> result;
        for (const auto& span : spans) {
            const size_t sb = charOffsets[static_cast<size_t>(span.startChar)];
            const size_t eb = charOffsets[static_cast<size_t>(span.endChar)];
            const std::string spanText = preedit.substr(sb, eb - sb);

            if (span.kind == SpanKind::Ascii) {
                // Issue #9: Shift+大文字起点の英日混在トークン（例: "GitHubwotsukau"）を自動分割し、
                // 英語部分を ASCII 文節、後続ローマ字部分をかな変換文節として構築する
                EnglishJapaneseSplitter::SplitResult splitRes;
                if (EnglishJapaneseSplitter::splitMixedToken(spanText, runtime, ws, splitRes, false)) {
                    const int engChars = static_cast<int>(splitRes.englishPart.size());
                    const int engEnd   = span.startChar + engChars;
                    result.push_back(ViterbiSegment{
                        span.startChar, engEnd,
                        splitRes.englishPart, splitRes.englishPart, splitRes.englishPart, "",
                        0, KanaUtils::hasAsciiAlpha(splitRes.englishPart)
                    });

                    auto kanaSegs = convertKanaSpan(runtime, ws, splitRes.kanaPart, engEnd, {}, nullptr, leftCtx);
                    if (kanaSegs.empty()) {
                        result.push_back(ViterbiSegment{
                            engEnd, span.endChar,
                            splitRes.kanaPart, splitRes.kanaPart, splitRes.kanaPart, ""
                        });
                    } else {
                        const int totalOrig = std::max(1, span.endChar - engEnd);
                        const int totalKana = std::max(1, static_cast<int>(KanaUtils::countUtf8Chars(splitRes.kanaPart)));
                        int curStart = engEnd;
                        for (size_t si = 0; si < kanaSegs.size(); ++si) {
                            auto& seg = kanaSegs[si];
                            const int localEnd = std::clamp(seg.endChar - engEnd, 1, totalKana);
                            int mappedEnd = (si + 1 == kanaSegs.size())
                                                ? span.endChar
                                                : std::clamp(engEnd + (localEnd * totalOrig) / totalKana,
                                                             curStart + 1, span.endChar);
                            if (mappedEnd <= curStart) mappedEnd = std::min(curStart + 1, span.endChar);
                            seg.startChar = curStart;
                            seg.endChar   = mappedEnd;
                            curStart      = mappedEnd;
                            result.push_back(std::move(seg));
                        }
                    }
                    continue;
                }

                result.push_back(ViterbiSegment{
                    span.startChar, span.endChar,
                    spanText, spanText, spanText, "",
                    0, KanaUtils::hasAsciiAlpha(spanText)
                });
                continue;
            }

            if (span.kind == SpanKind::Punct) {
                result.push_back(ViterbiSegment{
                    span.startChar, span.endChar,
                    spanText, spanText, spanText, ""
                });
                continue;
            }

            std::vector<int> localFb;
            for (int b : forcedBoundaries) {
                if (b > span.startChar && b < span.endChar) {
                    localFb.push_back(b - span.startChar);
                }
            }

            auto kanaSegs = convertKanaSpan(
                runtime, ws, spanText, span.startChar, localFb,
                (hasValidDual && !suppressEnglish) ? dualView : nullptr, leftCtx, suppressEnglish);
            for (auto& seg : kanaSegs) {
                result.push_back(std::move(seg));
            }
        }
        return result;
    }

    // Stage1 + Reranker で統合スコア順に Top-N 候補を返す（重複表記排除つき）
    static void rankTopCandidates(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        std::string_view yomi,
        size_t topN,
        std::vector<std::string>& outCandidates,
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr,
        bool suppressEnglish = false)
    {
        outCandidates.clear();
        if (yomi.empty() || !runtime.enginesReady() || topN == 0) return;

        // AUD-04: Stage1Engine::kMaxChars (120 文字) を超える長大スパンは直接 decodeTopN に渡すと
        // 120 文字で途中切断されるため、チャンク分割対応の convertToSegments 経由で結合結果を返す。
        if (KanaUtils::countUtf8Chars(yomi) > hp_ime::Stage1Engine::kMaxChars) {
            auto segs = convertToSegments(
                runtime, ws, std::string(yomi), emptyIntSet(), dualView, leftCtx, suppressEnglish);
            std::string joined;
            for (const auto& seg : segs) {
                joined += seg.word;
            }
            if (!joined.empty()) {
                outCandidates.push_back(std::move(joined));
            }
            return;
        }

        const size_t requestN = std::max<size_t>(topN, 16);
        std::vector<std::string> cands;
        std::vector<int32_t> costs;
        std::vector<std::vector<hp_ime::WordSegment>> segLists;
        hp_ime::EnAlignmentView alignView{};
        const hp_ime::EnAlignmentView* alignPtr = nullptr;
        if (!suppressEnglish && dualView != nullptr && dualView->kanaCharCount() > 0 &&
            dualView->kanaCharCount() <= hp_ime::Stage1Engine::kMaxChars &&
            dualView->kanaText() == yomi) {
            const size_t n = dualView->kanaCharCount();
            auto* alignMetaBuf = ws.fallback().alignMetaBuf;
            for (size_t i = 0; i < n; ++i) {
                const auto& m = dualView->metaAt(i);
                alignMetaBuf[i] = {m.raw_start, m.raw_end, m.flags};
            }
            alignView = {dualView->rawAscii().data(), dualView->rawAscii().size(), alignMetaBuf, n};
            alignPtr  = &alignView;
        }
        const auto udSnap = runtime.userDict().snapshot();
        const hp_ime::UserDictView udView = udSnap ? udSnap->makeStage1View() : hp_ime::UserDictView{};
        const hp_ime::UserDictView* udPtr = (udSnap && !udSnap->empty()) ? &udView : nullptr;
        try {
            runtime.stage1().decodeTopN(ws.stage1(), yomi, requestN, cands, &costs, nullptr, &segLists,
                                        alignPtr, suppressEnglish, udPtr);
        } catch (...) {
            return;
        }
        if (cands.empty()) return;

        attachHistoryFeatures(runtime, ws.stage1(), yomi, cands);

        std::vector<float> scores(cands.size(), 0.0f);
        std::vector<size_t> order(cands.size());
        std::iota(order.begin(), order.end(), 0);

        const auto& scoringCfg = hp_ime::kDefaultNodeScoringConfig;
        const size_t v2ScoredCount =
            (runtime.activeRerankerBackend() == RerankerBackend::CnnGbdtV2 &&
             ws.stage1().cand_feature_count > 0u)
                ? std::min(cands.size(),
                           std::min(ws.stage1().cand_feature_count, hp_ime::kMaxRankCandidates))
                : 0u;
        if (v2ScoredCount > 0u) {
            // topN > 16 でも GruV1 へ暗黙降格せず、先頭 v2ScoredCount 件（最大 16 件）を
            // RerankerV2 で採点し、17 件目以降は Stage 1 コスト順で後続配置する。
            runtime.rerankerV2().scoreCandidates(
                ws.reranker().v2, cands, ws.stage1().cand_features,
                v2ScoredCount, leftCtx, scores.data());
            applyRerankerV2NodePenalties(ws.stage1(), scores, scoringCfg, v2ScoredCount);
            applyUnifiedLogOddsRescore(runtime, yomi, cands, &segLists, scores);
            const auto headEnd = order.begin() + static_cast<std::ptrdiff_t>(v2ScoredCount);
            std::stable_sort(order.begin(), headEnd, [&](size_t a, size_t b) {
                return scores[a] > scores[b];
            });
            if (v2ScoredCount < cands.size()) {
                std::stable_sort(headEnd, order.end(), [&](size_t a, size_t b) {
                    const int32_t ca = (a < costs.size()) ? costs[a] : INF_COST;
                    const int32_t cb = (b < costs.size()) ? costs[b] : INF_COST;
                    return ca < cb;
                });
            }
        } else {
            size_t evalNodes = 0;
            runtime.reranker().scoreCandidatesTrie(ws.reranker(), cands, scores.data(), evalNodes);
            const float gruWeight = scoringCfg.gru_v1_lm_weight;
            const float scale     = scoringCfg.unified_rescore_cost_scale;
            for (size_t i = 0; i < cands.size(); ++i) {
                const int32_t combined =
                    saturateCombineGruCost(i < costs.size() ? costs[i] : 0, scores[i], gruWeight);
                scores[i] = sanitizeRankScore(-static_cast<float>(combined) * scale);
            }
            applyUnifiedLogOddsRescore(runtime, yomi, cands, &segLists, scores);
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                return scores[a] > scores[b];
            });
        }

        std::unordered_set<std::string> seen;
        seen.reserve(topN * 2);
        for (size_t idx : order) {
            if (seen.insert(cands[idx]).second) {
                outCandidates.push_back(std::move(cands[idx]));
                if (outCandidates.size() >= topN) break;
            }
        }
    }

    // Step 3-B: 統一対数オッズ再計算フック（applyUnifiedLogOddsRescore）との二重計上を防ぐため、
    //           特徴量レイアウト互換を保ちつつ S1F_HISTORY_* 二値付与は 0.0f 固定とする。
    static void attachHistoryFeatures(
        const EngineRuntime& runtime,
        hp_ime::Stage1Workspace& s1ws,
        std::string_view yomi,
        const std::vector<std::string>& cands) noexcept
    {
        (void)runtime;
        (void)yomi;
        const size_t n = std::min(s1ws.cand_feature_count, cands.size());
        for (size_t i = 0; i < n; ++i) {
            s1ws.cand_features[i].v[hp_ime::S1F_HISTORY_DECAY_EXACT]  = 0.0f;
            s1ws.cand_features[i].v[hp_ime::S1F_HISTORY_COMMIT_EXACT] = 0.0f;
        }
    }

private:
    static constexpr bool isSmallOrProlongedKana(uint32_t cp) noexcept {
        switch (cp) {
        case 0x3041u: case 0x3043u: case 0x3045u: case 0x3047u: case 0x3049u: // ぁぃぅぇぉ
        case 0x3063u: case 0x3083u: case 0x3085u: case 0x3087u: case 0x308Eu: // っゃゅょゎ
        case 0x3095u: case 0x3096u:                                           // ゕゖ
        case 0x30A1u: case 0x30A3u: case 0x30A5u: case 0x30A7u: case 0x30A9u: // ァィゥェォ
        case 0x30C3u: case 0x30E3u: case 0x30E5u: case 0x30E7u: case 0x30EEu: // ッャュョヮ
        case 0x30F5u: case 0x30F6u:                                           // ヵヶ
        case 0x30FCu: case 0x309Du: case 0x309Eu: case 0x30FDu: case 0x30FEu: // ーゝゞヽヾ
            return true;
        default:
            return false;
        }
    }

    static constexpr bool isNoStartKana(uint32_t cp) noexcept {
        return isSmallOrProlongedKana(cp) || cp == 0x3093u /*ん*/ || cp == 0x30F3u /*ン*/;
    }

    static constexpr bool isMajorParticleCp(uint32_t cp) noexcept {
        switch (cp) {
        case 0x306Fu: // は
        case 0x304Cu: // が
        case 0x3092u: // を
        case 0x306Bu: // に
        case 0x3067u: // で
        case 0x3068u: // と
        case 0x3082u: // も
        case 0x3078u: // へ
        case 0x306Eu: // の
        case 0x304Bu: // か
        case 0x306Du: // ね
        case 0x3088u: // よ
            return true;
        default:
            return false;
        }
    }

    static constexpr bool isContinuationAfterParticle(uint32_t cp) noexcept {
        return isNoStartKana(cp) ||
               cp == 0x306Fu /*は*/ || cp == 0x3082u /*も*/ || cp == 0x306Eu /*の*/ ||
               cp == 0x3066u /*て*/ || cp == 0x3067u /*で*/ || cp == 0x305Fu /*た*/ ||
               cp == 0x3060u /*だ*/;
    }

    static bool isClauseEnding2(std::string_view tail2) noexcept {
        return tail2 == "です" || tail2 == "ます" || tail2 == "した" || tail2 == "して" ||
               tail2 == "から" || tail2 == "まで" || tail2 == "ので" || tail2 == "のに" ||
               tail2 == "けど" || tail2 == "ない" || tail2 == "れる";
    }

    static std::vector<ViterbiSegment> convertKanaSpan(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::string& preedit,
        int baseCharOffset,
        const std::vector<int>& fbVec,
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr,
        bool suppressEnglish = false)
    {
        std::vector<size_t> charOffsets;
        std::vector<uint32_t> codepoints;
        for (size_t i = 0; i < preedit.size();) {
            charOffsets.push_back(i);
            const auto st = KanaUtils::stepUtf8(preedit, i);
            if (st.bytes == 0u) break;
            codepoints.push_back(st.codepoint);
            i += st.bytes;
        }
        charOffsets.push_back(preedit.size());

        const size_t numChars = codepoints.size();
        if (numChars == 0) return {};

        if (numChars <= hp_ime::Stage1Engine::kMaxChars) {
            return convertKanaSpanSingleChunk(
                runtime, ws, preedit, baseCharOffset, fbVec, dualView, leftCtx, suppressEnglish);
        }

        // AUD-04: Stage1Engine::kMaxChars (120 文字) を超える長大かなスパンをチャンク分割し、
        // 120 文字超での 1 巨大文節崩壊を防ぎつつ、強制境界・助詞/節末・UserDictSnapshot・
        // DualBufferView 多文字単位を跨がない自然な境界で順次デコード・結合する。
        constexpr size_t kMaxChunkChars = hp_ime::Stage1Engine::kMaxChars;
        constexpr size_t kMinChunkChars = 60u;
        constexpr size_t kMinTailChars  = 8u;

        const auto udSnap = runtime.userDict().snapshot();
        const size_t udScanMaxBytes =
            (udSnap && !udSnap->empty())
                ? std::min<size_t>(udSnap->maxYomiBytes, kMaxChunkChars * 4u)
                : 0u;

        auto isMidMultiCharRomaji = [&](size_t splitPos) noexcept -> bool {
            if (dualView == nullptr || baseCharOffset < 0) return false;
            const size_t absIdx = static_cast<size_t>(baseCharOffset) + splitPos;
            if (absIdx >= dualView->kanaCharCount()) return false;
            return (dualView->metaAt(absIdx).flags & FLAG_MULTI_CHAR_CONT) != 0u;
        };

        auto splitsUserDictEntry = [&](size_t chunkStart, size_t splitPos) noexcept -> bool {
            if (udScanMaxBytes == 0u) return false;
            const size_t splitByte = charOffsets[splitPos];
            for (size_t s = splitPos; s > chunkStart; --s) {
                const size_t startIdx  = s - 1u;
                const size_t startByte = charOffsets[startIdx];
                if (splitByte - startByte >= udScanMaxBytes) break;
                for (size_t e = splitPos + 1u; e <= numChars; ++e) {
                    const size_t lenBytes = charOffsets[e] - startByte;
                    if (lenBytes > udScanMaxBytes) break;
                    if (udSnap->exactRange.find(
                            std::string_view(preedit.data() + startByte, lenBytes)) !=
                        udSnap->exactRange.end()) {
                        return true;
                    }
                }
            }
            return false;
        };

        auto chooseChunkEnd = [&](size_t chunkStart) noexcept -> size_t {
            const size_t remaining = numChars - chunkStart;
            if (remaining <= kMaxChunkChars) {
                return numChars;
            }
            const size_t maxEnd = chunkStart + kMaxChunkChars;
            const size_t minEnd = chunkStart + kMinChunkChars;
            const size_t preferredHi =
                (remaining > kMaxChunkChars + kMinTailChars)
                    ? maxEnd
                    : std::max(minEnd, numChars - kMinTailChars);

            // 1. 強制境界が [minEnd, maxEnd] にあれば最大位置を採用
            size_t bestForced = 0u;
            for (int b : fbVec) {
                if (b > 0) {
                    const size_t ub = static_cast<size_t>(b);
                    if (ub >= minEnd && ub <= maxEnd && ub > bestForced) {
                        bestForced = ub;
                    }
                }
            }
            if (bestForced > 0u) {
                return bestForced;
            }

            auto isHardSafe = [&](size_t pos) noexcept -> bool {
                return !isMidMultiCharRomaji(pos) &&
                       !isSmallOrProlongedKana(codepoints[pos]) &&
                       !splitsUserDictEntry(chunkStart, pos);
            };

            // 2. 2 文字節末表現（「です」「ます」「から」等）直後
            for (size_t pos = preferredHi; pos >= minEnd; --pos) {
                if (pos >= chunkStart + 2u &&
                    isHardSafe(pos) &&
                    !isContinuationAfterParticle(codepoints[pos])) {
                    const std::string_view tail2(
                        preedit.data() + charOffsets[pos - 2u],
                        charOffsets[pos] - charOffsets[pos - 2u]);
                    if (isClauseEnding2(tail2)) {
                        return pos;
                    }
                }
            }

            // 3. 1 文字主要助詞（「は」「が」「を」「に」「で」「と」等）直後
            for (size_t pos = preferredHi; pos >= minEnd; --pos) {
                if (isHardSafe(pos) &&
                    !isContinuationAfterParticle(codepoints[pos]) &&
                    isMajorParticleCp(codepoints[pos - 1u])) {
                    return pos;
                }
            }

            // 4. 語頭不適文字・助詞直前を避けた安全境界
            for (size_t pos = preferredHi; pos >= minEnd; --pos) {
                if (isHardSafe(pos) &&
                    !isNoStartKana(codepoints[pos]) &&
                    !isMajorParticleCp(codepoints[pos])) {
                    return pos;
                }
            }

            // 5. ハード安全条件のみ満たす境界（preferredHi 優先、次に maxEnd まで）
            for (size_t pos = preferredHi; pos >= minEnd; --pos) {
                if (isHardSafe(pos)) {
                    return pos;
                }
            }
            for (size_t pos = maxEnd; pos > preferredHi; --pos) {
                if (isHardSafe(pos)) {
                    return pos;
                }
            }

            return maxEnd;
        };

        std::vector<ViterbiSegment> combined;
        combined.reserve(numChars / 3u + 4u);

        std::vector<int> chunkFb;
        size_t chunkStart = 0u;
        while (chunkStart < numChars) {
            const size_t chunkEnd = chooseChunkEnd(chunkStart);
            const size_t sb = charOffsets[chunkStart];
            const size_t eb = charOffsets[chunkEnd];
            const std::string chunkPreedit = preedit.substr(sb, eb - sb);

            chunkFb.clear();
            for (int b : fbVec) {
                if (b > static_cast<int>(chunkStart) && b < static_cast<int>(chunkEnd)) {
                    chunkFb.push_back(b - static_cast<int>(chunkStart));
                }
            }

            auto chunkSegs = convertKanaSpanSingleChunk(
                runtime, ws, chunkPreedit,
                baseCharOffset + static_cast<int>(chunkStart),
                chunkFb,
                dualView,
                (chunkStart == 0u) ? leftCtx : nullptr,
                suppressEnglish);
            if (chunkSegs.empty()) {
                combined.push_back(ViterbiSegment{
                    baseCharOffset + static_cast<int>(chunkStart),
                    baseCharOffset + static_cast<int>(chunkEnd),
                    chunkPreedit, chunkPreedit, chunkPreedit, ""
                });
            } else {
                for (auto& seg : chunkSegs) {
                    combined.push_back(std::move(seg));
                }
            }
            chunkStart = chunkEnd;
        }
        return combined;
    }

    static std::vector<ViterbiSegment> convertKanaSpanSingleChunk(
        const EngineRuntime& runtime,
        EngineWorkspace& ws,
        const std::string& preedit,
        int baseCharOffset,
        const std::vector<int>& fbVec,
        const DualBufferView* dualView = nullptr,
        const hp_ime::LeftContextView* leftCtx = nullptr,
        bool suppressEnglish = false)
    {
        std::vector<size_t> charOffsets;
        for (size_t i = 0; i < preedit.size();) {
            charOffsets.push_back(i);
            const size_t step = KanaUtils::nextUtf8Step(preedit, i);
            if (step == 0u) break;
            i += step;
        }
        charOffsets.push_back(preedit.size());

        const size_t numChars = charOffsets.size() - 1;
        if (numChars == 0) return {};

        // 強制境界が無い場合、全体が複数桁複合漢数字（例: "いちまんごせんななひゃく"）または
        // 複合漢数字＋助数詞（例: "いちまんごせんななひゃくえん"）であれば単一文節で一発変換する
        if (fbVec.empty()) {
            std::string primaryNum = NumberConverter::primarySurfaceForSegment(preedit);
            if (!primaryNum.empty()) {
                return {ViterbiSegment{
                    baseCharOffset,
                    baseCharOffset + static_cast<int>(numChars),
                    std::move(primaryNum), preedit, preedit, ""
                }};
            }
        }

        auto makeFallback = [&]() -> std::vector<ViterbiSegment> {
            return {ViterbiSegment{
                baseCharOffset,
                baseCharOffset + static_cast<int>(numChars),
                preedit, preedit, preedit, ""
            }};
        };

        // DualBufferView の該当スパン区間をゼロヒープで hp_ime::EnAlignmentView へ射影
        hp_ime::EnAlignmentView alignView{};
        const hp_ime::EnAlignmentView* alignPtr = nullptr;
        if (!suppressEnglish && dualView != nullptr && baseCharOffset >= 0 &&
            numChars <= hp_ime::Stage1Engine::kMaxChars &&
            static_cast<size_t>(baseCharOffset) + numChars <= dualView->kanaCharCount()) {
            auto* alignMetaBuf = ws.fallback().alignMetaBuf;
            for (size_t i = 0; i < numChars; ++i) {
                const auto& m = dualView->metaAt(static_cast<size_t>(baseCharOffset) + i);
                uint8_t fl = m.flags;
                if (i == 0) fl = static_cast<uint8_t>(fl & ~FLAG_MULTI_CHAR_CONT);
                alignMetaBuf[i] = {m.raw_start, m.raw_end, fl};
            }
            alignView = {dualView->rawAscii().data(), dualView->rawAscii().size(), alignMetaBuf, numChars};
            alignPtr  = &alignView;
        }

        const auto udSnap = runtime.userDict().snapshot();
        const hp_ime::UserDictView udView = udSnap ? udSnap->makeStage1View() : hp_ime::UserDictView{};
        const hp_ime::UserDictView* udPtr = (udSnap && !udSnap->empty()) ? &udView : nullptr;
        std::vector<std::string> cands;
        std::vector<int32_t> costs;
        std::vector<std::vector<hp_ime::WordSegment>> segLists;
        runtime.stage1().decodeTopN(ws.stage1(), preedit, 16, cands, &costs, &fbVec, &segLists,
                                    alignPtr, suppressEnglish, udPtr);
        if (cands.empty()) return makeFallback();

        attachHistoryFeatures(runtime, ws.stage1(), preedit, cands);

        std::vector<float> scores(cands.size(), 0.0f);
        size_t bestIdx = 0;

        const auto& scoringCfg = hp_ime::kDefaultNodeScoringConfig;
        if (runtime.activeRerankerBackend() == RerankerBackend::CnnGbdtV2 &&
            ws.stage1().cand_feature_count >= cands.size()) {
            runtime.rerankerV2().scoreCandidates(
                ws.reranker().v2, cands, ws.stage1().cand_features,
                ws.stage1().cand_feature_count, leftCtx, scores.data());
            applyRerankerV2NodePenalties(ws.stage1(), scores, scoringCfg);
        } else {
            size_t evalNodes = 0;
            runtime.reranker().scoreCandidatesTrie(ws.reranker(), cands, scores.data(), evalNodes);

            const float gruWeight = scoringCfg.gru_v1_lm_weight;
            const float scale     = scoringCfg.unified_rescore_cost_scale;
            for (size_t i = 0; i < cands.size(); ++i) {
                const int32_t combined =
                    saturateCombineGruCost(i < costs.size() ? costs[i] : 0, scores[i], gruWeight);
                scores[i] = sanitizeRankScore(-static_cast<float>(combined) * scale);
            }
        }
        applyUnifiedLogOddsRescore(runtime, preedit, cands, &segLists, scores);
        float bestUnified = -std::numeric_limits<float>::infinity();
        for (size_t i = 0; i < cands.size(); ++i) {
            if (std::isfinite(scores[i]) && scores[i] > bestUnified) {
                bestUnified = scores[i];
                bestIdx     = i;
            }
        }

        std::set<int> localFbSet(fbVec.begin(), fbVec.end());
        std::vector<RawSegment> chunks;
        if (bestIdx < segLists.size() && !segLists[bestIdx].empty()) {
            chunks = buildMergedRawSegments(preedit, segLists[bestIdx], localFbSet);
        }
        if (chunks.empty()) {
            std::vector<RawSegment> fallbackRaw;
            fallbackRaw.push_back(RawSegment{
                0, static_cast<int>(numChars), cands[bestIdx], preedit, preedit, "",
                classifyWord(cands[bestIdx], preedit)
            });
            chunks = mergeRawSegments(fallbackRaw, localFbSet);
        }

        // Issue #10 / #38: 複数桁の漢数字断片（例: [1][万][5][戦][7][百], [に][線に][十六年に]）を単一文節へ統合
        if (chunks.size() >= 2) {
            auto isNumeralHomophoneSuffix = [](std::string_view suf) noexcept -> bool {
                // 漢数字の読み「に(2)」「し(4)」「ご(5)」「く(9)」が誤って助詞・活用語尾に吸収された場合のみ継続走査
                return suf == "に" || suf == "し" || suf == "ご" || suf == "く";
            };
            std::vector<RawSegment> numMerged;
            numMerged.reserve(chunks.size());
            for (size_t i = 0; i < chunks.size();) {
                size_t bestEnd = i;
                std::string bestSurface;
                std::string bestStem;
                if (chunks[i].suffixWord.empty()) {
                    std::string accumYomi = chunks[i].yomi;
                    for (size_t j = i + 1; j < chunks.size(); ++j) {
                        if (localFbSet.count(chunks[j].startChar) != 0) break;
                        const std::string& nextStem =
                            chunks[j].stemYomi.empty() ? chunks[j].yomi : chunks[j].stemYomi;
                        std::string candidateStem = accumYomi + nextStem;
                        NumberConverter::ParsedNumber parsed{};
                        NumberConverter::ParsedNumeralWithCounter parsedWithCounter{};
                        if (NumberConverter::parseMultiDigitKanjiCompound(candidateStem, parsed)) {
                            bestEnd     = j;
                            bestSurface = NumberConverter::formatKanjiPositional(
                                parsed.value, parsed.explicitIchiSen);
                            bestStem    = std::move(candidateStem);
                        } else if (NumberConverter::parseNumeralWithCounter(candidateStem, parsedWithCounter) &&
                                   parsedWithCounter.number.unitCount >= 1 &&
                                   parsedWithCounter.number.componentCount >= 2) {
                            std::string primary = NumberConverter::primarySurfaceForSegment(candidateStem);
                            if (!primary.empty()) {
                                bestEnd     = j;
                                bestSurface = std::move(primary);
                                bestStem    = std::move(candidateStem);
                            }
                        }
                        if (!chunks[j].suffixWord.empty() && !isNumeralHomophoneSuffix(chunks[j].suffixWord)) {
                            break;
                        }
                        accumYomi += chunks[j].yomi;
                    }
                }
                if (bestEnd > i) {
                    RawSegment mergedSeg{};
                    mergedSeg.startChar  = chunks[i].startChar;
                    mergedSeg.endChar    = chunks[bestEnd].endChar;
                    mergedSeg.stemYomi   = bestStem;
                    mergedSeg.suffixWord = chunks[bestEnd].suffixWord;
                    mergedSeg.yomi       = bestStem;
                    for (size_t k = i; k <= bestEnd; ++k) {
                        if (k == i) mergedSeg.yomi = chunks[k].yomi;
                        else mergedSeg.yomi += chunks[k].yomi;
                    }
                    mergedSeg.word = std::move(bestSurface) + mergedSeg.suffixWord;
                    mergedSeg.pos  = chunks[bestEnd].pos;
                    mergedSeg.suffixLeftPosId = chunks[bestEnd].suffixLeftPosId;
                    numMerged.push_back(std::move(mergedSeg));
                    i = bestEnd + 1;
                } else {
                    numMerged.push_back(std::move(chunks[i]));
                    ++i;
                }
            }
            chunks = std::move(numMerged);
        }

        // Issue #10: 数詞文節＋助数詞文節（例: [1][話], [3][話], [一万五千七百][円です]）を統合
        if (chunks.size() >= 2) {
            std::vector<RawSegment> counterMerged;
            counterMerged.reserve(chunks.size());
            for (size_t i = 0; i < chunks.size(); ++i) {
                if (i + 1 < chunks.size() &&
                    localFbSet.count(chunks[i + 1].startChar) == 0 &&
                    chunks[i].suffixWord.empty() &&
                    NumberConverter::isNumericSurface(chunks[i].word))
                {
                    const std::string& nextStem =
                        chunks[i + 1].stemYomi.empty() ? chunks[i + 1].yomi : chunks[i + 1].stemYomi;
                    if (NumberConverter::isKnownCounter(nextStem)) {
                        const std::string combinedStem = chunks[i].yomi + nextStem;
                        NumberConverter::ParsedNumeralWithCounter wc{};
                        if (NumberConverter::parseNumeralWithCounter(combinedStem, wc)) {
                            RawSegment mergedSeg{};
                            mergedSeg.startChar  = chunks[i].startChar;
                            mergedSeg.endChar    = chunks[i + 1].endChar;
                            mergedSeg.yomi       = chunks[i].yomi + chunks[i + 1].yomi;
                            mergedSeg.stemYomi   = combinedStem;
                            mergedSeg.suffixWord = chunks[i + 1].suffixWord;
                            std::string primary  = NumberConverter::primarySurfaceForSegment(combinedStem);
                            if (!primary.empty()) {
                                mergedSeg.word = std::move(primary) + mergedSeg.suffixWord;
                            } else {
                                mergedSeg.word = chunks[i].word + chunks[i + 1].word;
                            }
                            mergedSeg.pos = chunks[i + 1].pos;
                            mergedSeg.suffixLeftPosId = chunks[i + 1].suffixLeftPosId;
                            counterMerged.push_back(std::move(mergedSeg));
                            ++i;
                            continue;
                        }
                    }
                }
                counterMerged.push_back(std::move(chunks[i]));
            }
            chunks = std::move(counterMerged);
        }

        // Issue #23: 強制境界が無い高優先度記号・ギリシア文字読み（"うぷしろん" / "おみくろん" 等）が
        // 辞書未登録により複数文節へ分断された場合、単一文節へ統合して記号候補展開を確実に行う
        if (fbVec.empty() && chunks.size() >= 2) {
            const SymbolDict::LookupView symView = SymbolDict::lookupView(preedit);
            if (symView.count > 0 && symView.highPriority) {
                RawSegment mergedSeg{};
                mergedSeg.startChar = 0;
                mergedSeg.endChar   = static_cast<int>(numChars);
                mergedSeg.word      = std::string(symView.items[0]);
                mergedSeg.yomi      = preedit;
                mergedSeg.stemYomi  = preedit;
                mergedSeg.pos       = POS_NOUN;
                chunks.clear();
                chunks.push_back(std::move(mergedSeg));
            }
        }

        std::vector<ViterbiSegment> segments;
        segments.reserve(chunks.size());

        for (auto& chunk : chunks) {
            segments.push_back(ViterbiSegment{
                baseCharOffset + chunk.startChar,
                baseCharOffset + chunk.endChar,
                std::move(chunk.word), std::move(chunk.yomi),
                std::move(chunk.stemYomi), std::move(chunk.suffixWord),
                0, chunk.isEnglishNode,
                chunk.stemRightPosId, chunk.suffixLeftPosId
            });
        }

        return segments;
    }

public:
    struct RawSegment {
        int         startChar       = 0;
        int         endChar         = 0;
        std::string word;
        std::string yomi;
        std::string stemYomi;
        std::string suffixWord;
        POS         pos             = POS_NOUN;
        bool        isEnglishNode   = false;
        uint16_t    leftPosId       = 0;
        uint16_t    rightPosId      = 0;
        uint16_t    stemRightPosId  = 0;
        uint16_t    suffixLeftPosId = 0;
    };

    // Issue #64: 中黒「・」(U+30FB) を除外した純全角カタカナ（長音符「ー」含む）判定
    static bool isPureKatakanaWord(std::string_view s) noexcept {
        return hp_ime::isPureKatakana(s) &&
               s.find("\xE3\x83\xBB") == std::string_view::npos;
    }

    // Issue #64: 先頭に連続する長音符「ー」(U+30FC, UTF-8: E3 83 BC) のバイト数を返す
    static size_t leadingProlongedMarkBytes(std::string_view s) noexcept {
        size_t pos = 0;
        while (pos + 3u <= s.size() &&
               s[pos] == '\xE3' && s[pos + 1u] == '\x83' && s[pos + 2u] == '\xBC') {
            pos += 3u;
        }
        return pos;
    }

    // Issue #64: 直前文節の末尾が句読点・括弧・記号・空白でなく、かつ接尾付属語を持たない場合に
    //            長音符「ー」の語幹吸収を許可する
    static bool canAbsorbProlongedMarkAfter(std::string_view prevWord,
                                            std::string_view prevSuffix) noexcept {
        if (!prevSuffix.empty() || prevWord.empty()) return false;
        uint32_t lastCp = 0u;
        for (size_t pos = 0; pos < prevWord.size();) {
            lastCp = KanaUtils::decodeUtf8(prevWord, pos);
        }
        if (lastCp == 0u || KanaUtils::isJapanesePunctuationOrSymbol(lastCp)) {
            return false;
        }
        if (lastCp == ' ' || lastCp == '\t' || lastCp == '\n' || lastCp == '\r') {
            return false;
        }
        if ((lastCp >= 0x21u && lastCp <= 0x2Fu) ||
            (lastCp >= 0x3Au && lastCp <= 0x40u) ||
            (lastCp >= 0x5Bu && lastCp <= 0x60u) ||
            (lastCp >= 0x7Bu && lastCp <= 0x7Eu)) {
            return false;
        }
        return true;
    }

    // Issue #64: 少なくとも一方が 1 文字の純全角カタカナ片である連続カタカナ結合判定
    //            （例: ワ+ン+ラ+イ+ナ+ー -> ワンライナー、カメラ+ケース -> 非結合）
    static bool shouldMergeKatakanaFragment(std::string_view prevWord,
                                            std::string_view prevSuffix,
                                            std::string_view nextWord) noexcept {
        if (!prevSuffix.empty()) return false;
        if (!isPureKatakanaWord(prevWord) || !isPureKatakanaWord(nextWord)) return false;
        return KanaUtils::countUtf8Chars(prevWord) == 1u ||
               KanaUtils::countUtf8Chars(nextWord) == 1u;
    }

    static std::vector<RawSegment> mergeRawSegments(const std::vector<RawSegment>& rawSegments,
                                                    const std::set<int>& localFbSet) {
        std::vector<RawSegment> chunks;
        chunks.reserve(rawSegments.size());

        auto tryMergeSingle = [&](const RawSegment& seg) -> bool {
            if (chunks.empty() || localFbSet.count(seg.startChar) != 0) {
                return false;
            }
            auto& back = chunks.back();

            const bool mergeFunction   = isFunctionPos(seg.pos);
            const bool mergePrefix     = (back.pos == POS_PREFIX);
            const bool mergeVerbAux    = (back.pos == POS_VERB && seg.pos == POS_AUX);
            const bool mergeEnCompound =
                back.isEnglishNode && seg.isEnglishNode &&
                back.suffixWord.empty() && seg.suffixWord.empty();
            const bool mergeKatakanaFrag =
                shouldMergeKatakanaFragment(back.word, back.suffixWord, seg.word);

            if (!mergeFunction && !mergePrefix && !mergeVerbAux &&
                !mergeEnCompound && !mergeKatakanaFrag) {
                return false;
            }

            const bool wasSuffixEmpty = back.suffixWord.empty();
            back.endChar = seg.endChar;
            back.word += seg.word;
            back.yomi += seg.yomi;

            if (mergeEnCompound || (!mergeFunction && !mergePrefix && !mergeVerbAux && mergeKatakanaFrag)) {
                back.stemYomi += seg.stemYomi.empty() ? seg.yomi : seg.stemYomi;
                back.stemRightPosId = seg.rightPosId;
            } else if (isFunctionPos(seg.pos)) {
                if (wasSuffixEmpty) {
                    back.suffixLeftPosId = seg.leftPosId;
                }
                back.suffixWord += seg.word;
            }
            if (back.pos == POS_PREFIX) {
                back.pos = seg.pos;
                if (!isFunctionPos(seg.pos)) {
                    back.stemRightPosId = seg.rightPosId;
                }
            }
            back.isEnglishNode = back.isEnglishNode || seg.isEnglishNode;
            return true;
        };

        for (const auto& seg : rawSegments) {
            if (!chunks.empty() && localFbSet.count(seg.startChar) == 0) {
                auto& back = chunks.back();
                const size_t leadBytes = leadingProlongedMarkBytes(seg.word);
                if (leadBytes > 0u && canAbsorbProlongedMarkAfter(back.word, back.suffixWord)) {
                    if (leadBytes == seg.word.size()) {
                        back.endChar = seg.endChar;
                        back.word += seg.word;
                        back.yomi += seg.yomi;
                        back.stemYomi += seg.stemYomi.empty() ? seg.yomi : seg.stemYomi;
                        back.stemRightPosId = seg.rightPosId;
                        back.isEnglishNode = back.isEnglishNode || seg.isEnglishNode;
                        continue;
                    }
                    if (seg.yomi.size() >= leadBytes &&
                        seg.yomi.compare(0u, leadBytes, seg.word, 0u, leadBytes) == 0) {
                        const int leadChars = static_cast<int>(leadBytes / 3u);
                        const std::string_view leadSlice = seg.word.substr(0u, leadBytes);
                        back.endChar = std::min(seg.endChar, seg.startChar + leadChars);
                        back.word += leadSlice;
                        back.yomi += leadSlice;
                        back.stemYomi += leadSlice;

                        RawSegment rem = seg;
                        rem.startChar = back.endChar;
                        rem.word      = seg.word.substr(leadBytes);
                        rem.yomi      = seg.yomi.substr(leadBytes);
                        rem.stemYomi  = rem.yomi;
                        rem.pos       = isFunctionPos(seg.pos) ? seg.pos : classifyWord(rem.word, rem.yomi);
                        rem.stemRightPosId = seg.rightPosId;
                        if (!tryMergeSingle(rem)) {
                            chunks.push_back(std::move(rem));
                        }
                        continue;
                    }
                }
            }

            if (!tryMergeSingle(seg)) {
                chunks.push_back(seg);
            }
        }
        return chunks;
    }

private:
    static std::vector<RawSegment> buildMergedRawSegments(
        std::string_view preedit,
        const std::vector<hp_ime::WordSegment>& wordSegs,
        const std::set<int>& localFbSet)
    {
        if (preedit.empty() || wordSegs.empty()) {
            return {};
        }
        std::vector<size_t> charOffsets;
        for (size_t i = 0; i < preedit.size();) {
            charOffsets.push_back(i);
            const size_t step = KanaUtils::nextUtf8Step(preedit, i);
            if (step == 0u) break;
            i += step;
        }
        charOffsets.push_back(preedit.size());
        const size_t numChars = charOffsets.size() - 1u;
        if (numChars == 0u) {
            return {};
        }

        const auto& scoringCfg = hp_ime::kDefaultNodeScoringConfig;
        std::vector<RawSegment> rawSegments;
        rawSegments.reserve(wordSegs.size());
        for (const auto& seg : wordSegs) {
            const int startChar = std::clamp(seg.start_char, 0, static_cast<int>(numChars));
            const int endChar   = std::clamp(seg.start_char + seg.char_length, startChar, static_cast<int>(numChars));
            if (endChar <= startChar) continue;

            std::string segYomi = seg.yomi;
            if (segYomi.empty()) {
                const size_t sb = charOffsets[static_cast<size_t>(startChar)];
                const size_t eb = charOffsets[static_cast<size_t>(endChar)];
                segYomi.assign(preedit.data() + sb, eb - sb);
            }
            std::string stemYomi = segYomi;
            std::string surface = seg.surface.empty() ? segYomi : seg.surface;
            POS pos = classifyWord(surface, segYomi);
            // Issue #38: Mozc id.def の平仮名助動詞 (29..267, 例: どうしよ+う) / 助詞 (268..433) を
            // 文節結合側でも正確に認識し、単一文節の不要な分断（[どうしよ][うもない] 等）を防ぐ
            if (!isFunctionPos(pos) && hp_ime::isPureHiragana(surface)) {
                if (seg.left_pos_id >= scoringCfg.mozc_pos_aux_start &&
                    seg.left_pos_id <= scoringCfg.mozc_pos_aux_end) {
                    pos = POS_AUX;
                } else if (seg.left_pos_id >= scoringCfg.mozc_pos_particle_start &&
                           seg.left_pos_id <= scoringCfg.mozc_pos_particle_end) {
                    pos = POS_PARTICLE;
                }
            }
            const bool isEn = ((seg.flags & hp_ime::kBeamFlagEnglish) != 0u);
            rawSegments.push_back(RawSegment{
                startChar, endChar, std::move(surface), std::move(segYomi), std::move(stemYomi), "", pos, isEn,
                seg.left_pos_id, seg.right_pos_id, seg.right_pos_id, 0u
            });
        }

        if (rawSegments.empty()) {
            return {};
        }
        int expected = 0;
        for (const auto& s : rawSegments) {
            if (s.startChar != expected) {
                return {};
            }
            expected = s.endChar;
        }
        if (expected != static_cast<int>(numChars)) {
            return {};
        }
        return mergeRawSegments(rawSegments, localFbSet);
    }

    static bool isFunctionPos(POS p) noexcept {
        return p == POS_PARTICLE || p == POS_AUX;
    }

    static bool endsWith(std::string_view s, std::string_view suffix) noexcept {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    }

    static POS classifyWord(const std::string& word, const std::string& yomi) noexcept {
        const POS pos = PosClassifier::classify(word, yomi);
        if (word == yomi && isFunctionPos(pos)) {
            return pos;
        }
        if (endsWith(word, "いた") || endsWith(word, "いだ") || endsWith(word, "した") ||
            endsWith(word, "った") || endsWith(word, "んだ") ||
            endsWith(word, "いて") || endsWith(word, "いで") || endsWith(word, "して") ||
            endsWith(word, "って") || endsWith(word, "んで") ||
            endsWith(yomi, "て") || endsWith(yomi, "で")) {
            return POS_VERB;
        }
        return pos;
    }
};

} // namespace mokz
