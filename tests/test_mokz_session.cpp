#include "mokz_session_test_helpers.hpp"

using namespace mokz_session_test;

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

    // 変換状態 (mozc γ) での BackSpace -> CancelToComposition で未変換の読みへ全戻し（IME_SPEC_NEXT §4 Table A）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_TRUE(out.consumed);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("きょうはいいてんきです"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape));
    EXPECT_TRUE(out.consumed);
    EXPECT_FALSE(out.hasComposition);
    EXPECT_TRUE(joinPreedit(out).empty());

    // 実辞書での「さきか？→先か」「あるな。→あるな。」「じゃな。→じゃな。」単発回帰テスト
    // （Enter 確定による leftContext_ 引き継ぎ干渉を避けるため、ケースごとに新規セッションで独立検証）
    auto checkConv = [&](const std::string& keys, const std::string& expectedPrefix) {
        mokz::MokzSession isoSession(runtime);
        mokz::SessionOutput isoOut;
        for (char c : keys) {
            isoOut = isoSession.handleKeyEvent(asciiKey(c));
            EXPECT_TRUE(isoOut.consumed);
        }
        isoOut = isoSession.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(isoOut.consumed);
        EXPECT_EQ(isoOut.mode, mokz::ImeMode::CONVERT_STAGE2);
        const std::string joined = joinPreedit(isoOut);
        EXPECT_TRUE(joined.rfind(expectedPrefix, 0) == 0);
        isoOut = isoSession.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(isoOut.consumed);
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
    // Phase 3 確定仕様: γ (1列リスト) で Right -> 候補窓を開いたまま (γ 維持) 隣の文節 1 ("？") へ追従
    // （前文節の候補選択は反映・一時状態リセット、縦棒はコンポジション全体末尾を維持）
    const std::string chosenSeg0Word = out.preeditSegments[0].text;
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[0].text, chosenSeg0Word);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    // γ で Left -> 文節 0 へ戻る（γ 維持、縦棒はコンポジション全体末尾を維持）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(out.preeditSegments[0].text, chosenSeg0Word);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    // mozc では γ の Enter は全文確定 (γ -> Δ)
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

    // Phase 3 確定仕様: γ (1列リスト) 中の Right は候補窓を開いたまま (γ 維持) 隣の文節 1 へ追従
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Right));
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_EQ(out.activeSegmentIndex, 1);
    EXPECT_EQ(out.preeditSegments[0].text, std::string("今日は"));
    EXPECT_EQ(out.charPos, 7);
    EXPECT_EQ(out.preeditCursorByte, 21);
    EXPECT_EQ(out.preeditSegments[1].style, mokz::PreeditStyle::Highlight);

    // γ で Left -> 文節 0 へ戻る（γ 維持、縦棒は全体末尾を維持）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
    EXPECT_TRUE(out.candidates.visible);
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

    // 5. B2 フラット編集 (msime): β で BackSpace -> ε へ入らず確定もせず漢字混じりフラットバッファ (ALPHA) で末尾 1 文字を削除（「で」、charPos=1）
    session.setProfile(mokz::KeymapProfile::MsIme);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(out.candidates.selectedIndex, 0);
    EXPECT_EQ(joinPreedit(out), std::string("です"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("で"));
    EXPECT_EQ(out.charPos, 1);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    session.setProfile(mokz::KeymapProfile::Mozc);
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

    //    (b) B2 フラット編集 (msime): 状態 β での BackSpace は確定前全文を漢字混じりフラットバッファ (ALPHA) にして末尾 1 文字を削除する（"アッシリ"）
    session.setProfile(mokz::KeymapProfile::MsIme);
    for (char c : std::string("asshiria")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリア"));

    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリ"));
    EXPECT_EQ(out.charPos, 4);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(joinPreedit(out).size()));
    (void)session.reset();

    // #62: η (CONVERT_STAGE1) の BackSpace は誤確定せず予測選択解除で ALPHA へ戻り元の未確定読みを保持する
    for (char c : std::string("asshiria")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_EQ(joinPreedit(out), std::string("アッシリア"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("あっしりあ"));
    (void)session.reset();

    // B2 フラット編集 (msime): 複数文節 CONVERT_STAGE2（「今日は良い天気」、文節 0「今日は」選択中）での BackSpace ->
    // 確定前全文を漢字混じり 1 本のフラットバッファへ展開して末尾 1 文字を削除（「今日は良い天」/ charPos == 6）
    for (char c : std::string("kyouhaiitenki")) {
        EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
    }
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(joinPreedit(out), std::string("今日は良い天気"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(out.preeditSegments.size(), size_t{1});
    EXPECT_EQ(out.activeSegmentIndex, 0);
    EXPECT_EQ(joinPreedit(out), std::string("今日は良い天"));
    EXPECT_EQ(out.charPos, 6);
    EXPECT_EQ(out.preeditCursorByte, static_cast<int>(std::string("今日は良い天").size()));
    EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Underline);
    (void)session.reset();

    // B2 フラット編集 (msime): 1文字だけの β での BackSpace -> そのまま IDLE へ遷移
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

    // #62: η (CONVERT_STAGE1) の BackSpace は 1 文字でも誤確定・消去せず ALPHA へ戻り元読み ("か") を保持
    // Step 3-B: 本番推論経路（enginesReady==true）では辞書外の履歴語がスコア無視で先頭を強奪しないこと
    runtime.history().recordCommit("か", "蚊");
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('k')).consumed);
    EXPECT_TRUE(session.handleKeyEvent(asciiKey('a')).consumed);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Tab));
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
    EXPECT_FALSE(joinPreedit(out).empty());
    EXPECT_TRUE(joinPreedit(out) != std::string("蚊"));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(out.consumed);
    EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
    EXPECT_TRUE(out.committedText.empty());
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(joinPreedit(out), std::string("か"));

    session.setProfile(mokz::KeymapProfile::Mozc);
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

    // 1. 1文字目子音 'k' のみで 40 件以上（最大 50 件）の予測が返り、
    //    Step 3-B では辞書外の学習語がスコア無視で先頭を強奪しないこと
    auto out = session.handleKeyEvent(asciiKey('k'));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_TRUE(out.candidates.visible);
    EXPECT_TRUE(out.candidates.items.size() >= 40);
    EXPECT_TRUE(out.candidates.items.size() <= 50);
    EXPECT_TRUE(out.candidates.items[0] != std::string("紙学習"));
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

MOKZ_TEST(Phase2MozcTableDrivenAndPurgeRegressions) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_phase2_mozc";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(rt);
    EXPECT_EQ(session.profile(), mokz::KeymapProfile::Mozc);

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, pred);
        return out;
    };
    auto typeRaw = [&](std::string_view s) {
        for (char c : s) {
            (void)sendChecked(asciiKey(c));
        }
    };

    // 1. mozc では β / γ に対するあらゆるキーで ε (SEGMENT_EDITING) に到達不能
    const std::vector<mokz::KeyEvent> allKeys = {
        specialKey(mokz::KeyCode::Space),
        specialKey(mokz::KeyCode::Space, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Enter),
        specialKey(mokz::KeyCode::Enter, mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Escape),
        specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Shift),
        asciiKey('z', mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::BackSpace),
        specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Delete),
        specialKey(mokz::KeyCode::Delete, mokz::KeyMod_Ctrl),
        asciiKey('d', mokz::KeyMod_Ctrl),
        asciiKey('n', mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Down, mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Left),
        specialKey(mokz::KeyCode::Right),
        specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Left, mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Right, mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Up),
        specialKey(mokz::KeyCode::Down),
        specialKey(mokz::KeyCode::Up, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Down, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::PageUp),
        specialKey(mokz::KeyCode::PageDown),
        specialKey(mokz::KeyCode::Home),
        specialKey(mokz::KeyCode::End),
        specialKey(mokz::KeyCode::F6),
        specialKey(mokz::KeyCode::F7),
    };
    for (bool startInGamma : {false, true}) {
        for (const auto& ev : allKeys) {
            session.reset();
            typeRaw("kyouhaiitenki");
            (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
            if (startInGamma) {
                (void)sendChecked(specialKey(mokz::KeyCode::Space)); // γ
                EXPECT_TRUE(session.conversionPopupVisible());
            } else {
                EXPECT_FALSE(session.conversionPopupVisible());
            }
            const auto out = sendChecked(ev);
            EXPECT_TRUE(out.mode != mokz::ImeMode::SEGMENT_EDITING);
            EXPECT_TRUE(session.state() != mokz::SessionState::EPSILON);
            EXPECT_EQ(session.conversionPopupVisible(), session.state() == mokz::SessionState::GAMMA);
        }
    }

    // 2. γ 通過後の残留フラグ排除: α -> Space(β) -> Space(γ) -> → / Esc / BS / F7
    {
        session.reset();
        typeRaw("kyouhaiitenki");
        auto beta = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_FALSE(session.conversionPopupVisible());
        EXPECT_FALSE(beta.candidates.visible);
        EXPECT_TRUE(beta.candidates.items.empty());

        auto gamma = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        EXPECT_TRUE(session.conversionPopupVisible());
        EXPECT_TRUE(gamma.candidates.visible);

        // Phase 3 確定仕様: γ + → は候補窓を開いたまま次文節へ追従 (γ 維持) し、
        // 前文節の候補インデックス・単漢字展開・旧バックアップを持ち越さず新文節へ再構築する
        auto moved = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        EXPECT_TRUE(session.conversionPopupVisible());
        EXPECT_TRUE(moved.candidates.visible);
        EXPECT_FALSE(moved.candidates.items.empty());
        EXPECT_FALSE(moved.singleKanjiExpanded);
        EXPECT_EQ(moved.activeSegmentIndex, 1);
        EXPECT_EQ(moved.candidates.items[static_cast<size_t>(moved.candidates.selectedIndex)],
                  moved.preeditSegments[1].text);
        EXPECT_TRUE(moved.committedText.empty());

        // γ -> F7 は β へ戻り候補窓・singleKanjiExpanded をクリア
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(session.conversionPopupVisible());
        auto afterF7 = sendChecked(specialKey(mokz::KeyCode::F7));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_FALSE(afterF7.candidates.visible);
        EXPECT_TRUE(afterF7.candidates.items.empty());
        EXPECT_FALSE(afterF7.singleKanjiExpanded);
    }

    // 3. Shift+Space で ConvertPrev -> γ、Enter / Ctrl+Enter in γ で Commit -> IDLE
    //    （末尾がアクション項目「単漢字...」の場合は展開、通常候補上では即確定）
    {
        session.reset();
        typeRaw("kyouha");
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
        auto prev = sendChecked(specialKey(mokz::KeyCode::Space, mokz::KeyMod_Shift));
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        EXPECT_TRUE(prev.candidates.visible);
        EXPECT_EQ(prev.candidates.selectedIndex, static_cast<int>(prev.candidates.items.size()) - 1);

        if (prev.candidates.itemKinds.back() != mokz::CandidateKind::Normal) {
            auto expanded = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
            EXPECT_TRUE(expanded.committedText.empty());
            EXPECT_TRUE(expanded.candidates.visible);
            // 展開後の通常候補上で Enter -> Commit -> IDLE
            auto committed = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_FALSE(committed.hasComposition);
            EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
            EXPECT_FALSE(committed.committedText.empty());
        } else {
            auto committed = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_FALSE(committed.hasComposition);
            EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
            EXPECT_FALSE(committed.committedText.empty());
        }

        typeRaw("kyouha");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto ctrlCommitted = sendChecked(specialKey(mokz::KeyCode::Enter, mokz::KeyMod_Ctrl));
        EXPECT_FALSE(ctrlCommitted.hasComposition);
        EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
        EXPECT_FALSE(ctrlCommitted.committedText.empty());
    }

    // 4. Home/End/Ctrl+←/→・Shift+↑/↓・Ctrl+Z・Ctrl+↓/Ctrl+N (CommitOnlyFirstSegment)
    {
        session.reset();
        typeRaw("kyouha");
        auto h = sendChecked(specialKey(mokz::KeyCode::Home));
        EXPECT_EQ(h.charPos, 0);
        auto e = sendChecked(specialKey(mokz::KeyCode::End));
        EXPECT_EQ(e.charPos, 4);
        auto cl = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Ctrl));
        EXPECT_EQ(cl.charPos, 0);
        auto cr = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Ctrl));
        EXPECT_EQ(cr.charPos, 4);
        auto cz = sendChecked(asciiKey('z', mokz::KeyMod_Ctrl));
        EXPECT_FALSE(cz.hasComposition);
        EXPECT_EQ(session.state(), mokz::SessionState::IDLE);

        typeRaw("kyouhaiitenki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β (3文節)
        auto last = sendChecked(specialKey(mokz::KeyCode::End));
        EXPECT_EQ(last.activeSegmentIndex, static_cast<int>(last.preeditSegments.size()) - 1);
        auto first = sendChecked(specialKey(mokz::KeyCode::Home));
        EXPECT_EQ(first.activeSegmentIndex, 0);
        auto clast = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Ctrl));
        EXPECT_EQ(clast.activeSegmentIndex, static_cast<int>(clast.preeditSegments.size()) - 1);
        auto cfirst = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Ctrl));
        EXPECT_EQ(cfirst.activeSegmentIndex, 0);

        auto sd = sendChecked(specialKey(mokz::KeyCode::Down, mokz::KeyMod_Shift));
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        EXPECT_TRUE(sd.candidates.visible);
        auto su = sendChecked(specialKey(mokz::KeyCode::Up, mokz::KeyMod_Shift));
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        EXPECT_EQ(su.candidates.selectedIndex, 0);

        // Ctrl+Z in γ -> α (全戻し)
        auto backAlpha = sendChecked(asciiKey('z', mokz::KeyMod_Ctrl));
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_EQ(joinPreedit(backAlpha), std::string("きょうはいいてんき"));

        // Ctrl+↓ / Ctrl+N で先頭文節のみ部分確定し残りは index 0 に詰められる
        auto beta = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(beta.preeditSegments.size() >= 3);
        const std::string seg0 = beta.preeditSegments[0].text;
        const std::string seg1 = beta.preeditSegments[1].text;
        auto partial1 = sendChecked(specialKey(mokz::KeyCode::Down, mokz::KeyMod_Ctrl));
        EXPECT_EQ(partial1.committedText, seg0);
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(partial1.activeSegmentIndex, 0);
        EXPECT_EQ(partial1.preeditSegments[0].text, seg1);

        auto partial2 = sendChecked(asciiKey('n', mokz::KeyMod_Ctrl));
        EXPECT_EQ(partial2.committedText, seg1);
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(partial2.activeSegmentIndex, 0);
    }

    // 5. Ctrl+D / Ctrl+Delete パージ (γ / η 限定) と learning = false 時の安全 no-op
    {
        session.reset();
        typeRaw("kanji");
        auto etaProbe = sendChecked(specialKey(mokz::KeyCode::Tab));
        EXPECT_EQ(session.state(), mokz::SessionState::ETA);
        EXPECT_FALSE(etaProbe.candidates.items.empty());
        const std::string targetWord = etaProbe.candidates.items[0];
        rt.history().recordCommit("かんじ", targetWord);
        EXPECT_FALSE(rt.history().getCommitExact("かんじ").empty());

        session.reset();
        typeRaw("kanji");
        // α では非パージ
        EXPECT_FALSE(session.wouldConsume(asciiKey('d', mokz::KeyMod_Ctrl)));
        EXPECT_FALSE(session.wouldConsume(specialKey(mokz::KeyCode::Delete, mokz::KeyMod_Ctrl)));
        // η (予測) で Ctrl+Delete パージ
        auto eta = sendChecked(specialKey(mokz::KeyCode::Tab));
        EXPECT_EQ(session.state(), mokz::SessionState::ETA);
        EXPECT_EQ(eta.candidates.items[0], targetWord);
        auto purgedEta = sendChecked(specialKey(mokz::KeyCode::Delete, mokz::KeyMod_Ctrl));
        EXPECT_TRUE(purgedEta.consumed);
        EXPECT_TRUE(rt.history().getCommitExact("かんじ").empty());

        // learning = false では Ctrl+D / Ctrl+Delete が学習・候補一覧を壊さない安全 no-op
        rt.setLearningEnabled(false);
        session.reset();
        typeRaw("kanji");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto gamma = sendChecked(specialKey(mokz::KeyCode::Space));
        const size_t beforeCount = gamma.candidates.items.size();
        const int beforeSel = gamma.candidates.selectedIndex;
        auto noop = sendChecked(asciiKey('d', mokz::KeyMod_Ctrl));
        EXPECT_TRUE(noop.consumed);
        EXPECT_EQ(noop.candidates.items.size(), beforeCount);
        EXPECT_EQ(noop.candidates.selectedIndex, beforeSel);
        rt.setLearningEnabled(true);
    }

    // 6. wouldConsume() が IDLE/α/β/γ/η/ε で新規キー含め handleKeyEvent().consumed と完全一致
    {
        const std::vector<std::vector<mokz::KeyEvent>> setups = {
            {},
            {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a')},
            {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a'),
             specialKey(mokz::KeyCode::Tab)},
            {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a'),
             specialKey(mokz::KeyCode::Space)},
            {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a'),
             specialKey(mokz::KeyCode::Space), specialKey(mokz::KeyCode::Space)},
        };
        for (const auto& setup : setups) {
            for (const auto& probe : allKeys) {
                mokz::MokzSession s(rt);
                for (const auto& e : setup) (void)s.handleKeyEvent(e);
                const bool pred = s.wouldConsume(probe);
                const auto act = s.handleKeyEvent(probe);
                EXPECT_EQ(pred, act.consumed);
            }
        }
        // B2 フラット編集 (MsIme) でも一致
        for (const auto& probe : allKeys) {
            mokz::MokzSession s(rt);
            s.setProfile(mokz::KeymapProfile::MsIme);
            for (char c : std::string("kyouha")) (void)s.handleKeyEvent(asciiKey(c));
            (void)s.handleKeyEvent(specialKey(mokz::KeyCode::Space));
            (void)s.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace));
            EXPECT_EQ(s.state(), mokz::SessionState::ALPHA);
            EXPECT_TRUE(s.isFlatConvertedEdit());
            const bool pred = s.wouldConsume(probe);
            const auto act = s.handleKeyEvent(probe);
            EXPECT_EQ(pred, act.consumed);
        }
        // ε (MsIme: Shift+BS 経由) でも一致
        for (const auto& probe : allKeys) {
            mokz::MokzSession s(rt);
            s.setProfile(mokz::KeymapProfile::MsIme);
            for (char c : std::string("kyouha")) (void)s.handleKeyEvent(asciiKey(c));
            (void)s.handleKeyEvent(specialKey(mokz::KeyCode::Space));
            (void)s.handleKeyEvent(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift));
            EXPECT_EQ(s.state(), mokz::SessionState::EPSILON);
            const bool pred = s.wouldConsume(probe);
            const auto act = s.handleKeyEvent(probe);
            EXPECT_EQ(pred, act.consumed);
        }
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST_MAIN()
