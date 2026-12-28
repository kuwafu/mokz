#include "mokz_session_test_helpers.hpp"
#include <map>

using namespace mokz_session_test;

MOKZ_TEST(Issue19ConvertingCharCaretAndAutoSegmentFollow) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue19_caret";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);
    // 本テストは BS->ε および γ Enter->β の msime 仕様（Phase 3 対象）を検証する
    session.setProfile(mokz::KeymapProfile::MsIme);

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

    // Phase 3 確定仕様: 状態 γ (1列リスト) で Right -> 選択候補を反映して候補窓を開いたまま (γ 維持) 文節 1 へ追従
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_TRUE(session.isCharCaretMode());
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

    // B2 フラット編集 (msime): 状態 β での BackSpace はフォーカス文節 0 に関わらず確定前全文を漢字混じりのまま
    // 1 本のフラットバッファ (ALPHA) へ展開し末尾 1 文字 ('気') を削除する
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.preeditSegments.size(), size_t{1});
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は") + chosenSeg1Word + "天");
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Underline);
    EXPECT_EQ(out.charPos, 6);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    EXPECT_FALSE(session.isCharCaretMode());
    EXPECT_TRUE(session.isFlatConvertedEdit());
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape));
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(out.hasComposition);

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

    // B2 フラット編集: 文節 2 ("天気") を選択した状態で BackSpace -> フラットバッファ ("今日は良い天", charPos == 6)
    for (char c : std::string("kyouhaiitenki")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_FALSE(out.candidates.visible);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_EQ(out.activeSegmentIndex, 2);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("今日は良い天"));
    EXPECT_EQ(out.charPos, 6);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #20: 英語判定文節の日本語フォールバック候補注入・F6..F8 貫通・英語抑止再変換・#19 キャレット整合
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
    // Phase 3 確定仕様: γ (1列リスト) で Right -> 選択候補を反映し候補窓を開いたまま (γ 維持) 文節 1 ("説明の") へ追従
    const std::string chosenSeg0 = out.preeditSegments[0].text;
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_TRUE(out.candidates.visible);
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

        // Phase 3 確定仕様: γ (1列リスト) で Left -> 選択候補を反映し候補窓を開いたまま (γ 維持) 文節 0 へ追従
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(out.candidates.visible);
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
    // 本テストは BS->ε / γ Esc->β / γ Enter->β の msime 仕様（Phase 3 対象）を検証する
    session.setProfile(mokz::KeymapProfile::MsIme);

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

        // β で Shift+Esc (seg 2 選択時) -> α 全戻し、縦棒キャレットは全体末尾 (9)
        // （msime Table B では単発 Esc in β は RevertSegmentToEdit -> ε）
        out = sendChecked(specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Shift));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうはいいてんき"));
        EXPECT_EQ(out.charPos, 9);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

        // 再変換し seg 1 で Shift+Esc -> α 復帰、縦棒キャレットは全体末尾 (9)
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        out = sendChecked(specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Shift));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("きょうはいいてんき"));
        EXPECT_EQ(out.charPos, 9);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));

        // 再変換し seg 0 で Shift+Esc -> α 復帰、縦棒キャレットは全体末尾 (9)
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.activeSegmentIndex, 0);
        out = sendChecked(specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Shift));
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

        // B2 フラット編集 (msime): β で非末尾文節 (seg 0: "今日は") 選択中の BackSpace ->
        // 確定前全文を漢字混じりフラットバッファ (ALPHA) へ展開し末尾 1 文字 ('気') を削除 ("今日は良い天", charPos == 6)
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(out.hasComposition);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い天"));
        EXPECT_EQ(out.charPos, 6);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(std::string("今日は良い天").size()));
        // 連続 BackSpace で文節末尾をまたいでさらに削除 ("今日は良い", charPos == 5)
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い"));
        EXPECT_EQ(out.charPos, 5);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(std::string("今日は良い").size()));
        // Space -> β（候補窓閉）
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        expectCaretAtCompositionEnd(out);

        // β で中間文節 (seg 1: "良い") 選択中の BackSpace -> やはりフラットバッファ ("今日は良い天")
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い天"));
        EXPECT_EQ(out.charPos, 6);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(std::string("今日は良い天").size()));

        // Phase 3 Table B: 状態 γ での BackSpace -> ClosePopup（β へ閉じる・選択候補保持）。
        // 続けて β で BackSpace -> B2 フラットバッファへ展開、Space で β へ再変換。
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        out = sendChecked(specialKey(mokz::KeyCode::Space)); // γ (seg 0)
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        expectCaretAtCompositionEnd(out);
        const std::string expectedSeg0 = out.preeditSegments[0].text;
        EXPECT_TRUE(static_cast<int>(mokz::KanaUtils::countUtf8Chars(expectedSeg0)) >= 2);
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // γ -> β (ClosePopup, 保持)
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments[0].text, expectedSeg0);
        const std::string expectedSeg1 = out.preeditSegments[1].text;

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // β -> ALPHA フラット ("<seg0><seg1>天")
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(out.hasComposition);
        const std::string expectedFlatFull = expectedSeg0 + expectedSeg1 + "天";
        EXPECT_EQ(joinPreedit(out), expectedFlatFull);
        EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(expectedFlatFull)));
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(expectedFlatFull.size()));
        // 削除後の Space で再変換 (ALPHA -> β) が発火すること
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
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
    //            Enter(γ->β), Esc(γ->β ClosePopup 保持), Shift+Left/Right(γ->γ)
    // -----------------------------------------------------------------------
    {
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);

        // Space で β -> γ（候補長が "今日は"(3) -> "京は"(2) へ変わっても縦棒はコンポジション全体末尾へ同期）
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京は"));
        expectCaretAtCompositionEnd(out);

        // Phase 3 Table B: γ で Esc -> ClosePopup（ロールバック巻き戻しせず "京は" を保持して β へ閉じる）
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京は"));
        expectCaretAtCompositionEnd(out);

        // 再度 Space で γ -> "京は" を選択し Enter -> 全文確定せずポップを閉じて β へ戻る (γ -> β)
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        out = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        expectCaretAtCompositionEnd(out);

        // Phase 3 確定仕様: β で Right -> seg 1 ("良い")、Space で γ -> "好い" 選択:
        // 1列リスト表示中の γ で Left を押すと "好い" を反映し候補窓を開いたまま (γ 維持) seg 0 へ追従
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments[1].text, std::string("好い"));
        expectCaretAtCompositionEnd(out);
        out = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(out.candidates.visible);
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

        // β -> γ で候補ポップ展開 (msime Table B では Space で展開): "ここで" が 2〜4 位 (index 1..3) に浮上
        out = sendChecked(specialKey(mokz::KeyCode::Space));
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

            // Phase 3 Table B: γ で Esc -> ClosePopup（選択中の "ここで履き物を脱ぐ" を保持して β へ閉じる）
            out = sendChecked(specialKey(mokz::KeyCode::Escape));
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_EQ(out.preeditSegments.size(), size_t{3});
            EXPECT_EQ(out.preeditSegments[0].text, std::string("ここで"));
            EXPECT_EQ(out.preeditSegments[1].text, std::string("履き物を"));
            EXPECT_EQ(out.preeditSegments[2].text, std::string("脱ぐ"));
            expectCaretAtCompositionEnd(out);

            // 再度 β -> Enter -> "ここで履き物を脱ぐ" 確定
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

        out = sendChecked(specialKey(mokz::KeyCode::Space));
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
    // 本テストは β->BS->ε 等の msime 仕様（Phase 3 対象）を検証する
    session.setProfile(mokz::KeymapProfile::MsIme);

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

    // 1. 単一文節 ("きょうは" -> "今日は"): β で BackSpace -> B2 フラット編集 "今日" -> Space で β 再変換
    {
        session.reset();
        (void)typeRaw("kyouha");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今日は"));
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(joinPreedit(out), std::string("今日"));
        expectCaretAtEnd(out);

        // 削除後に Space -> 漢字混じりバッファ ("今日") のまま β へ再変換
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(joinPreedit(out), std::string("今日"));
        // Space で γ を展開して候補内容を確認
        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_FALSE(out.candidates.items.empty());
        EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "今日は") ==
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

    // 2. B2 フラット編集: 連続 BackSpace で 0 文字到達時はそのまま IDLE へ遷移
    {
        session.reset();
        (void)typeRaw("kyouha");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(joinPreedit(out), std::string("今日は"));

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "今日" (ALPHA)
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今日"));
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "今" (ALPHA)
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("今"));
        expectCaretAtEnd(out);

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // 全消し -> IDLE
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_TRUE(joinPreedit(out).empty());
    }

    // 3. 複数文節 ("きょうはいいてんき" -> ["今日は", "良い", "天気"]):
    //    B2 フラット編集で文節境界を突き抜けて全消し (IDLE) まで連続削除できること
    {
        session.reset();
        (void)typeRaw("kyouhaiitenki");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(joinPreedit(out), std::string("今日は良い天気"));
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 2);

        const std::vector<std::string> expectedSteps = {
            "今日は良い天", "今日は良い", "今日は良", "今日は", "今日", "今", ""
        };
        for (const auto& exp : expectedSteps) {
            out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
            EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(joinPreedit(out), exp);
            EXPECT_EQ(out.hasComposition, !exp.empty());
            expectCaretAtEnd(out);
        }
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

        // Right -> seg 0 に "京は" を反映して候補窓を開いたまま (γ 維持) seg 1 ("良い") へ追従
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.activeSegmentIndex, 1);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京は"));
        EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
        expectCaretAtEnd(out);

        // seg 1 で γ -> 次候補選択後、Right -> 候補窓を開いたまま (γ 維持) seg 2 ("天気") へ追従
        out = sendChecked(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(out.candidates.visible);
        const std::string chosenSeg1 = out.preeditSegments[1].text;
        EXPECT_TRUE(chosenSeg1 != "良い");
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 2);
        EXPECT_EQ(out.preeditSegments[1].text, chosenSeg1);
        expectCaretAtEnd(out);

        // seg 2 で γ -> Left で候補窓を開いたまま (γ 維持) seg 1 へ追従
        out = sendChecked(specialKey(mokz::KeyCode::Down));
        EXPECT_TRUE(out.candidates.visible);
        const std::string chosenSeg2 = out.preeditSegments[2].text;
        out = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(out.candidates.visible);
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

            // 右端列 (col 3) での Right -> 選択候補を反映して候補窓を開いたまま (γ 維持) 次文節 (symSegIdx + 1) へ追従
            const std::string chosenRight = out.preeditSegments[static_cast<size_t>(symSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx + 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(symSegIdx)].text, chosenRight);
            expectCaretAtEnd(out);

            // symSegIdx へ戻り (γ 維持)、グリッド内 Left (col 1 -> col 0) のあと左端 Left で前文節へ追従 (γ 維持)
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);
            EXPECT_TRUE(out.candidates.visible);
            out = sendChecked(specialKey(mokz::KeyCode::PageDown)); // index 10+ (col 1)
            EXPECT_TRUE(session.isGridColumnNavigationActive());
            const int col1Idx = out.candidates.selectedIndex;
            out = sendChecked(specialKey(mokz::KeyCode::Left));     // col 0
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);
            EXPECT_EQ(out.candidates.selectedIndex, col1Idx - 9);
            const std::string chosenLeft = out.preeditSegments[static_cast<size_t>(symSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Left));     // 前文節へ追従 (γ 維持)
            EXPECT_TRUE(out.candidates.visible);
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
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_FALSE(out.singleKanjiExpanded);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx - 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(kouSegIdx)].text, chosenLeftSingle);
            expectCaretAtEnd(out);

            // (b) 右端列まで Right で進み、右端列での Right で次文節 (kouSegIdx + 1) へ追従 (γ 維持)
            out = sendChecked(specialKey(mokz::KeyCode::Right)); // kouSegIdx へ戻る (γ 維持)
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);
            EXPECT_TRUE(out.candidates.visible);
            {
                int triggerIdx = -1;
                for (size_t i = 0; i < out.candidates.items.size(); ++i) {
                    if (out.candidates.items[i] == mokz::CandidateBuilder::kSingleKanjiTriggerLabel) {
                        triggerIdx = static_cast<int>(i);
                        break;
                    }
                }
                EXPECT_TRUE(triggerIdx >= 0);
                if (triggerIdx >= 0) {
                    out = session.selectCandidate(triggerIdx);
                }
            }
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
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_FALSE(out.singleKanjiExpanded);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx + 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(kouSegIdx)].text, chosenRightSingle);
            expectCaretAtEnd(out);
        }
    }

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #39 (Batch 8): 専用状態 ε (SEGMENT_EDITING) の全仕様網羅テスト
// - β/γ 選択文節での BS 1 文字削り（漢字表示のまま 1 文字ずつ減る・ひらがな巻き戻しなし）と ε 遷移
// - 途中削り＋追記＋Space/Tab（東京都 -> BS -> 東京 + えき -> [東京][駅] in γ）
// - 全消し＋追記＋右側文節巻き込み再変換（[今日は][同仕様][もない] -> [今日は][どうしようもない] in γ）
// - 通常の β/γ でのハイブリッド自動確定維持
// - Enter（pending フラッシュ含む全体確定）、Esc（β/γ 元状態への完全ロールバック）
// - Left/Right（固定プレフィックス/追記部境界を跨ぐカーソル移動・途中挿入・Delete）
// - 空文節での追加 BS 安全 no-op（leftSegments 不破壊）と単一文節空での IDLE 遷移
// - 英語混在入力 (Shift+大文字 / 一時英数)、F6..F10、I-4 未確定上限ガード、未処理ナビキー安全消費＆wouldConsume() 一致
MOKZ_TEST(Issue39SegmentEditingModeEpsilonComprehensive) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue39_epsilon";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    std::filesystem::create_directories(synthDir, ec);

    // 決定的合成モデル（東京/駅、今日は/同仕様/もない/どうしようもない）
    {
        struct Entry {
            std::string yomi;
            std::string surface;
            uint16_t lid;
            uint16_t rid;
            int16_t cost;
        };
        std::vector<Entry> entries = {
            {"きょう", "今日", 1, 1, 100},
            {"は", "は", 2, 2, 50},
            {"どうしよう", "同仕様", 1, 1, 100},
            {"どうしよう", "どうしよう", 1, 1, 900},
            {"もない", "もない", 2, 2, 80},
            {"どうしようもない", "どうしようもない", 1, 1, 50},
            {"とうきょうと", "東京都", 1, 1, 80},
            {"とうきょう", "東京", 1, 1, 100},
            {"えき", "駅", 1, 1, 90},
            {"えき", "液", 1, 1, 400},
            {"あ", "あ", 1, 1, 100},
            {"か", "か", 2, 2, 80},
            {"ん", "ん", 2, 2, 80},
        };
        marisa::Keyset keyset;
        for (const auto& e : entries) {
            keyset.push_back(e.yomi.c_str(), e.yomi.size());
        }
        marisa::Trie trie;
        trie.build(keyset);
        const auto tmpMarisa = synthDir / "_tmp_eps.marisa";
        trie.save(tmpMarisa.string().c_str());
        std::vector<char> marisaBytes;
        {
            std::ifstream ifs(tmpMarisa, std::ios::binary | std::ios::ate);
            EXPECT_TRUE(static_cast<bool>(ifs));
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
            EXPECT_TRUE(trie.lookup(agent));
            byKeyId[agent.key().id()].push_back(e);
        }
        std::vector<uint32_t> tokenOffsets;
        std::vector<hp_ime::WordToken> tokens;
        std::vector<char> stringPool;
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

        constexpr uint32_t kPosCount = 4;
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
            std::ofstream ofs(synthDir / "reranker.bin", std::ios::binary | std::ios::trunc);
            ofs.write(rerankBuf.data(), static_cast<std::streamsize>(rerankBuf.size()));
        }
    }

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime);
    // ε (SEGMENT_EDITING) は msime 専用（Phase 3 対象）
    session.setProfile(mokz::KeymapProfile::MsIme);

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

    // 1. B2 フラット編集 途中削り＋追記＋Space/Tab: [東京都] -> BS×1 (東京, ALPHA) -> "eki" (東京えき) -> Space/Tab -> β
    for (mokz::KeyCode trigger : {mokz::KeyCode::Space, mokz::KeyCode::Tab}) {
        session.reset();
        (void)typeRaw("toukyouto");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("東京都"));

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // ALPHA フラット: "東京"
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(joinPreedit(out), std::string("東京"));
        EXPECT_EQ(out.charPos, 2);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(std::string("東京").size()));

        // B2 フラット編集中の文字追記は自動確定せず追記される
        out = typeRaw("eki");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(joinPreedit(out), std::string("東京えき"));
        EXPECT_EQ(out.charPos, 4);
        EXPECT_EQ(out.preeditCursorByte, static_cast<int>(std::string("東京えき").size()));

        if (trigger == mokz::KeyCode::Space) {
            out = sendChecked(specialKey(trigger));
            EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(joinPreedit(out), std::string("東京駅"));
        } else {
            // flatConvertedEdit_ 中は不要な予測ポップアップ (Tab) を抑止する
            out = sendChecked(specialKey(trigger));
            EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_EQ(joinPreedit(out), std::string("東京えき"));
        }
    }

    // 2. 全消し＋追記＋右側文節巻き込み再変換 & 空文節での追加 BS 安全 no-op
    //    [今日は][同仕様][もない] を作るため kyouha + doushiyou + monai ではなく、
    //    まずは kyouha(今日は) + doushiyou(同仕様) + monai(もない) を変換する。
    //    ("どうしようもない" が辞書一語でも 1 回目は "同仕様" を選ぶ/直接構築する)
    {
        session.reset();
        // まず "どうしよう" を "同仕様" に変換確定せず、3 文節になる読みをテストする
        // 辞書上 "どうしようもない" の方がコスト低いので、Shift+Left で [今日は][同仕様][もない] 状態を作る
        (void)typeRaw("kyouhadoushiyoumonai");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        // seg 1 へ移動して "どうしようもない" (8文字) を 3 回縮め、[今日は][同仕様][もない] を構築
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        for (int shrink = 0; shrink < 3; ++shrink) {
            out = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
        }
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("同仕様"));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("もない"));
        EXPECT_EQ(out.activeSegmentIndex, 1);

        // 中間文節の全消し＋追記＋右側文節巻き込み再変換 & 空文節での追加 BS 安全 no-op
        // (β+BS は常に末尾文節対象のため、中間文節 seg 1 は Shift+BS (RevertSegmentToEdit) で ε へ入る)
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift));
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("どうしよう"));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("もない"));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        EXPECT_EQ(out.charPos, 8); // "今日は"(3) + "どうしよう"(5)

        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_EQ(out.preeditSegments[1].text, std::string("どうしよ"));
        EXPECT_EQ(out.charPos, 7);

        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "どうし"
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "どう"
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "ど"
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // ""
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string(""));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("もない"));
        EXPECT_EQ(out.charPos, 3);

        // 空文節での追加 BS 境界動作: leftSegments ("今日は") を破壊せず安全 no-op で ε 維持
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string(""));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("もない"));
        EXPECT_EQ(out.charPos, 3);

        // そのまま "doushiyou" を打ち直し -> Space で左側 [今日は] 固定＋右側 [もない] 巻き込み再変換 (ε -> γ)
        out = typeRaw("doushiyou");
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("どうしよう"));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("もない"));

        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("どうしようもない"));
        EXPECT_EQ(out.activeSegmentIndex, 1);
    }

    // 3. ハイブリッド自動確定ルール: 通常の β / γ での文字入力は引き続き自動確定 (Δ -> α)
    {
        // β で自動確定
        session.reset();
        (void)typeRaw("toukyouto");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        out = sendChecked(asciiKey('a'));
        EXPECT_EQ(out.committedText, std::string("東京都"));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("あ"));

        // γ（候補ポップ表示中）でも通常時は自動確定
        session.reset();
        (void)typeRaw("toukyouto");
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
        out = sendChecked(specialKey(mokz::KeyCode::Space)); // γ
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(out.candidates.visible);
        const std::string gammaCommittedExpected = joinPreedit(out);
        EXPECT_FALSE(gammaCommittedExpected.empty());
        out = sendChecked(asciiKey('a'));
        EXPECT_EQ(out.committedText, gammaCommittedExpected);
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("あ"));
    }

    // 4. Esc 完全ロールバック（ε: Shift+BS 発）および B2 フラット編集 1 文字全消し
    {
        // β -> Shift+BS (ε) -> 追記 -> Esc -> 元の β へ完全復元
        session.reset();
        (void)typeRaw("toukyouto");
        auto origBeta = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(origBeta.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(origBeta.candidates.visible);

        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift));
        (void)typeRaw("eki");
        auto rolled = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(rolled.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(rolled.candidates.visible);
        EXPECT_TRUE(rolled.committedText.empty());
        EXPECT_EQ(joinPreedit(rolled), std::string("東京都"));

        // 単一 1 文字文節 ("駅") の γ で BS は ClosePopup -> β ("液" 保持)、
        // 続けて β で BS -> B2 フラット編集でそのまま IDLE へ遷移
        session.reset();
        (void)typeRaw("eki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β: "駅"
        auto origGamma = sendChecked(specialKey(mokz::KeyCode::Space)); // γ: 候補 1 ("液" / 1文字)
        EXPECT_TRUE(origGamma.candidates.visible);
        EXPECT_EQ(origGamma.candidates.selectedIndex, 1);
        EXPECT_EQ(joinPreedit(origGamma), std::string("液"));

        auto closedBeta = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(closedBeta.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(closedBeta.candidates.visible);
        EXPECT_EQ(joinPreedit(closedBeta), std::string("液"));

        auto idleOut = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(idleOut.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(idleOut.hasComposition);
        EXPECT_TRUE(joinPreedit(idleOut).empty());

        // 2 文字以上の γ ("とうきょうと") で γ -> ClosePopup(β) -> Shift+BS(ε) -> Esc で β ロールバックを確認
        (void)typeRaw("toukyouto");
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
        origGamma = sendChecked(specialKey(mokz::KeyCode::Space)); // γ (候補 1)
        EXPECT_TRUE(origGamma.candidates.visible);
        const std::string gammaSurface = joinPreedit(origGamma);
        closedBeta = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // ClosePopup -> β (保持)
        EXPECT_EQ(closedBeta.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(closedBeta.candidates.visible);
        EXPECT_EQ(joinPreedit(closedBeta), gammaSurface);
        auto eps = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // β -> ε
        EXPECT_EQ(eps.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_FALSE(eps.candidates.visible);
        (void)typeRaw("ka");
        rolled = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(rolled.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(rolled.candidates.visible);
        EXPECT_EQ(joinPreedit(rolled), gammaSurface);
    }

    // 5. Enter（pending フラッシュ含む全体確定）& ε (Shift+BS 発) での途中挿入・Delete・未処理ナビキー消費
    {
        session.reset();
        (void)typeRaw("toukyouto");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));     // β: "東京都"
        auto out = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // ε: "とうきょうと"(6)
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_EQ(joinPreedit(out), std::string("とうきょうと"));
        EXPECT_EQ(out.charPos, 6);
        out = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "とうきょう"(5)
        EXPECT_EQ(out.charPos, 5);

        out = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_EQ(joinPreedit(out), std::string("とうきょう"));
        EXPECT_EQ(out.charPos, 4);
        // Ctrl+Left で文節内先頭 (0)、Ctrl+Right で末尾 (5)
        out = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Ctrl));
        EXPECT_EQ(out.charPos, 0);
        out = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Ctrl));
        EXPECT_EQ(out.charPos, 5);

        // 先頭へ戻り 1 へ移動して 'a' ("あ") 挿入 -> "とあうきょう"、Delete で "う" 削除 -> "とあきょう"
        out = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Ctrl));
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.charPos, 1);
        out = sendChecked(asciiKey('a'));
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_EQ(joinPreedit(out), std::string("とあうきょう"));
        EXPECT_EQ(out.charPos, 2);
        out = sendChecked(specialKey(mokz::KeyCode::Delete));
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_EQ(joinPreedit(out), std::string("とあきょう"));
        EXPECT_EQ(out.charPos, 2);

        // 未処理ナビキー (Up / Down / PageUp / PageDown / Home / End) が漏れず安全消費
        for (const auto& nav : {
                 specialKey(mokz::KeyCode::Up),
                 specialKey(mokz::KeyCode::Down),
                 specialKey(mokz::KeyCode::PageUp),
                 specialKey(mokz::KeyCode::PageDown),
                 specialKey(mokz::KeyCode::Home),
                 specialKey(mokz::KeyCode::End),
             }) {
            out = sendChecked(nav);
            EXPECT_TRUE(out.consumed);
            EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
            EXPECT_EQ(joinPreedit(out), std::string("とあきょう"));
        }

        // Shift+Left / Shift+Right は非空 ε 内でカーソル移動
        out = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
        EXPECT_EQ(out.charPos, 1);
        out = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
        EXPECT_EQ(out.charPos, 2);

        // 未確定子音 'n' を残したまま Enter -> 'ん' へフラッシュして全文確定 ("とあんきょう") & IDLE
        out = sendChecked(asciiKey('n'));
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_EQ(joinPreedit(out), std::string("とあnきょう"));
        out = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(out.committedText, std::string("とあんきょう"));
    }

    // 6. B2 フラット編集 & ε 中の英語混在入力 (Shift+大文字の一時英数) と F7 カタカナ変換
    {
        session.reset();
        (void)typeRaw("toukyouto");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // B2 フラット編集: "東京"

        // Shift+大文字 'G' -> 自動確定せず ALPHA のまま一時英数モードで "東京G"
        auto out = sendChecked(asciiKey('G', mokz::KeyMod_Shift));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(joinPreedit(out), std::string("東京G"));
        out = typeRaw("it");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("東京Git"));
        out = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_EQ(out.committedText, std::string("東京Git"));

        // Phase 3 Table B: F7 カタカナ変換 in ε (Shift+BS 発) -> β 遷移
        (void)typeRaw("toukyouto");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift));
        for (int i = 0; i < 6; ++i) (void)sendChecked(specialKey(mokz::KeyCode::BackSpace));
        (void)typeRaw("eki");
        out = sendChecked(specialKey(mokz::KeyCode::F7));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("エキ"));
    }

    // 7. I-4 未確定上限ガード in ε (Shift+BS 発): 上限到達後もクラッシュ・無限伸長せず安全に消費
    {
        session.reset();
        (void)typeRaw("toukyouto");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto out = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // ε
        EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        for (size_t i = 0; i < mokz::kMaxPreeditChars + 16; ++i) {
            out = sendChecked(asciiKey('a'));
            EXPECT_TRUE(out.consumed);
            EXPECT_EQ(out.mode, mokz::ImeMode::SEGMENT_EDITING);
        }
        const std::string full = joinPreedit(out);
        EXPECT_TRUE(mokz::KanaUtils::countUtf8Chars(full) <= mokz::kMaxPreeditChars);
        EXPECT_TRUE(full.size() <= mokz::kMaxPreeditBytes);
    }

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #35 (S-1 / S-5):
// - S-1: selectCandidate() で別区切り候補（文節長違い）をマウスクリック確定しても文字重複・誤学習しないこと
// - S-5: INPUTTING 英語プレビュー中の Shift+大文字がかな巻き戻しを起こさないこと、
//        tempAsciiMode_ / CONVERT_STAGE1 のキー漏れ防止、および Ctrl/Alt ショートカット透過整合
MOKZ_TEST(Issue35_S1ClickResegmentAndS5EnglishPreviewAndKeyGuards) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue35_s15";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    // リポジトリ内の en_dict.bin があればロードして "linux" 英語プレビューを実検証する
    bool enDictLoaded = false;
    {
        namespace fs = std::filesystem;
        fs::path cur = fs::current_path(ec);
        for (int depth = 0; depth < 6; ++depth) {
            const fs::path cand = cur / "dict_tools" / "en_dict.bin";
            if (fs::is_regular_file(cand, ec)) {
                enDictLoaded = runtime.loadEnDict(cand);
                break;
            }
            if (!cur.has_parent_path() || cur == cur.parent_path()) break;
            cur = cur.parent_path();
        }
    }

    mokz::MokzSession session(runtime, mokz::FrontendCapabilities::singleColumnList());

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

    // --- S-1: selectCandidate() で別区切り候補 "ここで" (len=3) を直接クリック確定しても文字脱落・重複・誤学習なし ---
    {
        const auto altDir = synthDir / "alt_s1";
        std::filesystem::create_directories(altDir, ec);
        {
            struct Entry { std::string yomi, surface; uint16_t lid, rid; int16_t cost; };
            const std::vector<Entry> entries = {
                {"ここ", "ここ", 1, 1, 100}, {"で", "で", 2, 2, 50}, {"は", "は", 2, 2, 50},
                {"きもの", "着物", 1, 1, 100}, {"はきもの", "履き物", 1, 1, 2200},
                {"を", "を", 2, 2, 50}, {"ぬぐ", "脱ぐ", 3, 3, 100},
            };
            marisa::Keyset ks;
            std::map<std::string, std::vector<Entry>> grouped;
            for (const auto& e : entries) grouped[e.yomi].push_back(e);
            for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());
            marisa::Trie trie;
            trie.build(ks);
            const auto tp = altDir / "tmp_s1.marisa";
            trie.save(tp.string().c_str());
            std::ifstream tif(tp, std::ios::binary);
            std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)), std::istreambuf_iterator<char>());
            tif.close();
            std::filesystem::remove(tp, ec);
            std::vector<uint32_t> tokOffs(trie.size() + 1, 0);
            std::vector<hp_ime::WordToken> toks;
            std::string pool;
            std::vector<std::vector<Entry>> byId(trie.size());
            marisa::Agent ag;
            for (const auto& [y, vec] : grouped) { ag.set_query(y.c_str(), y.size()); if (trie.lookup(ag)) byId[ag.key().id()] = vec; }
            for (size_t id = 0; id < trie.size(); ++id) {
                tokOffs[id] = static_cast<uint32_t>(toks.size());
                for (const auto& e : byId[id]) {
                    hp_ime::WordToken wt{};
                    wt.string_offset = static_cast<uint32_t>(pool.size());
                    pool.append(e.surface); pool.push_back('\0');
                    wt.left_pos_id = e.lid; wt.right_pos_id = e.rid; wt.cost = e.cost;
                    toks.push_back(wt);
                }
            }
            tokOffs[trie.size()] = static_cast<uint32_t>(toks.size());
            constexpr uint32_t kPosDim = 8;
            std::vector<int16_t> pm(kPosDim * kPosDim, 200);
            for (uint32_t r = 0; r < kPosDim; ++r) pm[r * kPosDim + 0] = 0;
            pm[0 * kPosDim + 2] = 2500; pm[1 * kPosDim + 2] = 50; pm[2 * kPosDim + 2] = 50;
            pm[2 * kPosDim + 1] = 80; pm[2 * kPosDim + 3] = 80; pm[3 * kPosDim + 1] = 80; pm[1 * kPosDim + 1] = 120;
            hp_ime::DictHeader dh{};
            std::memcpy(dh.magic, "MYIMEDIC", 8); dh.version = 1;
            dh.marisa_size = static_cast<uint32_t>(trieBytes.size());
            dh.marisa_offset = hp_ime::align64(sizeof(hp_ime::DictHeader));
            const uint64_t tokOff = hp_ime::align64(dh.marisa_offset + dh.marisa_size);
            const uint64_t tokOffBytes = (static_cast<uint64_t>(trie.size()) + 1ULL) * sizeof(uint32_t);
            dh.token_table_offset = hp_ime::align64(tokOff + tokOffBytes);
            dh.token_count = static_cast<uint32_t>(toks.size()); dh.token_stride = sizeof(hp_ime::WordToken);
            dh.string_pool_offset = hp_ime::align64(dh.token_table_offset + toks.size() * sizeof(hp_ime::WordToken));
            dh.string_pool_size = static_cast<uint32_t>(pool.size()); dh.pos_count = kPosDim;
            dh.pos_matrix_offset = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);
            std::vector<char> db(dh.pos_matrix_offset + pm.size() * sizeof(int16_t), 0);
            std::memcpy(db.data(), &dh, sizeof(dh));
            std::memcpy(db.data() + dh.marisa_offset, trieBytes.data(), trieBytes.size());
            std::memcpy(db.data() + tokOff, tokOffs.data(), tokOffBytes);
            std::memcpy(db.data() + dh.token_table_offset, toks.data(), toks.size() * sizeof(hp_ime::WordToken));
            std::memcpy(db.data() + dh.string_pool_offset, pool.data(), pool.size());
            std::memcpy(db.data() + dh.pos_matrix_offset, pm.data(), pm.size() * sizeof(int16_t));
            std::ofstream(altDir / "dict.bin", std::ios::binary | std::ios::trunc).write(db.data(), static_cast<std::streamsize>(db.size()));
            std::filesystem::copy_file(synthDir / "kenlm.binary", altDir / "kenlm.binary", std::filesystem::copy_options::overwrite_existing, ec);
            std::filesystem::copy_file(synthDir / "reranker.bin", altDir / "reranker.bin", std::filesystem::copy_options::overwrite_existing, ec);
        }

        mokz::EngineRuntime altRt;
        EXPECT_TRUE(altRt.init(altDir, altDir / "user"));
        mokz::MokzSession altSession(altRt, mokz::FrontendCapabilities::singleColumnList());
        for (char c : std::string("kokodehakimonowonugu")) {
            EXPECT_TRUE(altSession.handleKeyEvent(asciiKey(c)).consumed);
        }
        (void)altSession.handleKeyEvent(specialKey(mokz::KeyCode::Space)); // β: ["ここでは", "着物を", "脱ぐ"]
        auto gamma = altSession.handleKeyEvent(specialKey(mokz::KeyCode::Space)); // γ (seg 0: len=4)
        EXPECT_TRUE(gamma.candidates.visible);

        int altIdx = -1;
        for (size_t i = 0; i < gamma.candidates.items.size(); ++i) {
            if (gamma.candidates.items[i] == "ここで") {
                altIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(altIdx >= 0);
        // Down 等を経由せず直接マウスクリック確定
        auto clicked = altSession.selectCandidate(altIdx);
        EXPECT_TRUE(clicked.consumed);
        EXPECT_FALSE(clicked.hasComposition);
        // "は" が消えて "ここで着物を脱ぐ" にならず、正確に "ここで履き物を脱ぐ" が確定する
        EXPECT_EQ(clicked.committedText, std::string("ここで履き物を脱ぐ"));

        // 誤学習 ("ここでは" -> "ここで") が記録されていないこと
        const auto wrongHist = altRt.history().getCommitExact("ここでは");
        EXPECT_TRUE(std::find(wrongHist.begin(), wrongHist.end(), "ここで") == wrongHist.end());
    }

    // --- S-5a: INPUTTING 英語プレビュー中 ("linux" -> "Linux") に Shift+P -> "ぃぬxP" へ崩れず "LinuxP" になること ---
    if (enDictLoaded) {
        session.reset();
        auto out = typeRaw("linux");
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(out), std::string("Linux"));

        out = sendChecked(asciiKey('P', mokz::KeyMod_Shift));
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("LinuxP"));
    }

    // --- S-5b: tempAsciiMode_ 中の Tab / Up / Down / PageUp / PageDown が未消費漏れしないこと ---
    {
        session.reset();
        auto out = sendChecked(asciiKey('G', mokz::KeyMod_Shift));
        out = typeRaw("it");
        EXPECT_TRUE(out.tempAsciiMode);
        EXPECT_EQ(joinPreedit(out), std::string("Git"));

        for (const auto& nav : {
                 specialKey(mokz::KeyCode::Tab),
                 specialKey(mokz::KeyCode::Up),
                 specialKey(mokz::KeyCode::Down),
                 specialKey(mokz::KeyCode::PageUp),
                 specialKey(mokz::KeyCode::PageDown),
             }) {
            out = sendChecked(nav);
            EXPECT_TRUE(out.consumed);
            EXPECT_TRUE(out.tempAsciiMode);
            EXPECT_EQ(joinPreedit(out), std::string("Git"));
        }
    }

    // --- S-5c: CONVERT_STAGE1 1 列目の Left / Delete が未消費漏れしないこと ---
    {
        session.reset();
        (void)typeRaw("kanji");
        auto st1 = sendChecked(specialKey(mokz::KeyCode::Tab));
        EXPECT_EQ(st1.mode, mokz::ImeMode::CONVERT_STAGE1);
        const int selBefore = st1.candidates.selectedIndex;

        auto leftOut = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(leftOut.consumed);
        EXPECT_EQ(leftOut.mode, mokz::ImeMode::CONVERT_STAGE1);
        EXPECT_EQ(leftOut.candidates.selectedIndex, selBefore);

        auto delOut = sendChecked(specialKey(mokz::KeyCode::Delete));
        EXPECT_TRUE(delOut.consumed);
        EXPECT_EQ(delOut.mode, mokz::ImeMode::CONVERT_STAGE1);
        EXPECT_EQ(delOut.candidates.selectedIndex, selBefore);
    }

    // --- S-5d: 未割当 Ctrl / Alt / Ctrl+Shift 修飾付きキーが全モードで誤消費されないこと ---
    {
        const std::vector<mokz::KeyEvent> ctrlAltShortcuts = {
            specialKey(mokz::KeyCode::F6, mokz::KeyMod_Ctrl),
            specialKey(mokz::KeyCode::F7, mokz::KeyMod_Alt),
            specialKey(mokz::KeyCode::Space, mokz::KeyMod_Ctrl),
            specialKey(mokz::KeyCode::Space, mokz::KeyMod_Alt),
            specialKey(mokz::KeyCode::Enter, mokz::KeyMod_Ctrl | mokz::KeyMod_Shift),
            specialKey(mokz::KeyCode::Enter, mokz::KeyMod_Alt),
            specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Ctrl),
            specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Alt),
            specialKey(mokz::KeyCode::Tab, mokz::KeyMod_Ctrl),
            specialKey(mokz::KeyCode::Tab, mokz::KeyMod_Alt),
            specialKey(mokz::KeyCode::Up, mokz::KeyMod_Ctrl),
            specialKey(mokz::KeyCode::Up, mokz::KeyMod_Alt),
            specialKey(mokz::KeyCode::PageDown, mokz::KeyMod_Ctrl),
            specialKey(mokz::KeyCode::PageUp, mokz::KeyMod_Alt),
            asciiKey('z', mokz::KeyMod_Ctrl | mokz::KeyMod_Shift),
            specialKey(mokz::KeyCode::Right, mokz::KeyMod_Alt),
        };

        auto assertAllPassThrough = [&]() {
            for (const auto& ev : ctrlAltShortcuts) {
                EXPECT_FALSE(session.wouldConsume(ev));
                const auto out = session.handleKeyEvent(ev);
                EXPECT_FALSE(out.consumed);
            }
        };

        // INPUTTING
        session.reset();
        (void)typeRaw("kanji");
        assertAllPassThrough();

        // CONVERT_STAGE1
        (void)sendChecked(specialKey(mokz::KeyCode::Tab));
        EXPECT_EQ(session.mode(), mokz::ImeMode::CONVERT_STAGE1);
        assertAllPassThrough();

        // CONVERT_STAGE2 (β & γ)
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(session.mode(), mokz::ImeMode::CONVERT_STAGE2);
        assertAllPassThrough();
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        assertAllPassThrough();

        // SEGMENT_EDITING (ε: msime 専用 — γ -> BS ClosePopup(β) -> Shift+BS(ε))
        session.setProfile(mokz::KeymapProfile::MsIme);
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace));
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift));
        EXPECT_EQ(session.mode(), mokz::ImeMode::SEGMENT_EDITING);
        assertAllPassThrough();
        session.setProfile(mokz::KeymapProfile::Mozc);

        // tempAsciiMode_
        session.reset();
        (void)sendChecked(asciiKey('A', mokz::KeyMod_Shift));
        EXPECT_TRUE(session.tempAsciiMode());
        assertAllPassThrough();
    }

    std::filesystem::remove_all(synthDir, ec);
}

// Issue #51 (AUD-05): GAMMA で別区切り候補（2〜4 位）を Down / Space で通過した後に
// ① Esc キャンセル（アクション上 ClosePopup / mozc 全戻し）、② 通常候補（元文節長）復帰、
// ③ 「単漢字...」展開（キー移動+Enter および別区切り選択中からの直接クリック）の各経路で
// 元の文節境界・読み・後続文節の選択状態が破壊されないことを検証する。
MOKZ_TEST(Issue51_Aud05_GammaAltBoundaryScrollAndBackupRestore) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue51_aud05";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    std::filesystem::create_directories(synthDir, ec);

    {
        struct Entry {
            std::string yomi;
            std::string surface;
            uint16_t    lid;
            uint16_t    rid;
            int16_t     cost;
        };
        const std::vector<Entry> entries = {
            // 1) 縮小 (-1) 別区切り: "ここではきものをぬぐ"
            //    デフォルト: ["ここでは", "着物を", "脱ぐ"] / 別区切り: ["ここで", "履き物を", "脱ぐ"]
            {"ここ", "ここ", 1, 1, 100},
            {"ここ", "此処", 1, 1, 650},
            {"で", "で", 2, 2, 50},
            {"は", "は", 2, 2, 50},
            {"きもの", "着物", 1, 1, 100},
            {"きもの", "きもの", 1, 1, 550},
            {"はきもの", "履き物", 1, 1, 2200},
            {"を", "を", 2, 2, 50},
            {"ぬぐ", "脱ぐ", 3, 3, 100},
            {"ぬぐ", "ぬぐ", 3, 3, 550},
            // 2) 伸長 (+2) 別区切り: "きょうかい"
            //    デフォルト: ["今日", "会"] / 別区切り: ["教会"]
            //    ※ "きょう" は SingleKanjiDict に単漢字登録あり、"きょうかい" は単漢字登録なし
            {"きょう", "今日", 1, 1, 100},
            {"きょう", "京", 1, 1, 550},
            {"きょう", "強", 1, 1, 850},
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
        const auto triePath = synthDir / "tmp_issue51.marisa";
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
        posMatrix[0 * kPosDim + 2] = 2500;
        posMatrix[1 * kPosDim + 2] = 50;
        posMatrix[2 * kPosDim + 2] = 50;
        posMatrix[2 * kPosDim + 1] = 80;
        posMatrix[2 * kPosDim + 3] = 80;
        posMatrix[3 * kPosDim + 1] = 80;
        posMatrix[1 * kPosDim + 1] = 120;

        hp_ime::DictHeader dh{};
        std::memcpy(dh.magic, "MYIMEDIC", 8);
        dh.version                 = 1;
        dh.marisa_size             = static_cast<uint32_t>(trieBytes.size());
        dh.marisa_offset           = hp_ime::align64(sizeof(hp_ime::DictHeader));
        const uint64_t tokOff      = hp_ime::align64(dh.marisa_offset + dh.marisa_size);
        const uint64_t tokOffBytes = (static_cast<uint64_t>(trie.size()) + 1ULL) * sizeof(uint32_t);
        dh.token_table_offset      = hp_ime::align64(tokOff + tokOffBytes);
        dh.token_count             = static_cast<uint32_t>(tokens.size());
        dh.token_stride            = sizeof(hp_ime::WordToken);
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
    auto findItemIdx = [](const mokz::SessionOutput& out, std::string_view text) -> int {
        for (size_t i = 0; i < out.candidates.items.size(); ++i) {
            if (out.candidates.items[i] == text) return static_cast<int>(i);
        }
        return -1;
    };
    auto moveToCandidate = [&](mokz::SessionOutput cur, int targetIdx) {
        for (int guard = 0; guard < 64 && cur.candidates.selectedIndex != targetIdx; ++guard) {
            cur = sendChecked(specialKey(mokz::KeyCode::Down));
        }
        EXPECT_EQ(cur.candidates.selectedIndex, targetIdx);
        return cur;
    };

    // ヘルパ: "ここではきものをぬぐ" で後続文節 seg[1]="きものを", seg[2]="ぬぐ" に選択変更し seg[0] へ戻る
    auto setupCustomizedKokoBeta = [&](mokz::KeymapProfile profile) {
        session.setProfile(profile);
        session.reset();
        (void)typeRaw("kokodehakimonowonugu");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β: ["ここでは", "着物を", "脱ぐ"]
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        // seg[1] を "きものを" に変更
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 1);
        out = sendChecked(specialKey(mokz::KeyCode::Space)); // γ (seg[1])
        const int kimonoHiraIdx = findItemIdx(out, "きものを");
        EXPECT_TRUE(kimonoHiraIdx >= 0);
        out = moveToCandidate(out, kimonoHiraIdx);
        // seg[2] へ移動し "ぬぐ" に変更
        out = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(out.activeSegmentIndex, 2);
        const int nuguHiraIdx = findItemIdx(out, "ぬぐ");
        EXPECT_TRUE(nuguHiraIdx >= 0);
        out = moveToCandidate(out, nuguHiraIdx);
        // seg[0] へ戻る（γ 維持追従 -> 確定前に seg[0] へフォーカス）
        out = sendChecked(specialKey(mokz::KeyCode::Left));
        out = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("ここでは"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("きものを"));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("ぬぐ"));
        return out;
    };

    // ヘルパ: "きょうかい" で後続文節 seg[1]="回" に選択変更し seg[0] ("今日") で GAMMA に入る
    auto setupCustomizedKyoukaiGamma = [&](mokz::KeymapProfile profile) {
        session.setProfile(profile);
        session.reset();
        (void)typeRaw("kyoukai");
        auto out = sendChecked(specialKey(mokz::KeyCode::Space)); // β: ["今日", "会"]
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        out = sendChecked(specialKey(mokz::KeyCode::Right)); // seg[1]
        EXPECT_EQ(out.activeSegmentIndex, 1);
        out = sendChecked(specialKey(mokz::KeyCode::Space)); // γ (seg[1])
        const int kaiAltIdx = findItemIdx(out, "回");
        EXPECT_TRUE(kaiAltIdx >= 0);
        out = moveToCandidate(out, kaiAltIdx);
        out = sendChecked(specialKey(mokz::KeyCode::Left)); // seg[0] (γ 維持)
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_EQ(out.activeSegmentIndex, 0);
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("回"));
        return out;
    };

    // -----------------------------------------------------------------------
    // 経路 ②: 通常候補（元文節長）復帰（mozc / msime 双方）
    //         別区切り候補を通過しても、通常候補へ戻ると元境界＋後続文節の選択状態が完全復元されること
    // -----------------------------------------------------------------------
    for (mokz::KeymapProfile prof : {mokz::KeymapProfile::Mozc, mokz::KeymapProfile::MsIme}) {
        // (a) 縮小 (-1) "ここで" を通過後に通常候補 "此処では" / "ここでは" へ復帰
        auto out = setupCustomizedKokoBeta(prof);
        const int altIdx  = findItemIdx(out, "ここで");
        const int normIdx = findItemIdx(out, "此処では");
        const int origIdx = findItemIdx(out, "ここでは");
        EXPECT_TRUE(altIdx >= 1 && altIdx <= 3);
        EXPECT_TRUE(normIdx >= 0);
        EXPECT_EQ(origIdx, 0);

        out = moveToCandidate(out, altIdx);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("ここで"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("履き物を"));

        out = moveToCandidate(out, normIdx);
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("此処では"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("きものを"));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("ぬぐ"));

        // 再度 "ここで" 通過 -> 候補 0 ("ここでは") へ復帰しても後続文節の選択状態を維持
        out = moveToCandidate(out, altIdx);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("ここで"));
        out = moveToCandidate(out, origIdx);
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("ここでは"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("きものを"));
        EXPECT_EQ(out.preeditSegments[2].text, std::string("ぬぐ"));

        // (b) 伸長 (+2) "教会" で 1 文節へ一時統合された後に通常候補 "京" へ復帰 -> 2 文節 ["京", "回"] が復元
        out = setupCustomizedKyoukaiGamma(prof);
        const int churchIdx = findItemIdx(out, "教会");
        const int kyouIdx   = findItemIdx(out, "京");
        EXPECT_TRUE(churchIdx >= 1 && churchIdx <= 3);
        EXPECT_TRUE(kyouIdx >= 0);

        out = moveToCandidate(out, churchIdx);
        EXPECT_EQ(out.preeditSegments.size(), size_t{1});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("教会"));

        out = moveToCandidate(out, kyouIdx);
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("京"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("回"));
    }

    // -----------------------------------------------------------------------
    // 経路 ③: 末尾アクション項目「単漢字...」への移動・展開（通過後 Enter / End+Enter / 直接クリック）
    //         "教会" (+2) を通過しても "きょう" の単漢字が展開され、後続文節 "回" も保持されること
    // -----------------------------------------------------------------------
    for (mokz::KeymapProfile prof : {mokz::KeymapProfile::Mozc, mokz::KeymapProfile::MsIme}) {
        // ③a: Down で別区切り "教会" を通過 -> 「単漢字...」へ移動 -> Enter で展開
        auto out = setupCustomizedKyoukaiGamma(prof);
        const int churchIdx = findItemIdx(out, "教会");
        const int kanjiTrig = findItemIdx(out, mokz::CandidateBuilder::kSingleKanjiTriggerLabel);
        EXPECT_TRUE(churchIdx >= 1 && churchIdx <= 3);
        EXPECT_TRUE(kanjiTrig > churchIdx);

        out = moveToCandidate(out, churchIdx);
        EXPECT_EQ(out.preeditSegments.size(), size_t{1});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("教会"));

        out = moveToCandidate(out, kanjiTrig);
        // アクション項目へフォーカスが移った時点で元の文節境界と後続文節 "回" が復元されていること
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("回"));

        out = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.singleKanjiExpanded);
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        EXPECT_EQ(out.preeditSegments[1].text, std::string("回"));
        EXPECT_TRUE(findItemIdx(out, "京") >= 0);
        EXPECT_TRUE(findItemIdx(out, "強") >= 0);

        // ③b: 別区切り "教会" をハイライト中のまま「単漢字...」を直接クリック (selectCandidate) しても展開・保持成功
        out = setupCustomizedKyoukaiGamma(prof);
        out = moveToCandidate(out, churchIdx);
        EXPECT_EQ(out.preeditSegments.size(), size_t{1});
        out = session.selectCandidate(kanjiTrig);
        EXPECT_TRUE(out.consumed);
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.singleKanjiExpanded);
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        EXPECT_EQ(out.preeditSegments[1].text, std::string("回"));
        EXPECT_TRUE(findItemIdx(out, "京") >= 0);
    }

    // ③c: "ここではきものをぬぐ" で縮小別区切り "ここで" を通過後に「単漢字...」を実行しても
    //     後続文節 ["きものを", "ぬぐ"] と元の stemYomi/suffixWord が保持されること
    {
        auto out = setupCustomizedKokoBeta(mokz::KeymapProfile::MsIme);
        const int altIdx    = findItemIdx(out, "ここで");
        const int kanjiTrig = findItemIdx(out, mokz::CandidateBuilder::kSingleKanjiTriggerLabel);
        EXPECT_TRUE(altIdx >= 1 && altIdx <= 3);
        if (kanjiTrig >= 0) {
            out = moveToCandidate(out, altIdx);
            EXPECT_EQ(out.preeditSegments[0].text, std::string("ここで"));
            out = sendChecked(specialKey(mokz::KeyCode::End)); // msime: End で末尾アクション項目へ直行
            EXPECT_EQ(out.candidates.selectedIndex, kanjiTrig);
            EXPECT_EQ(out.preeditSegments.size(), size_t{3});
            EXPECT_EQ(out.preeditSegments[0].text, std::string("ここでは"));
            EXPECT_EQ(out.preeditSegments[1].text, std::string("きものを"));
            EXPECT_EQ(out.preeditSegments[2].text, std::string("ぬぐ"));
            out = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_TRUE(out.singleKanjiExpanded);
            EXPECT_EQ(out.preeditSegments.size(), size_t{3});
            EXPECT_EQ(out.preeditSegments[1].text, std::string("きものを"));
            EXPECT_EQ(out.preeditSegments[2].text, std::string("ぬぐ"));
        }
    }

    // -----------------------------------------------------------------------
    // 経路 ①: Esc キャンセル
    //  - ①a (msime): 別区切り "教会" 通過 -> 末尾「単漢字...」へ移動 -> Esc (ClosePopup) で
    //                別区切り残骸ではなく元境界＋後続選択 ["今日", "回"] で β 復帰すること
    //  - ①b (mozc):  別区切り "教会" / "ここで" 通過 -> Esc (CancelToComposition) で
    //                α へ全読み無傷復元されること
    // -----------------------------------------------------------------------
    {
        auto out = setupCustomizedKyoukaiGamma(mokz::KeymapProfile::MsIme);
        const int churchIdx = findItemIdx(out, "教会");
        const int kanjiTrig = findItemIdx(out, mokz::CandidateBuilder::kSingleKanjiTriggerLabel);
        EXPECT_TRUE(churchIdx >= 1 && churchIdx <= 3);
        EXPECT_TRUE(kanjiTrig > churchIdx);

        out = moveToCandidate(out, churchIdx);
        EXPECT_EQ(out.preeditSegments.size(), size_t{1});
        // msime End で「単漢字...」へ移り Esc (ClosePopup) -> β で ["今日", "回"] が完全保持
        out = sendChecked(specialKey(mokz::KeyCode::End));
        EXPECT_EQ(out.candidates.selectedIndex, kanjiTrig);
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), size_t{2});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("今日"));
        EXPECT_EQ(out.preeditSegments[1].text, std::string("回"));

        // mozc: 別区切り通過後に Esc -> α へ全読み無傷復元（変換ポップは閉じ、再変換で 3 文節復元）
        out = setupCustomizedKokoBeta(mokz::KeymapProfile::Mozc);
        const int altIdx = findItemIdx(out, "ここで");
        out = moveToCandidate(out, altIdx);
        EXPECT_EQ(out.preeditSegments[0].text, std::string("ここで"));
        out = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(session.conversionPopupVisible());
        EXPECT_EQ(joinPreedit(out), std::string("ここではきものをぬぐ"));

        out = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(out.preeditSegments.size(), size_t{3});
        EXPECT_EQ(out.preeditSegments[0].text, std::string("ここでは"));
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST_MAIN()
