#include "mokz/storage/history_bin.hpp"
#include "mokz/storage/history_manager.hpp"
#include "mokz/storage/user_dict.hpp"
#include "mokz/storage/user_dict_bin.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int gFailures = 0;

#define EXPECT_TRUE(expr)                                                               \
    do {                                                                                \
        if (!(expr)) {                                                                  \
            std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": EXPECT_TRUE(" #expr \
                      << ") failed\n";                                                  \
            ++gFailures;                                                                \
        }                                                                               \
    } while (0)

#define EXPECT_FALSE(expr) EXPECT_TRUE(!(expr))

#define EXPECT_EQ(a, b)                                                                  \
    do {                                                                                 \
        const auto _a = (a);                                                             \
        const auto _b = (b);                                                             \
        if (!(_a == _b)) {                                                               \
            std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": EXPECT_EQ(" #a ", "  \
                      << #b ") failed\n";                                                \
            ++gFailures;                                                                 \
        }                                                                                \
    } while (0)

fs::path makeTempDir(const std::string& tag) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir =
        fs::temp_directory_path() / ("mokz_test_step3b_" + tag + "_" + std::to_string(now));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

struct TempDirGuard {
    fs::path dir;
    explicit TempDirGuard(const std::string& tag) : dir(makeTempDir(tag)) {}
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

void testUserDictBinCompileLookupAndGeneration() {
    TempDirGuard tmp("udbin");
    const fs::path binPath = tmp.dir / "user_dict.bin";

    std::vector<mokz::UserDictEntry> entries1 = {
        {"もくず", "Mokz", 1851u, 1851u, 1500},
        {"もくず", "藻屑", 1851u, 1851u, 1600},
        {"てすと", "テスト語", 1851u, 1851u, 1500},
        {"てすとじしょ", "テスト辞書", 1851u, 1851u, 1500},
    };
    EXPECT_TRUE(mokz::MappedUserDict::compileToFileAtomically(binPath, entries1, 1u));

    auto snap1 = mokz::MappedUserDict::open(binPath);
    EXPECT_TRUE(snap1 != nullptr && snap1->isValid());
    EXPECT_EQ(snap1->generation(), uint64_t{1u});
    EXPECT_EQ(snap1->entryCount(), uint32_t{4u});
    EXPECT_EQ(snap1->readingCount(), uint32_t{3u});

    const auto ex = snap1->getExact("もくず");
    EXPECT_EQ(ex.size(), size_t{2u});
    EXPECT_EQ(ex[0], std::string("Mokz"));
    EXPECT_EQ(ex[1], std::string("藻屑"));

    const auto pref = snap1->getPrefix("てすと", 10u);
    EXPECT_EQ(pref.size(), size_t{2u});
    EXPECT_EQ(pref[0], std::string("テスト語"));
    EXPECT_EQ(pref[1], std::string("テスト辞書"));

    uint32_t outIdx[8]{};
    size_t outBytes[8]{};
    const size_t mc = snap1->matchPrefixes("てすとじしょです", outIdx, outBytes, 8u);
    EXPECT_EQ(mc, size_t{2u});
    EXPECT_EQ(outBytes[0], std::string("てすと").size());
    EXPECT_EQ(outBytes[1], std::string("てすとじしょ").size());

    int16_t boostQ8 = 99;
    EXPECT_TRUE(snap1->findScoreBoostQ8("もくず", "Mokz", boostQ8));
    EXPECT_EQ(boostQ8, int16_t{0});
    EXPECT_FALSE(snap1->findScoreBoostQ8("もくず", "存在しない", boostQ8));

    // generation=2 へ差し替えた後でも、旧 shared_ptr(snap1) は破壊されず読めること（Windows 互換の世代ファイル）
    const fs::path binPath2 = tmp.dir / "user_dict.g2.bin";
    std::vector<mokz::UserDictEntry> entries2 = {
        {"しんご", "新語", 1851u, 1851u, 1500},
    };
    EXPECT_TRUE(mokz::MappedUserDict::compileToFileAtomically(binPath2, entries2, 2u));

    uint64_t probed = 0u;
    EXPECT_TRUE(mokz::MappedUserDict::probeGeneration(binPath2, probed));
    EXPECT_EQ(probed, uint64_t{2u});

    auto snap2 = mokz::MappedUserDict::open(binPath2);
    EXPECT_TRUE(snap2 != nullptr && snap2->isValid());
    EXPECT_EQ(snap2->generation(), uint64_t{2u});
    EXPECT_EQ(snap2->getExact("しんご").size(), size_t{1u});
    EXPECT_EQ(snap1->generation(), uint64_t{1u});
    EXPECT_EQ(snap1->getExact("もくず").size(), size_t{2u});

    // 破損ファイル (CRC 不一致) は open() が安全に nullptr を返すこと
    const fs::path badPath = tmp.dir / "corrupt_user_dict.bin";
    {
        fs::copy_file(binPath, badPath);
        std::fstream fsBad(badPath, std::ios::in | std::ios::out | std::ios::binary);
        fsBad.seekp(static_cast<std::streamoff>(sizeof(mokz::UserDictBinHeader)));
        const char flip = 0x7F;
        fsBad.write(&flip, 1);
    }
    EXPECT_TRUE(mokz::MappedUserDict::open(badPath) == nullptr);
}

void testUserDictCompilesMappedBinary() {
    TempDirGuard tmp("ud_wrap");
    const fs::path tsvPath = tmp.dir / "user_dict.tsv";
    {
        std::ofstream ofs(tsvPath);
        ofs << "もくず\tMokz\t名詞\n";
    }

    mokz::UserDict ud;
    auto warns = ud.loadFromFile(tsvPath);
    EXPECT_TRUE(warns.empty());
    const fs::path binPath1 = ud.mappedBinPath();
    EXPECT_TRUE(!binPath1.empty() && fs::exists(binPath1));
    EXPECT_EQ(ud.mappedGeneration(), uint64_t{1u});
    auto m1 = ud.mappedSnapshot();
    EXPECT_TRUE(m1 != nullptr && m1->getExact("もくず").size() == 1u);

    {
        std::ofstream ofs(tsvPath);
        ofs << "もくず\tMokz\t名詞\n";
        ofs << "へんかん\t変換\t名詞\n";
    }
    warns = ud.loadFromFile(tsvPath);
    EXPECT_TRUE(warns.empty());
    const fs::path binPath2 = ud.mappedBinPath();
    EXPECT_TRUE(!binPath2.empty() && fs::exists(binPath2));
    EXPECT_TRUE(ud.mappedGeneration() > m1->generation());
    EXPECT_EQ(ud.mappedSnapshot()->getExact("へんかん").size(), size_t{1u});
    EXPECT_EQ(m1->getExact("もくず").size(), size_t{1u});

    // user_dict = false で非破壊・mappedDict 解放
    ud.setEnabled(false);
    EXPECT_TRUE(ud.mappedSnapshot() == nullptr);
    EXPECT_TRUE(fs::exists(tsvPath));
    EXPECT_TRUE(fs::exists(binPath2));
}

void testHistoryBinCoreUndoSeqlockAndRecovery() {
    TempDirGuard tmp("histbin");
    const fs::path histPath = tmp.dir / "history.bin";
    const fs::path lockPath = tmp.dir / "history.lock";

    // 1. 作成・commit・undo 負フィードバック・removeBySurface
    {
        mokz::HistoryBin hb;
        bool created = false;
        bool recovered = false;
        EXPECT_TRUE(hb.openOrCreate(histPath, lockPath, created, &recovered));
        EXPECT_TRUE(created);
        EXPECT_FALSE(recovered);
        EXPECT_EQ(hb.capacity(), mokz::HistoryBin::kDefaultCapacity);
        EXPECT_EQ(fs::file_size(histPath),
                  static_cast<uintmax_t>(mokz::HistoryBin::fileSizeForCapacity(
                      mokz::HistoryBin::kDefaultCapacity)));

        EXPECT_TRUE(hb.recordCommit("かんじ", "漢字"));
        EXPECT_TRUE(hb.recordCommit("かんじ", "漢字"));
        auto r1 = hb.lookup("かんじ", "漢字");
        EXPECT_TRUE(r1.found);
        EXPECT_EQ(r1.commitCount, uint16_t{2u});
        EXPECT_EQ(r1.undoCount, uint16_t{0u});
        EXPECT_TRUE(r1.effectiveScore > 1.0f);

        EXPECT_TRUE(hb.recordUndo("かんじ", "漢字"));
        auto r2 = hb.lookup("かんじ", "漢字");
        EXPECT_TRUE(r2.found);
        EXPECT_EQ(r2.undoCount, uint16_t{1u});
        EXPECT_TRUE(r2.effectiveScore < r1.effectiveScore);

        EXPECT_EQ(hb.removeBySurface("漢字"), size_t{1u});
        EXPECT_FALSE(hb.lookup("かんじ", "漢字").found);
        EXPECT_EQ(hb.tombstoneCount(), uint32_t{1u});
    }

    // 2. seqlock 奇数スロットは安全にスキップされること
    {
        mokz::HistoryBin hb;
        bool created = true;
        EXPECT_TRUE(hb.openOrCreate(histPath, lockPath, created));
        EXPECT_FALSE(created);
        EXPECT_TRUE(hb.recordCommit("さとう", "佐藤"));
        EXPECT_TRUE(hb.lookup("さとう", "佐藤").found);
        hb.close();

        // 直接 RW マップで該当 LIVE スロットの seq を奇数化（書込中クラッシュ模擬）
        mokz::platform::RwMappedFile raw;
        bool rawCreated = true;
        EXPECT_TRUE(raw.openOrCreateFixed(
            histPath,
            mokz::HistoryBin::fileSizeForCapacity(mokz::HistoryBin::kDefaultCapacity),
            rawCreated));
        auto* slots = reinterpret_cast<mokz::HistoryBinSlot*>(
            raw.data() + sizeof(mokz::HistoryBinHeader));
        bool flipped = false;
        for (uint32_t i = 0u; i < mokz::HistoryBin::kDefaultCapacity; ++i) {
            if (slots[i].state == mokz::HistoryBin::kSlotLive) {
                slots[i].seq |= 1u;
                flipped = true;
                break;
            }
        }
        EXPECT_TRUE(flipped);
        EXPECT_TRUE(raw.flush(true));
        raw.close();

        EXPECT_TRUE(hb.openOrCreate(histPath, lockPath, created));
        EXPECT_FALSE(hb.lookup("さとう", "佐藤").found);
    }

    // 3. 破損ヘッダ退避復旧（.corrupt.<ts> 生成）
    {
        const fs::path badHist = tmp.dir / "bad_history.bin";
        {
            std::ofstream ofs(badHist, std::ios::binary);
            const std::vector<char> garbage(256, 'Z');
            ofs.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
        }
        mokz::HistoryBin hb;
        bool created = false;
        bool recovered = false;
        EXPECT_TRUE(hb.openOrCreate(badHist, lockPath, created, &recovered));
        EXPECT_TRUE(created);
        EXPECT_TRUE(recovered);
        EXPECT_EQ(hb.liveCount(), uint32_t{0u});

        bool foundBackup = false;
        for (const auto& ent : fs::directory_iterator(tmp.dir)) {
            if (ent.path().filename().string().find("bad_history.bin.corrupt.") == 0u) {
                foundBackup = true;
                break;
            }
        }
        EXPECT_TRUE(foundBackup);
    }
}

void testHistoryBinGcAndLegacySeed() {
    TempDirGuard tmp("gc_seed");

    // 1. ロード率超過時の GC & TOMBSTONE 清掃（generation 増加・tombstone==0）
    {
        const fs::path histPath = tmp.dir / "gc_history.bin";
        const fs::path lockPath = tmp.dir / "gc_history.lock";
        mokz::HistoryBin hb;
        bool created = false;
        EXPECT_TRUE(hb.openOrCreate(histPath, lockPath, created));
        EXPECT_TRUE(created);
        const uint64_t gen0 = hb.generation();

        for (int i = 0; i < 64; ++i) {
            const std::string key = "y" + std::to_string(i);
            const std::string val = "w" + std::to_string(i);
            EXPECT_TRUE(hb.recordCommit(key, val));
        }
        EXPECT_EQ(hb.removeBySurface("w0"), size_t{1u});
        EXPECT_EQ(hb.tombstoneCount(), uint32_t{1u});
        EXPECT_TRUE(hb.compactNow(true));
        EXPECT_TRUE(hb.generation() > gen0);
        EXPECT_EQ(hb.tombstoneCount(), uint32_t{0u});
        EXPECT_TRUE(hb.lookup("y63", "w63").found);
        EXPECT_FALSE(hb.lookup("y0", "w0").found);

        // 長すぎるキー (>47 B) は安全に拒否されること
        const std::string longKey(60, 'a');
        EXPECT_FALSE(hb.recordCommit(longKey, "短"));
    }

    // 2. 既存 user_history.dat / .decay からの非破壊シード（元ファイル残存）
    {
        const fs::path userDir = tmp.dir / "legacy_user";
        fs::create_directories(userDir);
        {
            mokz::HistoryManager hm;
            hm.initFromDirectory(userDir);
            hm.recordCommit("にほんご", "日本語");
            hm.save();
        }
        const fs::path datPath   = userDir / "user_history.dat";
        const fs::path decayPath = userDir / "user_history.dat.decay";
        const fs::path binPath   = userDir / "history.bin";
        EXPECT_TRUE(fs::exists(datPath));
        EXPECT_TRUE(fs::exists(decayPath));
        EXPECT_TRUE(fs::exists(binPath));

        // history.bin のみ消して再起動すると既存 .dat/.decay から非破壊シードされる
        fs::remove(binPath);
        EXPECT_FALSE(fs::exists(binPath));

        mokz::HistoryManager hm2;
        hm2.initFromDirectory(userDir);
        EXPECT_TRUE(fs::exists(datPath));
        EXPECT_TRUE(fs::exists(decayPath));
        EXPECT_TRUE(fs::exists(binPath));
        const auto seeded = hm2.lookupHistoryBin("にほんご", "日本語");
        EXPECT_TRUE(seeded.found);
        EXPECT_TRUE(seeded.effectiveScore > 0.0f);

        // recordUndo が HistoryManager 経由で効くこと
        hm2.recordUndo("にほんご", "日本語");
        const auto afterUndo = hm2.lookupHistoryBin("にほんご", "日本語");
        EXPECT_TRUE(afterUndo.found);
        EXPECT_EQ(afterUndo.undoCount, uint16_t{1u});
        EXPECT_TRUE(afterUndo.effectiveScore < seeded.effectiveScore);
    }
}

} // namespace

int main() {
    testUserDictBinCompileLookupAndGeneration();
    testUserDictCompilesMappedBinary();
    testHistoryBinCoreUndoSeqlockAndRecovery();
    testHistoryBinGcAndLegacySeed();

    if (gFailures != 0) {
        std::cerr << "FAILURES=" << gFailures << "\n";
        return 1;
    }
    std::cout << "[PASS] test_step3b_mmap_and_rescore\n";
    return 0;
}
