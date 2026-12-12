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
        std::string_view yomi;
        std::string_view surface;
        uint16_t lid;
        uint16_t rid;
        int16_t cost;
    };

    static constexpr Entry entries[] = {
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

        // Issue #23: ギリシア文字読みの通常辞書エントリ（競合語・高コスト語を含む）
        {"あるふぁ", "アルファ", 1, 1, 50},
        {"べーた", "ベータ", 1, 1, 50},
        {"がんま", "ガンマ", 1, 1, 50},
        {"でるた", "デルタ", 1, 1, 50},
        {"しぐま", "シグマ", 1, 1, 50},
        {"おめが", "オメガ", 1, 1, 50},
        {"ぎりしゃ", "ギリシャ", 1, 1, 50},
        {"かっぱ", "河童", 1, 1, 40},
        {"かっぱ", "カッパ", 1, 1, 60},
        {"にゅー", "ニュー", 1, 1, 40},
        {"くさい", "臭い", 1, 1, 40},
        {"ぱい", "パイ", 1, 1, 40},
        {"ぱい", "π", 1, 1, 8000},
        {"ろー", "ロー", 1, 1, 40},
        {"かい", "会", 1, 1, 40},
        {"かい", "回", 1, 1, 50},
        {"かい", "χ", 1, 1, 8000},
        {"きー", "キー", 1, 1, 40},
        {"う", "卯", 1, 1, 200},
        {"ぷし", "プシ", 1, 1, 200},
        {"ろん", "論", 1, 1, 200},
    };

    marisa::Keyset keyset;
    for (const auto& e : entries) {
        keyset.push_back(e.yomi.data(), e.yomi.size());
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
        agent.set_query(e.yomi.data(), e.yomi.size());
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
    static const hp_ime::QuantCodebook cb{};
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

    // Issue #23: 実辞書環境でのギリシア文字全 24 文字（大文字・小文字・語末シグマ ς）および "ぎりしゃ" 全種展開
    static constexpr struct {
        const char* romaji;
        const char* lower;
        const char* upper;
    } kRealGreekCases[] = {
        {"arufa",      "α", "Α"},
        {"be-ta",      "β", "Β"},
        {"ganma",      "γ", "Γ"},
        {"deruta",     "δ", "Δ"},
        {"ipushironn", "ε", "Ε"},
        {"ze-ta",      "ζ", "Ζ"},
        {"i-ta",       "η", "Η"},
        {"shi-ta",     "θ", "Θ"},
        {"iota",       "ι", "Ι"},
        {"kappa",      "κ", "Κ"},
        {"ramuda",     "λ", "Λ"},
        {"myu-",       "μ", "Μ"},
        {"nyu-",       "ν", "Ν"},
        {"kusai",      "ξ", "Ξ"},
        {"omikuronn",  "ο", "Ο"},
        {"pai",        "π", "Π"},
        {"ro-",        "ρ", "Ρ"},
        {"shiguma",    "σ", "Σ"},
        {"tau",        "τ", "Τ"},
        {"upushironn", "υ", "Υ"},
        {"fai",        "φ", "Φ"},
        {"kai",        "χ", "Χ"},
        {"pusai",      "ψ", "Ψ"},
        {"omega",      "ω", "Ω"},
    };
    for (const auto& tc : kRealGreekCases) {
        assertRealTopPage(tc.romaji, {tc.lower, tc.upper});
    }
    assertRealTopPage("shiguma", {"σ", "Σ", "ς"});

    // "ぎりしゃ" で全 49 文字（小文字 24 + 語末シグマ ς + 大文字 24）が重複なく展開されること
    {
        session.reset();
        typeRomaji(session, "girisha");
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(out.preeditSegments.size(), size_t(1));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
        EXPECT_TRUE(findIndex(out.candidates.items, "ギリシャ") >= 0);
        for (const auto& tc : kRealGreekCases) {
            EXPECT_TRUE(findIndex(out.candidates.items, tc.lower) >= 0);
            EXPECT_TRUE(findIndex(out.candidates.items, tc.upper) >= 0);
        }
        EXPECT_TRUE(findIndex(out.candidates.items, "ς") >= 0);
    }

    // 競合する一般日本語読み（かい / くさい / かっぱ）で通常日本語が先頭を維持し、ギリシア文字が 1 ページ目に続くこと
    {
        session.reset();
        typeRomaji(session, "kai");
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(joinPreedit(out) != std::string("χ"));
        EXPECT_TRUE(joinPreedit(out) != std::string("Χ"));
    }
}

MOKZ_TEST(Issue23GreekAlphabetDictAndConversion) {
    using mokz::SymbolDict;

    struct GreekSpec {
        const char* yomi;
        const char* romaji;
        const char* lower;
        const char* upper;
        bool        highPriority;
    };

    static constexpr GreekSpec kAll24[] = {
        {"あるふぁ",   "arufa",      "α", "Α", true},
        {"べーた",     "be-ta",      "β", "Β", true},
        {"がんま",     "ganma",      "γ", "Γ", true},
        {"でるた",     "deruta",     "δ", "Δ", true},
        {"いぷしろん", "ipushironn", "ε", "Ε", true},
        {"ぜーた",     "ze-ta",      "ζ", "Ζ", true},
        {"いーた",     "i-ta",       "η", "Η", true},
        {"しーた",     "shi-ta",     "θ", "Θ", true},
        {"いおた",     "iota",       "ι", "Ι", true},
        {"かっぱ",     "kappa",      "κ", "Κ", false},
        {"らむだ",     "ramuda",     "λ", "Λ", true},
        {"みゅー",     "myu-",       "μ", "Μ", true},
        {"にゅー",     "nyu-",       "ν", "Ν", false},
        {"くさい",     "kusai",      "ξ", "Ξ", false},
        {"おみくろん", "omikuronn",  "ο", "Ο", true},
        {"ぱい",       "pai",        "π", "Π", false},
        {"ろー",       "ro-",        "ρ", "Ρ", false},
        {"しぐま",     "shiguma",    "σ", "Σ", true},
        {"たう",       "tau",        "τ", "Τ", true},
        {"うぷしろん", "upushironn", "υ", "Υ", true},
        {"ふぁい",     "fai",        "φ", "Φ", true},
        {"かい",       "kai",        "χ", "Χ", false},
        {"ぷさい",     "pusai",      "ψ", "Ψ", true},
        {"おめが",     "omega",      "ω", "Ω", true},
    };

    // 1. SymbolDict 静的ルックアップ: 全 24 文字（大文字・小文字・語末シグマ ς）と異表記読み
    for (const auto& g : kAll24) {
        const auto view = SymbolDict::lookupView(g.yomi);
        EXPECT_TRUE(view.count >= 2u);
        EXPECT_EQ(view.highPriority, g.highPriority);
        const auto items = SymbolDict::lookup(g.yomi);
        EXPECT_TRUE(hasNoDuplicates(items));
        EXPECT_TRUE(findIndex(items, g.lower) >= 0);
        EXPECT_TRUE(findIndex(items, g.upper) >= 0);
    }

    // "でるた" -> Δ / δ, "しぐま" -> σ / Σ / ς
    {
        const auto deltaItems = SymbolDict::lookup("でるた");
        EXPECT_EQ(deltaItems.size(), size_t(2));
        EXPECT_EQ(deltaItems[0], std::string("Δ"));
        EXPECT_EQ(deltaItems[1], std::string("δ"));

        const auto sigmaItems = SymbolDict::lookup("しぐま");
        EXPECT_EQ(sigmaItems.size(), size_t(3));
        EXPECT_EQ(sigmaItems[0], std::string("σ"));
        EXPECT_EQ(sigmaItems[1], std::string("Σ"));
        EXPECT_EQ(sigmaItems[2], std::string("ς"));
    }

    // 異表記読みエイリアス
    {
        EXPECT_TRUE(findIndex(SymbolDict::lookup("えぷしろん"), "ε") >= 0);
        EXPECT_TRUE(findIndex(SymbolDict::lookup("えーた"), "η") >= 0);
        EXPECT_TRUE(findIndex(SymbolDict::lookup("ぐざい"), "ξ") >= 0);
        EXPECT_TRUE(findIndex(SymbolDict::lookup("くしー"), "ξ") >= 0);
        EXPECT_TRUE(findIndex(SymbolDict::lookup("ゆぷしろん"), "υ") >= 0);
        EXPECT_TRUE(findIndex(SymbolDict::lookup("ふぃー"), "φ") >= 0);
        EXPECT_TRUE(findIndex(SymbolDict::lookup("きー"), "χ") >= 0);
        EXPECT_TRUE(findIndex(SymbolDict::lookup("ぷしー"), "ψ") >= 0);
    }

    // "ぎりしゃ" / "ぎりしゃもじ" / "ぎりしあ" で全 49 文字（24 小文字 + ς + 24 大文字）を一括展開
    for (const char* bulkYomi : {"ぎりしゃ", "ぎりしゃもじ", "ぎりしあ", "ぎりしあもじ"}) {
        const auto all = SymbolDict::lookup(bulkYomi);
        EXPECT_EQ(all.size(), size_t(49));
        EXPECT_TRUE(hasNoDuplicates(all));
        for (const auto& g : kAll24) {
            EXPECT_TRUE(findIndex(all, g.lower) >= 0);
            EXPECT_TRUE(findIndex(all, g.upper) >= 0);
        }
        EXPECT_TRUE(findIndex(all, "ς") >= 0);
    }

    // 2. Session E2E: 合成辞書上で全 24 文字個別変換（1 ページ目以内）・"ぎりしゃ" 全 49 文字展開・
    //    辞書未登録の長読み（"うぷしろん"）の非分断統合・競合日本語語（"かい" / "かっぱ" / "くさい"）の順位保持
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_issue23_greek";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    EXPECT_TRUE(buildNumeralSymbolSyntheticModels(tmpDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.initEnginesOnly(tmpDir));
    mokz::MokzSession session(runtime);

    for (const auto& g : kAll24) {
        session.reset();
        typeRomaji(session, g.romaji);
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(out.preeditSegments.size(), size_t(1));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
        const int lowIdx = findIndex(out.candidates.items, g.lower);
        const int upIdx  = findIndex(out.candidates.items, g.upper);
        EXPECT_TRUE(lowIdx >= 0 && lowIdx < 9);
        EXPECT_TRUE(upIdx >= 0 && upIdx < 9);
    }

    // "しぐま" は σ / Σ / ς すべて 1 ページ目以内
    {
        session.reset();
        typeRomaji(session, "shiguma");
        (void)session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(findIndex(out.candidates.items, "σ") >= 0 && findIndex(out.candidates.items, "σ") < 9);
        EXPECT_TRUE(findIndex(out.candidates.items, "Σ") >= 0 && findIndex(out.candidates.items, "Σ") < 9);
        EXPECT_TRUE(findIndex(out.candidates.items, "ς") >= 0 && findIndex(out.candidates.items, "ς") < 9);
    }

    // "ぎりしゃ" E2E 変換で全 49 文字すべてが候補リストに展開される（32 件上限で途切れない）
    {
        session.reset();
        typeRomaji(session, "girisha");
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.preeditSegments.size(), size_t(1));
        EXPECT_EQ(joinPreedit(out), std::string("ギリシャ"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
        EXPECT_EQ(out.candidates.items[0], std::string("ギリシャ"));
        for (const auto& g : kAll24) {
            EXPECT_TRUE(findIndex(out.candidates.items, g.lower) >= 0);
            EXPECT_TRUE(findIndex(out.candidates.items, g.upper) >= 0);
        }
        EXPECT_TRUE(findIndex(out.candidates.items, "ς") >= 0);
    }

    // 競合する一般日本語読み（"かい"）: 1位は "会"（日本語優先）でありつつ χ / Χ が 1 ページ目に展開される
    {
        session.reset();
        typeRomaji(session, "kai");
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(joinPreedit(out), std::string("会"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.candidates.items[0], std::string("会"));
        const int chiLow = findIndex(out.candidates.items, "χ");
        const int chiUp  = findIndex(out.candidates.items, "Χ");
        EXPECT_TRUE(chiLow > 0 && chiLow < 9);
        EXPECT_TRUE(chiUp > 0 && chiUp < 9);
    }

    // 入力中サジェスト（INPUTTING）でも "あるふぁ" / "しぐま" / "ぎりしゃ" にギリシア文字が含まれる
    {
        session.reset();
        typeRomaji(session, "arufa");
        auto snap = session.snapshot();
        EXPECT_TRUE(findIndex(snap.candidates.items, "α") >= 0);
        EXPECT_TRUE(findIndex(snap.candidates.items, "Α") >= 0);

        session.reset();
        typeRomaji(session, "shiguma");
        snap = session.snapshot();
        EXPECT_TRUE(findIndex(snap.candidates.items, "σ") >= 0);
        EXPECT_TRUE(findIndex(snap.candidates.items, "ς") >= 0);

        session.reset();
        typeRomaji(session, "girisha");
        snap = session.snapshot();
        EXPECT_TRUE(findIndex(snap.candidates.items, "α") >= 0);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

int main() {
    return mokz_test::TestRegistry::runAll();
}
