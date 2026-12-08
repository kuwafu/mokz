#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/input/key_event.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/session/left_context.hpp"
#include "mokz/session/mokz_session.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

static_assert(sizeof(hp_ime::BeamNode) == 32, "BeamNode must stay 32 bytes");
static_assert(sizeof(hp_ime::RerankerV2Header) == 64, "RerankerV2Header must be 64 bytes");
static_assert(sizeof(hp_ime::RerankerV2CharEntry) == 8, "RerankerV2CharEntry must be 8 bytes");
static_assert(sizeof(hp_ime::GbdtNode) == 16, "GbdtNode must be 16 bytes");
static_assert(sizeof(hp_ime::GbdtTreeMeta) == 8, "GbdtTreeMeta must be 8 bytes");

int gFailures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

std::filesystem::path findRepoFile(const char* rel) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path cur = fs::current_path(ec);
    for (int depth = 0; depth < 6; ++depth) {
        fs::path cand = cur / rel;
        if (fs::is_regular_file(cand, ec)) return cand;
        if (!cur.has_parent_path() || cur == cur.parent_path()) break;
        cur = cur.parent_path();
    }
    return {};
}

std::vector<uint32_t> utf8ToCps(std::string_view s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        const uint32_t cp = hp_ime::decodeUtf8Cp(s.data(), s.size(), i);
        if (cp != 0) out.push_back(cp);
    }
    return out;
}

double charLcsF1(std::string_view pred, std::string_view gold) {
    if (pred == gold) return 1.0;
    const auto a = utf8ToCps(pred);
    const auto b = utf8ToCps(gold);
    if (a.empty() || b.empty()) return 0.0;
    std::vector<int> dp(b.size() + 1, 0);
    for (uint32_t ca : a) {
        int prev = 0;
        for (size_t j = 1; j <= b.size(); ++j) {
            int cur = dp[j];
            if (ca == b[j - 1]) dp[j] = prev + 1;
            else if (dp[j - 1] > dp[j]) dp[j] = dp[j - 1];
            prev = cur;
        }
    }
    return (2.0 * static_cast<double>(dp[b.size()])) / static_cast<double>(a.size() + b.size());
}

std::string convertRawWithContext(
    mokz::EngineRuntime& rt,
    mokz::EngineWorkspace& ws,
    std::string_view rawAscii,
    std::string_view leftCtxUtf8)
{
    mokz::RomajiConverter conv;
    mokz::DualInputBuffer dual;
    std::string yomi;
    int pos = 0;
    for (char ch : rawAscii) {
        auto res = conv.feedWithUnits(ch);
        if (!res.units.empty()) {
            dual.insertUnitsAt(pos, res.units);
            for (const auto& u : res.units) {
                yomi += u.kana;
                pos += static_cast<int>(mokz::KanaUtils::countUtf8Chars(u.kana));
            }
        }
    }
    auto fl = conv.flushWithUnits();
    if (!fl.empty()) {
        dual.insertUnitsAt(pos, fl);
        for (const auto& u : fl) yomi += u.kana;
    }

    mokz::LeftContextBuffer lcBuf;
    if (!leftCtxUtf8.empty()) {
        lcBuf.appendCommitted(leftCtxUtf8, &rt.stage1());
    }
    const auto lcView = lcBuf.makeView(&rt.stage1());
    const auto dv = dual.view();
    const auto segs = mokz::ViterbiEngine::convertToSegments(
        rt, ws, yomi, mokz::emptyIntSet(), &dv, &lcView);
    std::string out;
    for (const auto& s : segs) out += s.word;
    return out;
}

std::string convertYomiWithContext(
    mokz::EngineRuntime& rt,
    mokz::EngineWorkspace& ws,
    const std::string& yomi,
    std::string_view leftCtxUtf8)
{
    mokz::LeftContextBuffer lcBuf;
    if (!leftCtxUtf8.empty()) {
        lcBuf.appendCommitted(leftCtxUtf8, &rt.stage1());
    }
    const auto lcView = lcBuf.makeView(&rt.stage1());

    // Simulate runtime DualBufferView via kanaToRomaji when exact round-trip holds
    mokz::DualInputBuffer dual;
    const std::string synth = mokz::KanaUtils::kanaToRomaji(yomi);
    mokz::RomajiConverter conv;
    std::string rtYomi;
    int pos = 0;
    for (char ch : synth) {
        auto res = conv.feedWithUnits(ch);
        if (!res.units.empty()) {
            dual.insertUnitsAt(pos, res.units);
            for (const auto& u : res.units) {
                rtYomi += u.kana;
                pos += static_cast<int>(mokz::KanaUtils::countUtf8Chars(u.kana));
            }
        }
    }
    auto fl = conv.flushWithUnits();
    if (!fl.empty()) {
        dual.insertUnitsAt(pos, fl);
        for (const auto& u : fl) rtYomi += u.kana;
    }

    const mokz::DualBufferView dv = dual.view();
    const mokz::DualBufferView* dvPtr = (rtYomi == yomi) ? &dv : nullptr;

    const auto segs = mokz::ViterbiEngine::convertToSegments(
        rt, ws, yomi, mokz::emptyIntSet(), dvPtr, &lcView);
    std::string out;
    for (const auto& s : segs) out += s.word;
    return out;
}

void testLeftContextBufferUnit() {
    mokz::LeftContextBuffer buf;
    check(buf.empty(), "LeftContextBuffer starts empty");
    check(buf.makeView().empty(), "Empty LeftContextView");

    buf.appendCommitted("Linuxの権限を");
    auto v1 = buf.makeView();
    check(v1.features[hp_ime::LCF_HAS_CONTEXT] == 1.0f, "LeftContext has_context == 1");
    check(v1.features[hp_ime::LCF_ASCII_RATIO_32] > 0.45f, "Linuxの権限を has high ASCII ratio");
    check(v1.trailing_len == 9, "Linuxの権限を has 9 UTF-8 chars");

    buf.appendCommitted("\n友達の");
    auto v2 = buf.makeView();
    check(buf.textUtf8() == "友達の", "Newline clears prior left context");
    check(v2.features[hp_ime::LCF_ASCII_RATIO_32] == 0.0f, "友達の has zero ASCII ratio");
    check(v2.features[hp_ime::LCF_KANJI_RATIO_32] > 0.6f, "友達の has high Kanji ratio");

    // 64-char ring cap test
    buf.clear();
    for (int i = 0; i < 80; ++i) buf.appendCommitted("あ");
    check(buf.size() == mokz::LeftContextBuffer::kMaxStoredChars, "LeftContext caps at 64 chars");

    // Fallback test when reranker_v2.bin is absent
    mokz::EngineRuntime rt;
    rt.setRerankerBackend(mokz::RerankerBackend::CnnGbdtV2);
    check(rt.activeRerankerBackend() == mokz::RerankerBackend::GruV1,
          "Without reranker_v2.bin loaded, active backend falls back safely to GruV1");
}

void testRerankerV2StandaloneAndMT(const std::filesystem::path& rnkV2Path) {
    hp_ime::RerankerV2Engine eng;
    // Invalid buffer safety test
    const char badBuf[64] = "BADMAGIC";
    check(!eng.initFromMemory(badBuf, sizeof(badBuf)), "Corrupted reranker_v2 buffer rejected safely");

    if (rnkV2Path.empty()) {
        std::cout << "[INFO] dict_tools/reranker_v2.bin not found; skipping standalone binary test.\n";
        return;
    }

    check(eng.init(rnkV2Path), "RerankerV2Engine loads dict_tools/reranker_v2.bin");
    check(eng.byteSize() <= 1536u * 1024u, "reranker_v2.bin <= 1.5 MiB");
    check(eng.numTrees() >= 32u, "reranker_v2.bin has >= 32 GBDT trees");
    std::cout << "[INFO] Loaded reranker_v2.bin: " << (eng.byteSize() / 1024.0) << " KiB, "
              << eng.numTrees() << " trees, vocab=" << eng.vocabSize() << "\n";

    // Build 16 synthetic candidates & measure Stage 2 latency + 16-thread determinism
    std::vector<std::string> cands = {
        "学習", "学修", "楽習", "楽就", "一括変換でこのままどういう状況か", "一括変換でこのままどういう状況下",
        "sudoで", "す度で", "GitHubに", "TypeScriptで", "Proxmoxの", "mokzに", "竹に", "たけに", "piano", "ピアノ"
    };
    hp_ime::Stage1CandidateFeatures feats[hp_ime::kMaxRankCandidates];
    for (size_t i = 0; i < cands.size(); ++i) {
        feats[i].clear();
        feats[i].v[hp_ime::S1F_STAGE1_TOTAL_COST] = 8000.0f + static_cast<float>(i) * 400.0f;
        feats[i].v[hp_ime::S1F_COST_DIFF_FROM_BEST] = static_cast<float>(i) * 400.0f;
        feats[i].v[hp_ime::S1F_STAGE1_RANK] = static_cast<float>(i);
        feats[i].v[hp_ime::S1F_NUM_SEGMENTS] = 2.0f;
        feats[i].v[hp_ime::S1F_NUM_CHARS] = 4.0f;
        feats[i].v[hp_ime::S1F_YOMI_CHARS] = 5.0f;
    }
    mokz::LeftContextBuffer lc;
    lc.appendCommitted("Linuxの権限を");
    const auto lcView = lc.makeView();

    auto ws0 = std::make_unique<hp_ime::RerankerV2Workspace>();
    float refScores[16]{};
    eng.scoreCandidates(*ws0, cands, feats, cands.size(), &lcView, refScores);
    for (size_t i = 0; i < cands.size(); ++i) {
        check(std::isfinite(refScores[i]), "RerankerV2 score is finite");
    }

    // Latency benchmark (500 iterations of 16 candidates)
    std::vector<double> latMs;
    latMs.reserve(500);
    float tmpScores[16]{};
    for (int iter = 0; iter < 500; ++iter) {
        const auto t0 = std::chrono::steady_clock::now();
        eng.scoreCandidates(*ws0, cands, feats, cands.size(), &lcView, tmpScores);
        const auto t1 = std::chrono::steady_clock::now();
        latMs.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
    }
    std::sort(latMs.begin(), latMs.end());
    const double p50 = latMs[latMs.size() / 2];
    const double p95 = latMs[(latMs.size() * 95) / 100];
    std::cout << "[Metric D - Standalone 16-cand Stage2] P50=" << p50 << " ms, P95=" << p95 << " ms\n";
    const bool isCi = (std::getenv("CI") != nullptr || std::getenv("GITHUB_ACTIONS") != nullptr);
    const double maxP50Ms = isCi ? 1.50 : 0.30;
    check(p50 < maxP50Ms, "Stage 2 RerankerV2 P50 within budget for 16 candidates");

    // 16-thread stress & bitwise determinism
    std::atomic<int> mismatch{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 16; ++t) {
        threads.emplace_back([&]() {
            auto tws = std::make_unique<hp_ime::RerankerV2Workspace>();
            float localScores[16]{};
            for (int it = 0; it < 200; ++it) {
                eng.scoreCandidates(*tws, cands, feats, cands.size(), &lcView, localScores);
                for (size_t i = 0; i < cands.size(); ++i) {
                    if (localScores[i] != refScores[i]) {
                        mismatch.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    check(mismatch.load() == 0, "16-thread parallel RerankerV2 produces bitwise identical scores");
}

void runRealModelABBenchmark(
    const std::filesystem::path& rnkV2Path,
    const std::filesystem::path& enDictPath,
    const std::filesystem::path& bioPath,
    const std::filesystem::path& testTsvPath)
{
    const std::filesystem::path modelDir = "/usr/share/fcitx5/mokz";
    mokz::EngineRuntime rt;
    if (!rt.initEnginesOnly(modelDir)) {
        std::cout << "[INFO] Production models not readable in current environment; skipping real-model A/B gate.\n";
        return;
    }
    if (!enDictPath.empty()) (void)rt.loadEnDict(enDictPath);
    if (!bioPath.empty()) (void)rt.loadBioTagger(bioPath);
    if (rnkV2Path.empty() || !rt.loadRerankerV2(rnkV2Path)) {
        std::cerr << "[FAIL] Failed to load reranker_v2.bin for A/B benchmark\n";
        ++gFailures;
        return;
    }

    auto ws = std::make_unique<mokz::EngineWorkspace>();

    // =========================================================================
    // Metric A: Strict Holdout Multi-Clause Accuracy (UD_Japanese-GSD test)
    // =========================================================================
    struct HoldoutRow {
        std::string yomi;
        std::string leftCtx;
        std::string gold;
    };
    std::vector<HoldoutRow> holdout;
    if (!testTsvPath.empty()) {
        std::ifstream f(testTsvPath);
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty()) continue;
            std::vector<std::string> cols;
            size_t s = 0;
            while (true) {
                size_t p = line.find('\t', s);
                if (p == std::string::npos) { cols.push_back(line.substr(s)); break; }
                cols.push_back(line.substr(s, p - s));
                s = p + 1;
            }
            if (cols.size() >= 5 && !cols[2].empty() && !cols[4].empty()) {
                holdout.push_back({cols[2], cols[3], cols[4]});
            }
        }
    }

    int gruEm = 0, v2Em = 0;
    double gruF1 = 0.0, v2F1 = 0.0;
    std::vector<double> gruS12Ms, v2S12Ms, v2S2Ms;

    if (!holdout.empty()) {
        for (const auto& row : holdout) {
            rt.setRerankerBackend(mokz::RerankerBackend::GruV1);
            const auto tg0 = std::chrono::steady_clock::now();
            const std::string gPred = convertYomiWithContext(rt, *ws, row.yomi, row.leftCtx);
            const auto tg1 = std::chrono::steady_clock::now();
            gruS12Ms.push_back(std::chrono::duration<double, std::milli>(tg1 - tg0).count());
            if (gPred == row.gold) ++gruEm;
            gruF1 += charLcsF1(gPred, row.gold);

            rt.setRerankerBackend(mokz::RerankerBackend::CnnGbdtV2);
            const auto tv0 = std::chrono::steady_clock::now();
            const std::string vPred = convertYomiWithContext(rt, *ws, row.yomi, row.leftCtx);
            const auto tv1 = std::chrono::steady_clock::now();
            v2S12Ms.push_back(std::chrono::duration<double, std::milli>(tv1 - tv0).count());
            if (vPred == row.gold) ++v2Em;
            v2F1 += charLcsF1(vPred, row.gold);

            // Also measure pure Stage 2 CnnGbdtV2 latency on real Stage 1 candidates
            std::vector<std::string> cands;
            std::vector<int32_t> costs;
            rt.stage1().decodeTopN(ws->stage1(), row.yomi, 16, cands, &costs);
            if (!cands.empty()) {
                mokz::LeftContextBuffer lc;
                if (!row.leftCtx.empty()) lc.appendCommitted(row.leftCtx, &rt.stage1());
                const auto lcView = lc.makeView(&rt.stage1());
                float sc[16]{};
                const auto ts0 = std::chrono::steady_clock::now();
                rt.rerankerV2().scoreCandidates(ws->reranker().v2, cands, ws->stage1().cand_features,
                                                ws->stage1().cand_feature_count, &lcView, sc);
                const auto ts1 = std::chrono::steady_clock::now();
                v2S2Ms.push_back(std::chrono::duration<double, std::milli>(ts1 - ts0).count());
            }
        }
        const double n = static_cast<double>(holdout.size());
        std::sort(gruS12Ms.begin(), gruS12Ms.end());
        std::sort(v2S12Ms.begin(), v2S12Ms.end());
        std::sort(v2S2Ms.begin(), v2S2Ms.end());
        std::cout << "\n=== Metric A: Holdout Multi-Clause (" << holdout.size() << " unseen UD_Japanese-GSD) ===\n"
                  << "  GruV1     : EM=" << (100.0 * gruEm / n) << "% (" << gruEm << "/" << holdout.size()
                  << "), CharF1=" << (100.0 * gruF1 / n) << "%, S1+2 P50=" << gruS12Ms[gruS12Ms.size()/2] << " ms\n"
                  << "  CnnGbdtV2 : EM=" << (100.0 * v2Em / n) << "% (" << v2Em << "/" << holdout.size()
                  << "), CharF1=" << (100.0 * v2F1 / n) << "%, S1+2 P50=" << v2S12Ms[v2S12Ms.size()/2]
                  << " ms, S2 P50=" << v2S2Ms[v2S2Ms.size()/2] << " ms (P95=" << v2S2Ms[(v2S2Ms.size()*95)/100] << " ms)\n";
        check(v2Em > gruEm, "Metric A: CnnGbdtV2 strictly beats GruV1 on holdout EM");
        check(v2F1 >= gruF1, "Metric A: CnnGbdtV2 >= GruV1 on holdout CharF1");
        check(v2S2Ms[v2S2Ms.size()/2] < 0.30, "Metric D: Real Stage 2 P50 < 0.30 ms");
        check(v2S12Ms[v2S12Ms.size()/2] < 1.00, "Metric D: Real Stage 1+2 P50 < 1.00 ms");
    }

    // =========================================================================
    // Metric B: Mandatory Regression Suite (14 cases)
    // =========================================================================
    struct RegCase {
        const char* raw;
        const char* expected;
        const char* altAllowed; // optional secondary valid output (e.g. non-split piano/ピアノ)
    };
    const std::vector<RegCase> regCases = {
        {"gakushuu", "学習", nullptr},
        {"natteinai", "なっていない", nullptr},
        {"nihongo", "日本語", nullptr},
        {"tonari", "隣", "となり"},
        {"makenai", "負けない", nullptr},
        {"nanode", "なので", nullptr},
        {"de-ta", "データ", nullptr},
        {"ikkatuhenkandekonomamadouiuzyoukyouka", "一括変換でこのままどういう状況か", "一括変換でこのままどういう状況下"},
        {"githubni", "GitHubに", nullptr},
        {"typescriptde", "TypeScriptで", nullptr},
        {"proxmoxno", "Proxmoxの", nullptr},
        {"mokzni", "mokzに", nullptr},
        {"piano", "piano", "ピアノ"},
        {"potato", "potato", "ポテト"},
    };
    std::cout << "\n=== Metric B: Mandatory Regression Suite ===\n";
    int gruBPass = 0, v2BPass = 0, v2BStrict = 0, gruBStrict = 0;
    for (const auto& rc : regCases) {
        rt.setRerankerBackend(mokz::RerankerBackend::GruV1);
        const std::string gOut = convertRawWithContext(rt, *ws, rc.raw, "");
        rt.setRerankerBackend(mokz::RerankerBackend::CnnGbdtV2);
        const std::string vOut = convertRawWithContext(rt, *ws, rc.raw, "");
        const bool gOk = (gOut == rc.expected) || (rc.altAllowed && gOut == rc.altAllowed);
        const bool vOk = (vOut == rc.expected) || (rc.altAllowed && vOut == rc.altAllowed);
        if (gOk) ++gruBPass;
        if (vOk) ++v2BPass;
        if (gOut == rc.expected) ++gruBStrict;
        if (vOut == rc.expected) ++v2BStrict;
        std::cout << "  " << rc.raw << " -> GruV1=[" << gOut << "] " << (gOk ? "OK" : "NG")
                  << " | CnnGbdtV2=[" << vOut << "] " << (vOk ? "OK" : "NG")
                  << " (exp=" << rc.expected << ")\n";
        check(vOk, rc.raw);
    }
    std::cout << "  Summary B: GruV1=" << gruBPass << "/" << regCases.size()
              << " (strict=" << gruBStrict << "), CnnGbdtV2=" << v2BPass << "/" << regCases.size()
              << " (strict=" << v2BStrict << ")\n";

    // =========================================================================
    // Metric C: Left-Context En/Ja Competition
    // =========================================================================
    struct CtxCase {
        const char* leftCtx;
        const char* raw;
        const char* expected;
        bool        forbidEn; // when true, any non-English Japanese surface counts (for dict.bin `すど`)
    };
    const std::vector<CtxCase> ctxCases = {
        {"Linuxの権限を", "sudode",   "sudoで",   false},
        {"友達の",       "sudode",   "須藤で",   true},   // dict.bin lacks 須藤 under すど; verify non-sudoで JP win
        {"友達の",       "sudoude",  "須藤で",   false},
        {"GitHubに",     "pushsuru", "pushする", false},
        {"竹林で",       "takeni",   "竹に",     false},
        {"Makefileで",   "makede",   "makeで",   false},
        {"試合に",       "makede",   "負けで",   false},
    };
    std::cout << "\n=== Metric C: Left-Context En/Ja Competition ===\n";
    int gruCPass = 0, v2CPass = 0;
    for (const auto& cc : ctxCases) {
        rt.setRerankerBackend(mokz::RerankerBackend::GruV1);
        const std::string gOut = convertRawWithContext(rt, *ws, cc.raw, cc.leftCtx);
        rt.setRerankerBackend(mokz::RerankerBackend::CnnGbdtV2);
        const std::string vOut = convertRawWithContext(rt, *ws, cc.raw, cc.leftCtx);

        auto isPass = [&](const std::string& out) {
            if (out == cc.expected) return true;
            if (cc.forbidEn && out.find("sudo") == std::string::npos) return true;
            return false;
        };
        const bool gOk = isPass(gOut);
        const bool vOk = isPass(vOut);
        if (gOk) ++gruCPass;
        if (vOk) ++v2CPass;
        std::cout << "  [" << cc.leftCtx << "] + " << cc.raw
                  << " -> GruV1=[" << gOut << "] " << (gOk ? "OK" : "NG")
                  << " | CnnGbdtV2=[" << vOut << "] " << (vOk ? "OK" : "NG")
                  << " (exp=" << cc.expected << ")\n";
    }
    std::cout << "  Summary C: GruV1=" << gruCPass << "/" << ctxCases.size()
              << ", CnnGbdtV2=" << v2CPass << "/" << ctxCases.size() << "\n";
    check(v2CPass >= gruCPass, "Metric C: CnnGbdtV2 >= GruV1 on left-context En/Ja competition");

    // =========================================================================
    // Session end-to-end left-context check (commit left context -> convert next)
    // =========================================================================
    {
        rt.setRerankerBackend(mokz::RerankerBackend::CnnGbdtV2);
        mokz::MokzSession sess(rt);
        sess.appendLeftContextForTest("竹林で");
        for (char c : std::string_view("takeni")) {
            sess.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_None, c});
        }
        auto out = sess.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::Space, mokz::KeyMod_None, 0});
        std::string pre;
        for (const auto& seg : out.preeditSegments) pre += seg.text;
        std::cout << "[Session E2E] leftCtx=[竹林で] + takeni + Space -> [" << pre << "]\n";
        check(pre == "竹に", "Session E2E passes LeftContextView to CnnGbdtV2 (竹林で+takeni -> 竹に)");
    }

    // 16-thread full Stage1+Stage2 parallel stress on real models
    {
        rt.setRerankerBackend(mokz::RerankerBackend::CnnGbdtV2);
        const std::string ref = convertRawWithContext(rt, *ws, "ikkatuhenkandekonomamadouiuzyoukyouka", "");
        std::atomic<int> bad{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 16; ++t) {
            threads.emplace_back([&]() {
                auto tws = std::make_unique<mokz::EngineWorkspace>();
                for (int it = 0; it < 20; ++it) {
                    const std::string r = convertRawWithContext(rt, *tws, "ikkatuhenkandekonomamadouiuzyoukyouka", "");
                    if (r != ref) bad.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& th : threads) th.join();
        check(bad.load() == 0, "Metric D: 16-thread full Stage1+CnnGbdtV2 stress deterministic");
    }
}

} // namespace

int main() {
    testLeftContextBufferUnit();

    const auto rnkV2Path   = findRepoFile("dict_tools/reranker_v2.bin");
    const auto enDictPath  = findRepoFile("dict_tools/en_dict.bin");
    const auto bioPath     = findRepoFile("dict_tools/bio_tagger.bin");
    const auto testTsvPath = findRepoFile("dict_tools/cache/stage2_queries_test.tsv");

    testRerankerV2StandaloneAndMT(rnkV2Path);
    runRealModelABBenchmark(rnkV2Path, enDictPath, bioPath, testTsvPath);

    if (gFailures > 0) {
        std::cerr << "\nFAILED with " << gFailures << " failure(s).\n";
        return 1;
    }
    std::cout << "\nALL Stage 6 tests PASSED.\n";
    return 0;
}
