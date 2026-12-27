#include "mokz_session_test_helpers.hpp"
#include <map>

using namespace mokz_session_test;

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

    // 6. Issue #25 (msime): 状態 γ で Tab+2 同時押し -> 2番目候補を選択（γ -> γ、縦棒同期）、Enter (γ->β) + Enter (β->Δ) で確定
    {
        session.setProfile(mokz::KeymapProfile::MsIme);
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
        session.setProfile(mokz::KeymapProfile::Mozc);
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
    // 単漢字展開からの Esc 復帰・γ Enter->β は msime 固有契約（Table B / Phase 3 対象）
    session.setProfile(mokz::KeymapProfile::MsIme);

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

    // Phase 3 (msime Table B): Esc in γ は ClosePopup（ロールバックせず β へ閉じ、選択状態を保持）
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape));
    EXPECT_TRUE(out.consumed);
    EXPECT_TRUE(out.hasComposition);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_FALSE(out.singleKanjiExpanded);
    // Space で通常候補一覧を開き直すと「単漢字...」枠が復元されている
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(out.candidates.visible);
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape));
    EXPECT_FALSE(out.candidates.visible);
    // 再変換 (Shift+Esc -> α -> Space -> Space) して Tab+番号展開を検証
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Shift));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    out = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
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
    // 単漢字展開からの Esc 復帰・γ Enter->β は msime 固有契約（Table B / Phase 3 対象）
    session.setProfile(mokz::KeymapProfile::MsIme);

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

        // 単一文節の左端列 (col 0) での Left -> Phase 3 確定仕様では γ 維持のまま先頭文節に留まる
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(out.candidates.visible);
        EXPECT_TRUE(out.singleKanjiExpanded);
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

        // 単一文節の 1 列表示に戻った状態で Left -> Phase 3 確定仕様では γ 維持のまま先頭文節に留まる
        const std::string chosenKou = joinPreedit(out);
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(out.candidates.visible);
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
        // Issue #35 (S-5): 1 列目復帰後の Left はホストアプリへ漏らさず安全消費（no-op）する
        EXPECT_TRUE(session.wouldConsume(specialKey(mokz::KeyCode::Left)));
        out = session.handleKeyEvent(specialKey(mokz::KeyCode::Left));
        EXPECT_TRUE(out.consumed);
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE1);
        EXPECT_EQ(out.candidates.selectedIndex, 0);
        EXPECT_TRUE(out.committedText.empty());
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
    // 単漢字展開からの Esc 復帰・γ Enter->β は msime 固有契約（Table B / Phase 3 対象）
    session.setProfile(mokz::KeymapProfile::MsIme);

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
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx + 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(symSegIdx)].text, chosenRight);

            // 戻って PageDown 後 Left -> ±9 ジャンプせず候補窓を開いたまま (γ 維持) 前文節へ追従
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_EQ(out.activeSegmentIndex, symSegIdx);
            EXPECT_TRUE(out.candidates.visible);
            out = sendChecked(specialKey(mokz::KeyCode::PageDown));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_TRUE(out.candidates.selectedIndex >= 9);
            EXPECT_FALSE(linuxSession.isGridColumnNavigationActive());

            const std::string chosenLeft = out.preeditSegments[static_cast<size_t>(symSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_TRUE(out.candidates.visible);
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

            // 単漢字展開中の Right -> +9 ジャンプせず候補窓を開いたまま (γ 維持) 次文節 (kouSegIdx + 1) へ追従
            const std::string chosenSkRight = out.candidates.items[0];
            out = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_TRUE(out.candidates.visible);
            EXPECT_FALSE(out.singleKanjiExpanded);
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx + 1);
            EXPECT_EQ(out.preeditSegments[static_cast<size_t>(kouSegIdx)].text, chosenSkRight);

            // 単漢字展開中の Left -> -9 ジャンプせず候補窓を開いたまま (γ 維持) 前文節 (kouSegIdx - 1) へ追従
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_EQ(out.activeSegmentIndex, kouSegIdx);
            out = openSingleKanjiByTypedKind();
            EXPECT_TRUE(out.singleKanjiExpanded);
            out = sendChecked(specialKey(mokz::KeyCode::PageDown)); // 2 ページ目へ進めても
            EXPECT_TRUE(out.candidates.selectedIndex >= 9);
            EXPECT_FALSE(linuxSession.isGridColumnNavigationActive());

            const std::string chosenSkLeft = out.preeditSegments[static_cast<size_t>(kouSegIdx)].text;
            out = sendChecked(specialKey(mokz::KeyCode::Left));
            EXPECT_TRUE(out.candidates.visible);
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

// Issue #35 (S-2 / S-3 / S-4):
// - S-2: handleFnKey (F6..F10) が既存別区切り候補の charLength を上書き破壊しないこと
// - S-3: CONVERT_STAGE2 状態 β で履歴削除が誤発火せず、γ でもアクション項目が本文へ書き込まれないこと
// - S-4: Shift+Left/Right の無効端操作で singleKanjiExpanded_ が維持され、
//        有効伸縮時は後続再分割へ tailDualPtr を引き継ぎ seg.isEnglishNode をリセットすること
MOKZ_TEST(Issue35_S2FnCharLenS3PurgeProtectionS4ResizeEdgeAndDual) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue35_s234";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildRichSyntheticModels(synthDir));

    mokz::EngineRuntime runtime;
    EXPECT_TRUE(runtime.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(runtime, mokz::FrontendCapabilities::windowsTsfGrid());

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

    // --- S-2: F7 実行後も既存の別区切り候補（文節長違い）の charLength が破壊されないこと ---
    {
        // "ここではきものをぬぐ" -> デフォルト ["ここでは"(len=4), "着物を", "脱ぐ"]
        // 別区切り縮小 (-1): "ここで"(len=3) -> ["ここで", "履き物を", "脱ぐ"]
        const auto altDir = synthDir / "alt_s2";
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
            const auto tp = altDir / "tmp_s2.marisa";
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
        mokz::MokzSession altSession(altRt, mokz::FrontendCapabilities::windowsTsfGrid());
        for (char c : std::string("kokodehakimonowonugu")) {
            EXPECT_TRUE(altSession.handleKeyEvent(asciiKey(c)).consumed);
        }
        (void)altSession.handleKeyEvent(specialKey(mokz::KeyCode::Space)); // β: ["ここでは", "着物を", "脱ぐ"]
        auto gamma = altSession.handleKeyEvent(specialKey(mokz::KeyCode::Space)); // γ (seg 0: len=4)
        EXPECT_TRUE(gamma.candidates.visible);

        // 別区切り候補 "ここで" (len=3) が存在することを確認
        int altIdxBefore = -1;
        for (size_t i = 0; i < gamma.candidates.items.size(); ++i) {
            if (gamma.candidates.items[i] == "ここで") {
                altIdxBefore = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(altIdxBefore >= 0);

        // Space (2回目) で γ 展開＋候補 1 ("ここで") に進んでいるため Up で候補 0 ("ここでは", len=4) に戻してから F7
        (void)altSession.handleKeyEvent(specialKey(mokz::KeyCode::Up));

        // F7 は Table A/B 共通で β へ戻り、再度 Space で γ を開き直しても既存候補 "ここで" の charLength (=3) は破壊されない
        auto afterF7 = altSession.handleKeyEvent(specialKey(mokz::KeyCode::F7));
        EXPECT_FALSE(afterF7.candidates.visible);
        EXPECT_EQ(afterF7.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(afterF7.preeditSegments[0].text, std::string("ココデハ"));

        afterF7 = altSession.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(afterF7.candidates.visible);
        EXPECT_EQ(afterF7.candidates.items[0], std::string("ココデハ"));

        int altIdxAfter = -1;
        for (size_t i = 0; i < afterF7.candidates.items.size(); ++i) {
            if (afterF7.candidates.items[i] == "ここで") {
                altIdxAfter = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(altIdxAfter >= 1);
        // Space 再開時は selectedIndex == 1 に進むため、現在位置から目的候補 "ここで" まで Down で移動する
        mokz::SessionOutput moved = afterF7;
        for (int guard = 0;
             guard < static_cast<int>(afterF7.candidates.items.size()) &&
             moved.candidates.selectedIndex != altIdxAfter;
             ++guard) {
            moved = altSession.handleKeyEvent(specialKey(mokz::KeyCode::Down));
        }
        EXPECT_EQ(moved.candidates.selectedIndex, altIdxAfter);
        EXPECT_EQ(moved.preeditSegments[0].text, std::string("ここで"));
        EXPECT_EQ(moved.preeditSegments[1].text, std::string("履き物を"));
        EXPECT_EQ(joinPreedit(moved), std::string("ここで履き物を脱ぐ"));
    }

    // --- S-3: 状態 β での誤パージ防止 & 状態 γ でのアクション項目保護 ---
    {
        session.reset();
        runtime.history().recordCommit("かんじ", "特殊語");
        (void)typeRaw("kanji");
        auto beta = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(beta.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(beta.candidates.visible);

        // 状態 β では Ctrl+D / Ctrl+Delete / Shift+Delete で誤パージされない
        // （Shift+BS は mozc では CancelToComposition として扱い、パージは起きない）
        for (const auto& purgeEv : {
                 asciiKey('d', mokz::KeyMod_Ctrl),
                 specialKey(mokz::KeyCode::Delete, mokz::KeyMod_Ctrl),
                 specialKey(mokz::KeyCode::Delete, mokz::KeyMod_Shift),
             }) {
            EXPECT_FALSE(session.wouldConsume(purgeEv));
            auto res = session.handleKeyEvent(purgeEv);
            EXPECT_FALSE(res.consumed);
        }
        auto shiftBsRes = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift));
        EXPECT_EQ(shiftBsRes.mode, mokz::ImeMode::INPUTTING);
        const auto histBeforeGamma = runtime.history().getCommitExact("かんじ");
        EXPECT_TRUE(std::find(histBeforeGamma.begin(), histBeforeGamma.end(), "特殊語") !=
                    histBeforeGamma.end());
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β 復帰

        // 状態 γ を開き、アクション項目 (ExpandSingleKanji) 上で Ctrl+D を押しても本文へ混入しない
        auto gamma = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(gamma.candidates.visible);
        int actionIdx = -1;
        for (size_t i = 0; i < gamma.candidates.itemKinds.size(); ++i) {
            if (gamma.candidates.itemKinds[i] != mokz::CandidateKind::Normal) {
                actionIdx = static_cast<int>(i);
                break;
            }
        }
        if (actionIdx >= 0) {
            // Up で末尾のアクション項目へ移動
            auto cur = gamma;
            while (cur.candidates.selectedIndex != actionIdx) {
                cur = sendChecked(specialKey(mokz::KeyCode::Down));
            }
            const std::string textBeforePurge = joinPreedit(cur);
            auto purgedAction = sendChecked(asciiKey('d', mokz::KeyMod_Ctrl));
            EXPECT_TRUE(purgedAction.consumed);
            EXPECT_EQ(joinPreedit(purgedAction), textBeforePurge);
            EXPECT_TRUE(joinPreedit(purgedAction).find("単漢字") == std::string::npos);
        }

        // 通常候補を末尾まで順にパージしてもアクションラベルが本文へ一切書き込まれないこと
        session.reset();
        (void)typeRaw("kanji");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto g2 = sendChecked(specialKey(mokz::KeyCode::Space));
        for (int guard = 0; guard < 16 && g2.candidates.visible; ++guard) {
            g2 = sendChecked(asciiKey('d', mokz::KeyMod_Ctrl));
            EXPECT_TRUE(joinPreedit(g2).find("単漢字") == std::string::npos);
        }
        EXPECT_FALSE(g2.candidates.visible);
    }

    // --- S-4: 無効端操作での singleKanjiExpanded_ 維持 & 有効伸縮時の tailDualPtr / isEnglishNode 整合 ---
    {
        // (a) 1 文字単一文節 ("あ") で単漢字展開 -> Shift+Left / Shift+Right の無効端操作でも維持
        session.reset();
        (void)typeRaw("a");
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
        auto g = sendChecked(specialKey(mokz::KeyCode::Space)); // γ
        int skIdx = -1;
        for (size_t i = 0; i < g.candidates.itemKinds.size(); ++i) {
            if (g.candidates.itemKinds[i] == mokz::CandidateKind::ExpandSingleKanji) {
                skIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(skIdx >= 0);
        if (skIdx >= 0) {
            auto sk = session.selectCandidate(skIdx);
            EXPECT_TRUE(sk.singleKanjiExpanded);
            const size_t skCount = sk.candidates.items.size();
            EXPECT_TRUE(skCount >= 10u);

            // 1 文字なのでこれ以上縮められず、全体末尾なのでこれ以上伸ばせない -> 状態破壊なし
            auto afterShrink = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
            EXPECT_TRUE(afterShrink.singleKanjiExpanded);
            EXPECT_EQ(afterShrink.candidates.items.size(), skCount);

            auto afterExpand = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
            EXPECT_TRUE(afterExpand.singleKanjiExpanded);
            EXPECT_EQ(afterExpand.candidates.items.size(), skCount);
        }

        // (b) 有効伸縮で後続の英語テキストが tailDualPtr 経由で保持されること
        session.reset();
        (void)typeRaw("kyouha");
        (void)sendChecked(asciiKey('G', mokz::KeyMod_Shift));
        (void)typeRaw("it");
        auto conv = sendChecked(specialKey(mokz::KeyCode::Space)); // ["今日は", "Git"]
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(conv.preeditSegments.size(), size_t{2});
        EXPECT_EQ(conv.preeditSegments[1].text, std::string("Git"));

        // seg 0 ("今日は", 3文字) を 2 文字へ縮小 -> 後続 ("はGit") の英語部分 "Git" が失われない
        auto shrunk = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
        EXPECT_TRUE(joinPreedit(shrunk).find("Git") != std::string::npos);
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST_MAIN()
