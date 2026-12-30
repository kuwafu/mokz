#include "mokz/config/mokz_config.hpp"
#include "mokz/engine_runtime.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/session/mokz_session.hpp"
#include "mokz/storage/history_bin.hpp"
#include "mokz/storage/history_manager.hpp"
#include "mokz/storage/user_dict.hpp"
#include <stage1_engine.hpp>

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

void testUserDictSnapshotLookupAndToggle() {
    TempDirGuard tmp("ud_snap");
    const fs::path tsvPath = tmp.dir / "user_dict.tsv";
    {
        std::ofstream ofs(tsvPath);
        ofs << "もくず\tMokz\t名詞\n";
        ofs << "もくず\t藻屑\t名詞\n";
        ofs << "てすと\tテスト語\t名詞\n";
        ofs << "てすとじしょ\tテスト辞書\t名詞\n";
    }

    mokz::UserDict ud;
    auto warns = ud.loadFromFile(tsvPath);
    EXPECT_TRUE(warns.empty());
    auto snap1 = ud.snapshot();
    EXPECT_TRUE(snap1 != nullptr && !snap1->empty());
    EXPECT_EQ(snap1->size(), size_t{4u});
    EXPECT_TRUE(snap1->contains("もくず", "Mokz"));
    EXPECT_TRUE(snap1->contains("もくず", "藻屑"));
    EXPECT_FALSE(snap1->contains("もくず", "存在しない"));

    const auto ex = snap1->getExact("もくず");
    EXPECT_EQ(ex.size(), size_t{2u});
    EXPECT_EQ(ex[0], std::string("Mokz"));
    EXPECT_EQ(ex[1], std::string("藻屑"));

    const auto pref = snap1->getPrefix("てすと", 10u);
    EXPECT_EQ(pref.size(), size_t{2u});
    EXPECT_EQ(pref[0], std::string("テスト語"));
    EXPECT_EQ(pref[1], std::string("テスト辞書"));

    const auto view = snap1->makeStage1View();
    EXPECT_TRUE(view.ctx != nullptr);
    uint32_t outIdx[8]{};
    size_t outBytes[8]{};
    const size_t mc = view.match_prefixes(view.ctx, "てすとじしょです", outIdx, outBytes, 8u);
    EXPECT_EQ(mc, size_t{2u});
    EXPECT_EQ(outBytes[0], std::string("てすと").size());
    EXPECT_EQ(outBytes[1], std::string("てすとじしょ").size());

    // .bin キャッシュファイルが生成されないこと（AUD-17）
    bool foundBin = false;
    for (const auto& ent : fs::directory_iterator(tmp.dir)) {
        if (ent.path().extension() == ".bin") {
            foundBin = true;
        }
    }
    EXPECT_FALSE(foundBin);

    // 再読込後も旧 shared_ptr (snap1) は不変で安全に参照できること
    {
        std::ofstream ofs(tsvPath);
        ofs << "しんご\t新語\t名詞\n";
    }
    warns = ud.loadFromFile(tsvPath);
    EXPECT_TRUE(warns.empty());
    auto snap2 = ud.snapshot();
    EXPECT_TRUE(snap2 != nullptr);
    EXPECT_EQ(snap2->getExact("しんご").size(), size_t{1u});
    EXPECT_EQ(snap1->getExact("もくず").size(), size_t{2u});

    // user_dict = false で非破壊・スナップショット解放
    ud.setEnabled(false);
    EXPECT_TRUE(ud.snapshot() == nullptr);
    EXPECT_TRUE(fs::exists(tsvPath));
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

    // 2. 既存 user_history.dat / .decay からの初回非破壊シード（元ファイル残存・新規書込なし）
    {
        const fs::path userDir = tmp.dir / "legacy_user";
        fs::create_directories(userDir);
        const fs::path datPath   = userDir / "user_history.dat";
        const fs::path decayPath = userDir / "user_history.dat.decay";
        const fs::path binPath   = userDir / "history.bin";

        // レガシー .decay / .dat フィクスチャを直接配置
        {
            mokz::DecayHistory dh;
            dh.recordCommit("にほんご", "日本語");
            dh.save(decayPath);
        }
        {
            std::ofstream ofs(datPath, std::ios::binary | std::ios::trunc);
            const uint8_t type = 1u;
            const std::string y = "れがしー";
            const std::string w = "レガシー語";
            const uint16_t ly = static_cast<uint16_t>(y.size());
            const uint16_t lw = static_cast<uint16_t>(w.size());
            ofs.write(reinterpret_cast<const char*>(&type), sizeof(type));
            ofs.write(reinterpret_cast<const char*>(&ly), sizeof(ly));
            ofs.write(y.data(), static_cast<std::streamsize>(ly));
            ofs.write(reinterpret_cast<const char*>(&lw), sizeof(lw));
            ofs.write(w.data(), static_cast<std::streamsize>(lw));
        }
        auto readBytes = [](const fs::path& p) {
            std::ifstream ifs(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(ifs)),
                               std::istreambuf_iterator<char>());
        };
        const std::string datBefore   = readBytes(datPath);
        const std::string decayBefore = readBytes(decayPath);

        mokz::HistoryManager hm2;
        hm2.initFromDirectory(userDir);
        EXPECT_TRUE(fs::exists(datPath));
        EXPECT_TRUE(fs::exists(decayPath));
        EXPECT_TRUE(fs::exists(binPath));
        const auto seeded = hm2.lookupHistoryBin("にほんご", "日本語");
        EXPECT_TRUE(seeded.found);
        EXPECT_TRUE(seeded.effectiveScore > 0.0f);
        const auto seededDat = hm2.lookupHistoryBin("れがしー", "レガシー語");
        EXPECT_TRUE(seededDat.found);
        EXPECT_TRUE(seededDat.effectiveScore > 0.0f);

        // recordCommit / recordUndo / save でも旧 .dat/.decay は一切書き換えられない
        hm2.recordCommit("しんき", "新規語");
        hm2.recordUndo("にほんご", "日本語");
        hm2.save();
        const auto afterUndo = hm2.lookupHistoryBin("にほんご", "日本語");
        EXPECT_TRUE(afterUndo.found);
        EXPECT_EQ(afterUndo.undoCount, uint16_t{1u});
        EXPECT_TRUE(afterUndo.effectiveScore < seeded.effectiveScore);
        EXPECT_EQ(readBytes(datPath), datBefore);
        EXPECT_EQ(readBytes(decayPath), decayBefore);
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
                    EXPECT_TRUE(rt.userDict().snapshot() == nullptr);
                    EXPECT_FALSE(rt.history().lookupHistoryBin("かんじ", "漢字").found);
                } else {
                    EXPECT_TRUE(rt.userDict().snapshot() != nullptr);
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
        EXPECT_TRUE(rt.userDict().snapshot() != nullptr);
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
        EXPECT_TRUE(rt.userDict().snapshot() == nullptr);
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

    // 5. #46: MokzSession 確定直後の再変換 Undo (IDLE + Ctrl+BackSpace -> performUndoLastCommit) は
    //    周囲削除完了まで recordUndo() を遅延し、失敗 (abortUndoCommit / reset) では負フィードバックを記録せず、
    //    成功 (confirmUndoCommit または次操作継続) 時のみ recordUndo() を反映すること
    {
        mokz::MokzConfig cfg{};
        rt.applyConfig(cfg);
        mokz::MokzSession session(rt);
        auto typeAndCommitNihon = [&]() {
            for (char c : std::string("nihonn")) {
                (void)session.handleKeyEvent(
                    mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_None, c});
            }
            const auto committed =
                session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::Enter, mokz::KeyMod_None, 0});
            EXPECT_EQ(committed.committedText, std::string("にほん"));
            EXPECT_TRUE(session.canUndoLastCommit());
        };

        // 5a. 周囲削除失敗 (abortUndoCommit): recordUndo 未実行のまま IDLE へ戻る
        typeAndCommitNihon();
        const auto beforeUndo = rt.history().lookupHistoryBin("にほん", "にほん");
        EXPECT_TRUE(beforeUndo.found);
        EXPECT_EQ(beforeUndo.undoCount, uint16_t{0u});

        const auto undoneAbort =
            session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl, 0});
        EXPECT_TRUE(undoneAbort.undoCommit.active);
        const auto whilePending = rt.history().lookupHistoryBin("にほん", "にほん");
        EXPECT_EQ(whilePending.undoCount, uint16_t{0u});

        session.abortUndoCommit();
        EXPECT_FALSE(session.hasComposition());
        EXPECT_FALSE(session.canUndoLastCommit());
        const auto afterAbort = rt.history().lookupHistoryBin("にほん", "にほん");
        EXPECT_EQ(afterAbort.undoCount, uint16_t{0u});
        EXPECT_TRUE(std::fabs(afterAbort.effectiveScore - beforeUndo.effectiveScore) < 1e-4f);

        // 5b. 周囲削除失敗 (TSF Cancel -> reset()): 同様に recordUndo 未実行
        typeAndCommitNihon();
        const auto beforeReset = rt.history().lookupHistoryBin("にほん", "にほん");
        const auto undoneReset =
            session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl, 0});
        EXPECT_TRUE(undoneReset.undoCommit.active);
        (void)session.reset();
        const auto afterReset = rt.history().lookupHistoryBin("にほん", "にほん");
        EXPECT_EQ(afterReset.undoCount, beforeReset.undoCount);

        // 5c. 周囲削除成功 (confirmUndoCommit): recordUndo が 1 回だけ適用されスコアが減衰
        typeAndCommitNihon();
        const auto beforeConfirm = rt.history().lookupHistoryBin("にほん", "にほん");
        const auto undoneOk =
            session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl, 0});
        EXPECT_TRUE(undoneOk.undoCommit.active);
        session.confirmUndoCommit();
        session.confirmUndoCommit(); // 冪等性検証
        const auto afterConfirm = rt.history().lookupHistoryBin("にほん", "にほん");
        EXPECT_TRUE(afterConfirm.found);
        EXPECT_EQ(afterConfirm.undoCount, uint16_t{1u});
        EXPECT_TRUE(afterConfirm.effectiveScore < beforeConfirm.effectiveScore);
        (void)session.reset();

        // 5d. Windows TSF 経路（confirmUndoCommit 未呼出のまま次キー入力で継続）でも自動確定されること
        typeAndCommitNihon();
        const auto beforeAuto = rt.history().lookupHistoryBin("にほん", "にほん");
        const auto undoneAuto =
            session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl, 0});
        EXPECT_TRUE(undoneAuto.undoCommit.active);
        (void)session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::Escape, mokz::KeyMod_None, 0});
        const auto afterAuto = rt.history().lookupHistoryBin("にほん", "にほん");
        EXPECT_EQ(afterAuto.undoCount, static_cast<uint16_t>(beforeAuto.undoCount + 1u));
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

    // 3. HistoryManager::recordUndo() の history.bin 永続化および初回レガシー移行優先順位
    {
        const fs::path userDir = tmp.dir / "reseed_user";
        fs::create_directories(userDir);
        {
            mokz::HistoryManager hm;
            hm.initFromDirectory(userDir);
            hm.recordCommit("にほんご", "日本語");
            hm.recordCommit("ごがくしゅう", "誤学習");

            // 単発 undo -> score_ema ~0.15f として残る
            hm.recordUndo("にほんご", "日本語");
            // 2 回 undo -> effectiveScore == 0.0f になり getExact 候補から除外される
            hm.recordUndo("ごがくしゅう", "誤学習");
            hm.recordUndo("ごがくしゅう", "誤学習");
            hm.save();
        }
        EXPECT_TRUE(fs::exists(userDir / "history.bin"));
        EXPECT_FALSE(fs::exists(userDir / "user_history.dat"));
        EXPECT_FALSE(fs::exists(userDir / "user_history.dat.decay"));

        mokz::HistoryManager reloaded;
        reloaded.initFromDirectory(userDir);

        const auto kept = reloaded.lookupHistoryBin("にほんご", "日本語");
        EXPECT_TRUE(kept.found);
        EXPECT_TRUE(kept.effectiveScore > 0.0f && kept.effectiveScore < 0.25f);
        EXPECT_EQ(reloaded.getExact("にほんご").size(), size_t{1u});

        const auto zeroed = reloaded.lookupHistoryBin("ごがくしゅう", "誤学習");
        EXPECT_TRUE(zeroed.found);
        EXPECT_EQ(zeroed.effectiveScore, 0.0f);
        EXPECT_TRUE(reloaded.getExact("ごがくしゅう").empty());

        // 初回移行時: .decay の実スコア (~0.15f) が .dat の 1.0f より優先されること
        const fs::path migDir = tmp.dir / "legacy_priority";
        fs::create_directories(migDir);
        {
            mokz::DecayHistory dh;
            dh.recordCommit("にほんご", "日本語");
            dh.recordUndo("にほんご", "日本語"); // score 150 (0.15f)
            dh.save(migDir / "user_history.dat.decay");

            std::ofstream ofs(migDir / "user_history.dat", std::ios::binary | std::ios::trunc);
            const uint8_t type = 1u;
            const std::string y = "にほんご";
            const std::string w = "日本語";
            const uint16_t ly = static_cast<uint16_t>(y.size());
            const uint16_t lw = static_cast<uint16_t>(w.size());
            ofs.write(reinterpret_cast<const char*>(&type), sizeof(type));
            ofs.write(reinterpret_cast<const char*>(&ly), sizeof(ly));
            ofs.write(y.data(), static_cast<std::streamsize>(ly));
            ofs.write(reinterpret_cast<const char*>(&lw), sizeof(lw));
            ofs.write(w.data(), static_cast<std::streamsize>(lw));
        }
        mokz::HistoryManager migrated;
        migrated.initFromDirectory(migDir);
        const auto migKept = migrated.lookupHistoryBin("にほんご", "日本語");
        EXPECT_TRUE(migKept.found);
        EXPECT_TRUE(migKept.effectiveScore > 0.0f && migKept.effectiveScore < 0.25f);
    }

    // 4. UserDict の非 ASCII パスロード（.bin キャッシュ非生成）
    {
        const fs::path udDir = tmp.dir / "ud_gen";
        fs::create_directories(udDir);
        const fs::path tsvPath = udDir / mokz::platform::pathFromUtf8("ユーザー辞書.tsv");
        {
            std::ofstream ofs(tsvPath);
            ofs << "もくず\tMokz\t名詞\n";
        }
        mokz::UserDict ud1;
        const auto warns = ud1.loadFromFile(tsvPath);
        EXPECT_TRUE(warns.empty());
        const auto snap = ud1.snapshot();
        EXPECT_TRUE(snap != nullptr && snap->contains("もくず", "Mokz"));
        for (const auto& ent : fs::directory_iterator(udDir)) {
            EXPECT_TRUE(ent.path().extension() != ".bin");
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

    // 1. 9〜15 文字（25〜47B）の読みが HistoryManager -> history.bin に学習され、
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
        const auto longExact = hm.getExact(longYomi);
        EXPECT_EQ(longExact.size(), size_t{1u});
        EXPECT_EQ(longExact[0], longWord);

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

        // 3-c. 孤立した旧 user_dict.g1.bin があっても user_dict.tsv から正常ロードできること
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
        const auto snap = ud.snapshot();
        EXPECT_TRUE(snap != nullptr && !snap->empty());
        const auto ex = snap->getExact("もくず");
        EXPECT_EQ(ex.size(), size_t{1u});
        EXPECT_EQ(ex[0], std::string("藻屑"));
    }
}

void testSession5Aud10AndAud18Regressions() {
    TempDirGuard tmp("session5_aud10_18");

    // 1. AUD-10: seqlock 競合模擬（奇数化→偶数化の一時的競合中に同一スロットを再試行し、誤 found=false を出さない）
    {
        const fs::path histPath = tmp.dir / "seqlock_retry.bin";
        const fs::path lockPath = tmp.dir / "seqlock_retry.lock";

        mokz::HistoryBin hb;
        bool created = false;
        EXPECT_TRUE(hb.openOrCreate(histPath, lockPath, created));
        EXPECT_TRUE(hb.recordCommit("きょうごう", "競合テスト"));

        mokz::platform::RwMappedFile raw;
        bool rawCreated = true;
        EXPECT_TRUE(raw.openOrCreateFixed(
            histPath,
            mokz::HistoryBin::fileSizeForCapacity(mokz::HistoryBin::kDefaultCapacity),
            rawCreated));
        auto* slots = reinterpret_cast<mokz::HistoryBinSlot*>(
            raw.data() + sizeof(mokz::HistoryBinHeader));

        mokz::HistoryBinSlot* liveSlot = nullptr;
        for (uint32_t i = 0u; i < mokz::HistoryBin::kDefaultCapacity; ++i) {
            if (slots[i].state == mokz::HistoryBin::kSlotLive) {
                liveSlot = &slots[i];
                break;
            }
        }
        EXPECT_TRUE(liveSlot != nullptr);

        std::atomic<bool> started{false};
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> writeCycles{0u};
        std::thread contender([&]() {
            uint32_t seq = std::atomic_ref<uint32_t>(liveSlot->seq).load(std::memory_order_relaxed);
            started.store(true, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire)) {
                const uint32_t odd = (seq & ~1u) + 1u;
                const uint32_t step = (odd >> 1u) & 7u;
                std::atomic_ref<uint32_t>(liveSlot->seq).store(odd, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_release);
                // 奇数区間内は実書込と同等の軽量 in-memory 更新のみ（OS yield は行わない）
                std::atomic_ref<uint16_t>(liveSlot->commit_count).store(
                    static_cast<uint16_t>(1u + step), std::memory_order_relaxed);
                std::atomic_ref<float>(liveSlot->score_ema).store(
                    1.0f + 0.25f * static_cast<float>(step), std::memory_order_relaxed);
                seq = odd + 1u;
                std::atomic_ref<uint32_t>(liveSlot->seq).store(seq, std::memory_order_release);
                writeCycles.fetch_add(1u, std::memory_order_relaxed);
                // 書込サイクル間（偶数 seq 復帰後）でのみ yield する
                std::this_thread::yield();
            }
        });
        while (!started.load(std::memory_order_acquire) ||
               writeCycles.load(std::memory_order_relaxed) == 0u) {
            std::this_thread::yield();
        }

        int lookupMisses = 0;
        int collectMisses = 0;
        int tornReads = 0;
        uint32_t seenStepMask = 0u;
        for (int i = 0; i < 120; ++i) {
            for (int j = 0; j < 8; ++j) {
                const auto r = hb.lookup("きょうごう", "競合テスト");
                if (!r.found) {
                    ++lookupMisses;
                } else if (r.commitCount < 1u || r.commitCount > 8u) {
                    ++tornReads;
                } else {
                    const uint32_t step = static_cast<uint32_t>(r.commitCount - 1u);
                    const float expectedEma = 1.0f + 0.25f * static_cast<float>(step);
                    if (std::fabs(r.scoreEma - expectedEma) > 1e-4f) {
                        ++tornReads;
                    }
                    seenStepMask |= (1u << step);
                }
            }
            const auto ex = hb.collectExact("きょうごう");
            if (ex.empty() || ex[0] != "競合テスト") {
                ++collectMisses;
            }
            if ((i % 30) == 29) {
                std::this_thread::yield();
            }
        }
        stop.store(true, std::memory_order_release);
        contender.join();

        int distinctObservedSteps = 0;
        for (uint32_t bit = 0u; bit < 8u; ++bit) {
            if ((seenStepMask & (1u << bit)) != 0u) {
                ++distinctObservedSteps;
            }
        }
        EXPECT_TRUE(writeCycles.load(std::memory_order_relaxed) >= 10u);
        EXPECT_TRUE(distinctObservedSteps >= 2);
        EXPECT_EQ(tornReads, 0);
        EXPECT_EQ(lookupMisses, 0);
        EXPECT_EQ(collectMisses, 0);

        // 1-b. 恒久奇数スロット（書込中クラッシュ模擬）では kMaxSeqlockRetries 上限で安全スキップし
        //      無限ループに陥らず、他スロット参照も健全に動作すること
        const uint32_t stuckSeq =
            std::atomic_ref<uint32_t>(liveSlot->seq).load(std::memory_order_relaxed) | 1u;
        std::atomic_ref<uint32_t>(liveSlot->seq).store(stuckSeq, std::memory_order_release);
        EXPECT_FALSE(hb.lookup("きょうごう", "競合テスト").found);
        EXPECT_TRUE(hb.collectExact("きょうごう").empty());
        EXPECT_TRUE(hb.recordCommit("べつ", "別"));
        EXPECT_TRUE(hb.lookup("べつ", "別").found);
        const auto otherEx = hb.collectExact("べつ");
        EXPECT_EQ(otherEx.size(), size_t{1u});
        if (!otherEx.empty()) {
            EXPECT_EQ(otherEx[0], std::string("別"));
        }
        raw.close();
    }

#if !defined(_WIN32)
    // 2. AUD-10: 別インスタンスによる GC 置換（inode 変更）後に旧マッピングを掴み続けず自動再追従すること
    {
        const fs::path histPath = tmp.dir / "gc_retrack.bin";
        const fs::path lockPath = tmp.dir / "gc_retrack.lock";

        mokz::HistoryBin hb1;
        mokz::HistoryBin hb2;
        bool created1 = false;
        bool created2 = true;
        EXPECT_TRUE(hb1.openOrCreate(histPath, lockPath, created1));
        EXPECT_TRUE(hb2.openOrCreate(histPath, lockPath, created2));
        EXPECT_TRUE(created1);
        EXPECT_FALSE(created2);

        EXPECT_TRUE(hb1.recordCommit("まえ", "前"));
        EXPECT_TRUE(hb2.lookup("まえ", "前").found);
        const uint64_t genBefore = hb2.generation();

        // hb1 が GC でファイルを atomicReplaceFile 置換（新 inode & generation+1）
        EXPECT_TRUE(hb1.compactNow(true));
        EXPECT_TRUE(hb1.generation() > genBefore);
        EXPECT_TRUE(hb1.recordCommit("あと", "後"));

        // hb2 が旧 unlinked inode を掴み続けず、新ファイルへ自動再追従して参照・書込できること
        EXPECT_EQ(hb2.generation(), hb1.generation());
        EXPECT_TRUE(hb2.lookup("あと", "後").found);
        const auto exAfter = hb2.collectExact("あと");
        EXPECT_EQ(exAfter.size(), size_t{1u});
        EXPECT_EQ(exAfter[0], std::string("後"));

        // hb2 からの書込も新 inode 側へ反映され、hb1 から即座に見えること
        EXPECT_TRUE(hb2.recordCommit("にばんめ", "二番目"));
        EXPECT_TRUE(hb1.lookup("にばんめ", "二番目").found);

        // 2-b. 引退ビット (kHeaderFlagRetired) 付きの外部置換なしファイルは .corrupt.* 退避せず安全失敗すること
        const fs::path retiredDir = tmp.dir / "retired_no_quarantine";
        fs::create_directories(retiredDir);
        const fs::path retiredPath = retiredDir / "history.bin";
        const fs::path retiredLock = retiredDir / "history.lock";
        {
            mokz::HistoryBin seedBin;
            bool seedCreated = false;
            EXPECT_TRUE(seedBin.openOrCreate(retiredPath, retiredLock, seedCreated));
            EXPECT_TRUE(seedBin.recordCommit("いんたい", "引退前"));
            seedBin.close();
        }
        {
            mokz::platform::RwMappedFile raw;
            bool rawCreated = true;
            EXPECT_TRUE(raw.openOrCreateFixed(
                retiredPath,
                mokz::HistoryBin::fileSizeForCapacity(mokz::HistoryBin::kDefaultCapacity),
                rawCreated));
            auto* hdr = reinterpret_cast<mokz::HistoryBinHeader*>(raw.data());
            hdr->flags |= mokz::HistoryBin::kHeaderFlagRetired;
            EXPECT_TRUE(raw.flush(true));
            raw.close();
        }
        {
            mokz::HistoryBin probeBin;
            bool c = true;
            bool recovered = true;
            EXPECT_FALSE(probeBin.openOrCreate(retiredPath, retiredLock, c, &recovered));
            EXPECT_FALSE(recovered);
            EXPECT_TRUE(probeBin.hasWarning());
            bool foundCorrupt = false;
            for (const auto& ent : fs::directory_iterator(retiredDir)) {
                if (ent.path().filename().string().find(".corrupt.") != std::string::npos) {
                    foundCorrupt = true;
                }
            }
            EXPECT_FALSE(foundCorrupt);
        }

        // 2-c. 引退ビットなしの外部ファイル置換でも明示 refreshIfReplaced() で 1000ms 待たずに即追従すること
        const fs::path extDir = tmp.dir / "ext_replace_dir";
        fs::create_directories(extDir);
        const fs::path extPath = extDir / "history.bin";
        const fs::path extLock = extDir / "history.lock";
        const fs::path extAlt  = extDir / "history_new.bin";
        const fs::path extAltLock = extDir / "history_new.lock";
        {
            mokz::HistoryBin hbExt;
            bool c = false;
            EXPECT_TRUE(hbExt.openOrCreate(extPath, extLock, c));
            EXPECT_TRUE(hbExt.recordCommit("もと", "元データ"));
            EXPECT_FALSE(hbExt.refreshIfReplaced()); // 未置換なので false

            {
                mokz::HistoryBin altBin;
                bool ac = false;
                EXPECT_TRUE(altBin.openOrCreate(extAlt, extAltLock, ac));
                EXPECT_TRUE(altBin.recordCommit("がいぶ", "外部置換"));
                altBin.close();
            }
            EXPECT_TRUE(mokz::platform::atomicReplaceFile(extAlt, extPath));

            // 1000ms 未満のホットパスでは syscall 間引きされ、明示 refreshIfReplaced() で即追従
            EXPECT_TRUE(hbExt.refreshIfReplaced());
            EXPECT_TRUE(hbExt.lookup("がいぶ", "外部置換").found);
            EXPECT_FALSE(hbExt.lookup("もと", "元データ").found);
        }
    }
#endif

    // 3. AUD-18: 旧 .decay の tick = 0xFFFFFFFF 折返し保護・read-only 非書換・破損 count 拒否
    {
        const fs::path wrapDir = tmp.dir / "decay_tick_wrap";
        fs::create_directories(wrapDir);
        const fs::path decayPath = wrapDir / "user_history.dat.decay";

        // currentTick = 0xFFFFFFFF、正常レコード 1 件 + 不正レコード 1 件（旧 load は書き戻していた）を配置
        std::vector<char> raw(12u + 2u * sizeof(mokz::HistoryRecord), 0);
        const uint32_t magic = mokz::DecayHistory::FILE_MAGIC;
        const uint32_t maxTick = 0xFFFFFFFFu;
        const uint32_t count = 2u;
        std::memcpy(raw.data() + 0u, &magic, sizeof(magic));
        std::memcpy(raw.data() + 4u, &maxTick, sizeof(maxTick));
        std::memcpy(raw.data() + 8u, &count, sizeof(count));

        mokz::HistoryRecord rValid{};
        std::memcpy(rValid.yomi, "てすと", std::strlen("てすと"));
        std::memcpy(rValid.word, "折返保護", std::strlen("折返保護"));
        rValid.lastCommitTick = maxTick;
        rValid.score          = mokz::DecayHistory::INITIAL_SCORE;
        std::memcpy(raw.data() + 12u, &rValid, sizeof(rValid));

        mokz::HistoryRecord rBad{};
        std::memcpy(rBad.yomi, "だめ", std::strlen("だめ"));
        std::memcpy(rBad.word, "句点、入り", std::strlen("句点、入り")); // unlearnable
        rBad.lastCommitTick = maxTick;
        rBad.score          = mokz::DecayHistory::INITIAL_SCORE;
        std::memcpy(raw.data() + 12u + sizeof(rValid), &rBad, sizeof(rBad));

        {
            std::ofstream ofs(decayPath, std::ios::binary | std::ios::trunc);
            ofs.write(raw.data(), static_cast<std::streamsize>(raw.size()));
        }

        mokz::HistoryManager hm;
        hm.initFromDirectory(wrapDir);

        // read-only 維持: 不正レコードが含まれていても .decay 自体は一切書き換えられない
        {
            std::ifstream ifs(decayPath, std::ios::binary);
            std::vector<char> after((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
            EXPECT_EQ(after.size(), raw.size());
            EXPECT_EQ(std::memcmp(after.data(), raw.data(), raw.size()), 0);
        }

        // logicalTick は正規化されており 0xFFFFFFFF 飽和を起こさないこと
        EXPECT_TRUE(hm.historyBin().logicalTick() < 1000u);
        const auto imported = hm.lookupHistoryBin("てすと", "折返保護");
        EXPECT_TRUE(imported.found);
        EXPECT_TRUE(std::fabs(imported.effectiveScore - 1.0f) < 1e-4f);

        // 後続 commit も 0xFFFFFFFF 飽和による即時減衰を起こさず 1.0f で記録されること
        hm.recordCommit("つぎ", "次語");
        const auto nextRec = hm.lookupHistoryBin("つぎ", "次語");
        EXPECT_TRUE(nextRec.found);
        EXPECT_TRUE(std::fabs(nextRec.effectiveScore - 1.0f) < 1e-4f);

        // count > MAX_CAPACITY の破損 .decay は警告・破損検知されること
        const fs::path badCountDir = tmp.dir / "decay_bad_count";
        fs::create_directories(badCountDir);
        {
            std::ofstream ofs(badCountDir / "user_history.dat.decay", std::ios::binary | std::ios::trunc);
            const uint32_t badCnt = static_cast<uint32_t>(mokz::DecayHistory::MAX_CAPACITY + 1u);
            ofs.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
            ofs.write(reinterpret_cast<const char*>(&maxTick), sizeof(maxTick));
            ofs.write(reinterpret_cast<const char*>(&badCnt), sizeof(badCnt));
        }
        mokz::HistoryManager hmBadCnt;
        hmBadCnt.initFromDirectory(badCountDir);
        bool warned = false;
        for (const auto& w : hmBadCnt.lastLoadWarnings()) {
            if (w.find("user_history.dat.decay") != std::string::npos) warned = true;
        }
        EXPECT_TRUE(warned);
    }
}

void testIssue67HistorySegListAndStemMatching() {
    TempDirGuard tmp("issue67_rescore");
    const fs::path userDir = tmp.dir / "user";
    fs::create_directories(userDir);

    mokz::EngineRuntime rt;
    rt.initHistoryOnly(userDir);

    // history.bin v1 ヘッダ互換維持（MKZHIST1, version=1）
    {
        std::ifstream ifs(userDir / "history.bin", std::ios::binary);
        mokz::HistoryBinHeader hdr{};
        ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
        EXPECT_TRUE(ifs.good());
        EXPECT_EQ(std::memcmp(hdr.magic, mokz::HistoryBin::kMagic, 8), 0);
        EXPECT_EQ(hdr.version, uint32_t{1u});
    }

    auto mkSeg = [](std::string y, std::string s, int start, int len, uint16_t lpos = 1851u, uint16_t rpos = 1851u) {
        return hp_ime::WordSegment{std::move(y), std::move(s), start, len, lpos, rpos, 1000, 0u};
    };

    // 1. 複数文節: 文節単位で記録した履歴が全文再変換の segLists 走査でヒットする
    {
        rt.history().recordCommit("きょう", "今日");
        rt.history().recordCommit("かんじ", "漢字");
        rt.history().recordCommit("かく", "書く");
        // 複数文節中の単独付属語自己写像（例: "は"->"は"）が誤ブーストしないことも確認
        rt.history().recordCommit("は", "は");

        const std::vector<hp_ime::WordSegment> segsHit = {
            mkSeg("きょう", "今日", 0, 3),
            mkSeg("は", "は", 3, 1, 268u, 268u),
            mkSeg("かんじ", "漢字", 4, 3),
            mkSeg("を", "を", 7, 1, 268u, 268u),
            mkSeg("かく", "書く", 8, 2, 500u, 500u),
        };
        const std::vector<hp_ime::WordSegment> segsMiss = {
            mkSeg("きょう", "今日", 0, 3),
            mkSeg("は", "は", 3, 1, 268u, 268u),
            mkSeg("かんじ", "幹事", 4, 3),
            mkSeg("を", "を", 7, 1, 268u, 268u),
            mkSeg("かく", "書く", 8, 2, 500u, 500u),
        };
        const std::vector<hp_ime::WordSegment> segsStandalonePart = {
            mkSeg("きょう", "京", 0, 3),
            mkSeg("は", "は", 3, 1, 268u, 268u),
        };

        const float dHit = mokz::ViterbiEngine::computeHistoryDeltaLogOdds(
            rt, "きょうはかんじをかく", "今日は漢字を書く", &segsHit);
        const float dMiss = mokz::ViterbiEngine::computeHistoryDeltaLogOdds(
            rt, "きょうはかんじをかく", "今日は幹事を書く", &segsMiss);
        const float dPartOnly = mokz::ViterbiEngine::computeHistoryDeltaLogOdds(
            rt, "きょうは", "京は", &segsStandalonePart);

        EXPECT_TRUE(dHit > 0.0f);
        EXPECT_TRUE(dHit > dMiss);
        // 単独付属語 ("は"->"は") のみでは複数文節でブーストされない
        EXPECT_EQ(dPartOnly, 0.0f);
        // 上限 kHistMaxBoostLogOdds (2.4f) を超えない
        EXPECT_TRUE(dHit <= mokz::ViterbiEngine::kHistMaxBoostLogOdds + 1e-5f);

        // applyUnifiedLogOddsRescore が segLists を渡して順位逆転すること
        const std::vector<std::string> cands = {"今日は幹事を書く", "今日は漢字を書く"};
        const std::vector<std::vector<hp_ime::WordSegment>> segLists = {segsMiss, segsHit};
        std::vector<float> scores = {0.0f, -0.3f};
        mokz::ViterbiEngine::applyUnifiedLogOddsRescore(
            rt, "きょうはかんじをかく", cands, &segLists, scores);
        EXPECT_TRUE(scores[1] > scores[0]);
    }

    // 2. 二重加算防止: 全文一致と文節（語幹）一致の両方があっても合算せず max を採用する
    {
        rt.history().recordCommit("きがい", "気概");
        rt.history().recordCommit("きがいが", "気概が");
        const std::vector<hp_ime::WordSegment> segs = {
            mkSeg("きがい", "気概", 0, 3),
            mkSeg("が", "が", 3, 1, 369u, 369u),
        };
        const float dWholeOnly = mokz::ViterbiEngine::computeHistoryDeltaLogOdds(
            rt, "きがいが", "気概が", nullptr);
        const float dStemOnly = mokz::ViterbiEngine::computeHistoryDeltaLogOdds(
            rt, "きがい", "気概", nullptr);
        const float dBoth = mokz::ViterbiEngine::computeHistoryDeltaLogOdds(
            rt, "きがいが", "気概が", &segs);
        const float expected = std::max(dWholeOnly, dStemOnly);
        EXPECT_TRUE(std::fabs(dBoth - expected) < 1e-5f);

        // Undo 後はスコアが下がること
        const float beforeUndo = dBoth;
        rt.history().recordUndo("きがい", "気概");
        rt.history().recordUndo("きがいが", "気概が");
        const float afterUndo = mokz::ViterbiEngine::computeHistoryDeltaLogOdds(
            rt, "きがいが", "気概が", &segs);
        EXPECT_TRUE(afterUndo < beforeUndo);
    }

    // 3. 多数文節で合計が上限 kHistMaxBoostLogOdds (2.4f) を超えないこと
    {
        std::vector<hp_ime::WordSegment> manySegs;
        std::string fullYomi;
        std::string fullSurf;
        int charPos = 0;
        for (int i = 0; i < 6; ++i) {
            const std::string y = "ご" + std::string(1, static_cast<char>('a' + i));
            const std::string s = "語" + std::string(1, static_cast<char>('A' + i));
            rt.history().recordCommit(y, s);
            const int yChars = static_cast<int>(mokz::KanaUtils::countUtf8Chars(y));
            manySegs.push_back(mkSeg(y, s, charPos, yChars));
            charPos += yChars;
            fullYomi += y;
            fullSurf += s;
        }
        const float dMany = mokz::ViterbiEngine::computeHistoryDeltaLogOdds(
            rt, fullYomi, fullSurf, &manySegs);
        EXPECT_TRUE(dMany <= mokz::ViterbiEngine::kHistMaxBoostLogOdds + 1e-5f);
        EXPECT_TRUE(std::fabs(dMany - mokz::ViterbiEngine::kHistMaxBoostLogOdds) < 1e-5f);
    }
}

} // namespace

int main() {
    testUserDictSnapshotLookupAndToggle();
    testHistoryBinCoreUndoSeqlockAndRecovery();
    testHistoryBinGcAndLegacySeed();
    testConfigChildTogglesParseAndUpdate();
    testParentChildToggleTruthTableAndHotReload();
    testUnifiedRescoreRankingUndoAndToggles();
    testPackAHistoryUndoGcReseedAndAtomicTmp();
    testSession4Regressions();
    testSession5Aud10AndAud18Regressions();
    testIssue67HistorySegListAndStemMatching();

    if (gFailures != 0) {
        std::cerr << "FAILURES=" << gFailures << "\n";
        return 1;
    }
    std::cout << "[PASS] test_step3b_mmap_and_rescore\n";
    return 0;
}
