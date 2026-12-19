#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/session/mokz_session.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <marisa.h>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::filesystem::path findEnDictPath() {
    const std::filesystem::path candidates[] = {
        std::filesystem::path("dict_tools/en_dict.bin"),
        std::filesystem::path("../dict_tools/en_dict.bin"),
        std::filesystem::path("../../dict_tools/en_dict.bin"),
        std::filesystem::path("../../../dict_tools/en_dict.bin"),
        std::filesystem::path("/home/admin/fcitx5-mokz/dict_tools/en_dict.bin"),
    };
    std::error_code ec;
    for (const auto& p : candidates) {
        if (std::filesystem::is_regular_file(p, ec)) {
            return p;
        }
    }
    return {};
}

// ローマ字列から DualInputBuffer を構築（大文字小文字を保持しつつ RomajiConverter で変換）
mokz::DualInputBuffer buildDualFromAscii(std::string_view ascii) {
    mokz::RomajiConverter conv;
    mokz::DualInputBuffer buf;
    for (char c : ascii) {
        auto res = conv.feedWithUnits(c);
        if (!res.units.empty()) {
            buf.insertUnitsAt(static_cast<int>(buf.kanaCharCount()), res.units);
        }
    }
    auto flushed = conv.flushWithUnits();
    if (!flushed.empty()) {
        buf.insertUnitsAt(static_cast<int>(buf.kanaCharCount()), flushed);
    }
    return buf;
}

std::string joinSegments(const std::vector<mokz::ViterbiSegment>& segs) {
    std::string out;
    for (const auto& s : segs) out += s.word;
    return out;
}

// テスト用合成 dict.bin / kenlm.binary / reranker.bin を生成（実モデル非存在環境向け）
bool createSyntheticModels(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    struct Entry {
        std::string yomi;
        std::string surf;
        uint16_t    pos;
        int16_t     cost;
    };
    const std::vector<Entry> entries = {
        {"に", "に", 372, 2200},
        {"で", "で", 370, 2200},
        {"の", "の", 374, 2200},
        {"する", "する", 633, 2500},
        {"すど", "須藤", 1923, 5200},
        {"すど", "すど", 1851, 6500},
        {"なって", "なって", 500, 3000},
        {"いない", "いない", 500, 3000},
        {"なっていない", "なっていない", 500, 2500},
        {"まけ", "負け", 1851, 4500},
        {"たけ", "竹", 1851, 4500},
        {"ぴあの", "ピアノ", 1851, 5500},
        {"ぽたと", "ポテト", 1851, 5500},
        {"ぎ", "ぎ", 1851, 7000},
        {"てゅ", "てゅ", 1851, 8000},
        {"ぷ", "ぷ", 1851, 7000},
        {"な", "な", 163, 4500},
        {"ぎてゅ", "ぎてゅ", 1851, 9000},
    };

    marisa::Keyset ks;
    std::map<std::string, std::vector<Entry>> grouped;
    for (const auto& e : entries) grouped[e.yomi].push_back(e);
    for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());

    marisa::Trie trie;
    trie.build(ks);

    const auto triePath = dir / "tmp.marisa";
    trie.save(triePath.string().c_str());
    std::ifstream tif(triePath, std::ios::binary);
    std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)), std::istreambuf_iterator<char>());
    tif.close();
    std::filesystem::remove(triePath, ec);

    std::vector<uint32_t> tokenOffsets(trie.size() + 1, 0);
    std::vector<hp_ime::WordToken> tokens;
    std::string strPool;

    marisa::Agent ag;
    std::vector<std::vector<Entry>> byId(trie.size());
    for (const auto& [y, vec] : grouped) {
        ag.set_query(y.c_str(), y.size());
        if (trie.lookup(ag)) {
            byId[ag.key().id()] = vec;
        }
    }
    for (size_t id = 0; id < trie.size(); ++id) {
        tokenOffsets[id] = static_cast<uint32_t>(tokens.size());
        for (const auto& e : byId[id]) {
            hp_ime::WordToken wt{};
            wt.string_offset = static_cast<uint32_t>(strPool.size());
            strPool.append(e.surf);
            strPool.push_back('\0');
            wt.left_pos_id  = e.pos;
            wt.right_pos_id = e.pos;
            wt.cost         = e.cost;
            wt.flags        = 0;
            tokens.push_back(wt);
        }
    }
    tokenOffsets[trie.size()] = static_cast<uint32_t>(tokens.size());

    constexpr uint32_t kPosDim = 2672;
    std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 1500);
    // EOS は 0
    for (uint32_t r = 0; r < kPosDim; ++r) posMatrix[static_cast<size_t>(r) * kPosDim + 0] = 0;

    hp_ime::DictHeader dh{};
    std::memcpy(dh.magic, "MYIMEDIC", 8);
    dh.version            = 1;
    dh.marisa_size        = static_cast<uint32_t>(trieBytes.size());
    dh.marisa_offset      = hp_ime::align64(sizeof(hp_ime::DictHeader));
    const uint64_t tokOff = hp_ime::align64(dh.marisa_offset + dh.marisa_size);
    const uint64_t tokOffBytes = (static_cast<uint64_t>(trie.size()) + 1ULL) * sizeof(uint32_t);
    dh.token_table_offset = hp_ime::align64(tokOff + tokOffBytes);
    dh.token_count        = static_cast<uint32_t>(tokens.size());
    dh.token_stride       = sizeof(hp_ime::WordToken);
    dh.string_pool_offset = hp_ime::align64(dh.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
    dh.string_pool_size   = static_cast<uint32_t>(strPool.size());
    dh.pos_count          = kPosDim;
    dh.pos_matrix_offset  = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);
    const uint64_t totalDictSize =
        dh.pos_matrix_offset + posMatrix.size() * sizeof(int16_t);

    std::vector<char> dictBuf(totalDictSize, 0);
    std::memcpy(dictBuf.data(), &dh, sizeof(dh));
    std::memcpy(dictBuf.data() + dh.marisa_offset, trieBytes.data(), trieBytes.size());
    std::memcpy(dictBuf.data() + tokOff, tokenOffsets.data(), tokOffBytes);
    std::memcpy(dictBuf.data() + dh.token_table_offset, tokens.data(), tokens.size() * sizeof(hp_ime::WordToken));
    std::memcpy(dictBuf.data() + dh.string_pool_offset, strPool.data(), strPool.size());
    std::memcpy(dictBuf.data() + dh.pos_matrix_offset, posMatrix.data(), posMatrix.size() * sizeof(int16_t));
    {
        std::ofstream ofs(dir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
    }

    // 2. minimal kenlm.binary
    hp_ime::KenLM4Header lh{};
    std::memcpy(lh.magic, "MYKENLM4", 8);
    lh.version = 1;
    const uint64_t lmOff = hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
    for (int i = 0; i < 4; ++i) { lh.counts[i] = 0; lh.offsets[i] = lmOff; }
    std::vector<char> lmBuf(lmOff, 0);
    std::memcpy(lmBuf.data(), &lh, sizeof(lh));
    {
        std::ofstream ofs(dir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        ofs.write(lmBuf.data(), static_cast<std::streamsize>(lmBuf.size()));
    }

    // 3. minimal reranker.bin (MYGRULM1 ゼロ重み GRU)
    constexpr uint32_t kVocab = 16;
    auto align64Sz = [](size_t v) { return (v + 63) & ~size_t(63); };

    hp_ime::RerankerHeader rhdr{};
    std::memcpy(rhdr.magic, "MYGRULM1", 8);
    rhdr.version         = 1;
    rhdr.vocab_size      = kVocab;
    rhdr.embed_dim       = 64;
    rhdr.hidden_dim      = 128;
    rhdr.num_layers      = 2;
    rhdr.char_map_count  = 1;
    rhdr.char_map_offset = 64;
    rhdr.weights_offset  = 128;

    size_t off = rhdr.weights_offset;
    auto advance = [&](size_t len) { off = align64Sz(off + len); };
    advance(kVocab * 64);
    advance(kVocab * sizeof(float));
    advance(384 * 64);
    advance(384 * sizeof(float));
    advance(384 * sizeof(float));
    advance(384 * 128);
    advance(384 * sizeof(float));
    advance(384 * sizeof(float));
    advance(384 * 128);
    advance(384 * sizeof(float));
    advance(384 * sizeof(float));
    advance(384 * 128);
    advance(384 * sizeof(float));
    advance(384 * sizeof(float));
    advance(64 * 128);
    advance(64 * sizeof(float));
    advance(64 * sizeof(float));
    advance(kVocab * sizeof(float));

    std::vector<char> rrBuf(off, 0);
    std::memcpy(rrBuf.data(), &rhdr, sizeof(rhdr));
    hp_ime::CharMapEntry cme{0x4ECA, 4, 0};
    std::memcpy(rrBuf.data() + rhdr.char_map_offset, &cme, sizeof(cme));
    {
        std::ofstream ofs(dir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. 構造体レイアウト・POS フィルタ・en_dict.bin 読み込み＆安全フォールバック
// ---------------------------------------------------------------------------
MOKZ_TEST(Stage1EnDictFormatAndPosFilter) {
    static_assert(sizeof(hp_ime::BeamNode) == 32);
    static_assert(sizeof(hp_ime::EnDictHeader) == 64);
    static_assert(sizeof(hp_ime::EnDictEntry) == 8);

    // 許可品詞 (EOS / 助詞 / 助動詞 / サ変・スル / 記号)
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(0));    // EOS
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(372));  // 格助詞 に
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(370));  // 格助詞 で
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(374));  // 格助詞 の
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(433));  // 連体化 の
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(379));  // 格助詞 を
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(283));  // 係助詞 は
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(369));  // 格助詞 が
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(165));  // 助動詞 だ
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(172));  // 助動詞 です
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(633));  // サ変・スル する
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(638));  // サ変・スル し
    EXPECT_TRUE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(2652)); // 記号 句点 。

    // 非許可品詞 (一般名詞 / 固有名詞 / 通常動詞 / 形容詞 / 副詞 / 接頭詞 / 連体詞)
    EXPECT_FALSE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(1851)); // 名詞,一般
    EXPECT_FALSE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(1920)); // 名詞,固有名詞
    EXPECT_FALSE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(500));  // 通常動詞
    EXPECT_FALSE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(2200)); // 形容詞
    EXPECT_FALSE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(12));   // 副詞
    EXPECT_FALSE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(2600)); // 接頭詞
    EXPECT_FALSE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(2660)); // 連体詞
    EXPECT_FALSE(hp_ime::Stage1Engine::isAllowedAfterEnglishPos(2672)); // 範囲外

    const auto enDictPath = findEnDictPath();
    EXPECT_FALSE(enDictPath.empty());

    const auto synDir = std::filesystem::temp_directory_path() / "mokz_test_stage4_syn";
    EXPECT_TRUE(createSyntheticModels(synDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(synDir));
    // en_dict.bin 非存在時は英語注入無効で安全フォールバック
    EXPECT_FALSE(rt.stage1().hasEnDict());

    // en_dict.bin 読み込み
    EXPECT_TRUE(rt.loadEnDict(enDictPath));
    EXPECT_TRUE(rt.stage1().hasEnDict());
    EXPECT_TRUE(rt.stage1().enDictEntryCount() >= 30000u);
    EXPECT_TRUE(rt.stage1().enDictByteSize() < 1024u * 1024u);

    mokz::EngineWorkspace ws;

    auto decodeTopN = [&](std::string_view ascii) {
        auto dual = buildDualFromAscii(ascii);
        auto dv   = dual.view();
        hp_ime::EnAlignmentMeta metaBuf[hp_ime::Stage1Engine::kMaxChars];
        const size_t n = dv.kanaCharCount();
        for (size_t i = 0; i < n; ++i) {
            const auto& m = dv.metaAt(i);
            metaBuf[i] = {m.raw_start, m.raw_end, m.flags};
        }
        hp_ime::EnAlignmentView av{dv.rawAscii().data(), dv.rawAscii().size(), metaBuf, n};
        std::vector<std::string> cands;
        rt.stage1().decodeTopN(ws.stage1(), dv.kanaText(), 16, cands, nullptr, nullptr, nullptr, &av);
        return cands;
    };

    // 合成辞書 + 実 en_dict.bin での基本注入・競合・隔離テスト
    {
        auto c = decodeTopN("githubni");
        EXPECT_FALSE(c.empty());
        EXPECT_EQ(c[0], std::string("GitHubに"));
    }
    {
        auto c = decodeTopN("typescriptde");
        EXPECT_FALSE(c.empty());
        EXPECT_EQ(c[0], std::string("TypeScriptで"));
    }
    {
        auto c = decodeTopN("proxmoxno");
        EXPECT_FALSE(c.empty());
        EXPECT_EQ(c[0], std::string("Proxmoxの"));
    }
    {
        auto c = decodeTopN("githubnipushsuru");
        EXPECT_FALSE(c.empty());
        EXPECT_EQ(c[0], std::string("GitHubにpushする"));
    }
    {
        auto c = decodeTopN("NATde");
        EXPECT_FALSE(c.empty());
        EXPECT_EQ(c[0], std::string("NATで"));
    }
    {
        auto c = decodeTopN("natteinai");
        EXPECT_FALSE(c.empty());
        EXPECT_EQ(c[0], std::string("なっていない"));
    }
    {
        auto c = decodeTopN("sudode");
        bool hasSudo = false, hasJa = false;
        for (const auto& s : c) {
            if (s == "sudoで") hasSudo = true;
            if (s == "須藤で") hasJa = true;
        }
        EXPECT_TRUE(hasSudo);
        EXPECT_TRUE(hasJa);
    }
    {
        auto dual = buildDualFromAscii("githubni");
        auto dv   = dual.view();
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
        EXPECT_EQ(joinSegments(segs), std::string("GitHubに"));
        // 文節マージで GitHub + に が 1 文節になること
        EXPECT_EQ(segs.size(), size_t{1});
    }

    std::error_code ec;
    std::filesystem::remove_all(synDir, ec);
}

// ---------------------------------------------------------------------------
// 2. 実モデル（dict.bin + kenlm.binary + reranker.bin + en_dict.bin）総合検証＆性能計測
// ---------------------------------------------------------------------------
MOKZ_TEST(Stage1EnJaRealModelsAndLatencyBenchmark) {
    const auto dataDir    = mokz::platform::defaultSystemDataDir();
    const auto enDictPath = findEnDictPath();
    std::error_code ec;
    if (!std::filesystem::exists(dataDir / "dict.bin", ec) ||
        !std::filesystem::exists(dataDir / "kenlm.binary", ec) ||
        !std::filesystem::exists(dataDir / "reranker.bin", ec) ||
        enDictPath.empty()) {
        std::cout << "  [SKIP] Real models not accessible in current environment (" << dataDir << ")\n";
        return;
    }

    mokz::EngineRuntime rtBase;
    EXPECT_TRUE(rtBase.initEnginesOnly(dataDir));
    // ベースラインは en_dict を明示無効化（もしシステムに旧 en_dict.bin があっても無視）
    // ※ initEnginesOnly は dataDir/en_dict.bin が新フォーマットなら読み込むため、
    //    Stage1Engine 直接 init で厳密な純 v1 ベースラインを構築
    hp_ime::Stage1Engine baseStage1;
    EXPECT_TRUE(baseStage1.init(dataDir / "dict.bin", dataDir / "kenlm.binary"));
    EXPECT_FALSE(baseStage1.hasEnDict());

    mokz::EngineRuntime rtEn;
    EXPECT_TRUE(rtEn.initEnginesOnly(dataDir));
    EXPECT_TRUE(rtEn.loadEnDict(enDictPath));
    EXPECT_TRUE(rtEn.stage1().hasEnDict());

    mokz::EngineWorkspace ws;

    auto convertViaViterbi = [&](const mokz::EngineRuntime& rt, std::string_view ascii) {
        auto dual = buildDualFromAscii(ascii);
        auto dv   = dual.view();
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
        return joinSegments(segs);
    };

    auto stage1TopN = [&](const hp_ime::Stage1Engine& eng, std::string_view ascii, bool useAlign) {
        auto dual = buildDualFromAscii(ascii);
        auto dv   = dual.view();
        hp_ime::EnAlignmentMeta metaBuf[hp_ime::Stage1Engine::kMaxChars];
        const size_t n = dv.kanaCharCount();
        for (size_t i = 0; i < n; ++i) {
            const auto& m = dv.metaAt(i);
            metaBuf[i] = {m.raw_start, m.raw_end, m.flags};
        }
        hp_ime::EnAlignmentView av{dv.rawAscii().data(), dv.rawAscii().size(), metaBuf, n};
        std::vector<std::string> cands;
        eng.decodeTopN(ws.stage1(), dv.kanaText(), 16, cands, nullptr, nullptr, nullptr, useAlign ? &av : nullptr);
        return cands;
    };

    // --- [1] 英日混在・境界分割の正例テスト ---
    std::cout << "  [Mixed En+Ja Positive Cases]\n";
    for (const auto& [inp, expected] : std::vector<std::pair<std::string_view, std::string_view>>{
             {"githubni", "GitHubに"},
             {"typescriptde", "TypeScriptで"},
             {"proxmoxno", "Proxmoxの"},
             {"githubnipushsuru", "GitHubにpushする"},
         }) {
        const std::string out = convertViaViterbi(rtEn, inp);
        std::cout << "    " << inp << " -> " << out << "\n";
        EXPECT_EQ(out, std::string(expected));
    }

    // piano / potato: 途中分割（piaの / potaと 等）されず 1位が piano/ピアノ, potato/ポテト
    {
        const std::string outPiano = convertViaViterbi(rtEn, "piano");
        std::cout << "    piano -> " << outPiano << "\n";
        EXPECT_TRUE(outPiano == "piano" || outPiano == "ピアノ");

        const std::string outPotato = convertViaViterbi(rtEn, "potato");
        std::cout << "    potato -> " << outPotato << "\n";
        EXPECT_TRUE(outPotato == "potato" || outPotato == "ポテト");
    }

    // NATde (大文字入力) -> NATで が 1位または上位
    {
        const auto cands = stage1TopN(rtEn.stage1(), "NATde", true);
        const std::string viterbiOut = convertViaViterbi(rtEn, "NATde");
        std::cout << "    NATde -> top1=" << viterbiOut << " (stage1[0]="
                  << (cands.empty() ? "" : cands[0]) << ")\n";
        bool foundNat = false;
        for (size_t i = 0; i < std::min<size_t>(cands.size(), 5); ++i) {
            if (cands[i] == "NATで") foundNat = true;
        }
        EXPECT_TRUE(foundNat);
        EXPECT_EQ(viterbiOut, std::string("NATで"));
    }

    // --- [2] 並列競合テスト（ハード分割されていない証明） ---
    std::cout << "  [Parallel Competition Cases]\n";
    {
        const auto cands = stage1TopN(rtEn.stage1(), "sudode", true);
        bool hasSudo = false, hasJa = false;
        std::cout << "    sudode Stage1 Top-8:";
        for (size_t i = 0; i < std::min<size_t>(cands.size(), 8); ++i) {
            std::cout << " [" << i << "]" << cands[i];
        }
        std::cout << "\n";
        for (const auto& s : cands) {
            if (s == "sudoで") hasSudo = true;
            if (s == "須藤で" || s == "すどで" || s == "す度で" || s == "スドで" ||
                s.find("須藤") != std::string::npos) {
                hasJa = true;
            }
        }
        EXPECT_TRUE(hasSudo);
        EXPECT_TRUE(hasJa);
    }
    {
        const std::string outMakeno = convertViaViterbi(rtEn, "makeno");
        const auto candsMakeno = stage1TopN(rtEn.stage1(), "makeno", true);
        std::cout << "    makeno -> " << outMakeno << " (stage1[0]="
                  << (candsMakeno.empty() ? "" : candsMakeno[0]) << ")\n";
        EXPECT_TRUE(outMakeno.find("make") == std::string::npos);

        const std::string outTakeni = convertViaViterbi(rtEn, "takeni");
        const auto candsTakeni = stage1TopN(rtEn.stage1(), "takeni", true);
        std::cout << "    takeni -> " << outTakeni << " (stage1[0]="
                  << (candsTakeni.empty() ? "" : candsTakeni[0]) << ")\n";
        EXPECT_TRUE(outTakeni.find("take") == std::string::npos);
    }

    // --- [3] 純日本語の絶対非回帰テスト ---
    std::cout << "  [Pure Japanese Non-Regression Cases]\n";
    for (const auto& [inp, expected] : std::vector<std::pair<std::string_view, std::string_view>>{
             {"gakushuu", "学習"},
             {"natteinai", "なっていない"},
             {"nihongo", "日本語"},
             {"makenai", "負けない"},
             {"nanode", "なので"},
             {"de-ta", "データ"},
         }) {
        const std::string out = convertViaViterbi(rtEn, inp);
        std::cout << "    " << inp << " -> " << out << "\n";
        EXPECT_EQ(out, std::string(expected));
    }
    // tonari: 純 v1 ベースラインと完全一致かつ 'to' 誤爆ゼロ（Top-2 に 隣 あり）
    {
        const auto baseTonari = stage1TopN(baseStage1, "tonari", false);
        const auto enTonari   = stage1TopN(rtEn.stage1(), "tonari", true);
        const std::string viterbiTonari = convertViaViterbi(rtEn, "tonari");
        std::cout << "    tonari -> viterbi=" << viterbiTonari
                  << " base[0]=" << (baseTonari.empty() ? "" : baseTonari[0])
                  << " en[0]=" << (enTonari.empty() ? "" : enTonari[0])
                  << " en[1]=" << (enTonari.size() > 1 ? enTonari[1] : "") << "\n";
        EXPECT_FALSE(baseTonari.empty());
        EXPECT_FALSE(enTonari.empty());
        EXPECT_EQ(enTonari[0], baseTonari[0]);
        EXPECT_TRUE(viterbiTonari == "隣" || viterbiTonari == "となり");
        bool hasTonariKanji = false;
        for (size_t i = 0; i < std::min<size_t>(enTonari.size(), 3); ++i) {
            if (enTonari[i] == "隣") hasTonariKanji = true;
        }
        EXPECT_TRUE(hasTonariKanji);
    }

    {
        const std::string_view longJp = "ikkatuhenkandekonomamadouiuzyoukyouka";
        auto dual = buildDualFromAscii(longJp);
        auto dv   = dual.view();
        std::vector<std::string> baseCands, enCands;
        baseStage1.decodeTopN(ws.stage1(), dv.kanaText(), 8, baseCands);
        hp_ime::EnAlignmentMeta metaBuf[hp_ime::Stage1Engine::kMaxChars];
        const size_t n = dv.kanaCharCount();
        for (size_t i = 0; i < n; ++i) {
            const auto& m = dv.metaAt(i);
            metaBuf[i] = {m.raw_start, m.raw_end, m.flags};
        }
        hp_ime::EnAlignmentView av{dv.rawAscii().data(), dv.rawAscii().size(), metaBuf, n};
        rtEn.stage1().decodeTopN(ws.stage1(), dv.kanaText(), 8, enCands, nullptr, nullptr, nullptr, &av);
        const std::string viterbiOut = convertViaViterbi(rtEn, longJp);
        std::cout << "    " << longJp << " -> base=" << (baseCands.empty() ? "" : baseCands[0])
                  << " en=" << (enCands.empty() ? "" : enCands[0])
                  << " viterbi=" << viterbiOut << "\n";
        EXPECT_FALSE(baseCands.empty());
        EXPECT_FALSE(enCands.empty());
        EXPECT_EQ(enCands[0], baseCands[0]);
    }

    // --- [4] レイテンシベンチマーク (120文: 純日本語 + 英日混在) ---
    const std::vector<std::string> basePrompts = {
        "nihongowohenkansuru", "kyouhaiitenkidesune", "gakushuude-tagahuyasemasu",
        "natteinainodekakuninshimasu", "tonarinomisenimukau", "makenaiyouniganbarimasu",
        "ikkatuhenkandekonomamadouiuzyoukyouka", "atamagaokashikunarisoudesu",
        "shinkansennotikettowoyoyakushita", "puroguramingunobenkyouwotudukeru",
        "githubnipushsuru", "typescriptdekaishisuru", "proxmoxnoserversettei",
        "dockerdekonnteinawokidousuru", "linuxnoka-neruwobirudosuru",
        "sudodefairuwokakikaeru", "rustdehaipafomansunapuroguramu",
        "kubernetesdekurastawokanri", "pythondekeisanshimasu", "vscodedeeditoshiteimasu",
    };
    struct BenchItem {
        mokz::DualInputBuffer dual;
        std::vector<hp_ime::EnAlignmentMeta> meta;
        hp_ime::EnAlignmentView av;
    };
    std::vector<BenchItem> benchItems;
    benchItems.reserve(120);
    for (int rep = 0; rep < 6; ++rep) {
        for (const auto& s : basePrompts) {
            BenchItem bi;
            bi.dual = buildDualFromAscii(s);
            const auto dv = bi.dual.view();
            bi.meta.resize(dv.kanaCharCount());
            for (size_t i = 0; i < dv.kanaCharCount(); ++i) {
                const auto& m = dv.metaAt(i);
                bi.meta[i] = {m.raw_start, m.raw_end, m.flags};
            }
            benchItems.push_back(std::move(bi));
        }
    }
    for (auto& bi : benchItems) {
        const auto dv = bi.dual.view();
        bi.av = {dv.rawAscii().data(), dv.rawAscii().size(), bi.meta.data(), bi.meta.size()};
    }

    std::vector<std::string> tmpCands;
    // Warmup
    for (size_t i = 0; i < 20; ++i) {
        baseStage1.decodeTopN(ws.stage1(), benchItems[i].dual.kanaText(), 16, tmpCands);
        rtEn.stage1().decodeTopN(ws.stage1(), benchItems[i].dual.kanaText(), 16, tmpCands,
                                 nullptr, nullptr, nullptr, &benchItems[i].av);
    }

    std::vector<double> baseUs, enUs;
    baseUs.reserve(benchItems.size());
    enUs.reserve(benchItems.size());

    for (const auto& bi : benchItems) {
        auto t0 = std::chrono::steady_clock::now();
        baseStage1.decodeTopN(ws.stage1(), bi.dual.kanaText(), 16, tmpCands);
        auto t1 = std::chrono::steady_clock::now();
        baseUs.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());

        auto t2 = std::chrono::steady_clock::now();
        rtEn.stage1().decodeTopN(ws.stage1(), bi.dual.kanaText(), 16, tmpCands,
                                 nullptr, nullptr, nullptr, &bi.av);
        auto t3 = std::chrono::steady_clock::now();
        enUs.push_back(std::chrono::duration<double, std::micro>(t3 - t2).count());
    }

    std::sort(baseUs.begin(), baseUs.end());
    std::sort(enUs.begin(), enUs.end());
    const double baseP50 = baseUs[baseUs.size() / 2] / 1000.0;
    const double baseP95 = baseUs[(baseUs.size() * 95) / 100] / 1000.0;
    const double enP50   = enUs[enUs.size() / 2] / 1000.0;
    const double enP95   = enUs[(enUs.size() * 95) / 100] / 1000.0;
    const double deltaP50 = enP50 - baseP50;
    const double deltaP95 = enP95 - baseP95;

    std::cout << std::fixed << std::setprecision(4)
              << "  [Latency Benchmark (" << benchItems.size() << " queries)]\n"
              << "    Baseline (v1)  : P50=" << baseP50 << " ms, P95=" << baseP95 << " ms\n"
              << "    Stage4 (+en)   : P50=" << enP50 << " ms, P95=" << enP95 << " ms\n"
              << "    Overhead delta : P50=" << deltaP50 << " ms, P95=" << deltaP95 << " ms\n"
              << "    en_dict.bin    : " << (rtEn.stage1().enDictByteSize() / 1024.0) << " KiB ("
              << rtEn.stage1().enDictEntryCount() << " entries)\n";

    EXPECT_TRUE(deltaP50 < 0.1);
}

MOKZ_TEST_MAIN()
