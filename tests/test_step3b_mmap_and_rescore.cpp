#include "mokz/config/mokz_config.hpp"
#include "mokz/engine_runtime.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/session/mokz_session.hpp"
#include "mokz/storage/history_bin.hpp"
#include "mokz/storage/history_manager.hpp"
#include "mokz/storage/user_dict.hpp"
#include "mokz/storage/user_dict_bin.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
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

void testConfigChildTogglesParseAndUpdate() {
    TempDirGuard tmp("cfg_child");
    const fs::path cfgPath = tmp.dir / "config.ini";

    // 1. 既定値とテンプレート往復
    const mokz::MokzConfig defaults{};
    EXPECT_TRUE(defaults.userDictRescore);
    EXPECT_TRUE(defaults.learningRescore);
    const std::string formatted = mokz::formatDefaultConfigFile(defaults);
    const auto roundTrip = mokz::parseConfigText(formatted, cfgPath);
    EXPECT_TRUE(roundTrip.warnings.empty());
    EXPECT_EQ(roundTrip.config, defaults);
    EXPECT_TRUE(formatted.find("user_dict_rescore = true") != std::string::npos);
    EXPECT_TRUE(formatted.find("learning_rescore = true") != std::string::npos);

    // 2. BOM / CRLF / コメント / 大文字小文字混在
    const std::string mixedText =
        "\xEF\xBB\xBF"
        "profile = mozc\r\n"
        "user_dict = true\r\n"
        "User_Dict_Rescore = FALSE # disable user rescore\r\n"
        "learning = true\r\n"
        "LEARNING_RESCORE = FaLsE ; disable hist rescore\r\n";
    const auto parsed = mokz::parseConfigText(mixedText, cfgPath);
    EXPECT_TRUE(parsed.warnings.empty());
    EXPECT_TRUE(parsed.config.userDict);
    EXPECT_FALSE(parsed.config.userDictRescore);
    EXPECT_TRUE(parsed.config.learning);
    EXPECT_FALSE(parsed.config.learningRescore);

    // 3. 異常値は true へフォールバック + 警告 1 行ずつ
    const std::string badText =
        "user_dict_rescore = on\n"
        "learning_rescore = 0\n";
    const auto bad = mokz::parseConfigText(badText, cfgPath);
    EXPECT_TRUE(bad.config.userDictRescore);
    EXPECT_TRUE(bad.config.learningRescore);
    EXPECT_EQ(bad.warnings.size(), size_t{2u});

    // 4. ファイル未存在時の patch 生成 & 既存ファイル更新時のコメント・他キー保持
    mokz::ConfigPatch createPatch;
    createPatch.userDictRescore = false;
    std::string err;
    EXPECT_TRUE(mokz::updateConfigFileAtomically(cfgPath, createPatch, &err));
    const auto createdLoaded = mokz::loadConfigFile(cfgPath);
    EXPECT_TRUE(createdLoaded.warnings.empty());
    EXPECT_FALSE(createdLoaded.config.userDictRescore);
    EXPECT_TRUE(createdLoaded.config.learningRescore);

    {
        std::ofstream ofs(cfgPath, std::ios::binary | std::ios::trunc);
        ofs << "# keep header\n"
            << "profile = msime\n"
            << "user_dict = true\n"
            << "user_dict_rescore = true # child comment\n"
            << "learning = true\n"
            << "learning_rescore = false\n"
            << "commit_on_segment_move = true\n";
    }
    mokz::ConfigPatch parentOnly;
    parentOnly.userDict = false;
    EXPECT_TRUE(mokz::updateConfigFileAtomically(cfgPath, parentOnly, &err));
    const auto afterParent = mokz::loadConfigFile(cfgPath);
    EXPECT_FALSE(afterParent.config.userDict);
    EXPECT_TRUE(afterParent.config.userDictRescore);
    EXPECT_FALSE(afterParent.config.learningRescore);
    EXPECT_TRUE(afterParent.config.commitOnSegmentMove);

    std::ifstream ifs(cfgPath, std::ios::binary);
    const std::string raw((std::istreambuf_iterator<char>(ifs)),
                          std::istreambuf_iterator<char>());
    EXPECT_TRUE(raw.find("# keep header") != std::string::npos);
    EXPECT_TRUE(raw.find("# child comment") != std::string::npos);
}

void writeFileBumpTime(const fs::path& path, const std::string& content, int bumpSeconds) {
    {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    std::error_code ec;
    const auto now = fs::last_write_time(path, ec);
    if (!ec) {
        fs::last_write_time(path, now + std::chrono::seconds(bumpSeconds), ec);
    }
}

void testParentChildToggleTruthTableAndHotReload() {
    TempDirGuard tmp("cfg_matrix");
    const fs::path userDir = tmp.dir / "user";
    const fs::path cfgPath = tmp.dir / "config.ini";
    const fs::path tsvPath = userDir / "user_dict.tsv";
    fs::create_directories(userDir);

    // 事前シード: user_dict.tsv と history.bin
    {
        std::ofstream ofs(tsvPath);
        ofs << "もくず\tMokz\t名詞\n";
    }
    {
        mokz::HistoryManager seed;
        seed.initFromDirectory(userDir);
        seed.recordCommit("かんじ", "漢字");
        seed.save();
    }

    // 1. 4x2 真理値表（親 false 時は子値に関わらず全遮断、親 true + 子 false は子のみ false 伝播）
    {
        mokz::EngineRuntime rt;
        rt.initHistoryOnly(userDir);
        EXPECT_TRUE(rt.loadUserDictFile(tsvPath).empty());

        const bool boolVals[2] = {false, true};
        for (bool parent : boolVals) {
            for (bool child : boolVals) {
                mokz::MokzConfig cfg;
                cfg.userDict        = parent;
                cfg.userDictRescore = child;
                cfg.learning        = parent;
                cfg.learningRescore = child;
                rt.applyConfig(cfg);

                EXPECT_EQ(rt.userDictEnabled(), parent);
                EXPECT_EQ(rt.userDictRescoreEnabled(), child);
                EXPECT_EQ(rt.effectiveUserDictRescore(), parent && child);

                EXPECT_EQ(rt.learningEnabled(), parent);
                EXPECT_EQ(rt.learningRescoreEnabled(), child);
                EXPECT_EQ(rt.effectiveLearningRescore(), parent && child);

                if (!parent) {
                    EXPECT_TRUE(rt.userDict().mappedSnapshot() == nullptr);
                    EXPECT_FALSE(rt.history().lookupHistoryBin("かんじ", "漢字").found);
                } else {
                    EXPECT_TRUE(rt.userDict().mappedSnapshot() != nullptr);
                    EXPECT_TRUE(rt.history().lookupHistoryBin("かんじ", "漢字").found);
                }
            }
        }

        // 個別 setter も atomic / config 双方を更新すること
        rt.applyConfig(mokz::MokzConfig{});
        rt.setUserDictRescoreEnabled(false);
        rt.setLearningRescoreEnabled(false);
        EXPECT_FALSE(rt.userDictRescoreEnabled());
        EXPECT_FALSE(rt.learningRescoreEnabled());
        EXPECT_FALSE(rt.effectiveUserDictRescore());
        EXPECT_FALSE(rt.effectiveLearningRescore());
        EXPECT_FALSE(rt.config().userDictRescore);
        EXPECT_FALSE(rt.config().learningRescore);
        // 既存互換: formatConfigSummary() は 3 項目固定を維持
        EXPECT_EQ(rt.formatConfigSummary(),
                  std::string("profile=mozc user_dict=true learning=true"));
        EXPECT_TRUE(rt.formatDetailedConfigSummary().find("user_dict_rescore=false") !=
                    std::string::npos);
        EXPECT_TRUE(rt.formatDetailedConfigSummary().find("learning_rescore=false") !=
                    std::string::npos);
    }

    // 2. ホットリロード伝播（mtime / size 変化検知）
    {
        writeFileBumpTime(
            cfgPath,
            "profile = mozc\n"
            "user_dict = true\n"
            "user_dict_rescore = true\n"
            "learning = true\n"
            "learning_rescore = true\n",
            1);

        mokz::EngineRuntime rt;
        EXPECT_TRUE(rt.loadAndApplyConfigFile(cfgPath).empty());
        rt.initHistoryOnly(userDir);
        EXPECT_TRUE(rt.loadUserDictFile(tsvPath).empty());
        EXPECT_TRUE(rt.effectiveUserDictRescore());
        EXPECT_TRUE(rt.effectiveLearningRescore());

        // 親 true のまま子のみ false へホットリロード
        writeFileBumpTime(
            cfgPath,
            "profile = mozc\n"
            "user_dict = true\n"
            "user_dict_rescore = false\n"
            "learning = true\n"
            "learning_rescore = false\n",
            3);
        const auto rel1 = rt.reloadConfigAndUserDictIfChanged();
        EXPECT_TRUE(rel1.configChanged);
        EXPECT_TRUE(rel1.warnings.empty());
        EXPECT_TRUE(rt.userDictEnabled());
        EXPECT_FALSE(rt.userDictRescoreEnabled());
        EXPECT_FALSE(rt.effectiveUserDictRescore());
        EXPECT_TRUE(rt.learningEnabled());
        EXPECT_FALSE(rt.learningRescoreEnabled());
        EXPECT_FALSE(rt.effectiveLearningRescore());
        EXPECT_EQ(rt.formatConfigSummary(),
                  std::string("profile=mozc user_dict=true learning=true"));
        EXPECT_TRUE(rt.userDict().mappedSnapshot() != nullptr);
        EXPECT_TRUE(rt.history().lookupHistoryBin("かんじ", "漢字").found);

        // 親 false / 子 true へホットリロード -> 実効値は false かつ参照遮断
        writeFileBumpTime(
            cfgPath,
            "profile = mozc\n"
            "user_dict = false\n"
            "user_dict_rescore = true\n"
            "learning = false\n"
            "learning_rescore = true\n",
            5);
        const auto rel2 = rt.reloadConfigAndUserDictIfChanged();
        EXPECT_TRUE(rel2.configChanged);
        EXPECT_FALSE(rt.userDictEnabled());
        EXPECT_TRUE(rt.userDictRescoreEnabled());
        EXPECT_FALSE(rt.effectiveUserDictRescore());
        EXPECT_FALSE(rt.learningEnabled());
        EXPECT_TRUE(rt.learningRescoreEnabled());
        EXPECT_FALSE(rt.effectiveLearningRescore());
        EXPECT_TRUE(rt.userDict().mappedSnapshot() == nullptr);
        EXPECT_FALSE(rt.history().lookupHistoryBin("かんじ", "漢字").found);
    }
}

void testUnifiedRescoreRankingUndoAndToggles() {
    TempDirGuard tmp("unified_rescore");
    const fs::path userDir = tmp.dir / "user";
    const fs::path tsvPath = userDir / "user_dict.tsv";
    fs::create_directories(userDir);
    {
        std::ofstream ofs(tsvPath);
        ofs << "てすと\tユーザ語\t名詞\n";
    }

    mokz::EngineRuntime rt;
    rt.initHistoryOnly(userDir);
    EXPECT_TRUE(rt.loadUserDictFile(tsvPath).empty());

    // 1. 確定反復で滑らかに順位上昇 -> 確定直後 BackSpace(recordUndo) で減衰して元候補へ戻る
    {
        const std::vector<std::string> cands = {"基準候補", "学習候補"};
        std::vector<float> scores = {0.0f, -0.45f};
        mokz::ViterbiEngine::applyUnifiedLogOddsRescore(rt, "かんじ", cands, nullptr, scores);
        EXPECT_TRUE(scores[0] > scores[1]); // 初期状態は基準候補が 1 位

        // 1 回確定 -> log1p(1.0)*0.85 ≈ +0.589 > 0.45 -> 学習候補が 1 位へ滑らかに上昇
        rt.history().recordCommit("かんじ", "学習候補");
        scores = {0.0f, -0.45f};
        mokz::ViterbiEngine::applyUnifiedLogOddsRescore(rt, "かんじ", cands, nullptr, scores);
        EXPECT_TRUE(scores[1] > scores[0]);
        const float scoreAfter1 = scores[1];

        // 確定直後 BackSpace 模擬 (recordUndo) -> eff=0.15, delta≈+0.119 < 0.45 -> 元候補が 1 位へ復帰
        rt.history().recordUndo("かんじ", "学習候補");
        scores = {0.0f, -0.45f};
        mokz::ViterbiEngine::applyUnifiedLogOddsRescore(rt, "かんじ", cands, nullptr, scores);
        EXPECT_TRUE(scores[1] < scoreAfter1);
        EXPECT_TRUE(scores[0] > scores[1]);
    }

    // 2. 極端に低いベーススコアの履歴語は、大量確定されても 1 位を強奪しない（上限制約あり）
    {
        for (int i = 0; i < 40; ++i) {
            rt.history().recordCommit("てすと", "低スコア履歴語");
        }
        const std::vector<std::string> cands = {"最有力候補", "低スコア履歴語"};
        std::vector<float> scores = {0.0f, -10.0f};
        mokz::ViterbiEngine::applyUnifiedLogOddsRescore(rt, "てすと", cands, nullptr, scores);
        EXPECT_TRUE(scores[0] > scores[1]);
        EXPECT_TRUE(scores[1] <= -10.0f + mokz::ViterbiEngine::kHistMaxBoostLogOdds + 1e-4f);
    }

    // 3. 子トグル OFF 時に Delta_user = 0 / Delta_hist = 0 になること
    {
        const std::vector<std::string> cands = {"基準候補", "ユーザ語", "低スコア履歴語"};
        mokz::MokzConfig cfg{};
        cfg.userDict        = true;
        cfg.userDictRescore = true;
        cfg.learning        = true;
        cfg.learningRescore = true;
        rt.applyConfig(cfg);

        std::vector<float> onScores = {0.0f, 0.0f, 0.0f};
        mokz::ViterbiEngine::applyUnifiedLogOddsRescore(rt, "てすと", cands, nullptr, onScores);
        EXPECT_TRUE(onScores[1] > 0.0f);
        EXPECT_TRUE(onScores[2] > 0.0f);

        // user_dict_rescore = false -> Delta_user = 0, Delta_hist > 0
        cfg.userDictRescore = false;
        cfg.learningRescore = true;
        rt.applyConfig(cfg);
        std::vector<float> noUserScores = {0.0f, 0.0f, 0.0f};
        mokz::ViterbiEngine::applyUnifiedLogOddsRescore(rt, "てすと", cands, nullptr, noUserScores);
        EXPECT_EQ(noUserScores[1], 0.0f);
        EXPECT_TRUE(noUserScores[2] > 0.0f);

        // learning_rescore = false -> Delta_user > 0, Delta_hist = 0
        cfg.userDictRescore = true;
        cfg.learningRescore = false;
        rt.applyConfig(cfg);
        std::vector<float> noHistScores = {0.0f, 0.0f, 0.0f};
        mokz::ViterbiEngine::applyUnifiedLogOddsRescore(rt, "てすと", cands, nullptr, noHistScores);
        EXPECT_TRUE(noHistScores[1] > 0.0f);
        EXPECT_EQ(noHistScores[2], 0.0f);
    }

    // 4. attachHistoryFeatures() の二値特徴量が 0.0f 固定（二重計上防止）
    {
        auto s1ws = std::make_unique<hp_ime::Stage1Workspace>();
        s1ws->cand_feature_count = 2u;
        s1ws->cand_features[0].v[hp_ime::S1F_HISTORY_DECAY_EXACT]  = 1.0f;
        s1ws->cand_features[0].v[hp_ime::S1F_HISTORY_COMMIT_EXACT] = 1.0f;
        s1ws->cand_features[1].v[hp_ime::S1F_HISTORY_DECAY_EXACT]  = 1.0f;
        s1ws->cand_features[1].v[hp_ime::S1F_HISTORY_COMMIT_EXACT] = 1.0f;
        const std::vector<std::string> cands = {"基準候補", "低スコア履歴語"};
        mokz::ViterbiEngine::attachHistoryFeatures(rt, *s1ws, "てすと", cands);
        EXPECT_EQ(s1ws->cand_features[0].v[hp_ime::S1F_HISTORY_DECAY_EXACT], 0.0f);
        EXPECT_EQ(s1ws->cand_features[0].v[hp_ime::S1F_HISTORY_COMMIT_EXACT], 0.0f);
        EXPECT_EQ(s1ws->cand_features[1].v[hp_ime::S1F_HISTORY_DECAY_EXACT], 0.0f);
        EXPECT_EQ(s1ws->cand_features[1].v[hp_ime::S1F_HISTORY_COMMIT_EXACT], 0.0f);
    }

    // 5. MokzSession 確定直後の再変換 Undo (IDLE + Ctrl+BackSpace -> performUndoLastCommit) が recordUndo() を呼ぶこと
    {
        mokz::MokzConfig cfg{};
        rt.applyConfig(cfg);
        mokz::MokzSession session(rt);
        for (char c : std::string("nihonn")) {
            (void)session.handleKeyEvent(
                mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_None, c});
        }
        const auto committed =
            session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::Enter, mokz::KeyMod_None, 0});
        EXPECT_EQ(committed.committedText, std::string("にほん"));
        EXPECT_TRUE(session.canUndoLastCommit());
        const auto beforeUndo = rt.history().lookupHistoryBin("にほん", "にほん");
        EXPECT_TRUE(beforeUndo.found);
        EXPECT_EQ(beforeUndo.undoCount, uint16_t{0u});

        const auto undone =
            session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl, 0});
        EXPECT_TRUE(undone.undoCommit.active);
        const auto afterUndo = rt.history().lookupHistoryBin("にほん", "にほん");
        EXPECT_TRUE(afterUndo.found);
        EXPECT_EQ(afterUndo.undoCount, uint16_t{1u});
        EXPECT_TRUE(afterUndo.effectiveScore < beforeUndo.effectiveScore);
    }
}

void testPackAHistoryUndoGcReseedAndAtomicTmp() {
    TempDirGuard tmp("pack_a");

    // 1. recordUndo() が -0.35 を二重減算しないこと（score_ema == effectiveScore == 0.15）
    {
        const fs::path histPath = tmp.dir / "undo_single.bin";
        const fs::path lockPath = tmp.dir / "undo_single.lock";
        mokz::HistoryBin hb;
        bool created = false;
        EXPECT_TRUE(hb.openOrCreate(histPath, lockPath, created));
        EXPECT_FALSE(hb.hasWarning());

        EXPECT_TRUE(hb.recordCommit("あいう", "愛優"));
        const auto c1 = hb.lookup("あいう", "愛優");
        EXPECT_TRUE(c1.found);
        EXPECT_TRUE(std::fabs(c1.effectiveScore - 1.0f) < 1e-4f);

        EXPECT_TRUE(hb.recordUndo("あいう", "愛優"));
        const auto u1 = hb.lookup("あいう", "愛優");
        EXPECT_TRUE(u1.found);
        EXPECT_EQ(u1.undoCount, uint16_t{1u});
        // 1.0 * 0.5 - 0.35 = 0.15（二重減算なら 0.0 になっていた）
        EXPECT_TRUE(std::fabs(u1.scoreEma - 0.15f) < 1e-4f);
        EXPECT_TRUE(std::fabs(u1.effectiveScore - u1.scoreEma) < 1e-4f);

        // 2 回確定後に 1 回 undo しても effectiveScore == scoreEma であること
        EXPECT_TRUE(hb.recordCommit("かきく", "柿句"));
        EXPECT_TRUE(hb.recordCommit("かきく", "柿句"));
        EXPECT_TRUE(hb.recordUndo("かきく", "柿句"));
        const auto u2 = hb.lookup("かきく", "柿句");
        EXPECT_TRUE(u2.found);
        EXPECT_EQ(u2.undoCount, uint16_t{1u});
        EXPECT_TRUE(u2.scoreEma > 0.0f);
        EXPECT_TRUE(std::fabs(u2.effectiveScore - u2.scoreEma) < 1e-4f);

        // 2. undo_count > 0 かつ eff < kGcMinEffectiveScore は保持期間経過後に GC 回収されること
        EXPECT_TRUE(hb.recordCommit("けす", "消す"));
        EXPECT_TRUE(hb.recordUndo("けす", "消す"));
        EXPECT_TRUE(hb.recordUndo("けす", "消す"));
        const auto zeroed = hb.lookup("けす", "消す");
        EXPECT_TRUE(zeroed.found);
        EXPECT_EQ(zeroed.undoCount, uint16_t{2u});
        EXPECT_EQ(zeroed.effectiveScore, 0.0f);

        // 保持期間内は GC されない
        EXPECT_TRUE(hb.compactNow(false));
        EXPECT_FALSE(hb.hasWarning());
        EXPECT_TRUE(hb.lookup("けす", "消す").found);

        // kGcUndoRetentionTicks 以上 tick を進めてから GC -> 回収される
        for (uint64_t i = 0; i < mokz::HistoryBin::kGcUndoRetentionTicks; ++i) {
            EXPECT_TRUE(hb.recordCommit("t" + std::to_string(i), "v" + std::to_string(i)));
        }
        EXPECT_TRUE(hb.compactNow(false));
        EXPECT_FALSE(hb.hasWarning());
        EXPECT_FALSE(hb.lookup("けす", "消す").found);

        // .gc.tmp* が残留していないこと
        for (const auto& ent : fs::directory_iterator(tmp.dir)) {
            const auto name = ent.path().filename().string();
            EXPECT_TRUE(name.find(".gc.tmp") == std::string::npos);
        }
    }

    // 3. HistoryManager::recordUndo() と再シード時の三者整合（decayHistory_ 優先・誤学習非復活）
    {
        const fs::path userDir = tmp.dir / "reseed_user";
        fs::create_directories(userDir);
        {
            mokz::HistoryManager hm;
            hm.initFromDirectory(userDir);
            hm.recordCommit("にほんご", "日本語");
            hm.recordCommit("ごがくしゅう", "誤学習");

            // 単発 undo -> decayHistory_ に 150 (0.15f) として残る
            hm.recordUndo("にほんご", "日本語");
            // 2 回 undo -> 0 以下になり decayHistory_ / commitHistory_ / user_history.dat から削除
            hm.recordUndo("ごがくしゅう", "誤学習");
            hm.recordUndo("ごがくしゅう", "誤学習");
            hm.save();
        }
        EXPECT_TRUE(fs::remove(userDir / "history.bin"));

        mokz::HistoryManager reloaded;
        reloaded.initFromDirectory(userDir);

        const auto kept = reloaded.lookupHistoryBin("にほんご", "日本語");
        EXPECT_TRUE(kept.found);
        // commitHistory_ の 1.0f で上書きされず、decayHistory_ の実スコア (~0.15f) を維持すること
        EXPECT_TRUE(kept.effectiveScore > 0.0f && kept.effectiveScore < 0.25f);

        // 2 回 undo された誤学習は再シードでも復活しないこと
        EXPECT_FALSE(reloaded.lookupHistoryBin("ごがくしゅう", "誤学習").found);
        EXPECT_TRUE(reloaded.getCommitExact("ごがくしゅう").empty());
        EXPECT_TRUE(reloaded.getDecayExact("ごがくしゅう").empty());
    }

    // 4. UserDict の非 ASCII パス・再起動後世代単調増加・旧 .g*.bin 掃除
    {
        const fs::path udDir = tmp.dir / "ud_gen";
        fs::create_directories(udDir);
        const fs::path tsvPath = udDir / mokz::platform::pathFromUtf8("ユーザー辞書.tsv");
        {
            std::ofstream ofs(tsvPath);
            ofs << "もくず\tMokz\t名詞\n";
        }
        // レガシー旧世代ファイル (.g1.bin) を置いておくと、新規ロードは g2 以上になる
        const fs::path legacyBin = udDir / mokz::platform::pathFromUtf8("ユーザー辞書.g1.bin");
        {
            std::ofstream ofs(legacyBin, std::ios::binary);
            ofs << "legacy";
        }

        fs::path binGen2;
        {
            mokz::UserDict ud1;
            const auto warns = ud1.loadFromFile(tsvPath);
            EXPECT_TRUE(warns.empty());
            EXPECT_EQ(ud1.mappedGeneration(), uint64_t{2u});
            binGen2 = ud1.mappedBinPath();
            EXPECT_TRUE(!binGen2.empty() && fs::exists(binGen2));
            // 旧レガシー .g1.bin は掃除されていること
            EXPECT_FALSE(fs::exists(legacyBin));
        }

        // 別インスタンス（再起動模擬）で再ロード -> 既存最大世代+1 (=3) になり、旧世代 binGen2 が掃除されること
        {
            mokz::UserDict ud2;
            const auto warns = ud2.loadFromFile(tsvPath);
            EXPECT_TRUE(warns.empty());
            EXPECT_EQ(ud2.mappedGeneration(), uint64_t{3u});
            const fs::path binGen3 = ud2.mappedBinPath();
            EXPECT_TRUE(!binGen3.empty() && fs::exists(binGen3));
            EXPECT_FALSE(fs::exists(binGen2));
        }
    }

    // 5. writePrivateFileAtomically() 並列書込（固定名 .tmp 競合がないこと）
    {
        const fs::path target = tmp.dir / "atomic_race.dat";
        const std::vector<std::string> payloads = {
            std::string(4096, 'A'),
            std::string(4096, 'B'),
            std::string(4096, 'C'),
            std::string(4096, 'D'),
        };
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        for (size_t t = 0; t < payloads.size(); ++t) {
            threads.emplace_back([&, t]() {
                for (int i = 0; i < 40; ++i) {
                    if (!mokz::platform::writePrivateFileAtomically(
                            target, payloads[t].data(), payloads[t].size())) {
                        failures.fetch_add(1);
                    }
                }
            });
        }
        for (auto& th : threads) th.join();
        EXPECT_EQ(failures.load(), 0);
        std::ifstream ifs(target, std::ios::binary);
        const std::string got((std::istreambuf_iterator<char>(ifs)),
                              std::istreambuf_iterator<char>());
        bool matchesOne = false;
        for (const auto& p : payloads) {
            if (got == p) matchesOne = true;
        }
        EXPECT_TRUE(matchesOne);
        for (const auto& ent : fs::directory_iterator(tmp.dir)) {
            const auto name = ent.path().filename().string();
            EXPECT_TRUE(name.find("atomic_race.dat.tmp") == std::string::npos);
        }
    }
}

void testSession4Regressions() {
    TempDirGuard tmp("session4");

    // 1. MappedUserDict::probeGeneration() が破損 CRC / 範囲外オフセット / 過大サイズを拒否すること (1-1)
    {
        const fs::path goodPath = tmp.dir / "ud_valid.g7.bin";
        const std::vector<mokz::UserDictEntry> entries = {
            {"もくず", "Mokz", 1851u, 1851u, 2000},
        };
        std::string err;
        EXPECT_TRUE(mokz::MappedUserDict::compileToFileAtomically(goodPath, entries, 7u, &err));

        uint64_t gen = 0u;
        EXPECT_TRUE(mokz::MappedUserDict::probeGeneration(goodPath, gen));
        EXPECT_EQ(gen, uint64_t{7u});

        std::ifstream ifs(goodPath, std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(ifs)),
                          std::istreambuf_iterator<char>());
        EXPECT_TRUE(bytes.size() > sizeof(mokz::UserDictBinHeader));

        // 1-a. ペイロード 1 バイト反転（CRC 不一致）
        {
            const fs::path badCrcPath = tmp.dir / "ud_bad_crc.g7.bin";
            std::string bad = bytes;
            bad.back() = static_cast<char>(bad.back() ^ 0xFF);
            std::ofstream ofs(badCrcPath, std::ios::binary);
            ofs.write(bad.data(), static_cast<std::streamsize>(bad.size()));
            ofs.close();
            uint64_t badGen = 99u;
            EXPECT_FALSE(mokz::MappedUserDict::probeGeneration(badCrcPath, badGen));
        }

        // 1-b. string_pool_off をファイル末尾超の範囲外へ改竄
        {
            const fs::path badOffPath = tmp.dir / "ud_bad_off.g7.bin";
            std::string bad = bytes;
            mokz::UserDictBinHeader hdr{};
            std::memcpy(&hdr, bad.data(), sizeof(hdr));
            hdr.string_pool_off = static_cast<uint64_t>(bad.size()) + 64ULL;
            std::memcpy(bad.data(), &hdr, sizeof(hdr));
            std::ofstream ofs(badOffPath, std::ios::binary);
            ofs.write(bad.data(), static_cast<std::streamsize>(bad.size()));
            ofs.close();
            uint64_t badGen = 99u;
            EXPECT_FALSE(mokz::MappedUserDict::probeGeneration(badOffPath, badGen));
        }
    }

    // 2. 9〜15 文字（25〜47B）の読みが HistoryManager -> history.bin に学習され、
    //    DecayHistory の 24B 上限は維持されること
    {
        const fs::path userDir = tmp.dir / "long_yomi_hist";
        fs::create_directories(userDir);
        mokz::HistoryManager hm;
        hm.initFromDirectory(userDir);

        // 10 文字 (30B): 24B 超かつ 47B 以下
        const std::string longYomi = "あいうえおかきくけこ";
        const std::string longWord = "十文字の長い表記";
        EXPECT_TRUE(longYomi.size() == 30u);
        EXPECT_FALSE(mokz::DecayHistory::isLearnableWord(longYomi, longWord));
        EXPECT_TRUE(mokz::HistoryBin::isStorableKey(longYomi, longWord));

        hm.recordCommit(longYomi, longWord);
        const auto h1 = hm.lookupHistoryBin(longYomi, longWord);
        EXPECT_TRUE(h1.found);
        EXPECT_TRUE(h1.effectiveScore > 0.0f);
        EXPECT_TRUE(hm.getDecayExact(longYomi).empty());
        EXPECT_TRUE(hm.getCommitExact(longYomi).empty());

        hm.recordUndo(longYomi, longWord);
        const auto h2 = hm.lookupHistoryBin(longYomi, longWord);
        EXPECT_TRUE(h2.found);
        EXPECT_EQ(h2.undoCount, uint16_t{1u});
        EXPECT_TRUE(h2.effectiveScore < h1.effectiveScore);

        // 16 文字 (48B): history.bin 上限 47B を超えるため拒否されること
        const std::string tooLongYomi = "あいうえおかきくけこさしすせそた";
        EXPECT_TRUE(tooLongYomi.size() == 48u);
        EXPECT_FALSE(mokz::HistoryBin::isStorableKey(tooLongYomi, "表記"));
        hm.recordCommit(tooLongYomi, "表記");
        EXPECT_FALSE(hm.lookupHistoryBin(tooLongYomi, "表記").found);
    }

    // 3. アプデ時の破損/バージョン不一致バイナリキャッシュ警告とデータ引き継ぎ
    {
        const fs::path upgDir = tmp.dir / "upgrade_recovery";
        fs::create_directories(upgDir);

        // 3-a. 正常なレガシー履歴 (.decay) を保存した上で、互換性のないマジックの history.bin を配置
        {
            mokz::DecayHistory dh;
            dh.recordCommit("ひきつぎ", "引継語");
            dh.save(upgDir / "user_history.dat.decay");
        }
        {
            std::ofstream ofs(upgDir / "history.bin", std::ios::binary);
            const std::string badBin = "BADMAGIC_VERSION_MISMATCH_PAYLOAD_1234567890";
            ofs.write(badBin.data(), static_cast<std::streamsize>(badBin.size()));
        }

        mokz::HistoryManager hm;
        hm.initFromDirectory(upgDir);
        const auto warns = hm.lastLoadWarnings();
        EXPECT_FALSE(warns.empty());
        bool hasQuarantineWarn = false;
        for (const auto& w : warns) {
            if (w.find("history.bin") != std::string::npos) hasQuarantineWarn = true;
        }
        EXPECT_TRUE(hasQuarantineWarn);
        const auto recovered = hm.lookupHistoryBin("ひきつぎ", "引継語");
        EXPECT_TRUE(recovered.found);
        EXPECT_TRUE(recovered.effectiveScore > 0.0f);

        bool foundBackup = false;
        for (const auto& ent : fs::directory_iterator(upgDir)) {
            if (ent.path().filename().string().find("history.bin.corrupt.") == 0u) {
                foundBackup = true;
            }
        }
        EXPECT_TRUE(foundBackup);

        // 3-b. user_history.dat.decay が破損マジックのとき警告が記録されること
        const fs::path badDecayDir = tmp.dir / "bad_decay";
        fs::create_directories(badDecayDir);
        {
            std::ofstream ofs(badDecayDir / "user_history.dat.decay", std::ios::binary);
            const std::string garbage = "INVALID_DECAY_DATA_0123456789";
            ofs.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
        }
        mokz::HistoryManager hmBadDecay;
        hmBadDecay.initFromDirectory(badDecayDir);
        bool hasDecayWarn = false;
        for (const auto& w : hmBadDecay.lastLoadWarnings()) {
            if (w.find("user_history.dat.decay") != std::string::npos) hasDecayWarn = true;
        }
        EXPECT_TRUE(hasDecayWarn);

        // 3-c. 破損した user_dict.g1.bin があっても user_dict.tsv から再ビルドして引き継げること
        const fs::path udDir = tmp.dir / "ud_rebuild";
        fs::create_directories(udDir);
        const fs::path tsvPath = udDir / "user_dict.tsv";
        {
            std::ofstream ofs(tsvPath);
            ofs << "もくず\t藻屑\t名詞\n";
        }
        {
            std::ofstream ofs(udDir / "user_dict.g1.bin", std::ios::binary);
            ofs << "CORRUPT_UDIC_HEADER_BYTES";
        }
        mokz::UserDict ud;
        const auto udWarns = ud.loadFromFile(tsvPath);
        EXPECT_TRUE(udWarns.empty());
        const auto snap = ud.mappedSnapshot();
        EXPECT_TRUE(snap != nullptr && snap->isValid());
        const auto ex = snap->getExact("もくず");
        EXPECT_EQ(ex.size(), size_t{1u});
        EXPECT_EQ(ex[0], std::string("藻屑"));
    }
}

} // namespace

int main() {
    testUserDictBinCompileLookupAndGeneration();
    testUserDictCompilesMappedBinary();
    testHistoryBinCoreUndoSeqlockAndRecovery();
    testHistoryBinGcAndLegacySeed();
    testConfigChildTogglesParseAndUpdate();
    testParentChildToggleTruthTableAndHotReload();
    testUnifiedRescoreRankingUndoAndToggles();
    testPackAHistoryUndoGcReseedAndAtomicTmp();
    testSession4Regressions();

    if (gFailures != 0) {
        std::cerr << "FAILURES=" << gFailures << "\n";
        return 1;
    }
    std::cout << "[PASS] test_step3b_mmap_and_rescore\n";
    return 0;
}
