#include "test_framework.hpp"

#include "mokz/input/kana_utils.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/history_manager.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

MOKZ_TEST(RomajiBasicAndSokuon) {
    mokz::RomajiConverter rc;
    std::string out;
    for (char c : std::string("konnnichiha")) {
        auto r = rc.feed(c);
        out += r.committedKana;
    }
    out += rc.flush();
    EXPECT_EQ(out, std::string("こんにちは"));

    rc.clear();
    out.clear();
    for (char c : std::string("kitte")) {
        auto r = rc.feed(c);
        out += r.committedKana;
    }
    out += rc.flush();
    EXPECT_EQ(out, std::string("きって"));

    // 末尾の単独 'n' を flush すると 'ん' になる
    rc.clear();
    out.clear();
    for (char c : std::string("nihon")) {
        auto r = rc.feed(c);
        out += r.committedKana;
    }
    EXPECT_EQ(rc.pending(), std::string("n"));
    out += rc.flush();
    EXPECT_EQ(out, std::string("にほん"));
}

MOKZ_TEST(Issue5RomajiConsecutiveConsonantsBackspaceAndConvert) {
    mokz::RomajiConverter rc;

    // 1. 子音連続 ("ks") -> 後ろ削除 (BS) -> 母音追加 ('a') で先頭がアルファベット残りせず "か" になること
    {
        auto r1 = rc.feed('k');
        EXPECT_TRUE(r1.committedKana.empty());
        EXPECT_EQ(r1.pendingAscii, std::string("k"));

        auto r2 = rc.feed('s');
        EXPECT_TRUE(r2.committedKana.empty());
        EXPECT_EQ(r2.pendingAscii, std::string("ks"));

        EXPECT_TRUE(rc.backspace());
        EXPECT_EQ(rc.pending(), std::string("k"));

        auto r3 = rc.feed('a');
        EXPECT_EQ(r3.committedKana, std::string("か"));
        EXPECT_TRUE(r3.pendingAscii.empty());
    }

    // 2. 3文字連続子音 ("shk") -> 後ろ削除 -> 'a' で "しゃ" になること
    {
        rc.clear();
        EXPECT_TRUE(rc.feed('s').committedKana.empty());
        EXPECT_TRUE(rc.feed('h').committedKana.empty());
        auto rk = rc.feed('k');
        EXPECT_TRUE(rk.committedKana.empty());
        EXPECT_EQ(rk.pendingAscii, std::string("shk"));
        EXPECT_TRUE(rc.backspace());
        EXPECT_EQ(rc.pending(), std::string("sh"));
        auto ra = rc.feed('a');
        EXPECT_EQ(ra.committedKana, std::string("しゃ"));
        EXPECT_TRUE(ra.pendingAscii.empty());
    }

    // 3. 3連子音 ("kst") -> BS 2回 -> 'u' で "く"、また BS なしで 'a' なら "kさ"
    {
        rc.clear();
        (void)rc.feed('k');
        (void)rc.feed('s');
        (void)rc.feed('t');
        EXPECT_TRUE(rc.backspace());
        EXPECT_TRUE(rc.backspace());
        auto ru = rc.feed('u');
        EXPECT_EQ(ru.committedKana, std::string("く"));
        EXPECT_TRUE(ru.pendingAscii.empty());

        rc.clear();
        (void)rc.feed('k');
        (void)rc.feed('s');
        auto ra = rc.feed('a');
        EXPECT_EQ(ra.committedKana, std::string("kさ"));
        EXPECT_TRUE(ra.pendingAscii.empty());
    }

    // 4. "kn" のまま flush すると末尾 'n' が "ん" になること ("kん")
    {
        rc.clear();
        (void)rc.feed('k');
        (void)rc.feed('n');
        EXPECT_EQ(rc.flush(), std::string("kん"));
    }
}

MOKZ_TEST(KanaUtilsTransformations) {
    EXPECT_EQ(mokz::KanaUtils::countUtf8Chars("日本語テスト"), size_t{6});
    EXPECT_EQ(mokz::KanaUtils::substrByUtf8Char("日本語テスト", 1, 3), std::string("本語テ"));

    std::string s = "あいう";
    mokz::KanaUtils::popBackUtf8(s);
    EXPECT_EQ(s, std::string("あい"));

    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("にほんご", "nihongo", mokz::FnKey::F6), std::string("にほんご"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("にほんご", "nihongo", mokz::FnKey::F7), std::string("ニホンゴ"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("がぎぐ", "gagigu", mokz::FnKey::F8), std::string("ｶﾞｷﾞｸﾞ"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "abc", mokz::FnKey::F9), std::string("ａｂｃ"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "abc", mokz::FnKey::F10), std::string("abc"));
    EXPECT_EQ(mokz::KanaUtils::kanaToRomaji("きって"), std::string("kitte"));
}

MOKZ_TEST(HistoryPersistenceAndMultithreadSafety) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_history_dir";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::HistoryManager hm;
        hm.initFromDirectory(tmpDir);
        hm.recordCommit("にほん", "日本");
        hm.recordCommit("にほんご", "日本語");
        hm.recordCommit("にほん", "日本");

        auto exact = hm.getDecayExact("にほん");
        EXPECT_FALSE(exact.empty());
        EXPECT_EQ(exact[0], std::string("日本"));

        auto pref = hm.getDecayPrefix("にほん");
        EXPECT_FALSE(pref.empty());
        EXPECT_EQ(pref[0], std::string("日本語"));
        hm.save();
    }

    // 再ロード検証 + パージ検証
    {
        mokz::HistoryManager hm;
        hm.initFromDirectory(tmpDir);
        auto exact = hm.getDecayExact("にほん");
        EXPECT_FALSE(exact.empty());
        EXPECT_EQ(exact[0], std::string("日本"));

        hm.purgeWord("日本");
        EXPECT_TRUE(hm.getDecayExact("にほん").empty());
    }

    // 複数スレッドからの同時読み書き（データ競合・クラッシュ無しを確認）
    {
        mokz::HistoryManager hm;
        hm.initFromDirectory(tmpDir);
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&hm, t]() {
                for (int i = 0; i < 30; ++i) {
                    if (t % 2 == 0) {
                        hm.recordCommit("てすと", "テスト" + std::to_string(i % 5));
                    } else {
                        auto v = hm.getDecayExact("てすと");
                        auto s = hm.getCommitHistorySnapshot();
                        (void)v;
                        (void)s;
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        EXPECT_FALSE(hm.getDecayExact("てすと").empty());
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(P6HistoryBoundsPerfAndPerPathFileLock) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_history_p6";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir, ec);

    auto writeRec = [](std::ofstream& ofs, uint8_t type, const std::string& a, const std::string& b) {
        ofs.write(reinterpret_cast<const char*>(&type), sizeof(type));
        const uint16_t la = static_cast<uint16_t>(a.size());
        const uint16_t lb = static_cast<uint16_t>(b.size());
        ofs.write(reinterpret_cast<const char*>(&la), sizeof(la));
        ofs.write(a.data(), static_cast<std::streamsize>(la));
        ofs.write(reinterpret_cast<const char*>(&lb), sizeof(lb));
        ofs.write(b.data(), static_cast<std::streamsize>(lb));
    };

    // 1. 過大バイナリ文字列長 (> MAX_BINARY_STRING_BYTES) を安全に拒否して正常レコードのみ保持
    {
        const auto histFile = tmpDir / "user_history.dat";
        {
            std::ofstream ofs(histFile, std::ios::binary | std::ios::trunc);
            writeRec(ofs, 1, "にほん", "日本");
            const uint8_t type = 1;
            const uint16_t hugeLen = static_cast<uint16_t>(mokz::HistoryManager::MAX_BINARY_STRING_BYTES + 100u);
            ofs.write(reinterpret_cast<const char*>(&type), sizeof(type));
            ofs.write(reinterpret_cast<const char*>(&hugeLen), sizeof(hugeLen));
        }
        mokz::HistoryManager hm;
        hm.initFromDirectory(tmpDir);
        const auto exact = hm.getCommitExact("にほん");
        EXPECT_EQ(exact.size(), size_t{1});
        EXPECT_EQ(exact[0], std::string("日本"));
    }

    // 2. 大量レコード O(N) ロード + MAX_LOAD_HISTORY_SIZE / MAX_BIGRAM_KEYS 上限強制
    {
        const auto histFile = tmpDir / "user_history.dat";
        {
            std::ofstream ofs(histFile, std::ios::binary | std::ios::trunc);
            for (size_t i = 0; i < 3000; ++i) {
                writeRec(ofs, 1, "y" + std::to_string(i), "W" + std::to_string(i));
            }
            for (size_t i = 0; i < mokz::HistoryManager::MAX_BIGRAM_KEYS + 250u; ++i) {
                writeRec(ofs, 2, "p" + std::to_string(i), "n" + std::to_string(i));
            }
        }
        mokz::HistoryManager hm;
        hm.initFromDirectory(tmpDir);
        const auto snap = hm.getCommitHistorySnapshot();
        EXPECT_EQ(snap.size(), mokz::HistoryManager::MAX_LOAD_HISTORY_SIZE);
        EXPECT_EQ(snap[0].first, std::string("y2999"));
        EXPECT_EQ(snap[0].second, std::string("W2999"));
        EXPECT_TRUE(hm.bigramKeyCount() <= mokz::HistoryManager::MAX_BIGRAM_KEYS);
        EXPECT_EQ(hm.bigramKeyCount(), mokz::HistoryManager::MAX_BIGRAM_KEYS);
    }

    // 3. ScopedFileLock のパス別再入管理 & POSIX 0700/0600 パーミッション検証
    {
        const auto dirA  = tmpDir / "lock_a";
        const auto dirB  = tmpDir / "lock_b";
        const auto lockA = dirA / "user_history.lock";
        const auto lockB = dirB / "user_history.lock";

        mokz::platform::ScopedFileLock outerA(lockA);
        EXPECT_TRUE(outerA.isLocked());
        {
            mokz::platform::ScopedFileLock innerA(lockA);
            EXPECT_TRUE(innerA.isLocked());
            // 別パス lockB は lockA の再入深度に影響されず独立してロック取得できること
            mokz::platform::ScopedFileLock independentB(lockB);
            EXPECT_TRUE(independentB.isLocked());
        }

        // 履歴書込み後の POSIX パーミッション確認 (dir=0700, file=0600)
        mokz::HistoryManager hm;
        hm.initFromDirectory(dirA);
        hm.recordCommit("てすと", "テスト");
        hm.save();

#if !defined(_WIN32)
        struct stat st {};
        EXPECT_EQ(::stat(dirA.c_str(), &st), 0);
        EXPECT_EQ(st.st_mode & 0777, mode_t{0700});
        for (const char* name : {"user_history.dat", "user_history.dat.decay", "user_history.lock"}) {
            const auto fpath = dirA / name;
            EXPECT_EQ(::stat(fpath.c_str(), &st), 0);
            EXPECT_EQ(st.st_mode & 0777, mode_t{0600});
        }
#endif
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST_MAIN()
