// Standalone CLI for Stage 6: collects real Stage 1 Top-16 hard-negative candidates,
// 46 white-box Stage1CandidateFeatures, 8 LeftContextView features, and GruV1 baseline scores.
//
// Input TSV (stdin or --input):
//   query_id \t raw_ascii \t yomi \t left_ctx \t gold \t category
// Output TSV (stdout or --output):
//   query_id \t cand_idx \t category \t yomi \t left_ctx \t gold \t cand \t gru_score \t s1_f0..s1_f45 \t lc_f0..lc_f7

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/session/left_context.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::vector<std::string> splitTabs(const std::string& line) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = line.find('\t', start);
        if (pos == std::string::npos) {
            parts.push_back(line.substr(start));
            break;
        }
        parts.push_back(line.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

std::string sanitizeTsv(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\t' || c == '\r' || c == '\n') out.push_back(' ');
        else out.push_back(c);
    }
    return out;
}

bool buildDualFromRaw(std::string_view raw, mokz::DualInputBuffer& dual, std::string& outYomi) {
    dual.clear();
    outYomi.clear();
    if (raw.empty()) return false;
    mokz::RomajiConverter conv;
    int charPos = 0;
    for (char ch : raw) {
        auto res = conv.feedWithUnits(ch);
        if (!res.units.empty()) {
            dual.insertUnitsAt(charPos, res.units);
            for (const auto& u : res.units) {
                outYomi += u.kana;
                charPos += static_cast<int>(mokz::KanaUtils::countUtf8Chars(u.kana));
            }
        }
    }
    auto flushed = conv.flushWithUnits();
    if (!flushed.empty()) {
        dual.insertUnitsAt(charPos, flushed);
        for (const auto& u : flushed) {
            outYomi += u.kana;
        }
    }
    return !outYomi.empty();
}

} // namespace

int main(int argc, char** argv) {
    std::string modelDir   = "/usr/share/fcitx5/mokz";
    std::string enDictPath = "dict_tools/en_dict.bin";
    std::string bioPath    = "dict_tools/bio_tagger.bin";
    std::string inputPath;
    std::string outputPath;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--model-dir" && i + 1 < argc) modelDir = argv[++i];
        else if (arg == "--en-dict" && i + 1 < argc) enDictPath = argv[++i];
        else if (arg == "--bio" && i + 1 < argc) bioPath = argv[++i];
        else if (arg == "--input" && i + 1 < argc) inputPath = argv[++i];
        else if (arg == "--output" && i + 1 < argc) outputPath = argv[++i];
    }

    mokz::EngineRuntime runtime;
    if (!runtime.initEnginesOnly(modelDir)) {
        std::cerr << "ERROR: Failed to init engines from " << modelDir << "\n";
        return 1;
    }
    if (!enDictPath.empty()) {
        if (!runtime.loadEnDict(enDictPath)) {
            std::cerr << "WARNING: Failed to load en_dict from " << enDictPath << "\n";
        }
    }
    if (!bioPath.empty()) {
        if (!runtime.loadBioTagger(bioPath)) {
            std::cerr << "WARNING: Failed to load bio_tagger from " << bioPath << "\n";
        }
    }

    std::ifstream inFile;
    std::istream* in = &std::cin;
    if (!inputPath.empty()) {
        inFile.open(inputPath);
        if (!inFile) {
            std::cerr << "ERROR: Cannot open input " << inputPath << "\n";
            return 1;
        }
        in = &inFile;
    }

    std::ofstream outFile;
    std::ostream* out = &std::cout;
    if (!outputPath.empty()) {
        outFile.open(outputPath);
        if (!outFile) {
            std::cerr << "ERROR: Cannot open output " << outputPath << "\n";
            return 1;
        }
        out = &outFile;
    }

    mokz::EngineWorkspace ws;
    std::string line;
    size_t queryCount = 0;
    size_t rowCount = 0;

    std::vector<std::string> cands;
    std::vector<int32_t> costs;
    std::vector<float> gruScores;

    while (std::getline(*in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;

        auto cols = splitTabs(line);
        if (cols.size() < 5) continue;

        const std::string& qid      = cols[0];
        const std::string& rawAscii = cols[1];
        std::string        yomi     = cols[2];
        const std::string& leftCtxS = cols[3];
        const std::string& gold     = cols[4];
        const std::string  category = (cols.size() >= 6) ? cols[5] : "ja";

        mokz::DualInputBuffer dual;
        hp_ime::EnAlignmentMeta alignMetaBuf[hp_ime::Stage1Engine::kMaxChars];
        hp_ime::EnAlignmentView alignView{};
        const hp_ime::EnAlignmentView* alignPtr = nullptr;

        if (!rawAscii.empty()) {
            std::string derivedYomi;
            if (buildDualFromRaw(rawAscii, dual, derivedYomi)) {
                yomi = derivedYomi;
                const auto dv = dual.view();
                if (dv.kanaCharCount() > 0 && dv.kanaCharCount() <= hp_ime::Stage1Engine::kMaxChars) {
                    const size_t n = dv.kanaCharCount();
                    for (size_t i = 0; i < n; ++i) {
                        const auto& m = dv.metaAt(i);
                        alignMetaBuf[i] = {m.raw_start, m.raw_end, m.flags};
                    }
                    alignView = {dv.rawAscii().data(), dv.rawAscii().size(), alignMetaBuf, n};
                    alignPtr  = &alignView;
                }
            }
        } else if (!yomi.empty()) {
            // 純日本語クエリでも、ランタイム同様にローマ字由来 DualInputBuffer を構成できれば align を渡す
            const std::string synthRomaji = mokz::KanaUtils::kanaToRomaji(yomi);
            std::string rtYomi;
            if (!synthRomaji.empty() && buildDualFromRaw(synthRomaji, dual, rtYomi) && rtYomi == yomi) {
                const auto dv = dual.view();
                if (dv.kanaCharCount() > 0 && dv.kanaCharCount() <= hp_ime::Stage1Engine::kMaxChars) {
                    const size_t n = dv.kanaCharCount();
                    for (size_t i = 0; i < n; ++i) {
                        const auto& m = dv.metaAt(i);
                        alignMetaBuf[i] = {m.raw_start, m.raw_end, m.flags};
                    }
                    alignView = {dv.rawAscii().data(), dv.rawAscii().size(), alignMetaBuf, n};
                    alignPtr  = &alignView;
                }
            }
        }

        if (yomi.empty()) continue;

        mokz::LeftContextBuffer lcBuf;
        if (!leftCtxS.empty()) {
            lcBuf.appendCommitted(leftCtxS, &runtime.stage1());
        }
        const hp_ime::LeftContextView lcView = lcBuf.makeView(&runtime.stage1());

        cands.clear();
        costs.clear();
        runtime.stage1().decodeTopN(ws.stage1(), yomi, hp_ime::kMaxRankCandidates, cands, &costs, nullptr, nullptr, alignPtr);
        if (cands.empty()) continue;

        gruScores.assign(cands.size(), 0.0f);
        size_t evalNodes = 0;
        runtime.reranker().scoreCandidatesTrie(ws.reranker(), cands, gruScores.data(), evalNodes);

        const size_t n = std::min(cands.size(), ws.stage1().cand_feature_count);
        for (size_t i = 0; i < n; ++i) {
            (*out) << qid << '\t' << i << '\t' << category << '\t'
                   << sanitizeTsv(yomi) << '\t'
                   << sanitizeTsv(leftCtxS) << '\t'
                   << sanitizeTsv(gold) << '\t'
                   << sanitizeTsv(cands[i]) << '\t'
                   << gruScores[i];
            for (size_t f = 0; f < hp_ime::kStage1FeatureDim; ++f) {
                (*out) << '\t' << ws.stage1().cand_features[i].v[f];
            }
            for (size_t f = 0; f < hp_ime::kLeftContextFeatureDim; ++f) {
                (*out) << '\t' << lcView.features[f];
            }
            (*out) << '\n';
            ++rowCount;
        }
        ++queryCount;
    }

    std::cerr << "Collected " << queryCount << " queries (" << rowCount << " candidates)\n";
    return 0;
}
