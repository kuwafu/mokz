#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/input/key_event.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/session/mokz_session.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace {

mokz::KeyEvent makeAsciiKey(char c, bool shift = false) {
    mokz::KeyEvent ev;
    ev.code  = mokz::KeyCode::PrintableAscii;
    ev.ascii = c;
    if (shift || (c >= 'A' && c <= 'Z')) {
        ev.modifiers |= mokz::KeyMod_Shift;
    }
    return ev;
}

mokz::KeyEvent makeSpecialKey(mokz::KeyCode code, uint32_t mods = mokz::KeyMod_None) {
    mokz::KeyEvent ev;
    ev.code      = code;
    ev.modifiers = mods;
    return ev;
}

void assertBufferInvariants(const mokz::DualBufferView& view, std::string_view expectedPreedit) {
    EXPECT_EQ(std::string(view.kanaText()), std::string(expectedPreedit));
    EXPECT_EQ(view.kanaCharCount(), mokz::KanaUtils::countUtf8Chars(expectedPreedit));

    const size_t n = view.kanaCharCount();
    const size_t rawLen = view.rawAscii().size();
    for (size_t i = 0; i < n; ++i) {
        const auto& m = view.metaAt(i);
        EXPECT_TRUE(m.raw_start <= m.raw_end);
        EXPECT_TRUE(static_cast<size_t>(m.raw_end) <= rawLen);
        if (i == 0) {
            EXPECT_EQ(static_cast<unsigned>(m.flags & mokz::FLAG_MULTI_CHAR_CONT), 0u);
        } else {
            const auto& prev = view.metaAt(i - 1);
            if ((m.flags & mokz::FLAG_MULTI_CHAR_CONT) != 0u) {
                EXPECT_EQ(m.raw_start, prev.raw_start);
                EXPECT_EQ(m.raw_end, prev.raw_end);
            } else {
                EXPECT_TRUE(prev.raw_end <= m.raw_start);
            }
        }
    }
    EXPECT_TRUE(view.isValidBoundary(0));
    EXPECT_TRUE(view.isValidBoundary(n));
}

void feedAsciiToSession(mokz::MokzSession& session, std::string_view text) {
    for (char c : text) {
        const auto ev = makeAsciiKey(c);
        const bool expectedConsume = session.wouldConsume(ev);
        const auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, expectedConsume);
        assertBufferInvariants(session.dualBufferView(), session.currentPreedit());
    }
}

void sendKeyChecked(mokz::MokzSession& session, const mokz::KeyEvent& ev) {
    const bool expectedConsume = session.wouldConsume(ev);
    const auto out = session.handleKeyEvent(ev);
    EXPECT_EQ(out.consumed, expectedConsume);
    assertBufferInvariants(session.dualBufferView(), session.currentPreedit());
}

void initCleanRuntime(mokz::EngineRuntime& rt, const char* name) {
    const auto dir = std::filesystem::temp_directory_path() / name;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    rt.history().initFromDirectory(dir);
}

} // namespace

// ---------------------------------------------------------------------------
// 1. 代表入力の正確なアライメント検証
// ---------------------------------------------------------------------------
MOKZ_TEST(DualBufferRepresentativeAlignments) {
    mokz::EngineRuntime rt;
    initCleanRuntime(rt, "mokz_test_dual_rep");
    mokz::MokzSession session(rt);

    // 1-a. githubni -> ぎてゅbに (5 UTF-8 chars)
    //      [0, 4) = "github" (破綻あり), [4, 5) = "ni" (破綻なし)
    feedAsciiToSession(session, "githubni");
    {
        const auto v = session.dualBufferView();
        EXPECT_EQ(v.kanaCharCount(), size_t{5});
        EXPECT_EQ(std::string(v.kanaText()), std::string("ぎてゅbに"));
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, 4)), std::string("github"));
        EXPECT_TRUE(v.hasRomajiBrokenInRange(0, 4));
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(4, 5)), std::string("ni"));
        EXPECT_FALSE(v.hasRomajiBrokenInRange(4, 5));
        EXPECT_FALSE(v.hasUppercaseInRange(0, 5));
        EXPECT_FALSE(v.hasDanglingConsonant());
        // 拗音 て|ゅ の途中は境界不可
        EXPECT_TRUE(v.isValidBoundary(0));
        EXPECT_TRUE(v.isValidBoundary(1));
        EXPECT_FALSE(v.isValidBoundary(2));
        EXPECT_TRUE(v.isValidBoundary(3));
        EXPECT_TRUE(v.isValidBoundary(4));
        EXPECT_TRUE(v.isValidBoundary(5));
    }

    // 1-b. GitHubni (大文字混入):
    //   (i) DualInputBuffer 単体（生ローマ字ストリームでの大文字保持）
    {
        mokz::RomajiConverter conv;
        mokz::DualInputBuffer buf;
        for (char c : std::string_view("GitHubni")) {
            auto res = conv.feedWithUnits(c);
            if (!res.units.empty()) {
                buf.insertUnitsAt(static_cast<int>(buf.kanaCharCount()), res.units);
            }
        }
        const auto v = buf.view(conv.pending(), conv.pendingRaw());
        assertBufferInvariants(v, buf.kanaText());
        EXPECT_EQ(v.kanaCharCount(), size_t{5});
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, 4)), std::string("GitHub"));
        EXPECT_TRUE(v.hasUppercaseInRange(0, 4));
        EXPECT_TRUE(v.hasRomajiBrokenInRange(0, 4));
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(4, 5)), std::string("ni"));
        EXPECT_FALSE(v.hasUppercaseInRange(4, 5));
        EXPECT_FALSE(v.hasRomajiBrokenInRange(4, 5));
    }
    //   (ii) MokzSession 経由（Shift+G で一時英語モードに入り大文字保持、自動分割後も含む）
    session.reset();
    feedAsciiToSession(session, "GitHubni");
    {
        const auto v = session.dualBufferView();
        EXPECT_TRUE(v.hasUppercaseInRange(0, v.kanaCharCount()));
        EXPECT_EQ(std::string(v.rawAscii()), std::string("GitHubni"));
        // Shift+G により tempAsciiMode_ 経由で先頭 "GitHub" が FLAG_EXPLICIT_ASCII 付きで保持される
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, 6)), std::string("GitHub"));
        EXPECT_TRUE(v.hasUppercaseInRange(0, 6));
        EXPECT_TRUE((v.metaAt(0).flags & mokz::FLAG_EXPLICIT_ASCII) != 0u);
    }

    // 1-c. typescriptde -> tyぺscりptで (9 chars): 前半 "typescript" (破綻あり), 後半 "de" (破綻なし)
    session.reset();
    feedAsciiToSession(session, "typescriptde");
    {
        const auto v = session.dualBufferView();
        EXPECT_EQ(v.kanaCharCount(), size_t{9});
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, 8)), std::string("typescript"));
        EXPECT_TRUE(v.hasRomajiBrokenInRange(0, 8));
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(8, 9)), std::string("de"));
        EXPECT_FALSE(v.hasRomajiBrokenInRange(8, 9));
    }

    // 1-d. sudode -> すどで (3 chars): [0, 2)="sudo" (破綻なし), [2, 3)="de" (破綻なし)
    session.reset();
    feedAsciiToSession(session, "sudode");
    {
        const auto v = session.dualBufferView();
        EXPECT_EQ(std::string(v.kanaText()), std::string("すどで"));
        EXPECT_EQ(v.kanaCharCount(), size_t{3});
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, 2)), std::string("sudo"));
        EXPECT_FALSE(v.hasRomajiBrokenInRange(0, 2));
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(2, 3)), std::string("de"));
        EXPECT_FALSE(v.hasRomajiBrokenInRange(2, 3));
    }

    // 1-e. kya / sha / tcha 拗音境界ガード
    for (const auto& [ascii, expectedKana, expectedChars] :
         std::vector<std::tuple<std::string_view, std::string_view, size_t>>{
             {"kya", "きゃ", 2},
             {"sha", "しゃ", 2},
             {"tcha", "っちゃ", 3},
         }) {
        session.reset();
        feedAsciiToSession(session, ascii);
        const auto v = session.dualBufferView();
        EXPECT_EQ(std::string(v.kanaText()), std::string(expectedKana));
        EXPECT_EQ(v.kanaCharCount(), expectedChars);
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, expectedChars)), std::string(ascii));
        EXPECT_FALSE(v.hasRomajiBrokenInRange(0, expectedChars));
        EXPECT_TRUE(v.isValidBoundary(0));
        for (size_t mid = 1; mid < expectedChars; ++mid) {
            EXPECT_FALSE(v.isValidBoundary(mid));
        }
        EXPECT_TRUE(v.isValidBoundary(expectedChars));
    }

    // 1-f. ikkatuhenkandekonomamadouiuzyoukyouka -> 破綻 0 件・生 ASCII 完全一致
    session.reset();
    const std::string_view longJp = "ikkatuhenkandekonomamadouiuzyoukyouka";
    feedAsciiToSession(session, longJp);
    {
        const auto v = session.dualBufferView();
        EXPECT_FALSE(v.hasRomajiBrokenInRange(0, v.kanaCharCount()));
        EXPECT_FALSE(v.hasDanglingConsonant());
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, v.kanaCharCount())), std::string(longJp));
    }

    // 1-g. de-ta -> でーた (3 chars), rawSlice="de-ta", 破綻 0 件
    session.reset();
    feedAsciiToSession(session, "de-ta");
    {
        const auto v = session.dualBufferView();
        EXPECT_EQ(std::string(v.kanaText()), std::string("でーた"));
        EXPECT_EQ(v.kanaCharCount(), size_t{3});
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, 3)), std::string("de-ta"));
        EXPECT_FALSE(v.hasRomajiBrokenInRange(0, 3));
    }
}

// ---------------------------------------------------------------------------
// 2. flush() 境界テスト（末尾 'n' vs 末尾単独子音）
// ---------------------------------------------------------------------------
MOKZ_TEST(DualBufferFlushBoundaries) {
    mokz::EngineRuntime rt;
    initCleanRuntime(rt, "mokz_test_dual_flush");
    mokz::MokzSession session(rt);

    // kan + flush -> かん (破綻なし)
    feedAsciiToSession(session, "kan");
    EXPECT_FALSE(session.dualBufferView().hasDanglingConsonant());
    session.flushPending();
    {
        const auto v = session.dualBufferView();
        assertBufferInvariants(v, session.currentPreedit());
        EXPECT_EQ(std::string(v.kanaText()), std::string("かん"));
        EXPECT_EQ(v.kanaCharCount(), size_t{2});
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, 2)), std::string("kan"));
        EXPECT_FALSE(v.hasRomajiBrokenInRange(0, 2));
        EXPECT_FALSE(v.hasDanglingConsonant());
    }

    // git + flush -> ぎt (末尾に FLAG_ROMAJI_BROKEN)
    session.reset();
    feedAsciiToSession(session, "git");
    EXPECT_TRUE(session.dualBufferView().hasDanglingConsonant());
    session.flushPending();
    {
        const auto v = session.dualBufferView();
        assertBufferInvariants(v, session.currentPreedit());
        EXPECT_EQ(std::string(v.kanaText()), std::string("ぎt"));
        EXPECT_EQ(v.kanaCharCount(), size_t{2});
        EXPECT_EQ(std::string(v.rawSliceForKanaRange(0, 2)), std::string("git"));
        EXPECT_EQ(static_cast<unsigned>(v.metaAt(0).flags & mokz::FLAG_ROMAJI_BROKEN), 0u);
        EXPECT_TRUE((v.metaAt(1).flags & mokz::FLAG_ROMAJI_BROKEN) != 0u);
        EXPECT_TRUE(v.hasRomajiBrokenInRange(0, 2));
        EXPECT_FALSE(v.hasDanglingConsonant());
    }
}

// ---------------------------------------------------------------------------
// 3. 編集操作ストレステスト（拗音分割・途中挿入・BS/Del・変換→Esc復帰）
// ---------------------------------------------------------------------------
MOKZ_TEST(DualBufferEditingStress) {
    mokz::EngineRuntime rt;
    initCleanRuntime(rt, "mokz_test_dual_edit");
    mokz::MokzSession session(rt);

    // 3-a. sha + BackSpace (ゃ のみ削除 -> し が残りアライメント破綻しない)
    feedAsciiToSession(session, "sha");
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::BackSpace));
    {
        const auto v = session.dualBufferView();
        EXPECT_EQ(std::string(v.kanaText()), std::string("し"));
        EXPECT_EQ(v.kanaCharCount(), size_t{1});
        EXPECT_TRUE(v.isValidBoundary(0));
        EXPECT_TRUE(v.isValidBoundary(1));
    }
    // 残りの し も削除すると完全空になる
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::BackSpace));
    EXPECT_EQ(session.dualBufferView().kanaCharCount(), size_t{0});
    EXPECT_TRUE(session.dualBufferView().rawAscii().empty());

    // 3-b. sha の先頭 し を Delete で削除 -> ゃ が新リーダーへ昇格
    feedAsciiToSession(session, "sha");
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Left));
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Left));
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Delete));
    {
        const auto v = session.dualBufferView();
        EXPECT_EQ(std::string(v.kanaText()), std::string("ゃ"));
        EXPECT_EQ(v.kanaCharCount(), size_t{1});
        EXPECT_EQ(static_cast<unsigned>(v.metaAt(0).flags & mokz::FLAG_MULTI_CHAR_CONT), 0u);
    }

    // 3-c. 拗音 し|ゃ の途中へカーソル移動して挿入 → BS → Delete → Space 変換 → Escape 復帰
    session.reset();
    feedAsciiToSession(session, "shashin");
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Left)); // flush 'n' -> しゃしん, charPos=3
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Left)); // charPos=2
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Left)); // charPos=1 (し|ゃ の途中!)
    feedAsciiToSession(session, "ka");                            // しかゃしん
    EXPECT_EQ(session.currentPreedit(), std::string("しかゃしん"));
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::BackSpace)); // しゃしん
    EXPECT_EQ(session.currentPreedit(), std::string("しゃしん"));
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Delete));    // ししん
    EXPECT_EQ(session.currentPreedit(), std::string("ししん"));
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Space));     // CONVERT_STAGE2
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::Escape));    // INPUTTING 復帰
    EXPECT_EQ(session.mode(), mokz::ImeMode::INPUTTING);
    assertBufferInvariants(session.dualBufferView(), session.currentPreedit());

    // 3-d. restoreInputtingText 後の整合
    session.restoreInputtingText("にほんごABC", 4);
    assertBufferInvariants(session.dualBufferView(), session.currentPreedit());
    EXPECT_EQ(session.dualBufferView().kanaCharCount(), size_t{7});
}

// ---------------------------------------------------------------------------
// 4. 決定論的ランダム・プロパティテスト（固定シード 12,000 ステップ）
// ---------------------------------------------------------------------------
MOKZ_TEST(DualBufferDeterministicFuzz12000Steps) {
    mokz::EngineRuntime rt;
    initCleanRuntime(rt, "mokz_test_dual_fuzz");
    mokz::MokzSession session(rt);

    uint64_t rng = 0x20261207DEADBEEFULL;
    auto nextRand = [&rng]() -> uint64_t {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };

    constexpr int kTotalSteps = 12000;
    for (int step = 0; step < kTotalSteps; ++step) {
        const uint64_t r = nextRand() % 100;
        mokz::KeyEvent ev;

        if (r < 42) {
            // a-z
            ev = makeAsciiKey(static_cast<char>('a' + (nextRand() % 26)));
        } else if (r < 52) {
            // A-Z (Shift+大文字)
            ev = makeAsciiKey(static_cast<char>('A' + (nextRand() % 26)), true);
        } else if (r < 56) {
            // '-' (長音記号)
            ev = makeAsciiKey('-');
        } else if (r < 66) {
            ev = makeSpecialKey(mokz::KeyCode::BackSpace);
        } else if (r < 72) {
            ev = makeSpecialKey(mokz::KeyCode::Delete);
        } else if (r < 79) {
            ev = makeSpecialKey(mokz::KeyCode::Left);
        } else if (r < 86) {
            ev = makeSpecialKey(mokz::KeyCode::Right);
        } else if (r < 91) {
            ev = makeSpecialKey(mokz::KeyCode::Space);
        } else if (r < 96) {
            ev = makeSpecialKey(mokz::KeyCode::Escape);
        } else {
            ev = makeSpecialKey(mokz::KeyCode::Enter);
        }

        const bool expectedConsume = session.wouldConsume(ev);
        const auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, expectedConsume);

        const auto view = session.dualBufferView();
        assertBufferInvariants(view, session.currentPreedit());
    }
}

// ---------------------------------------------------------------------------
// 5. I-4 未確定プレエディット上限保護テスト
// ---------------------------------------------------------------------------
MOKZ_TEST(I4PreeditUpperBoundProtection) {
    mokz::EngineRuntime rt;
    initCleanRuntime(rt, "mokz_test_preedit_cap");
    mokz::MokzSession session(rt);

    // 1. 通常かな入力（'a' -> "あ" 3B）でバイト上限 kMaxPreeditBytes を超過しても安全に停止すること
    const size_t overCount = (mokz::kMaxPreeditBytes / 3u) + 300u;
    for (size_t i = 0; i < overCount; ++i) {
        const auto ev = makeAsciiKey('a');
        EXPECT_TRUE(session.wouldConsume(ev));
        const auto out = session.handleKeyEvent(ev);
        EXPECT_TRUE(out.consumed);
    }
    EXPECT_TRUE(session.currentPreedit().size() <= mokz::kMaxPreeditBytes);
    EXPECT_TRUE(mokz::KanaUtils::countUtf8Chars(session.currentPreedit()) <= mokz::kMaxPreeditChars);
    EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(session.currentPreedit()));
    EXPECT_EQ(session.currentPreedit().size(), (mokz::kMaxPreeditBytes / 3u) * 3u);
    assertBufferInvariants(session.dualBufferView(), session.currentPreedit());

    // 上限到達後も BackSpace / Enter が正常に機能すること
    const size_t beforeBs = session.currentPreedit().size();
    sendKeyChecked(session, makeSpecialKey(mokz::KeyCode::BackSpace));
    EXPECT_EQ(session.currentPreedit().size() + 3u, beforeBs);
    const auto commitOut = session.handleKeyEvent(makeSpecialKey(mokz::KeyCode::Enter));
    EXPECT_TRUE(commitOut.consumed);
    EXPECT_EQ(commitOut.committedText.size(), beforeBs - 3u);
    EXPECT_TRUE(session.currentPreedit().empty());

    // 2. 一時英語モード（Shift+A + 'x' 連打）で文字数上限 kMaxPreeditChars を超過しても安全に停止すること
    sendKeyChecked(session, makeAsciiKey('A', true));
    for (size_t i = 0; i < mokz::kMaxPreeditChars + 200u; ++i) {
        const auto ev = makeAsciiKey('x');
        EXPECT_TRUE(session.wouldConsume(ev));
        const auto out = session.handleKeyEvent(ev);
        EXPECT_TRUE(out.consumed);
    }
    EXPECT_TRUE(session.currentPreedit().size() <= mokz::kMaxPreeditBytes);
    EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(session.currentPreedit()), mokz::kMaxPreeditChars);
    assertBufferInvariants(session.dualBufferView(), session.currentPreedit());

    // 3. restoreInputtingText へ過大文字列を渡しても UTF-8 境界で安全に切り詰められること
    std::string hugeKana;
    hugeKana.reserve(mokz::kMaxPreeditBytes * 3u);
    for (size_t i = 0; i < mokz::kMaxPreeditBytes; ++i) hugeKana += "あ";
    session.restoreInputtingText(hugeKana, 999999);
    EXPECT_TRUE(session.currentPreedit().size() <= mokz::kMaxPreeditBytes);
    EXPECT_TRUE(mokz::KanaUtils::countUtf8Chars(session.currentPreedit()) <= mokz::kMaxPreeditChars);
    EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(session.currentPreedit()));
    assertBufferInvariants(session.dualBufferView(), session.currentPreedit());
}

MOKZ_TEST(Session4InsertCharCapNoRawDrift) {
    mokz::EngineRuntime rt;
    initCleanRuntime(rt, "mokz_test_insert_cap_raw_drift");
    mokz::MokzSession session(rt);

    // バイト上限の 3B 手前まで 'a' ("あ" 3B) で埋める
    const size_t fillChars = (mokz::kMaxPreeditBytes / 3u) - 1u;
    for (size_t i = 0; i < fillChars; ++i) {
        sendKeyChecked(session, makeAsciiKey('a'));
    }
    const std::string preBefore = session.currentPreedit();
    const std::string rawBefore = session.rawInputForTest();
    EXPECT_EQ(preBefore.size(), fillChars * 3u);
    EXPECT_EQ(rawBefore.size(), fillChars);

    // "kya" -> "きゃ" (6B) は残り 3B しかないため insertUnitsAtCursor が拒否される。
    // 'a' 確定時に rawInput_ だけ進まず、pending が残っても currentPreedit_ と整合すること。
    sendKeyChecked(session, makeAsciiKey('k'));
    sendKeyChecked(session, makeAsciiKey('y'));
    const std::string rawAfterKy = session.rawInputForTest();
    EXPECT_EQ(rawAfterKy.size(), rawBefore.size() + 2u);

    sendKeyChecked(session, makeAsciiKey('a'));
    EXPECT_EQ(session.currentPreedit(), preBefore);
    EXPECT_EQ(session.rawInputForTest(), rawAfterKy);
    assertBufferInvariants(session.dualBufferView(), session.currentPreedit());
}

MOKZ_TEST_MAIN()
