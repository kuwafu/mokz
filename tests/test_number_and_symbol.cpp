#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/nlp/number_converter.hpp"
#include "mokz/nlp/symbol_dict.hpp"
#include "mokz/session/mokz_session.hpp"
#include <dict_format.hpp>
#include <kenlm4_format.hpp>
#include <reranker_format.hpp>
#include <marisa.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

mokz::KeyEvent asciiKey(char c, uint8_t mods = mokz::KeyMod_None) {
    return mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mods, c};
}

mokz::KeyEvent specialKey(mokz::KeyCode code, uint8_t mods = mokz::KeyMod_None) {
    return mokz::KeyEvent{code, mods, 0};
}

std::string joinPreedit(const mokz::SessionOutput& out) {
    std::string s;
    for (const auto& seg : out.preeditSegments) s += seg.text;
    return s;
}

int findIndex(const std::vector<std::string>& items, std::string_view target) {
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i] == target) return static_cast<int>(i);
    }
    return -1;
}

bool hasNoDuplicates(const std::vector<std::string>& items) {
    std::unordered_set<std::string> seen;
    for (const auto& item : items) {
        if (!seen.insert(item).second) return false;
    }
    return true;
}

// 実辞書の現象（"いちわ"→[1][話], "にわ"→二輪/庭/2話ばかり, "いちまんごせんななひゃく"→[1][万][5][戦][7][百]）
// を忠実に再現する合成テスト辞書を構築する
bool buildNumeralSymbolSyntheticModels(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    struct Entry {
        std::string yomi;
        std::string surface;
        uint16_t lid;
        uint16_t rid;
        int16_t cost;
    };

    std::vector<Entry> entries = {
        {"いち", "1", 1, 1, 50},
        {"いち", "一", 1, 1, 300},
        {"いち", "位置", 1, 1, 200},
        {"に", "2", 1, 1, 50},
        {"に", "二", 1, 1, 300},
        {"さん", "3", 1, 1, 50},
        {"さん", "三", 1, 1, 300},
        {"ご", "5", 1, 1, 50},
        {"なな", "7", 1, 1, 50},
        {"わ", "話", 1, 1, 60},
        {"わ", "羽", 1, 1, 200},
        {"わ", "輪", 1, 1, 220},
        {"いちわ", "一話", 1, 1, 150},
        {"まん", "万", 1, 1, 60},
        {"せん", "戦", 1, 1, 40},
        {"せん", "千", 1, 1, 120},
        {"ひゃく", "百", 1, 1, 60},
        {"えん", "円", 1, 1, 50},
        {"です", "です", 4, 4, 50},
        {"1", "1", 1, 1, 30},
        {"2", "2", 1, 1, 30},
        {"3", "3", 1, 1, 30},
        {"15700", "15700", 1, 1, 30},

        // "にわ" で実辞書同様に 二輪/庭 が最上位で 2話/にわ/二話/丹羽/2羽/に和 が続く状況
        {"にわ", "二輪", 1, 1, 40},
        {"にわ", "庭", 1, 1, 50},
        {"にわ", "2話", 1, 1, 1100},
        {"にわ", "にわ", 1, 1, 1200},
        {"にわ", "二話", 1, 1, 1300},
        {"にわ", "丹羽", 1, 1, 1400},
        {"にわ", "2羽", 1, 1, 1500},
        {"にわ", "に和", 1, 1, 1600},

        // 記号読みの通常辞書エントリ
        {"かっこ", "括弧", 1, 1, 50},
        {"かっこ", "カッコ", 1, 1, 80},
        {"かっこ", "格好", 1, 1, 100},
        {"かっこ", "確固", 1, 1, 120},
        {"にじゅうかぎかっこ", "二重鉤括弧", 1, 1, 50},
        {"きごう", "記号", 1, 1, 50},
        {"きごう", "揮毫", 1, 1, 120},
        {"こめ", "米", 1, 1, 50},
        {"ゆうびん", "郵便", 1, 1, 50},
        {"なかぐろ", "中黒", 1, 1, 50},
    };

    marisa::Keyset keyset;
    for (const auto& e : entries) {
        keyset.push_back(e.yomi.c_str(), e.yomi.size());
    }
    marisa::Trie trie;
    trie.build(keyset);

    const auto tmpMarisa = dir / "_tmp_numsym.marisa";
    trie.save(tmpMarisa.string().c_str());
    std::vector<char> marisaBytes;
    {
        std::ifstream ifs(tmpMarisa, std::ios::binary | std::ios::ate);
        if (!ifs) return false;
        const auto sz = ifs.tellg();
        ifs.seekg(0);
        marisaBytes.resize(static_cast<size_t>(sz));
        ifs.read(marisaBytes.data(), sz);
    }
    std::filesystem::remove(tmpMarisa, ec);

    std::vector<std::vector<Entry>> byKeyId(trie.size());
    for (const auto& e : entries) {
        marisa::Agent agent;
        agent.set_query(e.yomi.c_str(), e.yomi.size());
        if (!trie.lookup(agent)) return false;
        byKeyId[agent.key().id()].push_back(e);
    }

    std::vector<uint32_t> tokenOffsets;
    std::vector<hp_ime::WordToken> tokens;
    std::vector<char> stringPool;
    tokenOffsets.reserve(trie.size() + 1);
    for (size_t kid = 0; kid < trie.size(); ++kid) {
        tokenOffsets.push_back(static_cast<uint32_t>(tokens.size()));
        for (const auto& e : byKeyId[kid]) {
            hp_ime::WordToken tok{};
            tok.string_offset = static_cast<uint32_t>(stringPool.size());
            tok.left_pos_id   = e.lid;
            tok.right_pos_id  = e.rid;
            tok.cost          = e.cost;
            tok.flags         = 0;
            tokens.push_back(tok);
            stringPool.insert(stringPool.end(), e.surface.begin(), e.surface.end());
            stringPool.push_back('\0');
        }
    }
    tokenOffsets.push_back(static_cast<uint32_t>(tokens.size()));

    constexpr uint32_t kPosCount = 8;
    std::vector<int16_t> posMatrix(kPosCount * kPosCount, 100);

    hp_ime::DictHeader dhdr{};
    std::memcpy(dhdr.magic, "MYIMEDIC", 8);
    dhdr.version             = 1;
    dhdr.marisa_size         = static_cast<uint32_t>(marisaBytes.size());
    dhdr.marisa_offset       = 64;
    const uint64_t tokOffPos = hp_ime::align64(dhdr.marisa_offset + dhdr.marisa_size);
    const uint64_t tokOffLen = tokenOffsets.size() * sizeof(uint32_t);
    dhdr.token_table_offset  = hp_ime::align64(tokOffPos + tokOffLen);
    dhdr.token_count         = static_cast<uint32_t>(tokens.size());
    dhdr.token_stride        = sizeof(hp_ime::WordToken);
    dhdr.string_pool_offset  = hp_ime::align64(dhdr.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
    dhdr.string_pool_size    = static_cast<uint32_t>(stringPool.size());
    dhdr.pos_count           = kPosCount;
    dhdr.pos_matrix_offset   = hp_ime::align64(dhdr.string_pool_offset + dhdr.string_pool_size);
    const uint64_t dictSize  = hp_ime::align64(dhdr.pos_matrix_offset + posMatrix.size() * sizeof(int16_t));

    std::vector<char> dictBuf(static_cast<size_t>(dictSize), 0);
    std::memcpy(dictBuf.data(), &dhdr, sizeof(dhdr));
    std::memcpy(dictBuf.data() + dhdr.marisa_offset, marisaBytes.data(), marisaBytes.size());
    std::memcpy(dictBuf.data() + tokOffPos, tokenOffsets.data(), tokOffLen);
    std::memcpy(dictBuf.data() + dhdr.token_table_offset, tokens.data(), tokens.size() * sizeof(hp_ime::WordToken));
    std::memcpy(dictBuf.data() + dhdr.string_pool_offset, stringPool.data(), stringPool.size());
    std::memcpy(dictBuf.data() + dhdr.pos_matrix_offset, posMatrix.data(), posMatrix.size() * sizeof(int16_t));

    {
        std::ofstream ofs(dir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
        if (!ofs) return false;
    }

    hp_ime::KenLM4Header lhdr{};
    std::memcpy(lhdr.magic, "MYKENLM4", 8);
    lhdr.version   = 1;
    lhdr.max_order = 4;
    const uint64_t tablesStart = sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook);
    for (int i = 0; i < 4; ++i) {
        lhdr.counts[i]  = 0;
        lhdr.offsets[i] = tablesStart;
    }
    hp_ime::QuantCodebook cb{};
    {
        std::ofstream ofs(dir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(&lhdr), sizeof(lhdr));
        ofs.write(reinterpret_cast<const char*>(&cb), sizeof(cb));
        if (!ofs) return false;
    }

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

    std::vector<char> rerankBuf(off, 0);
    std::memcpy(rerankBuf.data(), &rhdr, sizeof(rhdr));
    hp_ime::CharMapEntry cme{0x4ECA, 4, 0};
    std::memcpy(rerankBuf.data() + rhdr.char_map_offset, &cme, sizeof(cme));

    {
        std::ofstream ofs(dir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rerankBuf.data(), static_cast<std::streamsize>(rerankBuf.size()));
        if (!ofs) return false;
    }

    return true;
}

void typeRomaji(mokz::MokzSession& session, std::string_view romaji) {
    for (char c : romaji) {
        (void)session.handleKeyEvent(asciiKey(c));
    }
}

} // namespace

MOKZ_TEST(NumberConverterMultiDigit) {
    using mokz::NumberConverter;

    // 1. "いちまんごせんななひゃく" -> 15700 / "一万五千七百"
    {
        NumberConverter::ParsedNumber parsed{};
        EXPECT_TRUE(NumberConverter::parseMultiDigitKanjiCompound("いちまんごせんななひゃく", parsed));
        EXPECT_EQ(parsed.value, 15700ULL);
        EXPECT_EQ(NumberConverter::formatKanjiPositional(parsed.value), std::string("一万五千七百"));

        std::vector<std::string> cands;
        bool isPureMulti = false;
        EXPECT_TRUE(NumberConverter::generateCandidates("いちまんごせんななひゃく", cands, isPureMulti));
        EXPECT_TRUE(isPureMulti);
        EXPECT_FALSE(cands.empty());
        EXPECT_EQ(cands[0], std::string("一万五千七百"));
        EXPECT_TRUE(findIndex(cands, "15700") >= 0);
        EXPECT_TRUE(findIndex(cands, "15,700") >= 0);
        EXPECT_TRUE(findIndex(cands, "1万5700") >= 0);
    }

    // 2. その他の複数桁漢数字
    {
        NumberConverter::ParsedNumber p{};
        EXPECT_TRUE(NumberConverter::parseMultiDigitKanjiCompound("さんびゃくろくじゅうご", p));
        EXPECT_EQ(p.value, 365ULL);
        EXPECT_EQ(NumberConverter::formatKanjiPositional(p.value), std::string("三百六十五"));

        EXPECT_TRUE(NumberConverter::parseMultiDigitKanjiCompound("にせんにじゅうろく", p));
        EXPECT_EQ(p.value, 2026ULL);
        EXPECT_EQ(NumberConverter::formatKanjiPositional(p.value), std::string("二千二十六"));

        EXPECT_TRUE(NumberConverter::parseMultiDigitKanjiCompound(
            "いちおくにせんさんびゃくよんじゅうごまんろくせんななひゃくはちじゅうきゅう", p));
        EXPECT_EQ(p.value, 123456789ULL);
        EXPECT_EQ(NumberConverter::formatKanjiPositional(p.value),
                  std::string("一億二千三百四十五万六千七百八十九"));

        EXPECT_TRUE(NumberConverter::parseMultiDigitKanjiCompound("いっせんまん", p));
        EXPECT_EQ(p.value, 10000000ULL);
        EXPECT_EQ(NumberConverter::formatKanjiPositional(p.value, p.explicitIchiSen),
                  std::string("一千万"));
    }

    // 3. 算用数字 "15700" -> "一万五千七百"・"15,700" 等
    {
        std::vector<std::string> cands;
        bool isPureMulti = false;
        EXPECT_TRUE(NumberConverter::generateCandidates("15700", cands, isPureMulti));
        EXPECT_TRUE(isPureMulti);
        EXPECT_EQ(cands[0], std::string("15700"));
        EXPECT_TRUE(findIndex(cands, "15,700") >= 0);
        EXPECT_TRUE(findIndex(cands, "一万五千七百") >= 0);
        EXPECT_TRUE(findIndex(cands, "一五七〇〇") >= 0);
    }

    // 4. 誤検出ガード（単一語 "せん", "しわ", "くび" 等）
    {
        NumberConverter::ParsedNumber p{};
        EXPECT_FALSE(NumberConverter::parseMultiDigitKanjiCompound("せん", p));
        NumberConverter::ParsedNumeralWithCounter wc{};
        EXPECT_FALSE(NumberConverter::parseNumeralWithCounter("しわ", wc));
        EXPECT_FALSE(NumberConverter::parseNumeralWithCounter("くび", wc));
    }
}

MOKZ_TEST(NumberConverterCounters) {
    using mokz::NumberConverter;

    auto verifyCounter = [](std::string_view yomi, const std::vector<std::string>& required) {
        std::vector<std::string> cands;
        bool isPureMulti = false;
        EXPECT_TRUE(NumberConverter::generateCandidates(yomi, cands, isPureMulti));
        EXPECT_TRUE(hasNoDuplicates(cands));
        for (const auto& req : required) {
            const int idx = findIndex(cands, req);
            EXPECT_TRUE(idx >= 0 && idx < 9);
        }
    };

    verifyCounter("いちわ", {"一羽", "1羽", "一話", "1話"});
    verifyCounter("にわ",   {"二羽", "2羽", "二話", "2話"});
    verifyCounter("さんわ", {"三羽", "3羽", "三話", "3話"});
    verifyCounter("1わ",    {"1羽", "一羽", "1話", "一話"});
    verifyCounter("2わ",    {"2羽", "二羽", "2話", "二話"});
    verifyCounter("3わ",    {"3羽", "三羽", "3話", "三話"});

    // 促音便・連濁を含む助数詞
    verifyCounter("いっぽん", {"一本", "1本"});
    verifyCounter("さんぼん", {"三本", "3本"});
    verifyCounter("ろっぴき", {"六匹", "6匹"});
    verifyCounter("はっこ",   {"八個", "8個"});
    verifyCounter("じゅっかい", {"十回", "10回"});
    verifyCounter("よにん",   {"四人", "4人"});
    verifyCounter("いちまんごせんななひゃくえん", {"一万五千七百円", "15700円", "15,700円"});
    verifyCounter("15700えん", {"15,700円", "15700円", "一万五千七百円"});
}

MOKZ_TEST(SymbolDictLookup) {
    using mokz::SymbolDict;

    EXPECT_TRUE(SymbolDict::entryCount() > 50);

    {
        auto items = SymbolDict::lookup("かっこ");
        EXPECT_TRUE(findIndex(items, "「」") >= 0);
        EXPECT_TRUE(findIndex(items, "『』") >= 0);
        EXPECT_TRUE(findIndex(items, "【】") >= 0);
        EXPECT_TRUE(findIndex(items, "〈〉") >= 0);
        EXPECT_TRUE(findIndex(items, "《》") >= 0);
        EXPECT_TRUE(findIndex(items, "〔〕") >= 0);
        EXPECT_TRUE(SymbolDict::lookupView("かっこ").highPriority);
    }

    {
        auto items = SymbolDict::lookup("にじゅうかぎかっこ");
        EXPECT_FALSE(items.empty());
        EXPECT_EQ(items[0], std::string("『』"));
        EXPECT_TRUE(findIndex(items, "『") >= 0);
        EXPECT_TRUE(findIndex(items, "』") >= 0);
    }

    {
        auto items = SymbolDict::lookup("きごう");
        EXPECT_TRUE(findIndex(items, "※") >= 0);
        EXPECT_TRUE(findIndex(items, "〒") >= 0);
        EXPECT_TRUE(findIndex(items, "・") >= 0);
    }

    {
        auto openItems = SymbolDict::lookup("「");
        EXPECT_TRUE(findIndex(openItems, "『") >= 0);
        EXPECT_TRUE(findIndex(openItems, "【") >= 0);
        EXPECT_TRUE(findIndex(openItems, "〈") >= 0);
        EXPECT_TRUE(findIndex(openItems, "《") >= 0);
        EXPECT_TRUE(findIndex(openItems, "〔") >= 0);

        auto closeItems = SymbolDict::lookup("」");
        EXPECT_TRUE(findIndex(closeItems, "』") >= 0);
        EXPECT_TRUE(findIndex(closeItems, "】") >= 0);
    }
}

MOKZ_TEST(SessionEndToEndIssues10And11) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_issue10_11";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    EXPECT_TRUE(buildNumeralSymbolSyntheticModels(tmpDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.initEnginesOnly(tmpDir));

    mokz::MokzSession session(runtime);

    // Issue #10: "いちわ", "にわ", "さんわ", "1わ", "2わ", "3わ" で漢数字＋助数詞が1ページ目（上位9件以内）
    auto assertInTopPage = [&](std::string_view romaji, const std::vector<std::string>& expectedTop9,
                               size_t expectedSegments = 1) {
        session.reset();
        typeRomaji(session, romaji);
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), expectedSegments);
        // 2回目 Space で候補リスト展開 (フェーズ 3)
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
        for (const auto& exp : expectedTop9) {
            const int idx = findIndex(out.candidates.items, exp);
            EXPECT_TRUE(idx >= 0 && idx < 9);
        }
    };

    assertInTopPage("ichiwa", {"一羽", "1羽", "一話", "1話"});
    assertInTopPage("niwa",   {"二輪", "庭", "二羽", "2羽"});
    assertInTopPage("sanwa",  {"三羽", "3羽", "三話", "3話"});
    assertInTopPage("1wa",    {"1羽", "一羽", "1話", "一話"});
    assertInTopPage("2wa",    {"2羽", "二羽", "2話", "二話"});
    assertInTopPage("3wa",    {"3羽", "三羽", "3話", "三話"});

    // Issue #10: "いちまんごせんななひゃく" が1文節一発変換で "一万五千七百" になる
    {
        session.reset();
        typeRomaji(session, "ichimangosennnanahyaku");
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), size_t(1));
        EXPECT_EQ(joinPreedit(out), std::string("一万五千七百"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_FALSE(out.candidates.items.empty());
        EXPECT_EQ(out.candidates.items[0], std::string("一万五千七百"));
        EXPECT_TRUE(findIndex(out.candidates.items, "15700") >= 0);
        EXPECT_TRUE(findIndex(out.candidates.items, "15,700") >= 0);
    }

    // Issue #10: 文中の複数桁漢数字＋助数詞＋助動詞 "いちまんごせんななひゃくえんです"
    {
        session.reset();
        typeRomaji(session, "ichimangosennnanahyakuendesu");
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(out), std::string("一万五千七百円です"));
    }

    // Issue #10: 算用数字 "15700" からも1ページ目に "一万五千七百"・"15,700"
    assertInTopPage("15700", {"15700", "15,700", "一万五千七百", "１５７００"});

    // Issue #11: 括弧・記号読みからの変換（1ページ目以内）
    assertInTopPage("kakko",           {"括弧", "「」", "『』", "【】", "〈〉", "《》", "〔〕"});
    assertInTopPage("nijyuukagikakko", {"二重鉤括弧", "『』", "『", "』"});
    assertInTopPage("kigou",           {"記号", "※", "〒", "・"});
    assertInTopPage("kome",            {"米", "※"});
    assertInTopPage("yuubinn",         {"郵便", "〒"});
    assertInTopPage("nakaguro",        {"中黒", "・"});

    // Issue #11: 直接記号キー '[' ('「') / ']' ('」') からの括弧展開
    assertInTopPage("[", {"「", "『", "【", "〈", "《", "〔"});
    assertInTopPage("]", {"」", "』", "】", "〉", "》", "〕"});

    // 入力中サジェスト（INPUTTING モード）でも上位に展開されること
    {
        session.reset();
        typeRomaji(session, "ichiwa");
        auto snap = session.snapshot();
        EXPECT_EQ(snap.mode, mokz::ImeMode::INPUTTING);
        const int idx = findIndex(snap.candidates.items, "一羽");
        EXPECT_TRUE(idx >= 0 && idx < 9);
    }
    {
        session.reset();
        typeRomaji(session, "kakko");
        auto snap = session.snapshot();
        const int idx = findIndex(snap.candidates.items, "『』");
        EXPECT_TRUE(idx >= 0 && idx < 9);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(RealDictionaryIssues10And11IfInstalled) {
    const std::filesystem::path realDataDir = R"(C:\Program Files\Mokz\data)";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(realDataDir / "dict.bin", ec) ||
        !std::filesystem::is_regular_file(realDataDir / "kenlm.binary", ec) ||
        !std::filesystem::is_regular_file(realDataDir / "reranker.bin", ec)) {
        return; // CI など実辞書未インストール環境ではスキップ
    }

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.initEnginesOnly(realDataDir));

    mokz::MokzSession session(runtime);

    auto assertRealTopPage = [&](std::string_view romaji, const std::vector<std::string>& expectedTop9) {
        session.reset();
        typeRomaji(session, romaji);
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), size_t(1));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
        for (const auto& exp : expectedTop9) {
            const int idx = findIndex(out.candidates.items, exp);
            EXPECT_TRUE(idx >= 0 && idx < 9);
        }
    };

    assertRealTopPage("ichiwa", {"一羽", "1羽", "一話", "1話"});
    assertRealTopPage("niwa",   {"二羽", "2羽"});
    assertRealTopPage("sanwa",  {"三羽", "3羽", "三話", "3話"});
    assertRealTopPage("1wa",    {"1羽", "一羽", "1話", "一話"});
    assertRealTopPage("2wa",    {"2羽", "二羽", "2話", "二話"});
    assertRealTopPage("3wa",    {"3羽", "三羽", "3話", "三話"});

    session.reset();
    typeRomaji(session, "ichimangosennnanahyaku");
    auto numOut = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(numOut.preeditSegments.size(), size_t(1));
    EXPECT_EQ(joinPreedit(numOut), std::string("一万五千七百"));
    numOut = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(numOut.candidates.visible);
    EXPECT_FALSE(numOut.candidates.items.empty());
    EXPECT_EQ(numOut.candidates.items[0], std::string("一万五千七百"));

    assertRealTopPage("15700",           {"15700", "15,700", "一万五千七百"});
    assertRealTopPage("kakko",           {"括弧", "「」", "『』", "【】", "〈〉", "《》", "〔〕"});
    assertRealTopPage("nijyuukagikakko", {"二重鉤括弧", "『』", "『", "』"});
    assertRealTopPage("kigou",           {"記号", "※", "〒", "・"});
    assertRealTopPage("[",               {"「", "『", "【", "〈", "《", "〔"});
    assertRealTopPage("]",               {"」", "』", "】", "〉", "》", "〕"});
}

int main() {
    return mokz_test::TestRegistry::runAll();
}
