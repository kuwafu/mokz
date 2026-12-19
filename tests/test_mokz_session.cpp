#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/nlp/single_kanji_dict.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/session/candidate_builder.hpp"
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

bool hasNoDuplicates(const std::vector<std::string>& items) {
    std::unordered_set<std::string> seen;
    for (const auto& item : items) {
        if (!seen.insert(item).second) return false;
    }
    return true;
}

bool buildRichSyntheticModels(const std::filesystem::path& dir) {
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
        // 連文節・基本語
        {"きょう", "今日", 1, 1, 100},
        {"きょう", "京", 1, 1, 600},
        {"は", "は", 2, 2, 50},
        {"いい", "良い", 3, 3, 120},
        {"てんき", "天気", 1, 1, 110},
        {"ぎりしゃ", "ギリシャ", 1, 1, 110},
        {"です", "です", 4, 4, 60},
        {"の", "の", 2, 2, 50},
        {"を", "を", 2, 2, 50},
        {"と", "と", 2, 2, 50},
        {"に", "に", 2, 2, 50},
        {"つくる", "作る", 3, 3, 120},
        {"かんじ", "漢字", 1, 1, 100},
        {"かんじ", "感じ", 1, 1, 200},
        {"かんじ", "幹事", 1, 1, 300},
        // さきか？ -> 先か / あるな。 -> あるな。 / じゃな。 -> じゃな。
        {"さき", "先", 1, 1, 120},
        {"さき", "咲き", 3, 3, 1500},
        {"さき", "崎", 1, 1, 500},
        {"さきか", "サキカ", 1, 1, 9800},
        {"さきか", "先夏", 1, 1, 9500},
        {"か", "か", 2, 2, 80},
        {"ある", "ある", 3, 3, 100},
        {"ある", "有る", 3, 3, 350},
        {"あるな", "アルナ", 1, 1, 9800},
        {"な", "な", 2, 2, 80},
        {"じゃ", "じゃ", 4, 4, 100},
        {"じゃ", "邪", 1, 1, 600},
        {"じゃな", "ジャナ", 1, 1, 9800},
        {"あっしりあ", "アッシリア", 1, 1, 100},
        {"あっしりあ", "あっしりあ", 1, 1, 500},
        {"あっ", "あっ", 1, 1, 120},
        {"しり", "知り", 3, 3, 120},
        {"って", "って", 2, 2, 60},
        {"どこだっけ", "どこだっけ", 1, 1, 120},
        {"？", "？", 7, 7, 50},
        {"。", "。", 7, 7, 50},
    };

    // 1文字目子音 'k' 予測テスト用に 55 語を追加（か・き・く・け・こ）
    const std::vector<std::pair<std::string, std::string>> kWords = {
        {"かさ", "傘"}, {"かいしゃ", "会社"}, {"かいぎ", "会議"}, {"かくにん", "確認"},
        {"かぞく", "家族"}, {"かばん", "鞄"}, {"かみ", "紙"}, {"からい", "辛い"},
        {"かわ", "川"}, {"かんがえ", "考え"}, {"かんきょう", "環境"}, {"かんたん", "簡単"},
        {"きかい", "機会"}, {"きせつ", "季節"}, {"きぶん", "気分"}, {"きぼう", "希望"},
        {"きまり", "決まり"}, {"きもち", "気持ち"}, {"きゃく", "客"}, {"きゅう", "急"},
        {"きょうかい", "教会"}, {"きょうしつ", "教室"}, {"きょく", "曲"}, {"きれい", "綺麗"},
        {"くうき", "空気"}, {"くすり", "薬"}, {"くだもの", "果物"}, {"くつ", "靴"},
        {"くに", "国"}, {"くもり", "曇り"}, {"くらい", "暗い"}, {"くるま", "車"},
        {"くろう", "苦労"}, {"くんれん", "訓練"}, {"けいかく", "計画"}, {"けいけん", "経験"},
        {"けいたい", "携帯"}, {"けっこん", "結婚"}, {"けっか", "結果"}, {"けむり", "煙"},
        {"けんこう", "健康"}, {"けんさく", "検索"}, {"けんしゅう", "研修"}, {"けんとう", "検討"},
        {"こえ", "声"}, {"こころ", "心"}, {"こたえ", "答え"}, {"ことば", "言葉"},
        {"こども", "子供"}, {"こまかい", "細かい"}, {"こめ", "米"}, {"これら", "これら"},
        {"こんかい", "今回"}, {"こんご", "今後"}, {"こんしゅう", "今週"},
    };
    int kCost = 150;
    for (const auto& [y, w] : kWords) {
        entries.push_back({y, w, 1, 1, static_cast<int16_t>(kCost)});
        kCost += 10;
    }

    // 単漢字・単語の辞書大放出テスト用に "こう" へ 180 件のエントリを追加（うち重複表記も含める）
    for (int i = 0; i < 180; ++i) {
        entries.push_back({
            "こう",
            "候" + std::to_string(i),
            1, 1,
            static_cast<int16_t>(200 + i)
        });
    }
    entries.push_back({"こう", "候0", 2, 2, 999}); // 意図的重複エントリ

    marisa::Keyset keyset;
    for (const auto& e : entries) {
        keyset.push_back(e.yomi.c_str(), e.yomi.size());
    }
    marisa::Trie trie;
    trie.build(keyset);

    const auto tmpMarisa = dir / "_tmp_rich.marisa";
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
    dhdr.version            = 1;
    dhdr.marisa_size        = static_cast<uint32_t>(marisaBytes.size());
    dhdr.marisa_offset      = 64;
    const uint64_t tokOffPos = hp_ime::align64(dhdr.marisa_offset + dhdr.marisa_size);
    const uint64_t tokOffLen = tokenOffsets.size() * sizeof(uint32_t);
    dhdr.token_table_offset = hp_ime::align64(tokOffPos + tokOffLen);
    dhdr.token_count        = static_cast<uint32_t>(tokens.size());
    dhdr.token_stride       = sizeof(hp_ime::WordToken);
    dhdr.string_pool_offset = hp_ime::align64(dhdr.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
    dhdr.string_pool_size   = static_cast<uint32_t>(stringPool.size());
    dhdr.pos_count          = kPosCount;
    dhdr.pos_matrix_offset  = hp_ime::align64(dhdr.string_pool_offset + dhdr.string_pool_size);
    const uint64_t dictSize = hp_ime::align64(dhdr.pos_matrix_offset + posMatrix.size() * sizeof(int16_t));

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

} // namespace

MOKZ_TEST(SessionInputtingAndFnAndTabFlow) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_session_nodict";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    mokz::EngineRuntime runtime;
    runtime.initHistoryOnly(tmpDir);
    runtime.history().recordCommit("にほんご", "日本語");

    mokz::MokzSession session(runtime);

    // 1. ローマ字入力 -> ひらがな化 + サジェスト候補表示
    mokz::SessionOutput out;
    for (char c : std::string("nihongo")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.consumed);
    }
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("にほんご"));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_FALSE(out.candidates.items.empty());
    EXPECT_EQ(out.candidates.items[0], std::string("日本語"));

    // 2. Tab -> 予測候補選択（CONVERT_STAGE1：自動文節変換には移行しない）-> Enter で確定
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_EQ(joinPreedit(out), std::string("日本語"));
    EXPECT_EQ(out.candidates.selectedIndex, 0);

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.committedText, std::string("日本語"));
    EXPECT_FALSE(out.hasComposition);

    // 3. F7 (カタカナ) -> F6 (ひらがな) -> Enter 確定
    for (char c : std::string("tesuto")) {
        out = session.handleKeyEvent(asciiKey(c));
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::F7));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("テスト"));
    EXPECT_FALSE(out.candidates.visible);

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::F6));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(joinPreedit(out), std::string("てすと"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_EQ(out.committedText, std::string("てすと"));

    // 4. Shift + 大文字リテラル入力 + Escape キャンセル
    out = session.handleKeyEvent(asciiKey('A', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(joinPreedit(out), std::string("A"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape));
    EXPECT_TRUE(out.consumed);
    EXPECT_FALSE(out.hasComposition);

    // 5. 空状態での Escape / BackSpace は非消費 (ホストアプリへ通過)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape));
    EXPECT_FALSE(out.consumed);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_FALSE(out.consumed);

    // 6. Deactivate 時の自動確定
    for (char c : std::string("ai")) session.handleKeyEvent(asciiKey(c));
    out = session.commitOnDeactivate();
    EXPECT_EQ(out.committedText, std::string("あい"));
    EXPECT_FALSE(out.hasComposition);

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(SessionWithRealDictionaryIfAvailable) {
    const auto dataDir = mokz::platform::defaultSystemDataDir();
    std::error_code ec;
    if (!std::filesystem::exists(dataDir / "dict.bin", ec) ||
        !std::filesystem::exists(dataDir / "kenlm.binary", ec) ||
        !std::filesystem::exists(dataDir / "reranker.bin", ec)) {
        return; // モデル未配置環境ではスキップ
    }

    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_session_dict";
    std::filesystem::remove_all(tmpDir, ec);

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(dataDir, tmpDir));

    mokz::MokzSession session(runtime);
    mokz::SessionOutput out;
    for (char c : std::string("kyouhaiitenkidesu")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.consumed);
    }

    // Space (1回目) -> フェーズ 2: 一括変換 (CONVERT_STAGE2・候補窓非表示)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.preeditSegments.empty());
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.empty());

    // Space (2回目) -> フェーズ 3: 個別変換 (候補窓表示・末尾スタートキャレット)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_FALSE(out.candidates.items.empty());

    // Shift + Right で文節伸縮してもクラッシュせず有効な preedit が返る
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_FALSE(joinPreedit(out).empty());

    // 変換状態での確定前 Backspace -> 表示中の変換結果の末尾1文字を削除して即確定しコンポジション終了（実辞書）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_TRUE(out.consumed);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(out.committedText.empty());
    EXPECT_FALSE(out.hasComposition);
    EXPECT_TRUE(joinPreedit(out).empty());

    // 実辞書での「さきか？→先か」「あるな。→あるな。」「じゃな。→じゃな。」回帰テスト
    auto checkConv = [&](const std::string& keys, const std::string& expectedPrefix) {
        for (char c : keys) {
            out = session.handleKeyEvent(asciiKey(c));
            EXPECT_TRUE(out.consumed);
        }
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        const std::string joined = joinPreedit(out);
        EXPECT_TRUE(joined.rfind(expectedPrefix, 0) == 0);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(out.consumed);
    };
    checkConv("sakika?", "先か");
    checkConv("aruna.", "あるな。");
    checkConv("jana.", "じゃな。");

    // 実辞書での 1文字目子音 'k' 予測 (40件以上) テスト
    out = session.handleKeyEvent(asciiKey('k'));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.size() >= 40);
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    out = session.reset();

    // 実辞書での単漢字枠分離・展開テスト (Issue #15 準拠)
    for (char c : std::string("kou")) {
        out = session.handleKeyEvent(asciiKey(c));
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    // 2回目 Space で候補リスト展開
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_FALSE(out.candidates.items.empty());
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    if (out.candidates.items.back() == std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel)) {
        const int triggerIdx = static_cast<int>(out.candidates.items.size()) - 1;
        while (out.candidates.selectedIndex != triggerIdx) {
            out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        }
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(out.candidates.items.size() >= 100);
        EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    }
    (void)session.reset();

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(RegressionSakiKaAruNaJaNaAndPunctuationSplit) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_synth_regression";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);

    // 1. さきか？ -> 先か + ？
    for (char c : std::string("sakika?")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.empty());
    EXPECT_EQ(out.preeditSegments.size(), size_t{2});
    EXPECT_EQ(out.preeditSegments[0].text, std::string("先か"));
    EXPECT_EQ(out.preeditSegments[1].text, std::string("？"));
    // 2回目 Space で状態 γ 突入:
    // 状態 β で選択していた文節 0 ("先か") の候補リストが展開され、
    // 縦棒キャレット位置 (charPos / preeditCursorByte) はコンポジション全体末尾になることを検証
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    {
        const std::string fullPre = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(fullPre)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(fullPre.size()));
    }
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    EXPECT_EQ(out.candidates.items[0], std::string("先か"));
    // 全文候補と単一文節候補の混在が廃止されていること（アクティブ文節候補に「先か？」が混ざらない）
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "先か？") ==
                out.candidates.items.end());
    // Issue #29: γ (1列リスト) で Right -> Enter を挟まず選択候補を反映してポップを閉じ、
    // 隣の文節 1 ("？") へ直接移行 (γ -> β、縦棒はコンポジション全体末尾を維持)
    const std::string chosenSeg0Word = out.preeditSegments[0].text;
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[0].text, chosenSeg0Word);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    // β で Left -> 文節 0 へ戻り、縦棒はコンポジション全体末尾を維持
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].text, chosenSeg0Word);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    // β で Enter -> 全文確定 (β -> Δ)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_FALSE(out.hasComposition);
    EXPECT_EQ(out.committedText, chosenSeg0Word + "？");

    // 2. あるな。 -> あるな + 。
    for (char c : std::string("aruna.")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("あるな。"));
    EXPECT_EQ(out.preeditSegments.size(), size_t{2});
    EXPECT_EQ(out.preeditSegments[0].text, std::string("あるな"));
    EXPECT_EQ(out.preeditSegments[1].text, std::string("。"));
    (void)session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));

    // 3. じゃな。 -> じゃな + 。
    for (char c : std::string("jana.")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("じゃな。"));
    EXPECT_EQ(out.preeditSegments.size(), size_t{2});
    EXPECT_EQ(out.preeditSegments[0].text, std::string("じゃな"));
    EXPECT_EQ(out.preeditSegments[1].text, std::string("。"));
    (void)session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(CaretSegmentSeparationSpaceAndTabAndRightEndEdit) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_synth_edit";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    runtime.history().recordCommit("かんじ", "漢字");

    mokz::MokzSession session(runtime);

    // 1. 1回目の Space でフェーズ 2（一括変換フェーズ: 候補窓なし・文節単位選択・先頭文節強調）
    for (char c : std::string("kyouhaiitenki")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.empty());
    EXPECT_FALSE(session.isCharCaretMode());
    EXPECT_EQ(out.preeditSegments.size(), size_t{3});
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditSegments[1].text, std::string("良い"));
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.preeditSegments[2].text, std::string("天気"));
    EXPECT_EQ(out.preeditSegments[2].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    // 状態 β の縦棒は常にコンポジション全体末尾 ("今日は良い天気": 7文字 / 21バイト)
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);

    // 2. 状態 β 中の → / ← は文節単位の選択移動（候補窓非表示のまま、縦棒は全体末尾を維持）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_FALSE(session.isCharCaretMode());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditSegments[2].style, mokz::PreeditStyle::Underline);

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 2);
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);
    EXPECT_EQ(out.preeditSegments[2].style, mokz::PreeditStyle::Highlight);

    // 右端クランプ
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_EQ(out.activeSegmentIndex, 2);

    // ← で文節 2 -> 1 -> 0 へ戻り左端クランプ（縦棒は全体末尾を維持）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.charPos, 7);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.charPos, 7);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_EQ(out.activeSegmentIndex, 0);

    // 3. 2回目の Space で状態 γ（個別変換・候補窓表示）へ移行:
    //    文節 0 の候補リスト＆強調を維持し、縦棒キャレットはコンポジション全体末尾へ同期される
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_TRUE(session.isCharCaretMode());
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "今日は良い天気") ==
                out.candidates.items.end());
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    {
        const std::string fullPre = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(fullPre)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(fullPre.size()));
    }
    // Up で文節 0 の 1 番目候補（「今日は」）へ戻した際も全体末尾 (7文字 / 21バイト) へ同期
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Up));
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
    EXPECT_EQ(out.preeditSegments[1].text, std::string("良い"));
    EXPECT_EQ(out.preeditSegments[2].text, std::string("天気"));
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);

    // Issue #29: γ (1列リスト) 中の Right は Enter を挟まず選択候補を反映してポップを閉じ、
    // 隣の文節 1 へ直接移行 (γ -> β、縦棒はコンポジション全体末尾を維持)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);

    // β で Left -> 文節 0 へ戻る（縦棒は全体末尾を維持）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.charPos, 7);

    // 3b. Shift + → / Shift + ← で文節境界を手動伸縮しても全体末尾にキャレットが再同期される
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(joinPreedit(out))));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(joinPreedit(out))));

    // 4. 変換状態（β）から確定せず新文字を入力 ->
    //    現在変換中のテキスト（「今日は良い天気」）をその場で強制確定（committedText）し、
    //    新しい文字（'d'）から新規の未確定入力（α）を開始すること
    out = session.handleKeyEvent(asciiKey('d'));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(out.committedText, std::string("今日は良い天気"));
    EXPECT_EQ(joinPreedit(out), std::string("d"));
    EXPECT_EQ(out.charPos, 1);
    EXPECT_EQ(out.preeditCursorByte, 1);

    for (char c : std::string("esu")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_TRUE(out.committedText.empty());
    }
    EXPECT_EQ(joinPreedit(out), std::string("です"));
    EXPECT_EQ(out.charPos, 2);
    EXPECT_TRUE(out.candidates.visible);

    // 5. Issue #28: β で BackSpace -> α へ戻らず確定もせず状態 β を保持したまま末尾 1 文字を削除（「で」、charPos=1）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(out.candidates.selectedIndex, 0);
    EXPECT_EQ(joinPreedit(out), std::string("です"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("で"));
    EXPECT_EQ(out.charPos, 1);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    (void)session.reset();

    // 6. Tab / ↓ は予測候補選択（CONVERT_STAGE1）のみ行い、1回目の Space のみが自動文節変換を開始すること
    for (char c : std::string("kyouhaii")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_EQ(out.candidates.selectedIndex, 0);
    // 2回目の Tab で予測リスト内を移動（CONVERT_STAGE2 には移行しない）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    if (out.candidates.items.size() > 1) {
        EXPECT_EQ(out.candidates.selectedIndex, 1);
    }

    // Space を押して初めて自動文節区切り変換（状態 β）へ移行、縦棒はコンポジション全体末尾 ("今日は良い": 5文字 / 15バイト)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.preeditSegments.size(), size_t{2});
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditSegments[1].text, std::string("良い"));
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.candidates.selectedIndex, 0);
    EXPECT_EQ(out.charPos, 5);
    EXPECT_EQ(out.preeditCursorByte, 15);

    // 状態 β では Right 1 回で文節 1（「良い」）へ移動し、縦棒はコンポジション全体末尾 (5文字 / 15バイト) を維持
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.charPos, 5);
    EXPECT_EQ(out.preeditCursorByte, 15);

    (void)session.reset();

    // 7. Issue #3 仕様訂正（強制確定ルール）回帰:
    //    (a) 「あっしりあ」で予測候補（アッシリア）を選択後、確定せず 't' を入力 ->
    //        「アッシリア」がその場で committedText として強制確定し、
    //        新規プリエディット "t" から INPUTTING 状態が開始すること
    for (char c : std::string("asshiria")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_EQ(out.candidates.selectedIndex, 0);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリア"));

    out = session.handleKeyEvent(asciiKey('t'));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.committedText, std::string("アッシリア"));
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("t"));
    EXPECT_EQ(out.charPos, 1);
    EXPECT_EQ(out.preeditCursorByte, 1);

    for (char c : std::string("tedokodakke?")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_TRUE(out.committedText.empty());
    }
    EXPECT_EQ(joinPreedit(out), std::string("ってどこだっけ？"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.candidates.selectedIndex, 0);
    EXPECT_FALSE(out.preeditSegments.empty());
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

    // Issue #8: Shift + 大文字入力時は現在変換中のテキストを確定せず未確定のまま保持し、
    // 一時英語入力モード (tempAsciiMode) へ切り替えること
    out = session.handleKeyEvent(asciiKey('A', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_TRUE(out.tempAsciiMode);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(joinPreedit(out), std::string("ってどこだっけ？A"));
    (void)session.reset();

    //    (b) Issue #28: 状態 β での BackSpace は α へ戻さず状態 β を保持したまま末尾 1 文字を削除する（"アッシリ"）
    for (char c : std::string("asshiria")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリア"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリ"));
    EXPECT_EQ(out.charPos, 4);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    (void)session.reset();

    for (char c : std::string("asshiria")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリア"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_EQ(out.committedText, std::string("アッシリ"));
    EXPECT_FALSE(out.hasComposition);
    EXPECT_TRUE(joinPreedit(out).empty());
    EXPECT_FALSE(out.candidates.visible);

    // Issue #28: 複数文節 CONVERT_STAGE2（「今日は良い天気」、文節 0「今日は」選択中）での BackSpace ->
    // α へ巻き戻さず状態 β を保持したまま末尾 1 文字を削除（「今日は良い天」/ charPos == 6）し末尾キャレットを維持
    for (char c : std::string("kyouhaiitenki")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("今日は良い天気"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("今日は良い天"));
    EXPECT_EQ(out.charPos, 6);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    (void)session.reset();

    // 1文字だけの変換状態（CONVERT_STAGE2 / CONVERT_STAGE1）での BackSpace -> 空文字確定でコンポジション終了
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('a')).consumed);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("あ"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_FALSE(out.hasComposition);
    EXPECT_TRUE(joinPreedit(out).empty());

    runtime.history().recordCommit("か", "蚊");
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('k')).consumed);
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('a')).consumed);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_EQ(joinPreedit(out), std::string("蚊"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_FALSE(out.hasComposition);
    EXPECT_TRUE(joinPreedit(out).empty());

    (void)session.reset();
    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(FirstConsonantPredictionAndExactFullDump) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_synth_pred_dump";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    runtime.history().recordCommit("かみ", "紙学習");

    mokz::MokzSession session(runtime);

    // 1. 1文字目子音 'k' のみで 40 件以上（最大 50 件）の予測が返り、学習履歴が最優先されること
    auto out = session.handleKeyEvent(asciiKey('k'));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.size() >= 40);
    EXPECT_TRUE(out.candidates.items.size() <= 50);
    EXPECT_EQ(out.candidates.items[0], std::string("紙学習"));
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));

    // PageDown で多ページング移動可能
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::PageDown));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_EQ(out.candidates.selectedIndex, 9);
    (void)session.reset();

    // 2. Issue #15: 単一単語 "こう" 変換時は通常候補をコンパクトに保ち、末尾に「単漢字...」枠を配置すること
    for (char c : std::string("kou")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.preeditSegments.size(), size_t{1});
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.size() <= 45);
    EXPECT_FALSE(out.candidates.items.empty());
    EXPECT_EQ(out.candidates.items.back(), std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel));
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    // 「単漢字...」を選択確定すると単漢字一覧へ展開されること
    const int triggerIdx = static_cast<int>(out.candidates.items.size()) - 1;
    out = session.selectCandidate(triggerIdx);
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_TRUE(out.candidates.items.size() >= 20);
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    (void)session.reset();

    // 3. 連文節変換時 ("きょうはこう") は辞書大放出を発動させずコンパクトに抑えること
    for (char c : std::string("kyouhakou")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.preeditSegments.size() >= 2);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    // フェーズ 2 では Right 1 回で "こう" 文節（文節1）へ移動 -> Space で候補窓展開
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_EQ(out.activeSegmentIndex, 1);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.size() < 50);
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    (void)session.reset();

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(ShiftUppercaseTempAsciiAndMixedPreeditConversion) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_synth_ascii";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);

    // 1. Issue #8: Shift+G, i, t, Shift+H, u, b -> 一時英語入力モード ("GitHub")、候補非表示
    auto out = session.handleKeyEvent(asciiKey('G', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.tempAsciiMode);
    EXPECT_FALSE(out.candidates.visible);
    for (char c : std::string("it")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.tempAsciiMode);
    }
    out = session.handleKeyEvent(asciiKey('H', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.tempAsciiMode);
    for (char c : std::string("ub")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.tempAsciiMode);
    }
    EXPECT_EQ(joinPreedit(out), std::string("GitHub"));
    EXPECT_TRUE(out.tempAsciiMode);

    // 記号 / Left・Right 移動は確定まで一時英数モードを維持する
    for (char c : std::string("-v1.2!")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.tempAsciiMode);
    }
    EXPECT_EQ(joinPreedit(out), std::string("GitHub-v1.2!"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.tempAsciiMode);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.tempAsciiMode);

    // Enter で確定した瞬間に tempAsciiMode が自動解除され日本語入力へ復帰すること
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.committedText, std::string("GitHub-v1.2!"));
    EXPECT_FALSE(out.hasComposition);
    EXPECT_FALSE(out.tempAsciiMode);

    // Issue #24: tempAsciiMode 中の Space 押下時も半角スペース確定にせず、必ず α -> β (CONVERT_STAGE2) へ遷移し tempAsciiMode を解除
    out = session.handleKeyEvent(asciiKey('U', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.tempAsciiMode);
    out = session.handleKeyEvent(asciiKey('I', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.tempAsciiMode);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_FALSE(out.tempAsciiMode);
    EXPECT_EQ(joinPreedit(out), std::string("UI"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.committedText, std::string("UI"));
    EXPECT_FALSE(out.hasComposition);
    EXPECT_FALSE(out.tempAsciiMode);

    // Escape 押下時: 未確定を破棄して tempAsciiMode を解除し日本語へ復帰すること
    out = session.handleKeyEvent(asciiKey('O', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.tempAsciiMode);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape));
    EXPECT_TRUE(out.consumed);
    EXPECT_FALSE(out.hasComposition);
    EXPECT_FALSE(out.tempAsciiMode);

    // 確定直後の小文字入力は即座に日本語ローマ字変換されること
    for (char c : std::string("kyouha")) {
        out = session.handleKeyEvent(asciiKey(c));
    }
    EXPECT_FALSE(out.tempAsciiMode);
    EXPECT_EQ(joinPreedit(out), std::string("きょうは"));

    // 2. 変換中 (CONVERT_STAGE2) から Shift+大文字を入力しても直前の日本語文を確定せず未確定保持すること
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("今日は"));

    out = session.handleKeyEvent(asciiKey('A', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_TRUE(out.tempAsciiMode);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(joinPreedit(out), std::string("今日はA"));

    for (char c : std::string("pple-v2.0!")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.tempAsciiMode);
    }
    EXPECT_EQ(joinPreedit(out), std::string("今日はApple-v2.0!"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_EQ(out.committedText, std::string("今日はApple-v2.0!"));
    EXPECT_FALSE(out.hasComposition);
    EXPECT_FALSE(out.tempAsciiMode);

    // 3. 予測選択中 (CONVERT_STAGE1) からの Shift+大文字も確定せず未確定保持＋英語モード維持
    for (char c : std::string("asshiria")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリア"));

    out = session.handleKeyEvent(asciiKey('E', mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_TRUE(out.tempAsciiMode);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリアE"));

    // BackSpace で一部削除しても空にならない限り tempAsciiMode を維持
    out = session.handleKeyEvent(asciiKey('m'));
    out = session.handleKeyEvent(asciiKey('x'));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.tempAsciiMode);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリアEm"));

    // exitTempAsciiMode()（半角/全角による明示解除）で未確定を保ったまま日本語へ戻れること
    session.exitTempAsciiMode();
    EXPECT_FALSE(session.tempAsciiMode());
    for (char c : std::string("no")) {
        out = session.handleKeyEvent(asciiKey(c));
    }
    EXPECT_EQ(joinPreedit(out), std::string("アッシリアEmの"));
    (void)session.reset();

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Issue5SessionConsecutiveConsonantBackspaceAndIssue7SingleKanji) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_issue5_7";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    mokz::EngineRuntime runtime;
    runtime.initHistoryOnly(tmpDir);
    mokz::MokzSession session(runtime);

    // Issue #5: セッション経由での連続子音 -> BS -> 母音追加で先頭がアルファベット残りしないこと
    // (a) k -> s -> BS -> a => "か"
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('k')).consumed);
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('s')).consumed);
    EXPECT_EQ(joinPreedit(session.snapshot(false)), std::string("ks"));
    EXPECT_TRUE(session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace)).consumed);
    EXPECT_EQ(joinPreedit(session.snapshot(false)), std::string("k"));
    auto out = session.handleKeyEvent(asciiKey('a'));
    EXPECT_EQ(joinPreedit(out), std::string("か"));
    (void)session.reset();

    // (b) y -> i ("yい") -> BS ("y") -> a => "や" (再吸収パス)
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('y')).consumed);
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('i')).consumed);
    EXPECT_EQ(joinPreedit(session.snapshot(false)), std::string("yい"));
    EXPECT_TRUE(session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace)).consumed);
    out = session.handleKeyEvent(asciiKey('a'));
    EXPECT_EQ(joinPreedit(out), std::string("や"));
    (void)session.reset();

    // (c) 母音連続 a -> i -> BS -> k -> a => "あか"
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('a')).consumed);
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('i')).consumed);
    EXPECT_TRUE(session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace)).consumed);
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('k')).consumed);
    out = session.handleKeyEvent(asciiKey('a'));
    EXPECT_EQ(joinPreedit(out), std::string("あか"));
    (void)session.reset();

    // Issue #7: 単漢字変換辞書および変換候補生成（辞書なしモードでも確実に動作すること）
    EXPECT_TRUE(mokz::SingleKanjiDict::readingCount() > 3000);
    const auto aKanji = mokz::SingleKanjiDict::lookup("あ", 10);
    EXPECT_FALSE(aKanji.empty());
    EXPECT_TRUE(std::find(aKanji.begin(), aKanji.end(), "亜") != aKanji.end());
    EXPECT_TRUE(std::find(aKanji.begin(), aKanji.end(), "阿") != aKanji.end());

    // Issue #7 + #15: 送り仮名除外の訓読み語幹 ("ちい" -> "小", "うつく" -> "美") は
    // 通常候補末尾の「単漢字...」枠を展開することで単漢字候補に出ること
    for (char c : std::string("chii")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_FALSE(out.candidates.items.empty());
    EXPECT_EQ(out.candidates.items.back(), std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel));
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "小") ==
                out.candidates.items.end());
    out = session.selectCandidate(static_cast<int>(out.candidates.items.size()) - 1);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "小") !=
                out.candidates.items.end());
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    (void)session.reset();

    for (char c : std::string("utsuku")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_FALSE(out.candidates.items.empty());
    EXPECT_EQ(out.candidates.items.back(), std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel));
    out = session.selectCandidate(static_cast<int>(out.candidates.items.size()) - 1);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "美") !=
                out.candidates.items.end());
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    (void)session.reset();

    // 単漢字変換: "あ" の初期候補はコンパクトで末尾に「単漢字...」、展開後に "亜"・"阿" 等の単漢字が複数返ること
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('a')).consumed);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_FALSE(out.candidates.items.empty());
    EXPECT_EQ(out.candidates.items.back(), std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel));
    EXPECT_TRUE(out.candidates.items.size() < 10);
    out = session.selectCandidate(static_cast<int>(out.candidates.items.size()) - 1);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.candidates.items.size() >= 20);
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "亜") !=
                out.candidates.items.end());
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "阿") !=
                out.candidates.items.end());
    EXPECT_TRUE(hasNoDuplicates(out.candidates.items));
    (void)session.reset();

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(WouldConsumeMatchesHandleKeyEventAndExternalWorkspace) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_would_consume";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    mokz::EngineRuntime runtime;
    runtime.initHistoryOnly(tmpDir);
    runtime.history().recordCommit("にほんご", "日本語");

    const std::vector<mokz::KeyEvent> probeKeys = {
        specialKey(mokz::KeyCode::Unknown),
        asciiKey('a'),
        asciiKey('A', mokz::KeyMod_Shift),
        asciiKey('1'),
        asciiKey('9'),
        asciiKey('1', mokz::KeyMod_Tab),
        asciiKey('9', mokz::KeyMod_Tab),
        asciiKey('d', mokz::KeyMod_Ctrl),
        asciiKey('a', mokz::KeyMod_Ctrl),
        asciiKey('a', mokz::KeyMod_Alt),
        specialKey(mokz::KeyCode::Space),
        specialKey(mokz::KeyCode::Enter),
        specialKey(mokz::KeyCode::Tab),
        specialKey(mokz::KeyCode::Tab, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Escape),
        specialKey(mokz::KeyCode::BackSpace),
        specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Delete),
        specialKey(mokz::KeyCode::Left),
        specialKey(mokz::KeyCode::Right),
        specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Up),
        specialKey(mokz::KeyCode::Down),
        specialKey(mokz::KeyCode::PageUp),
        specialKey(mokz::KeyCode::PageDown),
        specialKey(mokz::KeyCode::F6),
        specialKey(mokz::KeyCode::F7),
    };

    auto verifyState = [&](const std::vector<mokz::KeyEvent>& setup) {
        mokz::EngineWorkspace sharedWs;
        for (const auto& probe : probeKeys) {
            mokz::MokzSession s(runtime, sharedWs);
            for (const auto& ev : setup) (void)s.handleKeyEvent(ev);
            const auto beforeSnap = s.snapshot(false);
            const bool predicted  = s.wouldConsume(probe);
            // wouldConsume は状態を一切変更しない
            const auto afterCheck = s.snapshot(false);
            EXPECT_EQ(beforeSnap.mode, afterCheck.mode);
            EXPECT_EQ(beforeSnap.hasComposition, afterCheck.hasComposition);
            EXPECT_EQ(joinPreedit(beforeSnap), joinPreedit(afterCheck));

            const auto actual = s.handleKeyEvent(probe);
            EXPECT_EQ(predicted, actual.consumed);
        }
    };

    // 1. 空の INPUTTING
    verifyState({});
    // 2. 候補ありの INPUTTING ("にほんご")
    verifyState({asciiKey('n'), asciiKey('i'), asciiKey('h'), asciiKey('o'),
                 asciiKey('n'), asciiKey('g'), asciiKey('o')});
    // 3. CONVERT_STAGE1 (Tab / Down 予測選択)
    verifyState({asciiKey('n'), asciiKey('i'), asciiKey('h'), asciiKey('o'),
                 asciiKey('n'), asciiKey('g'), asciiKey('o'), specialKey(mokz::KeyCode::Tab)});
    verifyState({asciiKey('n'), asciiKey('i'), asciiKey('h'), asciiKey('o'),
                 asciiKey('n'), asciiKey('g'), asciiKey('o'), specialKey(mokz::KeyCode::Down)});
    // 4. CONVERT_STAGE2 (F7)
    verifyState({asciiKey('t'), asciiKey('e'), asciiKey('s'), asciiKey('u'),
                 asciiKey('t'), asciiKey('o'), specialKey(mokz::KeyCode::F7)});
    // 5. tempAsciiMode (Shift+G -> i -> t)
    verifyState({asciiKey('G', mokz::KeyMod_Shift), asciiKey('i'), asciiKey('t')});

    // 6. 合成モデル上の CONVERT_STAGE2 (フェーズ 2: 1x Space 一括変換 / フェーズ 3: 2x Space 個別変換)
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_would_consume_synth";
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));
    {
        mokz::EngineRuntime synthRt;
        EXPECT_TRUE(synthRt.init(synthDir, synthDir / "user"));
        mokz::EngineWorkspace sharedWs;
        const std::vector<std::vector<mokz::KeyEvent>> setups = {
            {
                asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'),
                asciiKey('h'), asciiKey('a'), asciiKey('i'), asciiKey('i'),
                specialKey(mokz::KeyCode::Space)
            },
            {
                asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'),
                asciiKey('h'), asciiKey('a'), asciiKey('i'), asciiKey('i'),
                specialKey(mokz::KeyCode::Space), specialKey(mokz::KeyCode::Space)
            },
        };
        for (const auto& setup : setups) {
            for (const auto& probe : probeKeys) {
                mokz::MokzSession s(synthRt, sharedWs);
                for (const auto& ev : setup) (void)s.handleKeyEvent(ev);
                const auto beforeSnap = s.snapshot(false);
                const bool predicted  = s.wouldConsume(probe);
                const auto afterCheck = s.snapshot(false);
                EXPECT_EQ(beforeSnap.mode, afterCheck.mode);
                EXPECT_EQ(beforeSnap.charPos, afterCheck.charPos);
                EXPECT_EQ(joinPreedit(beforeSnap), joinPreedit(afterCheck));
                const auto actual = s.handleKeyEvent(probe);
                EXPECT_EQ(predicted, actual.consumed);
            }
        }
    }
    std::filesystem::remove_all(synthDir, ec);

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(Issue8ShiftUppercasePreservesCompositionAndSwitchesToTempAscii) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue8_temp_ascii";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(rt);

    auto typeStr = [&](std::string_view s) {
        mokz::SessionOutput last;
        for (char c : s) {
            const uint8_t mods = (c >= 'A' && c <= 'Z') ? mokz::KeyMod_Shift : mokz::KeyMod_None;
            last = session.handleKeyEvent(asciiKey(c, mods));
        }
        return last;
    };

    // 1. 入力開始時 (hasComposition == false) から Shift+A -> 未確定のまま一時英語入力へ移行、Enter 確定で自動復帰
    {
        session.reset();
        auto out = session.handleKeyEvent(asciiKey('A', mokz::KeyMod_Shift));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("A"));

        out = typeStr("pple");
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("Apple"));

        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(out.consumed);
        EXPECT_FALSE(out.hasComposition);
        EXPECT_FALSE(out.tempAsciiMode);
        EXPECT_EQ(out.committedText, std::string("Apple"));

        // 確定後は自動で日本語入力へ戻っていること
        out = session.handleKeyEvent(asciiKey('a'));
        EXPECT_FALSE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("あ"));
    }

    // 2. INPUTTING 中 (未確定かなあり) に Shift+A -> 前のかなを確定せず保持したまま一時英語入力へ移行
    {
        session.reset();
        (void)typeStr("kyouha");
        auto out = session.handleKeyEvent(asciiKey('G', mokz::KeyMod_Shift));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("きょうはG"));

        out = typeStr("itHub");
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("きょうはGitHub"));

        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("きょうはGitHub"));
        EXPECT_FALSE(out.tempAsciiMode);
    }

    // 3. CONVERT_STAGE2 中 (連文節変換中) に Shift+A -> 変換中の文を誤確定せず未確定保持＋一時英語入力へ移行
    {
        session.reset();
        (void)typeStr("kyouhaiitenkidesu");
        auto conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        const std::string beforeText = joinPreedit(conv);
        EXPECT_FALSE(beforeText.empty());

        auto out = session.handleKeyEvent(asciiKey('W', mokz::KeyMod_Shift));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty()); // 誤確定されないこと
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), beforeText + "W");

        out = typeStr("indows");
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), beforeText + "Windows");

        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, beforeText + "Windows");
        EXPECT_FALSE(out.tempAsciiMode);
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Issue14BareDigitInputsNumberAndTabDigitSelectsCandidate) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue14_tab_digit";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    rt.history().recordCommit("にほんご", "日本語");
    rt.history().recordCommit("にほんご", "ニホンゴ");
    mokz::MokzSession session(rt);

    auto typeStr = [&](std::string_view s) {
        mokz::SessionOutput last;
        for (char c : s) {
            last = session.handleKeyEvent(asciiKey(c));
        }
        return last;
    };

    // 1. INPUTTING（予測候補表示中）で単体数字 '1' を押しても候補選択にならず数字 '1' が入力されること
    {
        session.reset();
        auto out = typeStr("nihongo");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.candidates.items.size() >= 2);

        out = session.handleKeyEvent(asciiKey('1'));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("にほんご1"));
    }

    // 2. INPUTTING（予測候補表示中）で Tab+2 同時押し -> 候補2番目を選択確定すること
    {
        session.reset();
        auto out = typeStr("nihongo");
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.candidates.items.size() >= 2);
        const std::string expectedCand2 = out.candidates.items[1];

        out = session.handleKeyEvent(asciiKey('2', mokz::KeyMod_Tab));
        EXPECT_TRUE(out.consumed);
        EXPECT_FALSE(out.hasComposition);
        EXPECT_EQ(out.committedText, expectedCand2);
    }

    // 3. CONVERT_STAGE1 で単体数字 '2' は候補選択せず、現在選択中候補を確定＋新規 '2' を入力すること
    {
        session.reset();
        (void)typeStr("nihongo");
        auto st1 = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
        EXPECT_EQ(st1.mode, mokz::ImeMode::CONVERT_STAGE1);
        const std::string firstCand = st1.candidates.items[0];

        auto out = session.handleKeyEvent(asciiKey('2'));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.committedText, firstCand);
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("2"));
    }

    // 4. CONVERT_STAGE1 で Tab+2 は 2番目の候補を直接確定し、範囲外 Tab+9 は数字を漏らさず消費のみ
    {
        session.reset();
        (void)typeStr("nihongo");
        auto st1 = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
        EXPECT_EQ(st1.mode, mokz::ImeMode::CONVERT_STAGE1);
        const std::string cand2 = st1.candidates.items[1];

        if (st1.candidates.items.size() < 9) {
            auto noop = session.handleKeyEvent(asciiKey('9', mokz::KeyMod_Tab));
            EXPECT_TRUE(noop.consumed);
            EXPECT_TRUE(noop.committedText.empty());
            EXPECT_EQ(noop.mode, mokz::ImeMode::CONVERT_STAGE1);
        }

        auto out = session.handleKeyEvent(asciiKey('2', mokz::KeyMod_Tab));
        EXPECT_TRUE(out.consumed);
        EXPECT_FALSE(out.hasComposition);
        EXPECT_EQ(out.committedText, cand2);
    }

    // 5. CONVERT_STAGE2 で単体数字 '1' は候補選択せず、現在の変換文字列を確定して '1' を入力開始すること
    {
        session.reset();
        (void)typeStr("kyouha");
        auto conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(conv.candidates.visible);
        const std::string convText = joinPreedit(conv);

        auto out = session.handleKeyEvent(asciiKey('1'));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.committedText, convText);
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("1"));
    }

    // 6. Issue #25: 状態 γ で Tab+2 同時押し -> 2番目候補を選択（γ -> γ、縦棒同期）、Enter (γ->β) + Enter (β->Δ) で確定
    {
        session.reset();
        (void)typeStr("kyouha");
        auto conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(conv.candidates.visible);
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(conv.candidates.visible);
        EXPECT_TRUE(conv.candidates.items.size() >= 2);
        const std::string cand2 = conv.candidates.items[1];

        auto out = session.handleKeyEvent(asciiKey('2', mokz::KeyMod_Tab));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.candidates.selectedIndex, 1);
        EXPECT_EQ(joinPreedit(out), cand2);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(cand2)));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_EQ(out.committedText, cand2);
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Issue15SingleKanjiSlotSeparatedAndExpandedOnSelection) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue15_single_kanji";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(rt);

    // 1. "あ" 変換: 初回 Space (フェーズ 2) -> 2回目 Space (フェーズ 3) で通常候補末尾に「単漢字...」が入り、
    //    そこへカーソル移動してもプリエディットに「単漢字...」が入らないこと
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('a')).consumed);
    auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_FALSE(out.candidates.items.empty());
    EXPECT_EQ(out.candidates.items.back(), std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel));
    const int triggerIdx = static_cast<int>(out.candidates.items.size()) - 1;

    // Space で末尾の「単漢字...」枠まで移動
    while (out.candidates.selectedIndex != triggerIdx) {
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    }
    EXPECT_EQ(out.candidates.selectedIndex, triggerIdx);
    EXPECT_TRUE(joinPreedit(out) != std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel));

    // Enter で「単漢字...」枠を決定 -> 確定せず単漢字一覧へ展開されること
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(out.candidates.selectedIndex, 0);
    EXPECT_TRUE(out.candidates.items.size() >= 20);
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "亜") !=
                out.candidates.items.end());
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(),
                          mokz::CandidateBuilder::kSingleKanjiTriggerLabel) ==
                out.candidates.items.end());

    // Escape で単漢字展開から通常候補リストへ戻れること
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(out.candidates.items.back(), std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel));

    // Tab+番号で「単漢字...」枠を選んでも単漢字展開が発動すること
    if (triggerIdx < 9) {
        const char digit = static_cast<char>('1' + triggerIdx);
        out = session.handleKeyEvent(asciiKey(digit, mokz::KeyMod_Tab));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(out.candidates.items.size() >= 20);

        // 展開された単漢字一覧から Tab+1 で単漢字を選択 (γ->γ) -> Enter (γ->β) -> Enter (β->Δ) で確定できること
        const std::string firstSingleKanji = out.candidates.items[0];
        out = session.handleKeyEvent(asciiKey('1', mokz::KeyMod_Tab));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_EQ(joinPreedit(out), firstSingleKanji);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_EQ(out.committedText, firstSingleKanji);
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Issue15GridLeftRightColumnNavigationMatchesLayout) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue15_grid_lr";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(rt);

    auto expectedGridExpanded = [](const mokz::SessionOutput& out) {
        const int n = static_cast<int>(out.candidates.items.size());
        if (!out.candidates.visible || n <= mokz::MokzSession::CANDIDATE_PAGE_SIZE) {
            return false;
        }
        return out.singleKanjiExpanded ||
               (out.candidates.selectedIndex >= mokz::MokzSession::CANDIDATE_PAGE_SIZE);
    };

    // 1. 「単漢字...」展開中: selectedIndex == 0 から即座にグリッド列移動が有効、
    //    Right (+9) / Left (-9) および先頭・末尾クランプが動作すること
    {
        session.reset();
        EXPECT_TRUE(session.handleKeyEvent(asciiKey('a')).consumed);
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_FALSE(out.singleKanjiExpanded);
        EXPECT_EQ(session.isGridColumnNavigationActive(), expectedGridExpanded(out));

        // 末尾の「単漢字...」を展開
        const int triggerIdx = static_cast<int>(out.candidates.items.size()) - 1;
        out = session.selectCandidate(triggerIdx);
        EXPECT_TRUE(out.singleKanjiExpanded);
        EXPECT_EQ(out.candidates.selectedIndex, 0);
        const int total = static_cast<int>(out.candidates.items.size());
        EXPECT_TRUE(total >= 20);
        EXPECT_TRUE(session.isGridColumnNavigationActive());
        EXPECT_EQ(session.isGridColumnNavigationActive(), expectedGridExpanded(out));

        // Issue #29: 状態 γ の単漢字グリッド表示中:
        // グリッド内では Right (+9) / Left (-9) で列移動し (γ -> γ)、
        // ページ跨ぎは PageDown / PageUp で行い、左端列での Left / 右端列での Right は選択候補を反映して β へ移行する
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.singleKanjiExpanded);
        EXPECT_EQ(out.candidates.selectedIndex, 9);
        EXPECT_EQ(joinPreedit(out), out.candidates.items[9]);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.singleKanjiExpanded);
        EXPECT_EQ(out.candidates.selectedIndex, 18);
        EXPECT_EQ(joinPreedit(out), out.candidates.items[18]);

        // PageDown / PageUp でグリッドページを跨ぎ、グリッド内列移動が継続できること
        if (total > 38) {
            out = session.handleKeyEvent(specialKey(mokz::KeyCode::Down));     // 19 (col 2, row 1)
            out = session.handleKeyEvent(specialKey(mokz::KeyCode::Down));     // 20 (col 2, row 2)
            EXPECT_EQ(out.candidates.selectedIndex, 20);
            out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));    // 29 (page 0, col 3, row 2)
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_EQ(out.candidates.selectedIndex, 29);
            out = session.handleKeyEvent(specialKey(mokz::KeyCode::PageDown)); // 38 (page 1, col 0, row 2)
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.singleKanjiExpanded);
            EXPECT_EQ(out.candidates.selectedIndex, 38);
            EXPECT_EQ(joinPreedit(out), out.candidates.items[38]);
            out = session.handleKeyEvent(specialKey(mokz::KeyCode::PageUp));   // 29 (page 0, col 3, row 2)
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.singleKanjiExpanded);
            EXPECT_EQ(out.candidates.selectedIndex, 29);
            EXPECT_EQ(joinPreedit(out), out.candidates.items[29]);
        }

        // 左端列 (col 0) まで Left で戻れること
        while (out.candidates.visible && (out.candidates.selectedIndex % 36) >= 9) {
            out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        }
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.singleKanjiExpanded);
        EXPECT_TRUE((out.candidates.selectedIndex % 36) < 9);
        const std::string chosenLeftEdge = joinPreedit(out);

        // 左端列 (col 0) での Left -> 選択候補を反映してポップを閉じ β へ直接移行 (γ -> β)
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_FALSE(out.singleKanjiExpanded);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(joinPreedit(out), chosenLeftEdge);
    }

    // 2. 通常変換 (CONVERT_STAGE2, >9件の "こう"):
    //    PageDown で複数列グリッド展開後、グリッド内列移動を行い、右端列 Right / 1列目 Left で β へ直接移行
    {
        session.reset();
        for (char c : std::string("kou")) {
            EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
        }
        auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_FALSE(session.isGridColumnNavigationActive());
        EXPECT_EQ(session.isGridColumnNavigationActive(), expectedGridExpanded(out));

        // 2回目 Space -> γ 突入 (1列目: selectedIndex == 1)
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        const int total = static_cast<int>(out.candidates.items.size());
        EXPECT_TRUE(total >= 20);
        EXPECT_EQ(out.candidates.selectedIndex, 1);
        EXPECT_FALSE(session.isGridColumnNavigationActive());
        EXPECT_EQ(session.isGridColumnNavigationActive(), expectedGridExpanded(out));

        // PageDown で 2列目 (index 10) へ進み複数列グリッド展開
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::PageDown));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.candidates.selectedIndex, 10);
        EXPECT_EQ(joinPreedit(out), out.candidates.items[10]);
        EXPECT_TRUE(session.isGridColumnNavigationActive());
        EXPECT_EQ(session.isGridColumnNavigationActive(), expectedGridExpanded(out));

        // 複数列グリッド中で Right -> 右隣列同行 (19)、Left -> 10 -> 1（グリッド内列移動 γ -> γ）
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.candidates.selectedIndex, 19);
        EXPECT_EQ(joinPreedit(out), out.candidates.items[19]);
        EXPECT_EQ(session.isGridColumnNavigationActive(), expectedGridExpanded(out));

        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.candidates.selectedIndex, 10);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.candidates.selectedIndex, 1);
        EXPECT_FALSE(session.isGridColumnNavigationActive());
        EXPECT_EQ(session.isGridColumnNavigationActive(), expectedGridExpanded(out));

        // 1列表示に戻った状態で Left -> 選択候補を反映してポップを閉じ β へ直接移行 (γ -> β)
        const std::string chosenKou = joinPreedit(out);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(joinPreedit(out), chosenKou);
    }

    // 3. 予測選択 (CONVERT_STAGE1, >9件の 'k'): 2列目以降では Left/Right が列移動（確定せず）、
    //    wouldConsume も一致すること
    {
        session.reset();
        auto out = session.handleKeyEvent(asciiKey('k'));
        EXPECT_TRUE(out.candidates.items.size() >= 40);

        out = session.handleKeyEvent(specialKey(mokz::KeyCode::PageDown));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
        EXPECT_EQ(out.candidates.selectedIndex, 9);
        EXPECT_TRUE(session.isGridColumnNavigationActive());
        EXPECT_TRUE(session.wouldConsume(specialKey(mokz::KeyCode::Right)));
        EXPECT_TRUE(session.wouldConsume(specialKey(mokz::KeyCode::Left)));

        // Right で 9 -> 18（確定されない）
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
        EXPECT_EQ(out.candidates.selectedIndex, 18);

        // Left で 18 -> 9 -> 0
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(out.candidates.selectedIndex, 9);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(out.candidates.selectedIndex, 0);
        EXPECT_FALSE(session.isGridColumnNavigationActive());
        EXPECT_FALSE(session.wouldConsume(specialKey(mokz::KeyCode::Left)));
        EXPECT_TRUE(session.wouldConsume(specialKey(mokz::KeyCode::Right)));
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Issue9ShiftUppercaseAutoEnglishJapaneseBoundary) {
    // 1. EnglishJapaneseSplitter ルールベース単体テスト
    {
        mokz::EnglishJapaneseSplitter::SplitResult res;

        // 明示変換モード (liveTypingMode = false)
        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly("GitHubwotsukau", res, false));
        EXPECT_EQ(res.englishPart, std::string("GitHub"));
        EXPECT_EQ(res.kanaPart, std::string("をつかう"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly("Windowsnosettei", res, false));
        EXPECT_EQ(res.englishPart, std::string("Windows"));
        EXPECT_EQ(res.kanaPart, std::string("のせってい"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly("Applenitsuite", res, false));
        EXPECT_EQ(res.englishPart, std::string("Apple"));
        EXPECT_EQ(res.kanaPart, std::string("について"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly("Windows11nosettei", res, false));
        EXPECT_EQ(res.englishPart, std::string("Windows11"));
        EXPECT_EQ(res.kanaPart, std::string("のせってい"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly("GitHubdesu", res, false));
        EXPECT_EQ(res.englishPart, std::string("GitHub"));
        EXPECT_EQ(res.kanaPart, std::string("です"));

        // ライブ入力モード (liveTypingMode = true): 誤爆しないこと
        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly("GitHubwo", res, true));
        EXPECT_EQ(res.englishPart, std::string("GitHub"));
        EXPECT_EQ(res.kanaPart, std::string("を"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly("GitHubdesu", res, true));
        EXPECT_EQ(res.englishPart, std::string("GitHub"));
        EXPECT_EQ(res.kanaPart, std::string("です"));

        // 純粋な英単語は絶対に分割されないこと
        const std::vector<std::string> pureEnglish = {
            "GitHub", "Apple", "Windows", "Chrome", "Google", "Code", "Mode",
            "Create", "Update", "Delete", "Message", "Firefox", "Python", "Ubuntu"
        };
        for (const auto& w : pureEnglish) {
            EXPECT_FALSE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly(w, res, false));
            EXPECT_FALSE(mokz::EnglishJapaneseSplitter::splitMixedTokenRuleOnly(w, res, true));
        }
    }

    // 2. MokzSession ライブ入力＋Viterbi 変換統合テスト
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue9_en_jp";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(rt);

    auto typeStr = [&](std::string_view s) {
        mokz::SessionOutput last;
        for (char c : s) {
            const uint8_t mods = (c >= 'A' && c <= 'Z') ? mokz::KeyMod_Shift : mokz::KeyMod_None;
            last = session.handleKeyEvent(asciiKey(c, mods));
        }
        return last;
    };

    // (a) Shift+G i t Shift+H u b w o -> "を" 完成時点で自動的に tempAsciiMode を抜けて "GitHubを" へ切替
    {
        session.reset();
        auto out = typeStr("GitHub");
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("GitHub"));

        out = typeStr("wo");
        EXPECT_FALSE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("GitHubを"));

        // 後続の日本語ローマ字入力は通常の日本語入力として継続する
        out = typeStr("kyou");
        EXPECT_FALSE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("GitHubをきょう"));

        // Space で変換すると "GitHub" は英語のまま保持され、日本語部分のみ変換される
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(joinPreedit(out).starts_with("GitHub"));
    }

    // (b) Shift+W i n d o w s n o k y o u -> "のき" 辺りで自動切替され "Windowsのきょう" になる
    {
        session.reset();
        auto out = typeStr("Windows");
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("Windows"));

        out = typeStr("nokyou");
        EXPECT_FALSE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("Windowsのきょう"));
    }

    // (c) ViterbiEngine::convertToSegments 直接呼出でも未分割の混在トークンを日英分離して変換する
    {
        mokz::EngineWorkspace ws;
        auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, "GitHubwotsukau");
        EXPECT_TRUE(segs.size() >= 2);
        EXPECT_EQ(segs[0].word, std::string("GitHub"));
        EXPECT_EQ(segs[0].startChar, 0);
        EXPECT_EQ(segs[0].endChar, 6);
        EXPECT_EQ(segs[1].startChar, 6);
    }

    // (d) Issue #8/#9 回帰: 文頭および未確定文字ありの両方から、kModShift あり／なし／小文字+kModShift の
    //     いずれでも "UI" が一時英語入力として保持され、後続の助詞 "wo" で日本語入力へ自動復帰すること
    {
        auto verifyUiWo = [&](bool withModShift, bool lowercaseAscii, std::string_view prefixRomaji,
                              std::string_view expectedPrefixKana) {
            session.reset();
            if (!prefixRomaji.empty()) {
                (void)typeStr(prefixRomaji);
            }
            const uint8_t mod = withModShift ? mokz::KeyMod_Shift : mokz::KeyMod_None;
            const char chU    = lowercaseAscii ? 'u' : 'U';
            const char chI    = lowercaseAscii ? 'i' : 'I';

            auto out = session.handleKeyEvent(asciiKey(chU, mod));
            EXPECT_TRUE(out.consumed);
            EXPECT_TRUE(out.hasComposition);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_TRUE(out.tempAsciiMode);
            EXPECT_EQ(joinPreedit(out), std::string(expectedPrefixKana) + "U");

            out = session.handleKeyEvent(asciiKey(chI, mod));
            EXPECT_TRUE(out.consumed);
            EXPECT_TRUE(out.tempAsciiMode);
            EXPECT_EQ(joinPreedit(out), std::string(expectedPrefixKana) + "UI");

            out = session.handleKeyEvent(asciiKey('w'));
            EXPECT_TRUE(out.consumed);
            EXPECT_TRUE(out.tempAsciiMode);
            EXPECT_EQ(joinPreedit(out), std::string(expectedPrefixKana) + "UIw");

            out = session.handleKeyEvent(asciiKey('o'));
            EXPECT_TRUE(out.consumed);
            EXPECT_FALSE(out.tempAsciiMode);
            EXPECT_EQ(joinPreedit(out), std::string(expectedPrefixKana) + "UIを");
        };

        // 文頭（空状態）から: kModShift あり / なし / 小文字+kModShift
        verifyUiWo(/*withModShift=*/true, /*lowercaseAscii=*/false, "", "");
        verifyUiWo(/*withModShift=*/false, /*lowercaseAscii=*/false, "", "");
        verifyUiWo(/*withModShift=*/true, /*lowercaseAscii=*/true, "", "");
        // 未確定かな ("きょうは") がある状態から
        verifyUiWo(/*withModShift=*/true, /*lowercaseAscii=*/false, "kyouha", "きょうは");
        verifyUiWo(/*withModShift=*/false, /*lowercaseAscii=*/false, "kyouha", "きょうは");
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Stage1PureJapaneseHyphenAndRapidCommitRegression) {
    const auto dataDir = mokz::platform::defaultSystemDataDir();
    std::error_code ec;
    if (!std::filesystem::exists(dataDir / "dict.bin", ec) ||
        !std::filesystem::exists(dataDir / "kenlm.binary", ec) ||
        !std::filesystem::exists(dataDir / "reranker.bin", ec)) {
        return; // モデル未配置環境ではスキップ
    }

    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_stage1_regression";
    std::filesystem::remove_all(tmpDir, ec);

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(dataDir, tmpDir));
    mokz::MokzSession session(rt);

    auto typeAndConvert = [&](std::string_view keys, std::string& outPreedit, std::string& outConv1) {
        session.reset();
        mokz::SessionOutput out;
        for (char c : keys) {
            out = session.handleKeyEvent(asciiKey(c));
            EXPECT_TRUE(out.consumed);
            EXPECT_FALSE(out.tempAsciiMode);
        }
        outPreedit = joinPreedit(out);
        out        = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        outConv1 = joinPreedit(out);
        out      = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(out.consumed);
        EXPECT_FALSE(out.hasComposition);
    };

    // 1. ハイフン '-' -> 長音 'ー' 変換回帰
    {
        std::string pre, conv1;
        typeAndConvert("de-ta", pre, conv1);
        EXPECT_EQ(pre, std::string("でーた"));
        EXPECT_EQ(conv1, std::string("データ"));

        typeAndConvert("gakushuude-taga", pre, conv1);
        EXPECT_EQ(pre, std::string("がくしゅうでーたが"));
        EXPECT_EQ(conv1, std::string("学習データが"));
    }

    // 2. 一時英字モード (tempAsciiMode == true) では '-' を ASCII のまま維持する
    {
        session.reset();
        auto out = session.handleKeyEvent(asciiKey('G', mokz::KeyMod_Shift));
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.tempAsciiMode);
        for (char c : std::string("it-v1")) {
            out = session.handleKeyEvent(asciiKey(c));
            EXPECT_TRUE(out.consumed);
            EXPECT_TRUE(out.tempAsciiMode);
        }
        EXPECT_EQ(joinPreedit(out), std::string("Git-v1"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("Git-v1"));
        EXPECT_FALSE(out.tempAsciiMode);
    }

    // 3. v1 ベースライン 4 ケース変換品質回帰
    {
        std::string pre, conv1;
        typeAndConvert("gakushuu", pre, conv1);
        EXPECT_EQ(pre, std::string("がくしゅう"));
        EXPECT_EQ(conv1, std::string("学習"));

        typeAndConvert("natteinai", pre, conv1);
        EXPECT_EQ(pre, std::string("なっていない"));
        EXPECT_EQ(conv1, std::string("なっていない"));

        typeAndConvert("nihongo", pre, conv1);
        EXPECT_EQ(pre, std::string("にほんご"));
        EXPECT_EQ(conv1, std::string("日本語"));

        typeAndConvert("ikkatuhenkandekonomamadouiuzyoukyouka", pre, conv1);
        EXPECT_EQ(pre, std::string("いっかつへんかんでこのままどういうじょうきょうか"));
        EXPECT_TRUE(conv1.find("一括変換") != std::string::npos);
        EXPECT_TRUE(conv1.find("状況") != std::string::npos);
    }

    // 4. 連続確定遷移テスト (Enter 確定直後 / 変換中次文字自動確定直後の kyodou -> きょどう -> 挙動)
    {
        // (a) Enter 確定直後
        session.reset();
        mokz::SessionOutput out;
        for (char c : std::string("osorakuda")) {
            out = session.handleKeyEvent(asciiKey(c));
            EXPECT_TRUE(out.consumed);
        }
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.committedText, std::string("おそらくだ"));
        EXPECT_FALSE(out.hasComposition);

        for (char c : std::string("kyodou")) {
            out = session.handleKeyEvent(asciiKey(c));
            EXPECT_TRUE(out.consumed);
        }
        EXPECT_EQ(joinPreedit(out), std::string("きょどう"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(out), std::string("挙動"));

        // (b) 変換中 (CONVERT_STAGE2) のまま次文字 'k' で自動確定し続けて yodou を打鍵
        session.reset();
        for (char c : std::string("osorakuda")) {
            out = session.handleKeyEvent(asciiKey(c));
            EXPECT_TRUE(out.consumed);
        }
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);

        out = session.handleKeyEvent(asciiKey('k'));
        EXPECT_TRUE(out.consumed);
        EXPECT_FALSE(out.committedText.empty());
        EXPECT_TRUE(out.hasComposition);
        EXPECT_EQ(joinPreedit(out), std::string("k"));

        for (char c : std::string("yodou")) {
            out = session.handleKeyEvent(asciiKey(c));
            EXPECT_TRUE(out.consumed);
        }
        EXPECT_EQ(joinPreedit(out), std::string("きょどう"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(out), std::string("挙動"));
    }

    std::filesystem::remove_all(tmpDir, ec);
}

// Issue #23: JSIME（MS-IME）モード IDLE 状態の Space（全角 "\u3000"）と Shift + Space（半角 " "）の出し分け
MOKZ_TEST(Issue18IdleHalfwidthAndFullwidthSpace) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue23_space";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);

    // 1. IDLE 状態の単体 Space -> 全角スペース ("\u3000") を確定出力
    const auto plainSpace = specialKey(mokz::KeyCode::Space);
    EXPECT_TRUE(session.wouldConsume(plainSpace));
    auto out = session.handleKeyEvent(plainSpace);
    EXPECT_TRUE(out.consumed);
    EXPECT_FALSE(out.hasComposition);
    EXPECT_EQ(out.committedText, std::string("\xE3\x80\x80"));
    EXPECT_TRUE(joinPreedit(out).empty());

    // 2. IDLE 状態の Shift + Space -> 半角スペース (" ") を確定出力
    const auto shiftSpace = specialKey(mokz::KeyCode::Space, mokz::KeyMod_Shift);
    EXPECT_TRUE(session.wouldConsume(shiftSpace));
    out = session.handleKeyEvent(shiftSpace);
    EXPECT_TRUE(out.consumed);
    EXPECT_FALSE(out.hasComposition);
    EXPECT_EQ(out.committedText, std::string(" "));
    EXPECT_TRUE(joinPreedit(out).empty());

    // 3. Ctrl + Space / Alt + Space はショートカット透過（非消費）を維持
    const auto ctrlSpace = specialKey(mokz::KeyCode::Space, mokz::KeyMod_Ctrl);
    EXPECT_FALSE(session.wouldConsume(ctrlSpace));
    out = session.handleKeyEvent(ctrlSpace);
    EXPECT_FALSE(out.consumed);
    EXPECT_TRUE(out.committedText.empty());

    const auto altSpace = specialKey(mokz::KeyCode::Space, mokz::KeyMod_Alt);
    EXPECT_FALSE(session.wouldConsume(altSpace));
    out = session.handleKeyEvent(altSpace);
    EXPECT_FALSE(out.consumed);
    EXPECT_TRUE(out.committedText.empty());

    // 4. IDLE スペース確定直後に日本語入力を再開しても通常通りひらがな入力・変換できること
    for (char c : std::string_view("nihongo")) {
        (void)session.handleKeyEvent(asciiKey(c));
    }
    auto convOut = session.handleKeyEvent(plainSpace);
    EXPECT_TRUE(convOut.consumed);
    EXPECT_EQ(convOut.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_TRUE(convOut.hasComposition);

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #17: 英単語混在時の句読点判定修正（前後英数字挟み込みのみ半角 . / , 保持）
MOKZ_TEST(Issue17MixedEnglishPunctuationAndEnclosedAscii) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue17_punct";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    {
        namespace fs = std::filesystem;
        fs::path cur = fs::current_path(ec);
        for (int depth = 0; depth < 6; ++depth) {
            fs::path enDict = cur / "dict_tools" / "en_dict.bin";
            if (fs::is_regular_file(enDict, ec)) {
                (void)runtime.loadEnDict(enDict);
                break;
            }
            if (!cur.has_parent_path() || cur == cur.parent_path()) break;
            cur = cur.parent_path();
        }
    }
    mokz::MokzSession session(runtime);

    auto typeRaw = [&](std::string_view keys) {
        mokz::SessionOutput last;
        for (char c : keys) {
            const uint8_t mod = (c >= 'A' && c <= 'Z') ? mokz::KeyMod_Shift : mokz::KeyMod_None;
            const auto ev = asciiKey(c, mod);
            EXPECT_EQ(session.wouldConsume(ev), true);
            last = session.handleKeyEvent(ev);
            EXPECT_TRUE(last.consumed);
        }
        return last;
    };

    // 1. 前後が英数字で挟まれるケース: v2.0.0 / 3.14 / foo.bar / 1,000 は半角 . / , を保持
    {
        session.reset();
        auto out = typeRaw("v2.0.0");
        EXPECT_EQ(joinPreedit(out), std::string("v2.0.0"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("v2.0.0"));

        session.reset();
        out = typeRaw("3.14");
        EXPECT_EQ(joinPreedit(out), std::string("3.14"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("3.14"));

        session.reset();
        out = typeRaw("foo.bar");
        EXPECT_EQ(joinPreedit(out), std::string("foo.bar"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("foo.bar"));

        session.reset();
        out = typeRaw("1,000");
        EXPECT_EQ(joinPreedit(out), std::string("1,000"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("1,000"));
    }

    // 2. 英単語の後ろに文末・日本語が続くケース: githubni. / Python, / 英単語混在長文は全角 。 / 、
    {
        session.reset();
        auto out = typeRaw("githubni.");
        EXPECT_EQ(joinPreedit(out).ends_with("。"), true);
        EXPECT_EQ(joinPreedit(out).find('.'), std::string::npos);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(out).ends_with("。"), true);
        EXPECT_EQ(joinPreedit(out).find('.'), std::string::npos);

        session.reset();
        out = typeRaw("Python,");
        EXPECT_EQ(joinPreedit(out), std::string("Python、"));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("Python、"));

        // 途中のドットは半角保持しつつ、文末ドットのみ全角 。 になること
        session.reset();
        out = typeRaw("v2.0.0.");
        EXPECT_EQ(joinPreedit(out), std::string("v2.0.0。"));

        // 英単語混在長文: "kyouhagithubwotsukau." の文末が半角 '.' に引きずられず '。' になること
        session.reset();
        out = typeRaw("kyouhagithubwotsukau.");
        EXPECT_EQ(joinPreedit(out).ends_with("。"), true);
        EXPECT_EQ(joinPreedit(out).find('.'), std::string::npos);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(out).ends_with("。"), true);
        EXPECT_EQ(joinPreedit(out).find('.'), std::string::npos);
    }

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #19 精緻化: MS-IME 準拠 3 段階ステート遷移
// フェーズ 1 (INPUTTING) -> フェーズ 2 (初回 Space: 候補窓なし・文節単位選択)
// -> フェーズ 3 (2回目 Space / Down: 候補窓表示・末尾スタート縦棒キャレット＆ 1 文字移動・文節自動追従)
MOKZ_TEST(Issue19ConvertingCharCaretAndAutoSegmentFollow) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue19_caret";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);

    // フェーズ 1 (INPUTTING): 未変換入力中のキャレットは末尾スタート・Left/Right で 1 文字移動
    // "kyouhaiitenki" -> "きょうはよいてんき" (9文字)
    mokz::SessionOutput out;
    for (char c : std::string("kyouhaiitenki")) {
        out = session.handleKeyEvent(asciiKey(c));
        EXPECT_TRUE(out.consumed);
    }
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    const int inpLen = static_cast<int>(mokz::KanaUtils::countUtf8Chars(joinPreedit(out)));
    EXPECT_EQ(inpLen, 9);
    EXPECT_EQ(out.charPos, inpLen);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_EQ(out.charPos, inpLen - 1);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_EQ(out.charPos, inpLen);

    // 状態 β (一括変換: 初回 Space 直後):
    // 候補ウィンドウ非表示・先頭文節 (index = 0) のみ Highlight・縦棒キャレットはコンポジション全体末尾 (7文字 / 21バイト)
    // "kyouhaiitenki" -> ["今日は"(3文字), "良い"(2文字), "天気"(2文字)] (計 7 文字)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.empty());
    EXPECT_FALSE(session.isCharCaretMode());
    EXPECT_EQ(out.preeditSegments.size(), size_t{3});
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.preeditSegments[2].style, mokz::PreeditStyle::Underline);

    // 状態 β 中の単体 Right / Left は文節単位の選択移動 (0 -> 1 -> 2 -> 1 -> 0) で縦棒は全体末尾を維持
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_FALSE(session.isCharCaretMode());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditSegments[2].style, mokz::PreeditStyle::Underline);

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 2);
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);
    EXPECT_EQ(out.preeditSegments[2].style, mokz::PreeditStyle::Highlight);

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);

    // 状態 β 中の Shift+Right / Shift+Left は選択文節の伸縮 (±1 文字) で、候補窓非表示・全体末尾キャレットを維持
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_FALSE(session.isCharCaretMode());
    EXPECT_EQ(out.activeSegmentIndex, 1);

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
    EXPECT_TRUE(out.consumed);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_FALSE(session.isCharCaretMode());
    EXPECT_EQ(out.activeSegmentIndex, 1);

    // 文節 0 へ戻して 2 回目 Space で状態 γ（個別変換）へ移行
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_FALSE(out.candidates.visible);

    // 状態 γ (2回目 Space): 文節 0 の候補リスト展開・縦棒はコンポジション全体末尾
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_FALSE(out.candidates.items.empty());
    EXPECT_TRUE(session.isCharCaretMode());
    EXPECT_EQ(out.preeditSegments.size(), size_t{3});
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.preeditSegments[2].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.candidates.items[0], std::string("今日は"));
    {
        const std::string p3Init = joinPreedit(out);
        const int p3InitChars    = static_cast<int>(mokz::KanaUtils::countUtf8Chars(p3Init));
        EXPECT_EQ(out.charPos, p3InitChars);
        EXPECT_EQ(session.cursorCharPos(), p3InitChars);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(p3Init.size()));
    }

    // 状態 γ 中に Up で候補を差し替え文字列長が変化しても（例: "京は" 2文字 -> "今日は" 3文字）、
    // 文節 0 を維持したまま縦棒キャレットがコンポジション全体末尾 (7文字 / 21バイト) へ再同期されること
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Up));
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(session.cursorCharPos(), 7);
    EXPECT_EQ(out.preeditCursorByte, 21);

    // Issue #29: 状態 γ (1列リスト) で Right -> Enter を挟まず選択候補を反映してポップを閉じ文節 1 へ直接移行 (γ -> β)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_FALSE(session.isCharCaretMode());
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);

    // 状態 β で中間文節 (1) から Down -> γ 突入、縦棒はコンポジション全体末尾へ同期
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Down));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_TRUE(session.isCharCaretMode());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
    {
        const std::string downPre = joinPreedit(out);
        const int downTotalChars  = static_cast<int>(mokz::KanaUtils::countUtf8Chars(downPre));
        EXPECT_EQ(out.charPos, downTotalChars);
        EXPECT_EQ(session.cursorCharPos(), downTotalChars);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(downPre.size()));
    }

    // 状態 γ で Enter -> 選択候補を反映してポップを閉じ β へ戻り (γ -> β)、その後 Left で文節 0 へ移動 (β -> β)
    const std::string chosenSeg1Word = out.preeditSegments[1].text;
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[1].text, chosenSeg1Word);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[1].text, chosenSeg1Word);
    {
        const std::string leftPre = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(leftPre)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(leftPre.size()));
    }

    // Issue #28: 状態 β での BackSpace: α へ戻さず状態 β を保持したまま末尾 1 文字 ('気') を削除し、
    // 縦棒キャレットを全体末尾 (6文字) に維持する (β -> β)
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
    EXPECT_EQ(out.preeditSegments[1].text, chosenSeg1Word);
    EXPECT_EQ(out.preeditSegments[2].text, std::string("天"));
    EXPECT_EQ(out.charPos, 6);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    EXPECT_FALSE(session.isCharCaretMode());

    // 状態 β での Enter (全文確定: β -> Δ)
    session.reset();
    for (char c : std::string("kyouhaiitenki")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(joinPreedit(out), std::string("今日は良い天気"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
    EXPECT_EQ(out.committedText, std::string("今日は良い天気"));
    EXPECT_FALSE(out.hasComposition);

    // Issue #28: 文節 2 ("天気") を選択した状態で BackSpace -> β 保持のまま末尾 1 文字削除 ("今日は良い天", charPos == 6)
    for (char c : std::string("kyouhaiitenki")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_FALSE(out.candidates.visible);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_EQ(out.activeSegmentIndex, 2);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("今日は良い天"));
    EXPECT_EQ(out.charPos, 6);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #20: 英語判定文節の日本語フォールバック候補注入・F6..F8 貫通・英語抑止再変換・#19 キャレット整合
MOKZ_TEST(Issue20EnglishNodeJapaneseFallbackAndFnKeyPenetration) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue20_en_fallback";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    std::filesystem::create_directories(synthDir, ec);

    // 英語ノード (en_dict: made / site, BIO Tagger: mokz / arclight) が 1 位を獲る合成辞書を構築
    {
        struct Entry {
            std::string yomi;
            std::string surface;
            uint16_t lid;
            uint16_t rid;
            int16_t cost;
        };
        const std::vector<Entry> entries = {
            {"きょう", "今日", 1851, 1851, 1800},
            {"は", "は", 376, 376, 1500},
            {"に", "に", 372, 372, 1500},
            {"で", "で", 370, 370, 1500},
            // Issue #21 / #22 の英語名詞限定・統一下方修正下でも英語判定文節フォールバック経路 (Issue #20) を
            // 決定的に再現するため、英語名詞ノード (node / site) に対する合成辞書側の日本語候補コストを高く設定する
            {"ので", "野", 1851, 1851, 11200},
            {"ので", "ので", 372, 372, 17200},
            {"して", "為て", 1851, 1851, 11500},
            {"して", "仕手", 1851, 1851, 11800},
            {"して", "して", 617, 617, 17200},
        };

        marisa::Keyset ks;
        std::map<std::string, std::vector<Entry>> grouped;
        for (const auto& e : entries) grouped[e.yomi].push_back(e);
        for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());
        marisa::Trie trie;
        trie.build(ks);

        const auto tmpTrie = synthDir / "_tmp.marisa";
        trie.save(tmpTrie.string().c_str());
        std::ifstream tif(tmpTrie, std::ios::binary);
        std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)),
                                    std::istreambuf_iterator<char>());
        tif.close();
        std::filesystem::remove(tmpTrie, ec);

        std::vector<uint32_t> tokenOffsets(trie.size() + 1, 0);
        std::vector<hp_ime::WordToken> tokens;
        std::string strPool;
        marisa::Agent ag;
        std::vector<std::vector<Entry>> byId(trie.size());
        for (const auto& [y, vec] : grouped) {
            ag.set_query(y.c_str(), y.size());
            if (trie.lookup(ag)) byId[ag.key().id()] = vec;
        }
        for (size_t id = 0; id < trie.size(); ++id) {
            tokenOffsets[id] = static_cast<uint32_t>(tokens.size());
            for (const auto& e : byId[id]) {
                hp_ime::WordToken wt{};
                wt.string_offset = static_cast<uint32_t>(strPool.size());
                strPool.append(e.surface);
                strPool.push_back('\0');
                wt.left_pos_id  = e.lid;
                wt.right_pos_id = e.rid;
                wt.cost         = e.cost;
                tokens.push_back(wt);
            }
        }
        tokenOffsets[trie.size()] = static_cast<uint32_t>(tokens.size());

        constexpr uint32_t kPosDim = 2672;
        std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 1200);
        for (uint32_t r = 0; r < kPosDim; ++r) {
            posMatrix[static_cast<size_t>(r) * kPosDim + 0] = 0;
        }

        hp_ime::DictHeader dh{};
        std::memcpy(dh.magic, "MYIMEDIC", 8);
        dh.version            = 1;
        dh.marisa_size        = static_cast<uint32_t>(trieBytes.size());
        dh.marisa_offset      = hp_ime::align64(sizeof(hp_ime::DictHeader));
        const uint64_t tokOff = hp_ime::align64(dh.marisa_offset + dh.marisa_size);
        const uint64_t tokBytes = (static_cast<uint64_t>(trie.size()) + 1ULL) * sizeof(uint32_t);
        dh.token_table_offset = hp_ime::align64(tokOff + tokBytes);
        dh.token_count        = static_cast<uint32_t>(tokens.size());
        dh.token_stride       = sizeof(hp_ime::WordToken);
        dh.string_pool_offset = hp_ime::align64(dh.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
        dh.string_pool_size   = static_cast<uint32_t>(strPool.size());
        dh.pos_count          = kPosDim;
        dh.pos_matrix_offset  = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);
        const uint64_t totalSz = dh.pos_matrix_offset + posMatrix.size() * sizeof(int16_t);

        std::vector<char> dictBuf(totalSz, 0);
        std::memcpy(dictBuf.data(), &dh, sizeof(dh));
        std::memcpy(dictBuf.data() + dh.marisa_offset, trieBytes.data(), trieBytes.size());
        std::memcpy(dictBuf.data() + tokOff, tokenOffsets.data(), tokBytes);
        std::memcpy(dictBuf.data() + dh.token_table_offset, tokens.data(), tokens.size() * sizeof(hp_ime::WordToken));
        std::memcpy(dictBuf.data() + dh.string_pool_offset, strPool.data(), strPool.size());
        std::memcpy(dictBuf.data() + dh.pos_matrix_offset, posMatrix.data(), posMatrix.size() * sizeof(int16_t));
        std::ofstream(synthDir / "dict.bin", std::ios::binary | std::ios::trunc)
            .write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));

        hp_ime::KenLM4Header lh{};
        std::memcpy(lh.magic, "MYKENLM4", 8);
        lh.version = 1;
        const uint64_t lmOff = hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
        for (int i = 0; i < 4; ++i) { lh.counts[i] = 0; lh.offsets[i] = lmOff; }
        std::vector<char> lmBuf(lmOff, 0);
        std::memcpy(lmBuf.data(), &lh, sizeof(lh));
        std::ofstream(synthDir / "kenlm.binary", std::ios::binary | std::ios::trunc)
            .write(lmBuf.data(), static_cast<std::streamsize>(lmBuf.size()));

        constexpr uint32_t kVocab = 16;
        auto align64Sz = [](size_t v) { return (v + 63) & ~size_t(63); };
        hp_ime::RerankerHeader rhdr{};
        std::memcpy(rhdr.magic, "MYGRULM1", 8);
        rhdr.version = 1; rhdr.vocab_size = kVocab; rhdr.embed_dim = 64; rhdr.hidden_dim = 128;
        rhdr.num_layers = 2; rhdr.char_map_count = 1; rhdr.char_map_offset = 64; rhdr.weights_offset = 128;
        size_t off = rhdr.weights_offset;
        auto adv = [&](size_t len) { off = align64Sz(off + len); };
        adv(kVocab * 64); adv(kVocab * sizeof(float));
        adv(384 * 64); adv(384 * sizeof(float)); adv(384 * sizeof(float));
        adv(384 * 128); adv(384 * sizeof(float)); adv(384 * sizeof(float));
        adv(384 * 128); adv(384 * sizeof(float)); adv(384 * sizeof(float));
        adv(384 * 128); adv(384 * sizeof(float)); adv(384 * sizeof(float));
        adv(64 * 128); adv(64 * sizeof(float)); adv(64 * sizeof(float));
        adv(kVocab * sizeof(float));
        std::vector<char> rrBuf(off, 0);
        std::memcpy(rrBuf.data(), &rhdr, sizeof(rhdr));
        hp_ime::CharMapEntry cme{0x4ECA, 4, 0};
        std::memcpy(rrBuf.data() + rhdr.char_map_offset, &cme, sizeof(cme));
        std::ofstream(synthDir / "reranker.bin", std::ios::binary | std::ios::trunc)
            .write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    {
        namespace fs = std::filesystem;
        fs::path cur = fs::current_path(ec);
        for (int depth = 0; depth < 6; ++depth) {
            if (fs::is_regular_file(cur / "dict_tools" / "en_dict.bin", ec)) {
                (void)runtime.loadEnDict(cur / "dict_tools" / "en_dict.bin");
            }
            if (fs::is_regular_file(cur / "dict_tools" / "bio_tagger.bin", ec)) {
                (void)runtime.loadBioTagger(cur / "dict_tools" / "bio_tagger.bin");
            }
            if (runtime.stage1().hasEnDict() && runtime.stage1().hasBioTagger()) break;
            if (!cur.has_parent_path() || cur == cur.parent_path()) break;
            cur = cur.parent_path();
        }
    }
    EXPECT_TRUE(runtime.stage1().hasEnDict());
    EXPECT_TRUE(runtime.stage1().hasBioTagger());

    mokz::MokzSession session(runtime);

    auto typeRaw = [&](std::string_view keys) {
        mokz::SessionOutput last;
        for (char c : keys) {
            const uint8_t mod = (c >= 'A' && c <= 'Z') ? mokz::KeyMod_Shift : mokz::KeyMod_None;
            last = session.handleKeyEvent(asciiKey(c, mod));
            EXPECT_TRUE(last.consumed);
        }
        return last;
    };
    auto containsCand = [](const mokz::SessionOutput& o, std::string_view target) {
        return std::find(o.candidates.items.begin(), o.candidates.items.end(), target) !=
               o.candidates.items.end();
    };
    auto findCandIdx = [](const mokz::SessionOutput& o, std::string_view target) -> int {
        for (size_t i = 0; i < o.candidates.items.size(); ++i) {
            if (o.candidates.items[i] == target) return static_cast<int>(i);
        }
        return -1;
    };

    // 1. node -> 英語名詞 "node" 優先状態から、候補リスト経由・F6 押下・英語抑止再変換で「ので」「野」「ノデ」へ復帰
    {
        session.reset();
        (void)typeRaw("node");
        auto conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(conv.candidates.visible);
        EXPECT_EQ(joinPreedit(conv), std::string("node"));
        // 2回目 Space で候補リスト展開
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(conv.candidates.visible);
        EXPECT_TRUE(containsCand(conv, "野"));
        EXPECT_TRUE(containsCand(conv, "ので"));
        EXPECT_TRUE(containsCand(conv, "ノデ"));
        EXPECT_TRUE(containsCand(conv, "日本語で再変換..."));
        EXPECT_TRUE(hasNoDuplicates(conv.candidates.items));

        // 候補リスト経由で「ので」を選択確定
        const int hiraIdx = findCandIdx(conv, "ので");
        EXPECT_TRUE(hiraIdx >= 0);
        auto selOut = session.selectCandidate(hiraIdx);
        EXPECT_EQ(selOut.committedText, std::string("ので"));

        // 再度 "node" 英語優先状態（フェーズ 2）から F6/F7/F8 で ひらがな・全角カナ・半角カナへ強制切替
        (void)typeRaw("node");
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(joinPreedit(conv), std::string("node"));

        auto f6 = session.handleKeyEvent(specialKey(mokz::KeyCode::F6));
        EXPECT_EQ(joinPreedit(f6), std::string("ので"));
        auto f7 = session.handleKeyEvent(specialKey(mokz::KeyCode::F7));
        EXPECT_EQ(joinPreedit(f7), std::string("ノデ"));
        auto f8 = session.handleKeyEvent(specialKey(mokz::KeyCode::F8));
        EXPECT_EQ(joinPreedit(f8), std::string("ﾉﾃﾞ"));

        // "日本語で再変換..." アクション（英語ノード抑止）で漢字候補「野」へ復帰
        session.reset();
        (void)typeRaw("node");
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        const int reconvIdx = findCandIdx(conv, "日本語で再変換...");
        EXPECT_TRUE(reconvIdx >= 0);
        auto reconvOut = session.selectCandidate(reconvIdx);
        EXPECT_EQ(reconvOut.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(reconvOut.hasComposition);
        EXPECT_EQ(joinPreedit(reconvOut), std::string("野"));
    }

    // 2. site -> 英語 "site" 優先状態から「して」「シテ」「為て」へ復帰
    {
        session.reset();
        (void)typeRaw("site");
        auto conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(conv), std::string("site"));
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(conv.candidates.visible);
        EXPECT_TRUE(containsCand(conv, "為て"));
        EXPECT_TRUE(containsCand(conv, "して"));
        EXPECT_TRUE(containsCand(conv, "シテ"));
        EXPECT_TRUE(containsCand(conv, "日本語で再変換..."));
        EXPECT_TRUE(hasNoDuplicates(conv.candidates.items));

        auto f6 = session.handleKeyEvent(specialKey(mokz::KeyCode::F6));
        EXPECT_EQ(joinPreedit(f6), std::string("して"));
        auto f7 = session.handleKeyEvent(specialKey(mokz::KeyCode::F7));
        EXPECT_EQ(joinPreedit(f7), std::string("シテ"));

        session.reset();
        (void)typeRaw("site");
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        const int kanjiIdx = findCandIdx(conv, "為て");
        EXPECT_TRUE(kanjiIdx >= 0);
        auto selKanji = session.selectCandidate(kanjiIdx);
        EXPECT_EQ(selKanji.committedText, std::string("為て"));
    }

    // 3. BIO Tagger による未知英単語 (OOV) 判定スパン (mokz / arclight) および未変換中 F6..F8 の貫通復帰
    {
        // (a) BIO OOV: "mokzni" -> "mokz" + "に" (または "mokzに") から候補＆F6/F7/F8 でかな・カナへ復帰
        session.reset();
        (void)typeRaw("mokzni");
        auto conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(joinPreedit(conv).find("mokz") != std::string::npos);
        auto convCand = session.handleKeyEvent(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(convCand.candidates.visible);
        EXPECT_TRUE(containsCand(convCand, "もkz") || containsCand(convCand, "もkzに"));
        EXPECT_TRUE(containsCand(convCand, "モkz") || containsCand(convCand, "モkzニ"));
        EXPECT_TRUE(containsCand(convCand, "日本語で再変換..."));

        auto f6 = session.handleKeyEvent(specialKey(mokz::KeyCode::F6));
        EXPECT_TRUE(joinPreedit(f6).find("もkz") != std::string::npos);
        auto f7 = session.handleKeyEvent(specialKey(mokz::KeyCode::F7));
        EXPECT_TRUE(joinPreedit(f7).find("モkz") != std::string::npos);
        auto f8 = session.handleKeyEvent(specialKey(mokz::KeyCode::F8));
        EXPECT_TRUE(joinPreedit(f8).find("ﾓkz") != std::string::npos);

        // (b) 未変換入力中 (INPUTTING) の Shift+大文字英語 "Made" / 未知綴り "mokz" へ F6/F7/F8 貫通
        session.reset();
        (void)typeRaw("Made");
        auto inpF6 = session.handleKeyEvent(specialKey(mokz::KeyCode::F6));
        EXPECT_EQ(joinPreedit(inpF6), std::string("まで"));
        auto inpF7 = session.handleKeyEvent(specialKey(mokz::KeyCode::F7));
        EXPECT_EQ(joinPreedit(inpF7), std::string("マデ"));
        auto inpF8 = session.handleKeyEvent(specialKey(mokz::KeyCode::F8));
        EXPECT_EQ(joinPreedit(inpF8), std::string("ﾏﾃﾞ"));

        // (c) 長めの英語誤認スパン "Sitenode" (F10 で CONVERT_STAGE2 英語文節) から英語抑止再変換で
        //     複数文節 ("為て" + "野") へ切り直し復帰できること
        session.reset();
        (void)typeRaw("Sitenode");
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::F10));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(conv), std::string("Sitenode"));
        auto reconvLong = session.reconvertFocusedAsJapanese();
        EXPECT_TRUE(reconvLong.consumed);
        EXPECT_EQ(reconvLong.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(reconvLong.preeditSegments.size() >= 2u);
        EXPECT_EQ(joinPreedit(reconvLong), std::string("為て野"));
    }

    // 4. 日本語復帰後に文節長・文字数が変化しても Issue #19 縦棒キャレットと文節自動追従が破綻しないこと
    {
        // (a) 単一英語文節 "node"(4文字) -> 2回目 Space (フェーズ 3) -> Up で "node" 末尾 (charPos=4)
        //     から "野"(1文字) へ短縮復帰 -> charPos が [0, 1] へ再同期
        session.reset();
        (void)typeRaw("node");
        auto conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(joinPreedit(conv), std::string("node"));
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(conv.candidates.visible);
        EXPECT_TRUE(session.isCharCaretMode());
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Up));
        EXPECT_EQ(joinPreedit(conv), std::string("node"));
        for (int guard = 0; guard < 16 && conv.charPos < 4; ++guard) {
            conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
        }
        EXPECT_EQ(conv.charPos, 4);
        auto afterReconv = session.reconvertFocusedAsJapanese();
        EXPECT_TRUE(afterReconv.consumed);
        EXPECT_EQ(joinPreedit(afterReconv), std::string("野"));
        EXPECT_EQ(afterReconv.activeSegmentIndex, 0);
        EXPECT_TRUE(afterReconv.charPos >= 0 && afterReconv.charPos <= 1);
        EXPECT_EQ(afterReconv.preeditCursorByte,
                  static_cast<int>(mokz::KanaUtils::charIndexToByteOffset(joinPreedit(afterReconv),
                                                                          afterReconv.charPos)));

        // (b) 複数文節 "kyouhagithub" -> ["今日は"(3文字), "GitHub"(6文字)]:
        //     フェーズ 2 で Right 1回 -> 第2文節 ("GitHub") を選択し、Down でフェーズ 3（末尾スタート）へ移行後、
        //     F6 で日本語かな ("ぎてゅb": 4文字) へ短縮復帰してもキャレット位置と文節自動追従が破綻しないこと
        session.reset();
        (void)typeRaw("kyouhagithub");
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(conv.candidates.visible);
        EXPECT_TRUE(conv.preeditSegments.size() >= 2u);
        EXPECT_EQ(conv.activeSegmentIndex, 0);

        const int seg0Len = static_cast<int>(mokz::KanaUtils::countUtf8Chars(conv.preeditSegments[0].text));
        const int seg1Len = static_cast<int>(mokz::KanaUtils::countUtf8Chars(conv.preeditSegments[1].text));
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(conv.activeSegmentIndex, 1);
        EXPECT_EQ(conv.preeditSegments[1].text, std::string("GitHub"));

        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(conv.candidates.visible);
        EXPECT_TRUE(session.isCharCaretMode());
        conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Up));
        EXPECT_EQ(conv.activeSegmentIndex, 1);
        EXPECT_EQ(conv.preeditSegments[1].text, std::string("GitHub"));
        while (conv.charPos < seg0Len + seg1Len) {
            conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
        }
        EXPECT_EQ(conv.charPos, seg0Len + seg1Len);

        auto afterF6 = session.handleKeyEvent(specialKey(mokz::KeyCode::F6));
        EXPECT_TRUE(afterF6.consumed);
        EXPECT_EQ(afterF6.activeSegmentIndex, 1);
        EXPECT_EQ(afterF6.preeditSegments[1].text, std::string("ぎてゅb"));
        const int totalAfter = static_cast<int>(mokz::KanaUtils::countUtf8Chars(joinPreedit(afterF6)));
        EXPECT_TRUE(afterF6.charPos >= seg0Len && afterF6.charPos <= totalAfter);
        EXPECT_EQ(afterF6.preeditCursorByte,
                  static_cast<int>(mokz::KanaUtils::charIndexToByteOffset(joinPreedit(afterF6),
                                                                          afterF6.charPos)));

        // Enter で γ -> β 復帰したのち Left で文節 0 へ戻れること
        if (afterF6.candidates.visible) {
            afterF6 = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
            EXPECT_FALSE(afterF6.candidates.visible);
            EXPECT_TRUE(afterF6.committedText.empty());
        }
        afterF6 = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(afterF6.activeSegmentIndex, 0);
        EXPECT_EQ(afterF6.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Issue19Phase3PreservesFocusedSegmentWithEndCaret) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_koreha_setsumei";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    std::filesystem::create_directories(synthDir, ec);

    // 「これは / 説明の / 難しい」の 3 文節を生成する独立合成辞書
    {
        struct Entry {
            std::string yomi;
            std::string surface;
            uint16_t    lid;
            uint16_t    rid;
            int16_t     cost;
        };
        const std::vector<Entry> entries = {
            {"これ", "これ", 1, 1, 100},
            {"これ", "此れ", 1, 1, 300},
            {"これ", "是", 1, 1, 450},
            {"は", "は", 2, 2, 50},
            {"せつめい", "説明", 1, 1, 100},
            {"せつめい", "せつめい", 1, 1, 350},
            {"の", "の", 2, 2, 50},
            {"むずかしい", "難しい", 3, 3, 110},
            {"むずかしい", "むずかしい", 3, 3, 380},
        };

        marisa::Keyset ks;
        for (const auto& e : entries) ks.push_back(e.yomi.c_str(), e.yomi.size());
        marisa::Trie trie;
        trie.build(ks);

        const auto tmpTrie = synthDir / "_tmp_ks.marisa";
        trie.save(tmpTrie.string().c_str());
        std::ifstream tif(tmpTrie, std::ios::binary);
        std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)),
                                    std::istreambuf_iterator<char>());
        tif.close();
        std::filesystem::remove(tmpTrie, ec);

        std::vector<std::vector<Entry>> byId(trie.size());
        for (const auto& e : entries) {
            marisa::Agent ag;
            ag.set_query(e.yomi.c_str(), e.yomi.size());
            if (trie.lookup(ag)) byId[ag.key().id()].push_back(e);
        }

        std::vector<uint32_t>          tokenOffsets(trie.size() + 1, 0);
        std::vector<hp_ime::WordToken> tokens;
        std::string                    strPool;
        for (size_t id = 0; id < trie.size(); ++id) {
            tokenOffsets[id] = static_cast<uint32_t>(tokens.size());
            for (const auto& e : byId[id]) {
                hp_ime::WordToken wt{};
                wt.string_offset = static_cast<uint32_t>(strPool.size());
                strPool.append(e.surface);
                strPool.push_back('\0');
                wt.left_pos_id  = e.lid;
                wt.right_pos_id = e.rid;
                wt.cost         = e.cost;
                tokens.push_back(wt);
            }
        }
        tokenOffsets[trie.size()] = static_cast<uint32_t>(tokens.size());

        constexpr uint32_t   kPosDim = 8;
        std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 100);

        hp_ime::DictHeader dh{};
        std::memcpy(dh.magic, "MYIMEDIC", 8);
        dh.version              = 1;
        dh.marisa_size          = static_cast<uint32_t>(trieBytes.size());
        dh.marisa_offset        = hp_ime::align64(sizeof(hp_ime::DictHeader));
        const uint64_t tokOff   = hp_ime::align64(dh.marisa_offset + dh.marisa_size);
        const uint64_t tokBytes = (static_cast<uint64_t>(trie.size()) + 1ULL) * sizeof(uint32_t);
        dh.token_table_offset   = hp_ime::align64(tokOff + tokBytes);
        dh.token_count          = static_cast<uint32_t>(tokens.size());
        dh.token_stride         = sizeof(hp_ime::WordToken);
        dh.string_pool_offset   = hp_ime::align64(dh.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
        dh.string_pool_size     = static_cast<uint32_t>(strPool.size());
        dh.pos_count            = kPosDim;
        dh.pos_matrix_offset    = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);
        const uint64_t totalSz  = dh.pos_matrix_offset + posMatrix.size() * sizeof(int16_t);

        std::vector<char> dictBuf(totalSz, 0);
        std::memcpy(dictBuf.data(), &dh, sizeof(dh));
        std::memcpy(dictBuf.data() + dh.marisa_offset, trieBytes.data(), trieBytes.size());
        std::memcpy(dictBuf.data() + tokOff, tokenOffsets.data(), tokBytes);
        std::memcpy(dictBuf.data() + dh.token_table_offset, tokens.data(), tokens.size() * sizeof(hp_ime::WordToken));
        std::memcpy(dictBuf.data() + dh.string_pool_offset, strPool.data(), strPool.size());
        std::memcpy(dictBuf.data() + dh.pos_matrix_offset, posMatrix.data(), posMatrix.size() * sizeof(int16_t));
        std::ofstream(synthDir / "dict.bin", std::ios::binary | std::ios::trunc)
            .write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));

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
            std::ofstream ofs(synthDir / "kenlm.binary", std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(&lhdr), sizeof(lhdr));
            ofs.write(reinterpret_cast<const char*>(&cb), sizeof(cb));
        }

        constexpr uint32_t kVocab = 16;
        auto align64Sz = [](size_t v) { return (v + 63) & ~size_t(63); };
        hp_ime::RerankerHeader rhdr{};
        std::memcpy(rhdr.magic, "MYGRULM1", 8);
        rhdr.version = 1; rhdr.vocab_size = kVocab; rhdr.embed_dim = 64; rhdr.hidden_dim = 128;
        rhdr.num_layers = 2; rhdr.char_map_count = 1; rhdr.char_map_offset = 64; rhdr.weights_offset = 128;
        size_t off = rhdr.weights_offset;
        auto adv = [&](size_t len) { off = align64Sz(off + len); };
        adv(kVocab * 64); adv(kVocab * sizeof(float));
        adv(384 * 64); adv(384 * sizeof(float)); adv(384 * sizeof(float));
        adv(384 * 128); adv(384 * sizeof(float)); adv(384 * sizeof(float));
        adv(384 * 128); adv(384 * sizeof(float)); adv(384 * sizeof(float));
        adv(384 * 128); adv(384 * sizeof(float)); adv(384 * sizeof(float));
        adv(64 * 128); adv(64 * sizeof(float)); adv(64 * sizeof(float));
        adv(kVocab * sizeof(float));
        std::vector<char> rrBuf(off, 0);
        std::memcpy(rrBuf.data(), &rhdr, sizeof(rhdr));
        hp_ime::CharMapEntry cme{0x4ECA, 4, 0};
        std::memcpy(rrBuf.data() + rhdr.char_map_offset, &cme, sizeof(cme));
        std::ofstream(synthDir / "reranker.bin", std::ios::binary | std::ios::trunc)
            .write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);

    // 1. 「これは / 説明の / 難しい」: フェーズ 2 で文節 0（先頭文節）選択中に Space でフェーズ 3 突入
    for (char c : std::string("korehasetsumeinomuzukashii")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    auto out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.preeditSegments.size(), size_t{3});
    EXPECT_EQ(out.preeditSegments[0].text, std::string("これは"));
    EXPECT_EQ(out.preeditSegments[1].text, std::string("説明の"));
    EXPECT_EQ(out.preeditSegments[2].text, std::string("難しい"));
    EXPECT_EQ(out.activeSegmentIndex, 0);

    // 2回目 Space -> 文節 0 ("これは") の候補リストが展開され、縦棒キャレットはコンポジション全体末尾へ同期
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.candidates.items[0], std::string("これは"));
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "難しい") ==
                out.candidates.items.end());
    {
        const std::string pre = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(pre)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(pre.size()));
    }
    // さらに Space で短い候補 ("是は": 2文字) へ差し替わっても文節 0 を維持し、新しいコンポジション全体末尾へ同期
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.activeSegmentIndex, 0);
    {
        const std::string pre = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(pre)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(pre.size()));
    }
    // Issue #29: γ (1列リスト) で Right -> Enter を挟まず選択候補を反映してポップを閉じ文節 1 ("説明の") へ直接移行
    const std::string chosenSeg0 = out.preeditSegments[0].text;
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[0].text, chosenSeg0);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
    {
        const std::string pre = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(pre)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(pre.size()));
    }

    // 2. 状態 β で文節 1（中間文節 "説明の"）を選択した状態で Space を押して状態 γ 突入
    session.reset();
    for (char c : std::string("korehasetsumeinomuzukashii")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.charPos, 9); // "これは説明の難しい" 全体末尾

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.candidates.items[0], std::string("説明の"));
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "難しい") ==
                out.candidates.items.end());
    {
        const std::string pre = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(pre)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(pre.size()));

        // Issue #29: γ (1列リスト) で Left -> Enter を挟まず選択候補を反映してポップを閉じ文節 0 へ直接移行 (γ -> β)
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Highlight);
        const std::string afterLeft = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(afterLeft)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(afterLeft.size()));
    }

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #24: 未変換状態 α の全文ローマ字巻き戻し完全廃止および Space での確実な β 遷移
MOKZ_TEST(Issue24StateAlphaNoRollbackAndSpaceToBeta) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue24_alpha";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    bool hasEnDict = false;
    {
        namespace fs = std::filesystem;
        fs::path cur = fs::current_path(ec);
        for (int depth = 0; depth < 6; ++depth) {
            fs::path enDict = cur / "dict_tools" / "en_dict.bin";
            if (fs::is_regular_file(enDict, ec)) {
                hasEnDict = runtime.loadEnDict(enDict);
                break;
            }
            if (!cur.has_parent_path() || cur == cur.parent_path()) break;
            cur = cur.parent_path();
        }
    }
    EXPECT_TRUE(hasEnDict);

    mokz::MokzSession session(runtime);

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out        = session.handleKeyEvent(ev);
        EXPECT_EQ(pred, out.consumed);
        return out;
    };

    auto typeRaw = [&](std::string_view keys) {
        mokz::SessionOutput last;
        for (char c : keys) {
            const uint8_t mod = (c >= 'A' && c <= 'Z') ? mokz::KeyMod_Shift : mokz::KeyMod_None;
            last = sendChecked(asciiKey(c, mod));
            EXPECT_TRUE(last.consumed);
        }
        return last;
    };

    // 1. 途中子音残し・タイポ混入時に先行ひらがながローマ字へ巻き戻らないこと
    {
        // (a) きょうk
        session.reset();
        auto out = typeRaw("kyouk");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうk"));

        // (b) にっぽんx
        session.reset();
        out = typeRaw("nipponnx");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("にっぽんx"));

        // (c) てすとtr（2文字未確定破綻子音でも先行 "てすと" がローマ字へ戻らない）
        session.reset();
        out = typeRaw("tesutotr");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("てすとtr"));
        // Enter で未変換文字列をそのまま確定 (α -> Δ)
        auto commitOut = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(commitOut.committedText, std::string("てすとtr"));
        EXPECT_FALSE(commitOut.hasComposition);

        // (d) きょうはgてすと（途中破綻子音 'g' を挟んでも前後ひらがなを巻き戻さない）
        session.reset();
        out = typeRaw("kyouhagtesuto");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうはgてすと"));
        EXPECT_EQ(out.charPos, 8);
        // Left / Right で 1 文字単位のキャレット移動 (α -> α)
        out = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうはgてすと"));
        EXPECT_EQ(out.charPos, 7);
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(out.charPos, 8);
        // Esc で破棄 (α -> IDLE)
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(joinPreedit(out).empty());
    }

    // 2. 英語名詞＋日本語戻り目・先行ひらがな＋英語名詞の局所保持（巻き戻しなし）
    {
        // (a) linuxwo -> "Linuxを"（局所英語＋日本語戻り目ひらがな維持）
        session.reset();
        auto out = typeRaw("linuxwo");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("Linuxを"));
        // Left / Right でも "ぃぬxを" へ崩れず 1 文字単位移動できること
        out = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("Linuxを"));
        EXPECT_EQ(out.charPos, 5);
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.charPos, 6);
        // Enter でそのまま確定
        auto commitOut = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(commitOut.committedText, std::string("Linuxを"));
        EXPECT_FALSE(commitOut.hasComposition);

        // (b) windowswo -> "Windowsを"
        session.reset();
        out = typeRaw("windowswo");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("Windowsを"));

        // (c) きょうlinux -> "きょうLinux"（先行 "きょう" を維持したまま局所英語保持）
        session.reset();
        out = typeRaw("kyoulinux");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうLinux"));
        commitOut = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(commitOut.committedText, std::string("きょうLinux"));

        // (d) きょうlinuxwo -> "きょうLinuxを"
        session.reset();
        out = typeRaw("kyoulinuxwo");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうLinuxを"));

        // (e) linuxtowindows -> "LinuxとWindows"（複数英語名詞＋介在ひらがな）
        session.reset();
        out = typeRaw("linuxtowindows");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("LinuxとWindows"));

        // (f) Shift+大文字起点 "UIwotsukuru" でも en_dict ロード下で "UIをつくる" がローマ字へ戻らない
        session.reset();
        out = typeRaw("UIwotsukuru");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("UIをつくる"));

        // (g) Issue #23 ギリシア文字読み "arufa" は引き続き "あるふぁ" を維持
        session.reset();
        out = typeRaw("arufa");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("あるふぁ"));
    }

    // 3. 状態 α の Space 押下時は英字のみ／英字混在であっても必ず α -> β (CONVERT_STAGE2) へ遷移
    for (const char* rawSeq : {
             "linux", "windows", "github", "arufa",
             "linuxwo", "windowswo", "kyoulinux", "kyoulinuxwo",
             "main.cpp", "mokz_core", "kyouhagtesuto", "tesutotr"}) {
        session.reset();
        (void)typeRaw(rawSeq);
        auto conv = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(conv.consumed);
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(conv.hasComposition);
        EXPECT_TRUE(conv.committedText.empty());
        EXPECT_FALSE(conv.candidates.visible);
        EXPECT_FALSE(joinPreedit(conv).empty());
    }

    // Shift+大文字混在（"きょうLinux" / "UI"）でも Space は半角スペース確定にせず α -> β 遷移
    {
        session.reset();
        auto typed = typeRaw("kyouLinux");
        EXPECT_EQ(typed.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(typed), std::string("きょうLinux"));
        auto conv = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(conv.hasComposition);
        EXPECT_TRUE(conv.committedText.empty());
        EXPECT_FALSE(conv.tempAsciiMode);
        EXPECT_FALSE(conv.candidates.visible);
        EXPECT_EQ(joinPreedit(conv), std::string("今日Linux"));
    }

    // 4. Issue #23 IDLE 時の全角 Space / 半角 Shift+Space が壊れていないこと
    {
        session.reset();
        auto fullSp = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_FALSE(fullSp.hasComposition);
        EXPECT_EQ(fullSp.committedText, std::string("\xE3\x80\x80"));

        auto halfSp = sendChecked(specialKey(mokz::KeyCode::Space, mokz::KeyMod_Shift));
        EXPECT_FALSE(halfSp.hasComposition);
        EXPECT_EQ(halfSp.committedText, std::string(" "));
    }

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #25: α ⇄ β ⇄ γ → Δ 全状態遷移・縦棒キャレット同期・β BackSpace/Esc・γ Enter/Left/Right/Esc・
//            γ 別区切り候補（-2..+4）2〜4 位上位浮上＆即座の後続文節再分割
MOKZ_TEST(Issue25StateTransitionsCaretBackSpaceAndAltBoundary) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue25_transitions";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    std::filesystem::create_directories(synthDir, ec);

    // 合成モデル構築:
    //  1) きょうはいいてんき -> ["今日は", "良い", "天気"]（複数文節・文字長変化候補 "京" 含む）
    //  2) ここではきものをぬぐ -> デフォルト ["ここでは", "着物を", "脱ぐ"] / 別区切り縮小(-1) ["ここで", "履き物を", "脱ぐ"]
    //  3) きょうかい -> デフォルト ["今日", "会"] / 別区切り伸長(+2) ["教会"]
    {
        struct Entry {
            std::string yomi;
            std::string surface;
            uint16_t lid;
            uint16_t rid;
            int16_t cost;
        };
        const std::vector<Entry> entries = {
            {"きょう", "今日", 1, 1, 100},
            {"きょう", "京", 1, 1, 550},
            {"きょう", "強", 1, 1, 900},
            {"は", "は", 2, 2, 50},
            {"いい", "良い", 3, 3, 120},
            {"いい", "好い", 3, 3, 450},
            {"てんき", "天気", 1, 1, 110},
            {"てんき", "転機", 1, 1, 500},
            {"も", "も", 2, 2, 50},
            // 別区切り縮小 (-1): ここではきものをぬぐ
            {"ここ", "ここ", 1, 1, 100},
            {"ここ", "此処", 1, 1, 700},
            {"で", "で", 2, 2, 50},
            {"きもの", "着物", 1, 1, 100},
            {"はきもの", "履き物", 1, 1, 2200},
            {"を", "を", 2, 2, 50},
            {"ぬぐ", "脱ぐ", 3, 3, 100},
            // 別区切り伸長 (+2): きょうかい -> ["今日", "会"] vs ["教会"]
            {"かい", "会", 1, 1, 110},
            {"かい", "回", 1, 1, 450},
            {"きょうかい", "教会", 1, 1, 2400},
        };

        marisa::Keyset ks;
        std::map<std::string, std::vector<Entry>> grouped;
        for (const auto& e : entries) grouped[e.yomi].push_back(e);
        for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());

        marisa::Trie trie;
        trie.build(ks);
        const auto triePath = synthDir / "tmp_issue25.marisa";
        trie.save(triePath.string().c_str());
        std::ifstream tif(triePath, std::ios::binary);
        std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)),
                                    std::istreambuf_iterator<char>());
        tif.close();
        std::filesystem::remove(triePath, ec);

        std::vector<uint32_t> tokenOffsets(trie.size() + 1, 0);
        std::vector<hp_ime::WordToken> tokens;
        std::string strPool;
        marisa::Agent ag;
        std::vector<std::vector<Entry>> byId(trie.size());
        for (const auto& [y, vec] : grouped) {
            ag.set_query(y.c_str(), y.size());
            if (trie.lookup(ag)) byId[ag.key().id()] = vec;
        }
        for (size_t id = 0; id < trie.size(); ++id) {
            tokenOffsets[id] = static_cast<uint32_t>(tokens.size());
            for (const auto& e : byId[id]) {
                hp_ime::WordToken wt{};
                wt.string_offset = static_cast<uint32_t>(strPool.size());
                strPool.append(e.surface);
                strPool.push_back('\0');
                wt.left_pos_id  = e.lid;
                wt.right_pos_id = e.rid;
                wt.cost         = e.cost;
                wt.flags        = 0;
                tokens.push_back(wt);
            }
        }
        tokenOffsets[trie.size()] = static_cast<uint32_t>(tokens.size());

        constexpr uint32_t kPosDim = 8;
        std::vector<int16_t> posMatrix(kPosDim * kPosDim, 200);
        for (uint32_t r = 0; r < kPosDim; ++r) posMatrix[r * kPosDim + 0] = 0;
        posMatrix[0 * kPosDim + 2] = 2500; // BOS  -> PART (文頭助詞は高コスト)
        posMatrix[1 * kPosDim + 2] = 50; // NOUN -> PART
        posMatrix[2 * kPosDim + 2] = 50; // PART -> PART (で -> は)
        posMatrix[2 * kPosDim + 1] = 80; // PART -> NOUN
        posMatrix[2 * kPosDim + 3] = 80; // PART -> VERB/ADJ
        posMatrix[3 * kPosDim + 1] = 80; // ADJ  -> NOUN
        posMatrix[1 * kPosDim + 1] = 120;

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
        dh.string_pool_offset =
            hp_ime::align64(dh.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
        dh.string_pool_size   = static_cast<uint32_t>(strPool.size());
        dh.pos_count          = kPosDim;
        dh.pos_matrix_offset  = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);
        const uint64_t totalDictSize = dh.pos_matrix_offset + posMatrix.size() * sizeof(int16_t);

        std::vector<char> dictBuf(totalDictSize, 0);
        std::memcpy(dictBuf.data(), &dh, sizeof(dh));
        std::memcpy(dictBuf.data() + dh.marisa_offset, trieBytes.data(), trieBytes.size());
        std::memcpy(dictBuf.data() + tokOff, tokenOffsets.data(), tokOffBytes);
        std::memcpy(dictBuf.data() + dh.token_table_offset, tokens.data(),
                    tokens.size() * sizeof(hp_ime::WordToken));
        std::memcpy(dictBuf.data() + dh.string_pool_offset, strPool.data(), strPool.size());
        std::memcpy(dictBuf.data() + dh.pos_matrix_offset, posMatrix.data(),
                    posMatrix.size() * sizeof(int16_t));
        std::ofstream ofs(synthDir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
        EXPECT_TRUE(static_cast<bool>(ofs));

        hp_ime::KenLM4Header lh{};
        std::memcpy(lh.magic, "MYKENLM4", 8);
        lh.version = 1;
        const uint64_t lmOff =
            hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
        for (int i = 0; i < 4; ++i) {
            lh.counts[i]  = 0;
            lh.offsets[i] = lmOff;
        }
        std::vector<char> lmBuf(lmOff, 0);
        std::memcpy(lmBuf.data(), &lh, sizeof(lh));
        std::ofstream lfs(synthDir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        lfs.write(lmBuf.data(), static_cast<std::streamsize>(lmBuf.size()));
        EXPECT_TRUE(static_cast<bool>(lfs));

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
        size_t off           = rhdr.weights_offset;
        auto advance         = [&](size_t len) { off = align64Sz(off + len); };
        advance(kVocab * 64); advance(kVocab * sizeof(float));
        advance(384 * 64); advance(384 * sizeof(float)); advance(384 * sizeof(float));
        advance(384 * 128); advance(384 * sizeof(float)); advance(384 * sizeof(float));
        advance(384 * 128); advance(384 * sizeof(float)); advance(384 * sizeof(float));
        advance(384 * 128); advance(384 * sizeof(float)); advance(384 * sizeof(float));
        advance(64 * 128); advance(64 * sizeof(float)); advance(64 * sizeof(float));
        advance(kVocab * sizeof(float));
        std::vector<char> rrBuf(off, 0);
        std::memcpy(rrBuf.data(), &rhdr, sizeof(rhdr));
        hp_ime::CharMapEntry cme{0x4ECA, 4, 0};
        std::memcpy(rrBuf.data() + rhdr.char_map_offset, &cme, sizeof(cme));
        std::ofstream rfs(synthDir / "reranker.bin", std::ios::binary | std::ios::trunc);
        rfs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
        EXPECT_TRUE(static_cast<bool>(rfs));
    }

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out        = session.handleKeyEvent(ev);
        EXPECT_EQ(pred, out.consumed);
        return out;
    };
    auto typeRaw = [&](std::string_view keys) {
        mokz::SessionOutput last;
        for (char c : keys) {
            last = sendChecked(asciiKey(c));
            EXPECT_TRUE(last.consumed);
        }
        return last;
    };
    auto expectCaretAtCompositionEnd = [](const mokz::SessionOutput& out) {
        int chars = 0;
        int bytes = 0;
        for (int i = 0; i < static_cast<int>(out.preeditSegments.size()); ++i) {
            const auto& seg = out.preeditSegments[static_cast<size_t>(i)];
            chars += static_cast<int>(mokz::KanaUtils::countUtf8Chars(seg.text));
            bytes += static_cast<int>(seg.text.size());
            if (i == out.activeSegmentIndex) {
                EXPECT_EQ(seg.style, mokz::PreeditStyle::Highlight);
            } else {
                EXPECT_EQ(seg.style, mokz::PreeditStyle::Underline);
            }
        }
        EXPECT_EQ(out.charPos, chars);
        EXPECT_EQ(out.preeditCursorByte, bytes);
    };

    // -----------------------------------------------------------------------
    // 1. 状態 β: Left/Right, Shift+Left/Right, Esc, BackSpace（非末尾文節含む）, 新規文字, Enter
    // -----------------------------------------------------------------------
    {
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い天気"));
        expectCaretAtCompositionEnd(out);

        // Right / Left (β -> β): 強調文節が移動しても縦棒は常にコンポジション全体末尾を維持
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 1);
        expectCaretAtCompositionEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 2);
        expectCaretAtCompositionEnd(out);

        // β で Esc (seg 2 選択時) -> α 復帰、縦棒キャレットは全体末尾 (9)
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうはいいてんき"));
        EXPECT_EQ(out.charPos, 9);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

        // 再変換し seg 1 で Esc -> α 復帰、縦棒キャレットは全体末尾 (9)
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうはいいてんき"));
        EXPECT_EQ(out.charPos, 9);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

        // 再変換し seg 0 で Esc -> α 復帰、縦棒キャレットは全体末尾 (9)
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.activeSegmentIndex, 0);
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(out.charPos, 9);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

        // β で Shift+Right / Shift+Left (β -> β): 文節伸縮＋縦棒は全体末尾へ同期
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        out = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        expectCaretAtCompositionEnd(out);
        out = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        expectCaretAtCompositionEnd(out);

        // Issue #28: β で非末尾文節 (seg 0: "今日は") 選択中の BackSpace ->
        // α へ巻き戻さず確定もせず状態 β を保持したまま末尾 1 文字 ('気') を削除 ("今日は良い天", charPos == 6)
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(out.hasComposition);
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い天"));
        expectCaretAtCompositionEnd(out);
        // 連続 BackSpace で末尾 1 文字文節 ('天') が削除されても状態 β を維持 ("今日は良い", charPos == 5)
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い"));
        expectCaretAtCompositionEnd(out);
        // そのまま Space で残り文字列に対して再度イベント β（再変換・候補展開）が発火すること
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        expectCaretAtCompositionEnd(out);

        // β で中間文節 (seg 1: "良い") 選択中の BackSpace -> β 保持のまま末尾 1 文字削除
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い天"));
        expectCaretAtCompositionEnd(out);

        // 状態 γ (候補ポップ表示中、seg 0 選択中) での BackSpace ->
        // ポップを閉じて状態 β を保持したまま末尾 1 文字を削除し、縦棒キャレットを末尾に維持
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        out = sendChecked(specialKey(mokz::KeyCode::Down));  // γ (seg 0)
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        expectCaretAtCompositionEnd(out);
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(out.hasComposition);
        EXPECT_EQ(out.preeditSegments[2].text, std::string("天"));
        expectCaretAtCompositionEnd(out);
        // 削除後の Space で再変換・候補展開が発火すること
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(out.candidates.visible);
        expectCaretAtCompositionEnd(out);

        // β で新規文字入力 -> 現在変換を全文確定 (β -> Δ) + 新規 α 開始
        session.reset();
        (void)typeRaw("kyouha");
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(joinPreedit(out), std::string("今日は"));
        out = sendChecked(asciiKey('a'));
        EXPECT_EQ(out.committedText, std::string("今日は"));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("あ"));
    }

    // -----------------------------------------------------------------------
    // 2. 状態 γ: Down/Space/Up/PageDown/PageUp/Left/Right/Tab+数字(γ->γ),
    //            Enter(γ->β), Esc(γ->β), Shift+Left/Right(γ->γ)
    // -----------------------------------------------------------------------
    {
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);

        // Down で β -> γ（候補長が "今日は"(3) -> "京は"(2) へ変わっても縦棒はコンポジション全体末尾へ同期）
        out = sendChecked(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京は"));
        expectCaretAtCompositionEnd(out);

        // γ で Esc -> 候補変更を取り消してポップを閉じ β へ戻る（"今日は" へ復元）
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        expectCaretAtCompositionEnd(out);

        // 再度 Space で γ -> "京は" を選択し Enter -> 全文確定せずポップを閉じて β へ戻る (γ -> β)
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京は"));
        out = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京は"));
        expectCaretAtCompositionEnd(out);

        // Issue #29: β で Right -> seg 1 ("良い")、Down で γ -> "好い" 選択:
        // 1列リスト表示中の γ で Left を押すと Enter を挟まず "好い" を反映して seg 0 へ直接移行 (γ -> β)
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        out = sendChecked(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments[1].text, std::string("好い"));
        expectCaretAtCompositionEnd(out);
        out = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(out.preeditSegments[1].text, std::string("好い"));
        expectCaretAtCompositionEnd(out);

        // γ で Shift+Right / Shift+Left -> ポップ表示を維持したまま文節伸縮＆再分割 (γ -> γ)
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        out = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        expectCaretAtCompositionEnd(out);
        out = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        expectCaretAtCompositionEnd(out);

        // Esc (γ -> β) -> Enter (β -> Δ) で最終確定
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_FALSE(out.candidates.visible);
        const std::string expectedFinal = joinPreedit(out);
        out = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_EQ(out.committedText, expectedFinal);
    }

    // -----------------------------------------------------------------------
    // 3. 状態 γ 別区切り候補の上位浮上（2〜4 位）＆即座の後続文節再分割
    //    (a) 縮小 (-1): "ここではきものをぬぐ" -> ["ここでは", "着物を", "脱ぐ"]
    //                   ポップ 2〜4 位に "ここで" が浮上し、選択時に ["ここで", "履き物を", "脱ぐ"] へ再分割
    // -----------------------------------------------------------------------
    {
        session.reset();
        (void)typeRaw("kokodehakimonowonugu");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("ここでは"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("着物を"));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("脱ぐ"));
        expectCaretAtCompositionEnd(out);

        // β -> γ で候補ポップ展開: "ここで" が 2〜4 位 (index 1..3) に浮上していること
        out = sendChecked(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(out.candidates.visible);
        int altIdx = -1;
        for (size_t i = 0; i < out.candidates.items.size(); ++i) {
            if (out.candidates.items[i] == "ここで") {
                altIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(altIdx >= 1 && altIdx <= 3);

        // "ここで" を選択すると即座に seg[1] 以降が ["履き物を", "脱ぐ"] へ再分割され、縦棒は全体末尾へ同期
        if (altIdx >= 1 && altIdx <= 3) {
            for (int step = 0; step < 32 && out.candidates.selectedIndex != altIdx; ++step) {
                out = sendChecked(specialKey(mokz::KeyCode::Down));
            }
            EXPECT_EQ(out.candidates.selectedIndex, altIdx);
            EXPECT_EQ(out.preeditSegments.size(), size_t{3});
            EXPECT_EQ(out.preeditSegments[0].text, std::string("ここで"));
            EXPECT_EQ(out.preeditSegments[1].text, std::string("履き物を"));
            EXPECT_EQ(out.preeditSegments[2].text, std::string("脱ぐ"));
            expectCaretAtCompositionEnd(out);

            // γ で Esc -> 別区切り再分割ごと取り消されて元の β ["ここでは", "着物を", "脱ぐ"] へ戻る
            out = sendChecked(specialKey(mokz::KeyCode::Escape));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_EQ(out.preeditSegments.size(), size_t{3});
            EXPECT_EQ(out.preeditSegments[0].text, std::string("ここでは"));
            EXPECT_EQ(out.preeditSegments[1].text, std::string("着物を"));
            EXPECT_EQ(out.preeditSegments[2].text, std::string("脱ぐ"));
            expectCaretAtCompositionEnd(out);

            // 再度 γ で "ここで" を選び Enter (γ -> β) + Enter (β -> Δ) -> "ここで履き物を脱ぐ" 確定
            out = sendChecked(specialKey(mokz::KeyCode::Down));
            for (int step = 0; step < 32 && out.candidates.selectedIndex != altIdx; ++step) {
                out = sendChecked(specialKey(mokz::KeyCode::Down));
            }
            out = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(joinPreedit(out), std::string("ここで履き物を脱ぐ"));
            out = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_FALSE(out.hasComposition);
            EXPECT_EQ(out.committedText, std::string("ここで履き物を脱ぐ"));
        }
    }

    //    (b) 伸長 (+2): "きょうかい" -> デフォルト ["今日", "会"]、ポップ 2〜4 位に "教会" が浮上
    {
        session.reset();
        (void)typeRaw("kyoukai");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("会"));

        out = sendChecked(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(out.candidates.visible);
        int churchIdx = -1;
        for (size_t i = 0; i < out.candidates.items.size(); ++i) {
            if (out.candidates.items[i] == "教会") {
                churchIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(churchIdx >= 1 && churchIdx <= 3);

        if (churchIdx >= 1 && churchIdx <= 3) {
            for (int step = 0; step < 32 && out.candidates.selectedIndex != churchIdx; ++step) {
                out = sendChecked(specialKey(mokz::KeyCode::Down));
            }
            EXPECT_EQ(out.candidates.selectedIndex, churchIdx);
            EXPECT_EQ(out.preeditSegments.size(), size_t{1});
            EXPECT_EQ(out.preeditSegments[0].text, std::string("教会"));
            expectCaretAtCompositionEnd(out);

            out = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            out = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_FALSE(out.hasComposition);
            EXPECT_EQ(out.committedText, std::string("教会"));
        }
    }

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #28: 状態 β での BackSpace 時に α へ巻き戻さず・確定もせず β 保持のまま末尾 1 文字削除し、
// 空で IDLE・Space 押下で残り文字列に対してイベント β（再変換・候補展開）を発火させる回帰テスト
MOKZ_TEST(Issue28StateBetaBackSpaceKeepsBetaAndSpaceRevertsRemaining) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue28_beta_bs";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, pred);
        return out;
    };
    auto typeRaw = [&](std::string_view s) {
        mokz::SessionOutput last;
        for (char c : s) {
            last = sendChecked(asciiKey(c));
        }
        return last;
    };
    auto expectCaretAtEnd = [](const mokz::SessionOutput& out) {
        const std::string full = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(full)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(full.size()));
    };

    // 1. 単一文節 ("きょうは" -> "今日は"): β で BackSpace -> β 保持のまま "今日" -> Space で "きょう" を再変換・候補展開
    {
        session.reset();
        (void)typeRaw("kyouha");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今日は"));
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(joinPreedit(out), std::string("今日"));
        expectCaretAtEnd(out);

        // 削除後に Space -> 残りの文字列 ("きょう") に対して再度イベント β（再変換・候補展開）が発火
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "今日は") ==
                    out.candidates.items.end());
        EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "今日") !=
                    out.candidates.items.end());
        EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "京") !=
                    out.candidates.items.end());
        expectCaretAtEnd(out);

        // γ で Enter -> β 復帰（Δ確定しない）、再度 Enter -> Δ確定
        const std::string selectedWord = joinPreedit(out);
        out = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_EQ(out.committedText, selectedWord);
    }

    // 2. 連続 BackSpace で全文字削除 -> 空になった時点で IDLE へ戻る
    {
        session.reset();
        (void)typeRaw("kyouha");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(joinPreedit(out), std::string("今日は"));

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "今日" (β)
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今日"));
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "今" (β)
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今"));
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // IDLE
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(joinPreedit(out).empty());
    }

    // 3. 複数文節 ("きょうはいいてんき" -> ["今日は", "良い", "天気"]):
    //    β で BackSpace を押しても先行文節がひらがなへ巻き戻らず β を維持し、
    //    末尾文節削除後に Space で残り文字列を再変換・候補展開すること
    {
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い天気"));

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("良い"));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("天"));
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("良い"));
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        expectCaretAtEnd(out);
    }

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #29: 状態 γ で Enter を挟まず横矢印キー (Left / Right) で直接前後文節へ移行でき、
// 複数列グリッド表示中はグリッド内左右列移動を行いつつ左端列 Left / 右端列 Right で前後文節へ移行する回帰テスト
MOKZ_TEST(Issue29StateGammaHorizontalArrowsDirectSegmentAndGridEdges) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue29_gamma_arrows";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, pred);
        return out;
    };
    auto typeRaw = [&](std::string_view s) {
        mokz::SessionOutput last;
        for (char c : s) {
            last = sendChecked(asciiKey(c));
        }
        return last;
    };
    auto expectCaretAtEnd = [](const mokz::SessionOutput& out) {
        const std::string full = joinPreedit(out);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(full)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(full.size()));
    };

    // 1. 1列リスト表示中の γ: Enter を挟まず Right / Left で選択候補を反映し即座に次／前文節へ移行
    {
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β: ["今日は", "良い", "天気"]
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.activeSegmentIndex, 0);

        out = sendChecked(specialKey(mokz::KeyCode::Down)); // γ: seg 0 -> "京は"
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_FALSE(session.isGridColumnNavigationActive());
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京は"));

        // Enter を挟まず Right -> seg 0 に "京は" を反映して即座に seg 1 ("良い") へ移行 (γ -> β)
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.activeSegmentIndex, 1);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京は"));
        EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
        expectCaretAtEnd(out);

        // seg 1 で γ -> 次候補選択後、Enter を挟まず Right -> seg 2 ("天気") へ直接移行
        out = sendChecked(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(out.candidates.visible);
        const std::string chosenSeg1 = out.preeditSegments[1].text;
        EXPECT_TRUE(chosenSeg1 != "良い");
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 2);
        EXPECT_EQ(out.preeditSegments[1].text, chosenSeg1);
        expectCaretAtEnd(out);

        // seg 2 で γ -> Left で Enter を挟まず seg 1 へ直接移行
        out = sendChecked(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(out.candidates.visible);
        const std::string chosenSeg2 = out.preeditSegments[2].text;
        out = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 1);
        EXPECT_EQ(out.preeditSegments[2].text, chosenSeg2);
        expectCaretAtEnd(out);
    }

    // 2. 複数列グリッド表示中（通常多候補グリッド: ["今日は", "ぎりしゃ" (49件超), "天気"]）:
    //    グリッド内では列移動し、右端列の Right で次文節へ、左端からの Left で前文節へ直接移行
    {
        session.reset();
        (void)typeRaw("kyouhagirishatenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        int symSegIdx = -1;
        for (size_t i = 0; i < out.preeditSegments.size(); ++i) {
            if (out.preeditSegments[i].text == "ギリシャ" || out.preeditSegments[i].text == "ぎりしゃ" ||
                out.preeditSegments[i].text == "α") {
                symSegIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(symSegIdx > 0 && symSegIdx + 1 < static_cast<int>(out.preeditSegments.size()));

        if (symSegIdx > 0 && symSegIdx + 1 < static_cast<int>(out.preeditSegments.size())) {
            for (int step = 0; step < 8 && out.activeSegmentIndex < symSegIdx; ++step) {
                out = sendChecked(specialKey(mokz::KeyCode::Right));
            }
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);

            // Space -> γ (1列目), PageDown -> 2列目 (index 10) で複数列グリッド展開
            out = sendChecked(specialKey(mokz::KeyCode::Space));
            EXPECT_TRUE(out.candidates.visible);
            const int total = static_cast<int>(out.candidates.items.size());
            EXPECT_TRUE(total >= 36);
            out = sendChecked(specialKey(mokz::KeyCode::PageDown));
            EXPECT_TRUE(session.isGridColumnNavigationActive());
            EXPECT_EQ(out.candidates.selectedIndex, 10);

            // グリッド内 Right -> col 2 (index 19) -> col 3 (index 28, 右端列, γ 維持)
            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);
            EXPECT_EQ(out.candidates.selectedIndex, 19);

            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);
            EXPECT_EQ(out.candidates.selectedIndex, 28);

            // 右端列 (col 3) での Right -> 選択候補を反映して次文節 (symSegIdx + 1) へ直接移行
            const std::string chosenRight = out.preeditSegments[static_cast<size_t>(symSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx + 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(symSegIdx)].text, chosenRight);
            expectCaretAtEnd(out);

            // symSegIdx へ戻り、グリッド内 Left (col 1 -> col 0) のあと左端 Left で前文節 (symSegIdx - 1) へ直接移行
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);
            out = sendChecked(specialKey(mokz::KeyCode::Space));
            out = sendChecked(specialKey(mokz::KeyCode::PageDown)); // index 10+ (col 1)
            EXPECT_TRUE(session.isGridColumnNavigationActive());
            const int col1Idx = out.candidates.selectedIndex;
            out = sendChecked(specialKey(mokz::KeyCode::Left));     // col 0
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);
            EXPECT_EQ(out.candidates.selectedIndex, col1Idx - 9);
            const std::string chosenLeft = out.preeditSegments[static_cast<size_t>(symSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Left));     // 前文節へ直接移行
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx - 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(symSegIdx)].text, chosenLeft);
            expectCaretAtEnd(out);
        }
    }

    // 3. 単漢字複数列グリッド表示中 (["今日は", "候0", "天気"]):
    //    単漢字展開グリッド内で左右列移動しつつ、左端列 (col 0) の Left で前文節へ、
    //    右端列の Right で次文節へ直接移行すること
    {
        session.reset();
        (void)typeRaw("kyouhakoutenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        int kouSegIdx = -1;
        for (size_t i = 0; i < out.preeditSegments.size(); ++i) {
            if (out.preeditSegments[i].text == "候0") {
                kouSegIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(kouSegIdx > 0 && kouSegIdx + 1 < static_cast<int>(out.preeditSegments.size()));

        if (kouSegIdx > 0 && kouSegIdx + 1 < static_cast<int>(out.preeditSegments.size())) {
            for (int step = 0; step < 8 && out.activeSegmentIndex < kouSegIdx; ++step) {
                out = sendChecked(specialKey(mokz::KeyCode::Right));
            }
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);

            auto openSingleKanjiGrid = [&]() -> mokz::SessionOutput {
                auto g = sendChecked(specialKey(mokz::KeyCode::Space)); // γ
                int triggerIdx = -1;
                for (size_t i = 0; i < g.candidates.items.size(); ++i) {
                    if (g.candidates.items[i] == mokz::CandidateBuilder::kSingleKanjiTriggerLabel) {
                        triggerIdx = static_cast<int>(i);
                        break;
                    }
                }
                EXPECT_TRUE(triggerIdx >= 0);
                if (triggerIdx >= 0) {
                    g = session.selectCandidate(triggerIdx);
                }
                return g;
            };

            // (a) col 0 -> col 1 -> col 0 -> 左端列 Left で前文節 (kouSegIdx - 1) へ直接移行
            out = openSingleKanjiGrid();
            EXPECT_TRUE(out.singleKanjiExpanded);
            EXPECT_TRUE(session.isGridColumnNavigationActive());
            EXPECT_EQ(out.candidates.selectedIndex, 0);

            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.singleKanjiExpanded);
            EXPECT_EQ(out.candidates.selectedIndex, 9);
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);

            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.singleKanjiExpanded);
            EXPECT_EQ(out.candidates.selectedIndex, 0);
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);

            const std::string chosenLeftSingle = out.candidates.items[0];
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_FALSE(out.singleKanjiExpanded);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx - 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(kouSegIdx)].text, chosenLeftSingle);
            expectCaretAtEnd(out);

            // (b) 右端列まで Right で進み、右端列での Right で次文節 (kouSegIdx + 1) へ直接移行
            out = sendChecked(specialKey(mokz::KeyCode::Right)); // kouSegIdx へ戻る
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);
            out = openSingleKanjiGrid();
            EXPECT_TRUE(out.singleKanjiExpanded);
            const int total     = static_cast<int>(out.candidates.items.size());
            const int pageCount = std::min(total, 36);
            const int cols      = std::min(4, (pageCount + 8) / 9);
            EXPECT_TRUE(cols >= 2);
            for (int c = 1; c < cols; ++c) {
                out = sendChecked(specialKey(mokz::KeyCode::Right));
                EXPECT_TRUE(out.candidates.visible);
                EXPECT_TRUE(out.singleKanjiExpanded);
                EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);
                EXPECT_EQ(out.candidates.selectedIndex, c * 9);
            }
            const std::string chosenRightSingle = out.preeditSegments[static_cast<size_t>(kouSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_FALSE(out.singleKanjiExpanded);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx + 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(kouSegIdx)].text, chosenRightSingle);
            expectCaretAtEnd(out);
        }
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Batch6AFrontendCapabilitiesSingleColumnVsTsfGridAndTypedCandidates) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_batch6a_caps";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));

    // 1. Linux 1列 UI (Fcitx5 / IBus): supportsGridNavigation = false, pageSize = 9, maxGridCols = 1
    //    10 件以上の候補・PageDown 後・単漢字展開中でも Left/Right は ±9 ジャンプせず即座に前後文節へ直接移行すること
    {
        mokz::MokzSession linuxSession(rt, mokz::FrontendCapabilities::singleColumnList());
        EXPECT_FALSE(linuxSession.capabilities().supportsGridNavigation);
        EXPECT_EQ(linuxSession.capabilities().pageSize, mokz::kDefaultCandidatePageSize);
        EXPECT_EQ(linuxSession.capabilities().maxGridCols, mokz::kSingleColumnGridMaxCols);

        auto sendChecked = [&](const mokz::KeyEvent& ev) {
            const bool predicted = linuxSession.wouldConsume(ev);
            auto out = linuxSession.handleKeyEvent(ev);
            EXPECT_EQ(predicted, out.consumed);
            return out;
        };
        auto typeRaw = [&](std::string_view s) {
            mokz::SessionOutput last;
            for (char c : s) {
                last = sendChecked(asciiKey(c));
                EXPECT_TRUE(last.consumed);
            }
            return last;
        };

        // (a) 10 件以上（"ぎりしゃ": 49 件超）で PageDown し 2 ページ目 (index 10) にいても
        //     Right で次文節へ、Left で前文節へ直接移行すること
        (void)typeRaw("kyouhagirishatenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        int symSegIdx = -1;
        for (size_t i = 0; i < out.preeditSegments.size(); ++i) {
            if (out.preeditSegments[i].text == "ギリシャ" || out.preeditSegments[i].text == "ぎりしゃ" ||
                out.preeditSegments[i].text == "α") {
                symSegIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(symSegIdx > 0 && symSegIdx + 1 < static_cast<int>(out.preeditSegments.size()));
        if (symSegIdx > 0 && symSegIdx + 1 < static_cast<int>(out.preeditSegments.size())) {
            for (int step = 0; step < 8 && out.activeSegmentIndex < symSegIdx; ++step) {
                out = sendChecked(specialKey(mokz::KeyCode::Right));
            }
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);

            out = sendChecked(specialKey(mokz::KeyCode::Space)); // γ
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.candidates.items.size() >= 36u);
            EXPECT_EQ(out.candidates.itemKinds.size(), out.candidates.items.size());

            // PageDown で 2 ページ目 (index 10) へ進んでも 1 列 UI ではグリッド列移動にならない
            out = sendChecked(specialKey(mokz::KeyCode::PageDown));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_EQ(out.candidates.selectedIndex, 10);
            EXPECT_FALSE(linuxSession.isGridColumnNavigationActive());

            const std::string chosenRight = out.preeditSegments[static_cast<size_t>(symSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx + 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(symSegIdx)].text, chosenRight);

            // 戻って PageDown 後 Left -> ±9 ジャンプせず前文節へ直接移行
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);
            out = sendChecked(specialKey(mokz::KeyCode::Space));
            out = sendChecked(specialKey(mokz::KeyCode::PageDown));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.candidates.selectedIndex >= 9);
            EXPECT_FALSE(linuxSession.isGridColumnNavigationActive());

            const std::string chosenLeft = out.preeditSegments[static_cast<size_t>(symSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx - 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(symSegIdx)].text, chosenLeft);
        }

        // (b) 単漢字展開中でも 1 列 UI ではグリッド列移動せず Left/Right で即座に前後文節へ移行すること
        linuxSession.reset();
        (void)typeRaw("kyouhakoutenki");
        out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        int kouSegIdx = -1;
        for (size_t i = 0; i < out.preeditSegments.size(); ++i) {
            if (out.preeditSegments[i].text == "候0") {
                kouSegIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(kouSegIdx > 0 && kouSegIdx + 1 < static_cast<int>(out.preeditSegments.size()));
        if (kouSegIdx > 0 && kouSegIdx + 1 < static_cast<int>(out.preeditSegments.size())) {
            for (int step = 0; step < 8 && out.activeSegmentIndex < kouSegIdx; ++step) {
                out = sendChecked(specialKey(mokz::KeyCode::Right));
            }
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);

            auto openSingleKanjiByTypedKind = [&]() -> mokz::SessionOutput {
                auto g = sendChecked(specialKey(mokz::KeyCode::Space)); // γ
                EXPECT_EQ(g.candidates.itemKinds.size(), g.candidates.items.size());
                int triggerIdx = -1;
                for (size_t i = 0; i < g.candidates.itemKinds.size(); ++i) {
                    if (g.candidates.itemKinds[i] == mokz::CandidateKind::ExpandSingleKanji) {
                        triggerIdx = static_cast<int>(i);
                        break;
                    }
                }
                EXPECT_TRUE(triggerIdx >= 0);
                if (triggerIdx >= 0) {
                    g = linuxSession.selectCandidate(triggerIdx);
                }
                return g;
            };

            out = openSingleKanjiByTypedKind();
            EXPECT_TRUE(out.singleKanjiExpanded);
            EXPECT_TRUE(out.candidates.items.size() >= 10u);
            EXPECT_FALSE(linuxSession.isGridColumnNavigationActive());

            // 単漢字展開中の Right -> +9 ジャンプせず次文節 (kouSegIdx + 1) へ直接移行
            const std::string chosenSkRight = out.candidates.items[0];
            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_FALSE(out.singleKanjiExpanded);
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx + 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(kouSegIdx)].text, chosenSkRight);

            // 単漢字展開中の Left -> -9 ジャンプせず前文節 (kouSegIdx - 1) へ直接移行
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);
            out = openSingleKanjiByTypedKind();
            EXPECT_TRUE(out.singleKanjiExpanded);
            out = sendChecked(specialKey(mokz::KeyCode::PageDown)); // 2 ページ目へ進めても
            EXPECT_TRUE(out.candidates.selectedIndex >= 9);
            EXPECT_FALSE(linuxSession.isGridColumnNavigationActive());

            const std::string chosenSkLeft = out.preeditSegments[static_cast<size_t>(kouSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_FALSE(out.singleKanjiExpanded);
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx - 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(kouSegIdx)].text, chosenSkLeft);

            // F7 変換および Shift+Left/Right で singleKanjiExpanded が必ず false にリセットされること
            out = sendChecked(specialKey(mokz::KeyCode::Right));
            out = openSingleKanjiByTypedKind();
            EXPECT_TRUE(out.singleKanjiExpanded);
            out = sendChecked(specialKey(mokz::KeyCode::F7));
            EXPECT_FALSE(out.singleKanjiExpanded);

            out = openSingleKanjiByTypedKind();
            EXPECT_TRUE(out.singleKanjiExpanded);
            out = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
            EXPECT_FALSE(out.singleKanjiExpanded);
        }
    }

    // 2. Windows TSF 4x9 グリッド能力: supportsGridNavigation = true, pageSize = 9, maxGridCols = 4
    //    単漢字展開直後から 4 列グリッド列移動が有効になり、右端/左端で文節移行する #29 挙動を維持
    {
        mokz::MokzSession winSession(rt, mokz::FrontendCapabilities::windowsTsfGrid());
        EXPECT_TRUE(winSession.capabilities().supportsGridNavigation);
        EXPECT_EQ(winSession.capabilities().pageSize, mokz::kDefaultCandidatePageSize);
        EXPECT_EQ(winSession.capabilities().maxGridCols, mokz::kDefaultCandidateGridMaxCols);

        for (char c : std::string("kyouhakoutenki")) {
            EXPECT_TRUE(winSession.handleKeyEvent(asciiKey(c)).consumed);
        }
        auto out = winSession.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        int kouSegIdx = -1;
        for (size_t i = 0; i < out.preeditSegments.size(); ++i) {
            if (out.preeditSegments[i].text == "候0") {
                kouSegIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(kouSegIdx > 0 && kouSegIdx + 1 < static_cast<int>(out.preeditSegments.size()));
        if (kouSegIdx > 0 && kouSegIdx + 1 < static_cast<int>(out.preeditSegments.size())) {
            for (int step = 0; step < 8 && out.activeSegmentIndex < kouSegIdx; ++step) {
                out = winSession.handleKeyEvent(specialKey(mokz::KeyCode::Right));
            }
            out = winSession.handleKeyEvent(specialKey(mokz::KeyCode::Space));
            int triggerIdx = -1;
            for (size_t i = 0; i < out.candidates.itemKinds.size(); ++i) {
                if (out.candidates.itemKinds[i] == mokz::CandidateKind::ExpandSingleKanji) {
                    triggerIdx = static_cast<int>(i);
                    break;
                }
            }
            EXPECT_TRUE(triggerIdx >= 0);
            if (triggerIdx >= 0) {
                out = winSession.selectCandidate(triggerIdx);
                EXPECT_TRUE(out.singleKanjiExpanded);
                EXPECT_TRUE(winSession.isGridColumnNavigationActive());

                // TSF 4x9 グリッドでは Right で +9 列移動 (γ -> γ)
                out = winSession.handleKeyEvent(specialKey(mokz::KeyCode::Right));
                EXPECT_TRUE(out.candidates.visible);
                EXPECT_TRUE(out.singleKanjiExpanded);
                EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);
                EXPECT_EQ(out.candidates.selectedIndex, 9);
            }
        }
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST_MAIN()
