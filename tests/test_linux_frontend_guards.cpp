#include "test_framework.hpp"

#include "key_translator.hpp"
#include "mokz/engine_runtime.hpp"
#include "mokz/session/mokz_session.hpp"

#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>

namespace {

mokz::KeyEvent asciiKey(char c) {
    return mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_None, c};
}

mokz::KeyEvent specialKey(mokz::KeyCode code) {
    return mokz::KeyEvent{code, mokz::KeyMod_None, 0};
}

std::string joinPreedit(const mokz::SessionOutput& out) {
    std::string s;
    for (const auto& seg : out.preeditSegments) {
        s += seg.text;
    }
    return s;
}

} // namespace

// Issue #34 (I-8): IBus CandidateClicked のページ内範囲外・ラップアラウンド・INT_MAX 超過ガード検証
MOKZ_TEST(Issue34_IBusCandidateClickIndexBoundsAndOverflow) {
    using mokz::ibus_fe::kDefaultLookupPageSize;
    using mokz::ibus_fe::resolveCandidateClickIndex;

    // 正常ケース: 各ページの先頭〜末尾
    {
        const auto p0First = resolveCandidateClickIndex(9u, 0u, 0u);
        EXPECT_TRUE(p0First.has_value());
        EXPECT_EQ(*p0First, 0);

        const auto p0Last = resolveCandidateClickIndex(9u, 4u, 8u);
        EXPECT_TRUE(p0Last.has_value());
        EXPECT_EQ(*p0Last, 8);

        const auto p2Mid = resolveCandidateClickIndex(9u, 22u, 3u);
        EXPECT_TRUE(p2Mid.has_value());
        EXPECT_EQ(*p2Mid, 21);

        // lookupPageSize == 0 は既定値 (9) へフォールバック
        const auto fallbackPage = resolveCandidateClickIndex(0u, 9u, 5u);
        EXPECT_TRUE(fallbackPage.has_value());
        EXPECT_EQ(*fallbackPage, 14);
    }

    // 範囲外 index >= pageSize は拒否
    EXPECT_FALSE(resolveCandidateClickIndex(9u, 0u, 9u).has_value());
    EXPECT_FALSE(resolveCandidateClickIndex(9u, 18u, 9u).has_value());
    EXPECT_FALSE(resolveCandidateClickIndex(5u, 10u, 5u).has_value());
    EXPECT_FALSE(resolveCandidateClickIndex(0u, 0u, kDefaultLookupPageSize).has_value());
    EXPECT_FALSE(resolveCandidateClickIndex(9u, 9u, std::numeric_limits<std::uint32_t>::max()).has_value());

    // INT_MAX 境界 & 符号なしラップアラウンド保護
    constexpr std::uint32_t kIntMax = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
    // 2147483647 = 9 * 238609294 + 1 -> pageStart = 2147483646
    {
        const auto exactIntMax = resolveCandidateClickIndex(9u, kIntMax, 1u);
        EXPECT_TRUE(exactIntMax.has_value());
        EXPECT_EQ(*exactIntMax, std::numeric_limits<int>::max());

        const auto overflowByOne = resolveCandidateClickIndex(9u, kIntMax, 2u);
        EXPECT_FALSE(overflowByOne.has_value());

        const auto uintMaxCursor = resolveCandidateClickIndex(9u, std::numeric_limits<std::uint32_t>::max(), 0u);
        EXPECT_FALSE(uintMaxCursor.has_value());
    }
}

// Issue #34 (M-5): IBus 初期化例外フォールバック後の session == nullptr 耐性契約
MOKZ_TEST(Issue34_IBusNullSessionCallbackGuard) {
    struct MockIBusEngineState {
        mokz::MokzSession* session = nullptr;

        bool processKey(const mokz::KeyEvent& ev) {
            if (!session) return false;
            return session->handleKeyEvent(ev).consumed;
        }
        bool clickCandidate(std::uint32_t pageSize, std::uint32_t cursorPos, std::uint32_t index) {
            if (!session) return false;
            const auto idx = mokz::ibus_fe::resolveCandidateClickIndex(pageSize, cursorPos, index);
            if (!idx.has_value()) return false;
            return session->selectCandidate(*idx).consumed;
        }
        void reset() {
            if (!session) return;
            (void)session->reset();
        }
    };

    MockIBusEngineState failedInitEngine{};
    EXPECT_FALSE(failedInitEngine.processKey(asciiKey('a')));
    EXPECT_FALSE(failedInitEngine.clickCandidate(9u, 0u, 0u));
    failedInitEngine.reset();
}

// Issue #34 (I-7): Fcitx5 共有 EngineRuntime + IC 別 MokzSession 分離と弱参照コールバック保護
MOKZ_TEST(Issue34_Fcitx5PerIcSessionIsolationAndWeakCallbackGuard) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_issue34_ic_isolation";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        auto sharedRuntime = std::make_shared<mokz::EngineRuntime>();
        sharedRuntime->initHistoryOnly(tmpDir / "user");

        // 2 つの入力コンテキストが同一 EngineRuntime を共有しつつ独立した singleColumnList セッションを保持
        mokz::MokzSession ic1(*sharedRuntime, mokz::FrontendCapabilities::singleColumnList());
        mokz::MokzSession ic2(*sharedRuntime, mokz::FrontendCapabilities::singleColumnList());

        EXPECT_FALSE(ic1.capabilities().supportsGridNavigation);
        EXPECT_EQ(ic1.capabilities().maxGridCols, 1);
        EXPECT_FALSE(ic2.capabilities().supportsGridNavigation);
        EXPECT_EQ(ic2.capabilities().maxGridCols, 1);

        // IC1 で入力・確定を行っても IC2 の未確定状態・LeftContext に一切漏洩しない
        for (char c : std::string("nihongo")) {
            EXPECT_TRUE(ic1.handleKeyEvent(asciiKey(c)).consumed);
        }
        EXPECT_TRUE(ic1.hasComposition());
        EXPECT_FALSE(ic2.hasComposition());

        const auto ic1Commit = ic1.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(ic1Commit.committedText, std::string("にほんご"));
        EXPECT_FALSE(ic1.leftContext().empty());
        EXPECT_TRUE(ic2.leftContext().empty());

        // IC2 で独立して未確定入力しても IC1 に影響しない
        for (char c : std::string("tesuto")) {
            EXPECT_TRUE(ic2.handleKeyEvent(asciiKey(c)).consumed);
        }
        EXPECT_EQ(joinPreedit(ic2.snapshot(true)), std::string("てすと"));
        EXPECT_FALSE(ic1.hasComposition());

        // 弱参照コールバック保護: 所有者破棄後に SuggestWord 相当コールバックを呼んでも安全に無操作
        struct OwnerRef {
            int calls = 0;
        };
        auto owner = std::make_shared<OwnerRef>();
        std::weak_ptr<OwnerRef> weakOwner = owner;
        std::function<void(int)> selectCb = [weakOwner](int) {
            if (auto locked = weakOwner.lock()) {
                ++locked->calls;
            }
        };

        selectCb(0);
        EXPECT_EQ(owner->calls, 1);
        owner.reset();
        EXPECT_TRUE(weakOwner.expired());
        selectCb(0); // 所有者破棄後も UAF せず安全にリターン
    }

    std::filesystem::remove_all(tmpDir, ec);
}

// #46 & #47: Linux フロントエンド（Fcitx5 / IBus）の Undo 周囲削除成否ガードと IDLE Undo クリア統一契約
MOKZ_TEST(Issue46And47_LinuxUndoSurroundingGuardAndIdleInvalidation) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_issue46_47_linux";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::EngineRuntime rt;
        rt.initHistoryOnly(tmpDir / "user");
        mokz::MokzSession session(rt, mokz::FrontendCapabilities::singleColumnList());

        auto commitNihongo = [&]() {
            (void)session.reset();
            for (char c : std::string("nihongo")) {
                EXPECT_TRUE(session.handleKeyEvent(asciiKey(c)).consumed);
            }
            const auto ent = session.handleKeyEvent(specialKey(mokz::KeyCode::Enter));
            EXPECT_EQ(ent.committedText, std::string("にほんご"));
            EXPECT_TRUE(session.canUndoLastCommit());
        };

        auto simulateLinuxUndoDispatch = [&](bool surroundingDeleteSucceeds) -> bool {
            const auto out = session.handleKeyEvent(
                mokz::KeyEvent{mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl, 0});
            if (out.undoCommit.active) {
                if (surroundingDeleteSucceeds) {
                    session.confirmUndoCommit();
                    return true; // Fcitx5 filterAndAccept / IBus return TRUE
                }
                session.abortUndoCommit();
                return false; // 周囲削除失敗時は素通し
            }
            return out.consumed;
        };

        // 1. #46: 周囲削除失敗時は recordUndo せず・セッションを IDLE に戻し・キーも消費しない
        commitNihongo();
        {
            const auto before = rt.history().lookupHistoryBin("にほんご", "にほんご");
            EXPECT_TRUE(before.found);
            EXPECT_EQ(before.undoCount, 0u);
        }
        EXPECT_FALSE(simulateLinuxUndoDispatch(/*surroundingDeleteSucceeds=*/false));
        EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
        EXPECT_FALSE(session.hasComposition());
        EXPECT_FALSE(session.canUndoLastCommit());
        {
            const auto afterFail = rt.history().lookupHistoryBin("にほんご", "にほんご");
            EXPECT_TRUE(afterFail.found);
            EXPECT_EQ(afterFail.undoCount, 0u);
        }

        // 2. #46: 周囲削除成功時は confirmUndoCommit() で recordUndo が確定し・キーを消費・未確定復元する
        commitNihongo();
        EXPECT_TRUE(simulateLinuxUndoDispatch(/*surroundingDeleteSucceeds=*/true));
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_TRUE(session.hasComposition());
        EXPECT_EQ(joinPreedit(session.snapshot(true)), std::string("にほんご"));
        {
            const auto afterOk = rt.history().lookupHistoryBin("にほんご", "にほんご");
            EXPECT_TRUE(afterOk.found);
            EXPECT_EQ(afterOk.undoCount, 1u);
        }

        // 3. #47: IDLE 時に Ctrl+C / Ctrl+A / Ctrl+V が届いた直後は canUndoLastCommit が消えて Undo が素通し
        for (char c : {'c', 'a', 'v'}) {
            commitNihongo();
            const auto pass = session.handleKeyEvent(
                mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_Ctrl, c});
            EXPECT_FALSE(pass.consumed);
            EXPECT_FALSE(session.canUndoLastCommit());
            EXPECT_FALSE(simulateLinuxUndoDispatch(/*surroundingDeleteSucceeds=*/true));
        }
    }

    std::filesystem::remove_all(tmpDir, ec);
}

// #60 (AUD-14): Linux Fcitx5 / IBus 共通 nextTabHeldState の固着防止遷移テスト
MOKZ_TEST(Issue60_TabHeldStateTransitionGuards) {
    using mokz::TabChordEventInfo;
    using mokz::nextTabHeldState;

    auto tabPress = [](bool blockingMod) {
        return TabChordEventInfo{false, true, false, false, false, blockingMod};
    };
    auto tabRelease = []() {
        return TabChordEventInfo{true, true, false, false, false, false};
    };
    auto shiftTabPress = []() {
        return TabChordEventInfo{false, true, true, false, false, true};
    };
    auto digitPress = [](bool blockingMod) {
        return TabChordEventInfo{false, false, false, false, true, blockingMod};
    };
    auto otherKeyPress = [](bool blockingMod = false) {
        return TabChordEventInfo{false, false, false, false, false, blockingMod};
    };
    auto modPress = []() {
        return TabChordEventInfo{false, false, false, true, false, false};
    };

    // 通常の Tab + 1..9 -> Tab 離上
    bool held = false;
    held = nextTabHeldState(held, tabPress(false));
    EXPECT_TRUE(held);
    held = nextTabHeldState(held, digitPress(false));
    EXPECT_TRUE(held);
    held = nextTabHeldState(held, modPress());
    EXPECT_TRUE(held);
    held = nextTabHeldState(held, tabRelease());
    EXPECT_FALSE(held);

    // Ctrl+Tab / Alt+Tab / Super+Tab / Shift+Tab (ISO_Left_Tab) では絶対に tabHeld が立たない
    EXPECT_FALSE(nextTabHeldState(false, tabPress(true)));
    EXPECT_FALSE(nextTabHeldState(true, tabPress(true)));
    EXPECT_FALSE(nextTabHeldState(false, shiftTabPress()));
    EXPECT_FALSE(nextTabHeldState(true, shiftTabPress()));

    // Tab 離上イベントを取りこぼしても非 Tab・非数字キー ('a' / Space / Enter 等) や修飾付き数字で即解除
    held = nextTabHeldState(false, tabPress(false));
    EXPECT_TRUE(held);
    held = nextTabHeldState(held, otherKeyPress(false));
    EXPECT_FALSE(held);

    held = nextTabHeldState(false, tabPress(false));
    EXPECT_TRUE(held);
    held = nextTabHeldState(held, digitPress(true)); // Ctrl+1 等
    EXPECT_FALSE(held);

    // 別キーの離上では既存の tabHeld を誤解除しない
    held = nextTabHeldState(false, tabPress(false));
    EXPECT_TRUE(held);
    held = nextTabHeldState(held, TabChordEventInfo{true, false, false, false, true, false});
    EXPECT_TRUE(held);
}

// #44: IBus 修飾マスク定数（Mod3/Hyper・Meta）および tabHeld 抑止契約
// （translateIBusKey の除外実動テストは mokz_ibus_key_translator をリンクする test_ibus_frontend 側で実施）
MOKZ_TEST(Issue44_IBusMetaAndMod3ExclusionGuards) {
    using namespace mokz::ibus_fe;
    EXPECT_EQ(kMod3Mask, 1u << 5);
    EXPECT_EQ(kMetaMask, 1u << 28);

    constexpr std::uint32_t kTabBlock =
        kShiftMask | kControlMask | kMod1Mask | kMod3Mask |
        kMod4Mask | kSuperMask | kHyperMask | kMetaMask;
    EXPECT_FALSE(mokz::nextTabHeldState(
        false, mokz::TabChordEventInfo{false, true, false, false, false, (kMod3Mask & kTabBlock) != 0u}));
    EXPECT_FALSE(mokz::nextTabHeldState(
        false, mokz::TabChordEventInfo{false, true, false, false, false, (kMetaMask & kTabBlock) != 0u}));
}

MOKZ_TEST_MAIN()
