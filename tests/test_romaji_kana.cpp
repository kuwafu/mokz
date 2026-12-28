#include "test_framework.hpp"

#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/session/left_context.hpp"
#include "mokz/storage/history_manager.hpp"
#include <stage1_engine.hpp>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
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

        auto exact = hm.getExact("にほん");
        EXPECT_FALSE(exact.empty());
        EXPECT_EQ(exact[0], std::string("日本"));

        auto pref = hm.getPrefix("にほん");
        EXPECT_FALSE(pref.empty());
        EXPECT_EQ(pref[0], std::string("日本語"));
        hm.save();
    }

    // 再ロード検証 + パージ検証
    {
        mokz::HistoryManager hm;
        hm.initFromDirectory(tmpDir);
        auto exact = hm.getExact("にほん");
        EXPECT_FALSE(exact.empty());
        EXPECT_EQ(exact[0], std::string("日本"));

        hm.purgeWord("日本");
        EXPECT_TRUE(hm.getExact("にほん").empty());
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
                        auto v = hm.getExact("てすと");
                        auto s = hm.getHistorySnapshot();
                        (void)v;
                        (void)s;
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        EXPECT_FALSE(hm.getExact("てすと").empty());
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

    // 1. レガシー .dat 初回移行時: 過大バイナリ文字列長 (> MAX_BINARY_STRING_BYTES) を安全に拒否して正常レコードのみ保持
    {
        const auto subDir = tmpDir / "p6_oversize";
        std::filesystem::create_directories(subDir, ec);
        const auto histFile = subDir / "user_history.dat";
        {
            std::ofstream ofs(histFile, std::ios::binary | std::ios::trunc);
            writeRec(ofs, 1, "にほん", "日本");
            const uint8_t type = 1;
            const uint16_t hugeLen = static_cast<uint16_t>(mokz::HistoryManager::MAX_BINARY_STRING_BYTES + 100u);
            ofs.write(reinterpret_cast<const char*>(&type), sizeof(type));
            ofs.write(reinterpret_cast<const char*>(&hugeLen), sizeof(hugeLen));
        }
        mokz::HistoryManager hm;
        hm.initFromDirectory(subDir);
        const auto exact = hm.getExact("にほん");
        EXPECT_EQ(exact.size(), size_t{1});
        EXPECT_EQ(exact[0], std::string("日本"));
    }

    // 2. レガシー .dat 初回移行時: 大量レコード O(N) ロード + MAX_LOAD_HISTORY_SIZE 上限強制 + 廃止済み type == 2 読み飛ばし
    {
        const auto subDir = tmpDir / "p6_legacy_cap";
        std::filesystem::create_directories(subDir, ec);
        const auto histFile = subDir / "user_history.dat";
        {
            std::ofstream ofs(histFile, std::ios::binary | std::ios::trunc);
            writeRec(ofs, 2, "legacy_prev", "legacy_next");
            for (size_t i = 0; i < 3000; ++i) {
                writeRec(ofs, 1, "y" + std::to_string(i), "W" + std::to_string(i));
            }
            for (size_t i = 0; i < 100; ++i) {
                writeRec(ofs, 2, "p" + std::to_string(i), "n" + std::to_string(i));
            }
            writeRec(ofs, 1, "あと", "後続");
        }
        mokz::HistoryManager hm;
        hm.initFromDirectory(subDir);
        const auto snap = hm.getHistorySnapshot();
        EXPECT_EQ(snap.size(), mokz::HistoryManager::MAX_LOAD_HISTORY_SIZE);
        EXPECT_EQ(snap[0].first, std::string("あと"));
        EXPECT_EQ(snap[0].second, std::string("後続"));
        EXPECT_EQ(snap[1].first, std::string("y2999"));
        EXPECT_EQ(snap[1].second, std::string("W2999"));
    }

    // 3. ScopedFileLock のパス別再入管理 & POSIX 0700/0600 パーミッション検証 (history.bin 一本化確認)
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

        // 履歴書込み後の POSIX パーミッション確認 (dir=0700, history.bin/lock=0600, 旧 .dat/.decay 非生成)
        mokz::HistoryManager hm;
        hm.initFromDirectory(dirA);
        hm.recordCommit("てすと", "テスト");
        hm.save();

        EXPECT_TRUE(std::filesystem::exists(dirA / "history.bin", ec));
        EXPECT_FALSE(std::filesystem::exists(dirA / "user_history.dat", ec));
        EXPECT_FALSE(std::filesystem::exists(dirA / "user_history.dat.decay", ec));

#if !defined(_WIN32)
        struct stat st {};
        EXPECT_EQ(::stat(dirA.c_str(), &st), 0);
        EXPECT_EQ(st.st_mode & 0777, mode_t{0700});
        for (const char* name : {"history.bin", "user_history.lock"}) {
            const auto fpath = dirA / name;
            EXPECT_EQ(::stat(fpath.c_str(), &st), 0);
            EXPECT_EQ(st.st_mode & 0777, mode_t{0600});
        }
#endif
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(M3UnifiedStrictUtf8AndOverflowGuards) {
    // 1. 不正 UTF-8 列と境界正常 UTF-8 列に対する KanaUtils::stepUtf8 / Stage1Engine stepUtf8Strict の完全一致
    const std::vector<std::string> samples = {
        std::string("\xC2" "a", 2),                 // 継続バイト欠落 + ASCII
        std::string("\x80\x80", 2),                 // 孤立継続バイト
        std::string("\xED\xA0\x80", 3),             // サロゲート U+D800
        std::string("\xED\xBF\xBF", 3),             // サロゲート U+DFFF
        std::string("\xC0\xAF", 2),                 // 2B 冗長符号 ('/')
        std::string("\xC1\xBF", 2),                 // 2B 冗長符号
        std::string("\xE0\x80\xAF", 3),             // 3B 冗長符号
        std::string("\xF0\x80\x80\xAF", 4),         // 4B 冗長符号
        std::string("\xF4\x90\x80\x80", 4),         // U+110000 (> U+10FFFF)
        std::string("\xF5\x80\x80\x80", 4),         // 不正 4B 先頭 0xF5
        std::string("\xF7\xBF\xBF\xBF", 4),         // 不正 4B 先頭 0xF7
        std::string("\xE3\x81", 2),                 // 3B 途中切れ
        std::string("あ\xC2" "a\x80😀"),            // 正常 + 不正混在
        std::string("\xED\x9F\xBF\xEE\x80\x80\xF4\x8F\xBF\xBF", 10), // U+D7FF, U+E000, U+10FFFF (正常境界)
    };

    // 個別の厳格デコード期待値確認
    {
        size_t pos = 0;
        const std::string_view s("\xC2" "a", 2);
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(s), size_t{2});
        EXPECT_EQ(mokz::KanaUtils::decodeUtf8(s, pos), 0xFFFDu);
        EXPECT_EQ(pos, size_t{1});
        EXPECT_EQ(mokz::KanaUtils::decodeUtf8(s, pos), static_cast<uint32_t>('a'));
        EXPECT_EQ(pos, size_t{2});
    }
    {
        const std::string_view s("\x80\x80", 2);
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(s), size_t{2});
        EXPECT_FALSE(mokz::KanaUtils::isValidUtf8(s));
    }
    {
        const std::string_view s("\xED\xA0\x80", 3);
        EXPECT_FALSE(mokz::KanaUtils::isValidUtf8(s));
        size_t pos = 0;
        EXPECT_EQ(mokz::KanaUtils::decodeUtf8(s, pos), 0xFFFDu);
        EXPECT_EQ(pos, size_t{1});
    }
    {
        const std::string_view s("\xC0\xAF", 2);
        EXPECT_FALSE(mokz::KanaUtils::isValidUtf8(s));
        size_t pos = 0;
        EXPECT_EQ(mokz::KanaUtils::decodeUtf8(s, pos), 0xFFFDu);
        EXPECT_EQ(pos, size_t{1});
    }
    {
        const std::string_view validBoundary("\xED\x9F\xBF\xEE\x80\x80\xF4\x8F\xBF\xBF", 10);
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(validBoundary));
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(validBoundary), size_t{3});
    }

    for (const std::string& sample : samples) {
        // KanaUtils と Stage1Engine のステッパが全オフセットで完全一致すること
        EXPECT_EQ(static_cast<int>(mokz::KanaUtils::countUtf8Chars(sample)),
                  hp_ime::detail::countUtf8CharsStrict(sample));
        for (size_t pos = 0; pos < sample.size();) {
            const auto ks = mokz::KanaUtils::stepUtf8(sample, pos);
            const auto hs = hp_ime::detail::stepUtf8Strict(sample, pos);
            EXPECT_EQ(ks.codepoint, hs.codepoint);
            EXPECT_EQ(ks.bytes, hs.bytes);
            EXPECT_EQ(ks.valid, hs.valid);
            EXPECT_TRUE(ks.bytes >= 1u);
            pos += ks.bytes;
        }

        // DualInputBuffer の I1 不変条件（meta_.size() == countUtf8Chars(kanaText_)）が全不正列で維持されること
        mokz::DualInputBuffer db;
        db.assignPlainText(sample);
        EXPECT_EQ(db.kanaCharCount(), mokz::KanaUtils::countUtf8Chars(db.kanaText()));
        while (db.kanaCharCount() > 0) {
            EXPECT_TRUE(db.eraseCharAt(0));
            EXPECT_EQ(db.kanaCharCount(), mokz::KanaUtils::countUtf8Chars(db.kanaText()));
        }

        // popBackUtf8 が 1 呼び出しにつき必ず文字数を 1 だけ減らすこと（融合しない一般列）
        std::string popStr = sample;
        while (!popStr.empty()) {
            const size_t before = mokz::KanaUtils::countUtf8Chars(popStr);
            mokz::KanaUtils::popBackUtf8(popStr);
            const size_t after = mokz::KanaUtils::countUtf8Chars(popStr);
            EXPECT_EQ(after + 1u, before);
        }

        // toHalfWidthKanaFixed は不正バイト列から決して不正 UTF-8 を再出力しないこと
        char hwBuf[128]{};
        const size_t hwLen = mokz::KanaUtils::toHalfWidthKanaFixed(sample, hwBuf, sizeof(hwBuf));
        EXPECT_TRUE(hwLen <= sizeof(hwBuf));
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(std::string_view(hwBuf, hwLen)));

        // LeftContextBuffer::appendCommitted + textUtf8 も決して不正 UTF-8 を再出力しないこと
        mokz::LeftContextBuffer lctx;
        lctx.appendCommitted(sample);
        const std::string lcText = lctx.textUtf8();
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(lcText));
        for (unsigned char b : lcText) {
            EXPECT_TRUE(b < 0xF5u);
        }
    }

    // 境界融合エッジケース: "\xC2a\x80" の中央 'a' を削除しても DualInputBuffer I1 が維持されること
    {
        mokz::DualInputBuffer db;
        db.assignPlainText(std::string("\xC2" "a\x80", 3));
        EXPECT_EQ(db.kanaCharCount(), size_t{3});
        EXPECT_TRUE(db.eraseCharAt(1));
        EXPECT_EQ(db.kanaCharCount(), mokz::KanaUtils::countUtf8Chars(db.kanaText()));
    }

    // 2. substrByUtf8Char / eraseUtf8CharAt の INT_MAX 付近オーバーフロー防止
    {
        const int maxInt = (std::numeric_limits<int>::max)();
        const std::string sample = "あいうえお";
        EXPECT_EQ(mokz::KanaUtils::substrByUtf8Char(sample, 2, maxInt), std::string("うえお"));
        EXPECT_EQ(mokz::KanaUtils::substrByUtf8Char(sample, maxInt, 1), std::string(""));
        EXPECT_EQ(mokz::KanaUtils::substrByUtf8Char(sample, maxInt, maxInt), std::string(""));
        EXPECT_EQ(mokz::KanaUtils::substrByUtf8Char(sample, maxInt - 1, 10), std::string(""));

        std::string mutableSample = sample;
        EXPECT_FALSE(mokz::KanaUtils::eraseUtf8CharAt(mutableSample, maxInt));
        EXPECT_EQ(mutableSample, sample);
    }
}

MOKZ_TEST(M6RomajiFixedBufferNoUtf8Truncation) {
    // 1. 171 文字超の ASCII ('a' x 200) を 512B 固定バッファへ変換してもマルチバイト UTF-8 が途中切断されないこと
    {
        const std::string longAscii(200, 'a');
        char outBuf[512]{};
        const size_t len = mokz::RomajiConverter::convertAsciiToKanaFixed(longAscii, outBuf, sizeof(outBuf));
        EXPECT_EQ(len, size_t{510}); // 170 * 3B = 510B（残り 2B へ 3B "あ" を途中書込しない）
        const std::string_view outSv(outBuf, len);
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(outSv));
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(outSv), size_t{170});
    }

    // 2. 複数文字かな ("きゃ"=6B) で残容量不足になった場合、後続 ASCII が割り込まず安全に打ち切られること
    {
        const std::string input = std::string(170, 'a') + "kyax";
        char outBuf[512]{};
        const size_t len = mokz::RomajiConverter::convertAsciiToKanaFixed(input, outBuf, sizeof(outBuf));
        EXPECT_EQ(len, size_t{510});
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(std::string_view(outBuf, len)));
    }

    // 3. constexpr テーブル経由の変換結果が通常 RomajiConverter と完全一致すること
    {
        const std::vector<std::string> cases = {"konnnichiha", "kitte", "tcha", "shinbun", "va-jon", "n'a"};
        for (const std::string& raw : cases) {
            mokz::RomajiConverter rc;
            std::string expected;
            for (char c : raw) expected += rc.feed(c).committedKana;
            expected += rc.flush();

            char fixedBuf[128]{};
            const size_t n = mokz::RomajiConverter::convertAsciiToKanaFixed(raw, fixedBuf, sizeof(fixedBuf));
            EXPECT_EQ(std::string(fixedBuf, n), expected);
        }
    }
}

// #62 (AUD-20): 小書き・kanaToRomaji 拡張・mozc 限定 z 記号・F9/F10 サイクル
MOKZ_TEST(Issue62_SmallKanaKanaToRomajiMozcZAndFnCycle) {
    auto feedAll = [](const std::string& raw, bool mozcZ) {
        mokz::RomajiConverter rc;
        rc.setMozcZSymbolsEnabled(mozcZ);
        std::string out;
        for (char c : raw) out += rc.feed(c).committedKana;
        out += rc.flush();
        return out;
    };

    // 1. xka/lka=ヵ, xke/lke=ヶ, ye=いぇ
    EXPECT_EQ(feedAll("xka", false), std::string("ヵ"));
    EXPECT_EQ(feedAll("lka", false), std::string("ヵ"));
    EXPECT_EQ(feedAll("xke", false), std::string("ヶ"));
    EXPECT_EQ(feedAll("lke", false), std::string("ヶ"));
    EXPECT_EQ(feedAll("ye", false), std::string("いぇ"));

    // 2. kanaToRomaji 拡張
    EXPECT_EQ(mokz::KanaUtils::kanaToRomaji("ゔ"), std::string("vu"));
    EXPECT_EQ(mokz::KanaUtils::kanaToRomaji("ゔぁ"), std::string("va"));
    EXPECT_EQ(mokz::KanaUtils::kanaToRomaji("くぁ"), std::string("qa"));
    EXPECT_EQ(mokz::KanaUtils::kanaToRomaji("ぐぁ"), std::string("gwa"));
    EXPECT_EQ(mokz::KanaUtils::kanaToRomaji("つぁつぃつぇつぉ"), std::string("tsatsitsetso"));
    EXPECT_EQ(mokz::KanaUtils::kanaToRomaji("てゅでゅいぇヵヶ"), std::string("thudhuyexkaxke"));

    // 3. mozc z 記号はプロファイル有効時のみ発火し、無効時 (msime) は暴発しない
    EXPECT_EQ(feedAll("z-", true), std::string("〜"));
    EXPECT_EQ(feedAll("z.", true), std::string("…"));
    EXPECT_EQ(feedAll("z,", true), std::string("‥"));
    EXPECT_EQ(feedAll("z/", true), std::string("・"));
    EXPECT_EQ(feedAll("z[", true), std::string("『"));
    EXPECT_EQ(feedAll("z]", true), std::string("』"));
    EXPECT_EQ(feedAll("zhzjzkzl", true), std::string("←↓↑→"));

    EXPECT_EQ(feedAll("z.", false), std::string("z。"));
    EXPECT_EQ(feedAll("z,", false), std::string("z、"));
    EXPECT_EQ(feedAll("z-", false), std::string("zー"));
    EXPECT_EQ(feedAll("za", true), std::string("ざ"));

    // 4. F9 / F10 連打サイクル（Default / Upper / Title）
    using C = mokz::KanaUtils::AlphaCaseCycle;
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "abc", mokz::FnKey::F9, C::Default), std::string("ａｂｃ"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "abc", mokz::FnKey::F9, C::Upper),   std::string("ＡＢＣ"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "abc", mokz::FnKey::F9, C::Title),   std::string("Ａｂｃ"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "Sitenode", mokz::FnKey::F10, C::Default), std::string("Sitenode"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "Sitenode", mokz::FnKey::F10, C::Upper),   std::string("SITENODE"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "Sitenode", mokz::FnKey::F10, C::Title),   std::string("Sitenode"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "abc", mokz::FnKey::F10, C::Upper),   std::string("ABC"));
    EXPECT_EQ(mokz::KanaUtils::applyFnConversion("てすと", "abc", mokz::FnKey::F10, C::Title),   std::string("Abc"));
}

MOKZ_TEST_MAIN()
