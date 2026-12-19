#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/key_event.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/session/mokz_session.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <marisa.h>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::filesystem::path findDictToolFile(const char* name) {
    const std::filesystem::path candidates[] = {
        std::filesystem::path("dict_tools") / name,
        std::filesystem::path("../dict_tools") / name,
        std::filesystem::path("../../dict_tools") / name,
        std::filesystem::path("../../../dict_tools") / name,
        std::filesystem::path("/home/admin/fcitx5-mokz/dict_tools") / name,
    };
    std::error_code ec;
    for (const auto& p : candidates) {
        if (std::filesystem::is_regular_file(p, ec)) return p;
    }
    return {};
}

mokz::KeyEvent asciiKey(char c, uint32_t mods = mokz::KeyMod_None) {
    mokz::KeyEvent ev;
    ev.code      = mokz::KeyCode::PrintableAscii;
    ev.ascii     = c;
    ev.modifiers = mods;
    return ev;
}

mokz::KeyEvent specialKey(mokz::KeyCode code, uint32_t mods = mokz::KeyMod_None) {
    mokz::KeyEvent ev;
    ev.code      = code;
    ev.modifiers = mods;
    return ev;
}

std::string joinPreedit(const mokz::SessionOutput& out) {
    std::string s;
    for (const auto& seg : out.preeditSegments) s += seg.text;
    return s;
}

std::string joinSegments(const std::vector<mokz::ViterbiSegment>& segs) {
    std::string s;
    for (const auto& seg : segs) s += seg.word;
    return s;
}

mokz::SessionOutput sendChecked(mokz::MokzSession& s, const mokz::KeyEvent& ev) {
    const bool pred = s.wouldConsume(ev);
    const auto out  = s.handleKeyEvent(ev);
    EXPECT_EQ(pred, out.consumed);
    // DualInputBuffer は常に非破壊で currentPreedit() と完全一致
    EXPECT_EQ(s.dualBuffer().kanaText(), s.currentPreedit());
    EXPECT_EQ(s.dualBuffer().kanaCharCount(), mokz::KanaUtils::countUtf8Chars(s.currentPreedit()));
    return out;
}

mokz::SessionOutput typeString(mokz::MokzSession& s, std::string_view str) {
    mokz::SessionOutput last;
    for (char c : str) {
        const uint32_t mods = (c >= 'A' && c <= 'Z') ? mokz::KeyMod_Shift : mokz::KeyMod_None;
        last = sendChecked(s, asciiKey(c, mods));
    }
    return last;
}

mokz::DualInputBuffer buildDualFromAscii(std::string_view ascii) {
    mokz::RomajiConverter conv;
    mokz::DualInputBuffer buf;
    for (char c : ascii) {
        auto res = conv.feedWithUnits(c);
        if (!res.units.empty()) {
            buf.insertUnitsAt(static_cast<int>(buf.kanaCharCount()), res.units);
        }
    }
    auto flushed = conv.flushWithUnits();
    if (!flushed.empty()) {
        buf.insertUnitsAt(static_cast<int>(buf.kanaCharCount()), flushed);
    }
    return buf;
}

bool createSyntheticModels(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    struct Entry {
        std::string yomi;
        std::string surf;
        uint16_t    pos;
        int16_t     cost;
    };
    const std::vector<Entry> entries = {
        {"に", "に", 372, 2200},
        {"で", "で", 370, 2200},
        {"の", "の", 374, 2200},
        {"を", "を", 379, 2200},
        {"する", "する", 633, 2500},
        {"たけ", "竹", 1851, 4500},
        {"すど", "須藤", 1923, 5200},
        {"まけ", "負け", 1851, 4500},
        {"でーた", "データ", 1851, 3500},
        {"にほんご", "日本語", 1851, 3500},
        {"がくしゅう", "学習", 1841, 3500},
        {"なっていない", "なっていない", 500, 2500},
        {"ぎ", "ぎ", 1851, 7000},
        {"てゅ", "てゅ", 1851, 8000},
        {"も", "も", 284, 3000},
        {"あ", "あ", 1851, 6000},
        {"ぃ", "ぃ", 1851, 7000},
        {"ふ", "ふ", 1851, 6000},
        {"ん", "ん", 1851, 6000},
    };

    marisa::Keyset ks;
    std::map<std::string, std::vector<Entry>> grouped;
    for (const auto& e : entries) grouped[e.yomi].push_back(e);
    for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());
    marisa::Trie trie;
    trie.build(ks);

    const auto triePath = dir / "tmp.marisa";
    trie.save(triePath.string().c_str());
    std::ifstream tif(triePath, std::ios::binary);
    std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)), std::istreambuf_iterator<char>());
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
            strPool.append(e.surf);
            strPool.push_back('\0');
            wt.left_pos_id  = e.pos;
            wt.right_pos_id = e.pos;
            wt.cost         = e.cost;
            wt.flags        = 0;
            tokens.push_back(wt);
        }
    }
    tokenOffsets[trie.size()] = static_cast<uint32_t>(tokens.size());

    constexpr uint32_t kPosDim = 2672;
    std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 1500);
    for (uint32_t r = 0; r < kPosDim; ++r) posMatrix[static_cast<size_t>(r) * kPosDim + 0] = 0;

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
    dh.string_pool_offset = hp_ime::align64(dh.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
    dh.string_pool_size   = static_cast<uint32_t>(strPool.size());
    dh.pos_count          = kPosDim;
    dh.pos_matrix_offset  = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);
    const uint64_t totalDictSize = dh.pos_matrix_offset + posMatrix.size() * sizeof(int16_t);

    std::vector<char> dictBuf(totalDictSize, 0);
    std::memcpy(dictBuf.data(), &dh, sizeof(dh));
    std::memcpy(dictBuf.data() + dh.marisa_offset, trieBytes.data(), trieBytes.size());
    std::memcpy(dictBuf.data() + tokOff, tokenOffsets.data(), tokOffBytes);
    std::memcpy(dictBuf.data() + dh.token_table_offset, tokens.data(), tokens.size() * sizeof(hp_ime::WordToken));
    std::memcpy(dictBuf.data() + dh.string_pool_offset, strPool.data(), strPool.size());
    std::memcpy(dictBuf.data() + dh.pos_matrix_offset, posMatrix.data(), posMatrix.size() * sizeof(int16_t));
    {
        std::ofstream ofs(dir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
    }

    hp_ime::KenLM4Header lh{};
    std::memcpy(lh.magic, "MYKENLM4", 8);
    lh.version = 1;
    const uint64_t lmOff = hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
    for (int i = 0; i < 4; ++i) { lh.counts[i] = 0; lh.offsets[i] = lmOff; }
    std::vector<char> lmBuf(lmOff, 0);
    std::memcpy(lmBuf.data(), &lh, sizeof(lh));
    {
        std::ofstream ofs(dir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        ofs.write(lmBuf.data(), static_cast<std::streamsize>(lmBuf.size()));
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
    {
        std::ofstream ofs(dir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. UX 層テスト: プレエディット動的切替・Space 即コミット・曖昧語隔離・記号保護・wouldConsume
// ---------------------------------------------------------------------------
MOKZ_TEST(Stage5UxPreeditSpaceCommitAndSymbolProtection) {
    const auto enDictPath = findDictToolFile("en_dict.bin");
    const auto bioPath    = findDictToolFile("bio_tagger.bin");
    EXPECT_FALSE(enDictPath.empty());
    EXPECT_FALSE(bioPath.empty());

    const auto synDir = std::filesystem::temp_directory_path() / "mokz_test_stage5_ux";
    EXPECT_TRUE(createSyntheticModels(synDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synDir, synDir / "user"));
    EXPECT_TRUE(rt.loadEnDict(enDictPath));
    EXPECT_TRUE(rt.loadBioTagger(bioPath));

    mokz::MokzSession session(rt);

    // 1-a. 打鍵中プレエディット遷移: g -> gi -> git -> gith -> githu -> github ("GitHub") -> githubn -> githubni ("GitHubに")
    {
        auto out = sendChecked(session, asciiKey('g'));
        EXPECT_EQ(joinPreedit(out), std::string("g"));
        out = sendChecked(session, asciiKey('i'));
        EXPECT_EQ(joinPreedit(out), std::string("ぎ"));
        out = sendChecked(session, asciiKey('t'));
        EXPECT_EQ(joinPreedit(out), std::string("ぎt"));
        out = sendChecked(session, asciiKey('h'));
        EXPECT_EQ(joinPreedit(out), std::string("ぎth"));
        out = sendChecked(session, asciiKey('u'));
        EXPECT_EQ(joinPreedit(out), std::string("ぎてゅ"));
        out = sendChecked(session, asciiKey('b'));
        EXPECT_EQ(joinPreedit(out), std::string("GitHub"));
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::LikelyEnglish);

        out = sendChecked(session, asciiKey('n'));
        EXPECT_EQ(joinPreedit(out), std::string("GitHubn"));
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::MixedEnJaPreview);

        out = sendChecked(session, asciiKey('i'));
        EXPECT_EQ(joinPreedit(out), std::string("GitHubに"));
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::MixedEnJaPreview);

        // BackSpace で戻しても DualInputBuffer が無傷なので即座に GitHub へ復帰
        out = sendChecked(session, specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(joinPreedit(out), std::string("GitHub"));
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::LikelyEnglish);

        // 's' 追加で複数形識別子 "githubs" (LikelyEnglish) へ遷移し、BS で "GitHub" へ戻る
        out = sendChecked(session, asciiKey('s'));
        EXPECT_EQ(joinPreedit(out), std::string("githubs"));
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::LikelyEnglish);

        out = sendChecked(session, specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(joinPreedit(out), std::string("GitHub"));
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::LikelyEnglish);
    }

    // 1-b. Issue #24: 状態 α で英字のみ ("GitHub") に Space を押しても半角スペース即確定せず必ず α -> β へ遷移
    {
        auto out = sendChecked(session, specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("GitHub"));
        EXPECT_FALSE(session.lastCommitWasAsciiSpace());

        auto commitOut = sendChecked(session, specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(commitOut.committedText, std::string("GitHub"));
        EXPECT_FALSE(commitOut.hasComposition);
    }

    // 1-c. Issue #24: Shift+大文字の一時英数状態 α でも Space は半角スペース確定にせず α -> β 遷移する
    {
        session.reset();
        auto out = sendChecked(session, asciiKey('I', mokz::KeyMod_Shift));
        EXPECT_EQ(joinPreedit(out), std::string("I"));
        EXPECT_TRUE(out.tempAsciiMode);
        out = sendChecked(session, specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(out.committedText.empty());
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(out.hasComposition);
        EXPECT_FALSE(out.tempAsciiMode);
        EXPECT_FALSE(out.candidates.visible);
        EXPECT_EQ(joinPreedit(out), std::string("I"));
        EXPECT_FALSE(session.lastCommitWasAsciiSpace());

        out = sendChecked(session, specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("I"));
        EXPECT_FALSE(out.hasComposition);
    }

    // 1-d. 曖昧語の隔離: node / sudo / make (名詞/CLI) + Space は即コミットされず CONVERT_STAGE2 へ遷移
    //      非名詞一般動詞 "take" は Issue #22 名詞限定フィルタにより LikelyJapanese のまま隔離される
    {
        session.reset();
        auto typedTake = typeString(session, "take");
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::LikelyJapanese);
        EXPECT_EQ(joinPreedit(typedTake), std::string("たけ"));
    }
    for (const char* amb : {"node", "sudo", "make"}) {
        session.reset();
        auto typed = typeString(session, amb);
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::Ambiguous);
        EXPECT_TRUE(joinPreedit(typed) != std::string(amb)); // ひらがな表示維持

        auto conv = sendChecked(session, specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(conv.committedText.empty());
        EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(conv.hasComposition);
        EXPECT_FALSE(conv.candidates.visible);

        // 2回目 Space で候補リスト展開し、かな/漢字と生 ASCII の両方が存在すること
        conv = sendChecked(session, specialKey(mokz::KeyCode::Space));
        EXPECT_TRUE(conv.candidates.visible);
        bool hasAscii = false, hasNonAscii = false;
        for (const auto& item : conv.candidates.items) {
            if (item == amb) hasAscii = true;
            else if (!item.empty() && static_cast<unsigned char>(item[0]) >= 0x80u) hasNonAscii = true;
        }
        EXPECT_TRUE(hasAscii);
        EXPECT_TRUE(hasNonAscii);
    }

    // 1-e. 記号保護: 純日本語 de-ta / nihongo. は保護しつつ、英語 main.cpp / mokz_core は半角記号維持
    {
        session.reset();
        auto out = typeString(session, "de-ta");
        EXPECT_EQ(joinPreedit(out), std::string("でーた"));
        out = sendChecked(session, specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(out), std::string("データ"));

        session.reset();
        out = typeString(session, "nihongo.");
        EXPECT_EQ(joinPreedit(out), std::string("にほんご。"));

        session.reset();
        out = typeString(session, "main.cpp");
        EXPECT_EQ(joinPreedit(out), std::string("main.cpp"));
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::LikelyEnglish);
        out = sendChecked(session, specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("main.cpp"));

        session.reset();
        out = typeString(session, "mokz_core");
        EXPECT_EQ(joinPreedit(out), std::string("mokz_core"));
        EXPECT_EQ(session.currentInputIntent(), mokz::InputIntent::LikelyEnglish);
        out = sendChecked(session, specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(out.committedText, std::string("mokz_core"));
    }

    // 1-f. WouldConsumeMatchesHandleKeyEvent: 新規全状態で全プローブキーを 100% 検証
    {
        const std::vector<mokz::KeyEvent> probeKeys = {
            asciiKey('a'), asciiKey('A', mokz::KeyMod_Shift), asciiKey('.'), asciiKey('_'),
            asciiKey('-'), asciiKey('/'), asciiKey('('),
            specialKey(mokz::KeyCode::Space), specialKey(mokz::KeyCode::Enter),
            specialKey(mokz::KeyCode::Escape), specialKey(mokz::KeyCode::BackSpace),
            specialKey(mokz::KeyCode::Delete), specialKey(mokz::KeyCode::Left),
            specialKey(mokz::KeyCode::Right), specialKey(mokz::KeyCode::Tab),
        };
        auto checkAllProbes = [&](const std::function<void(mokz::MokzSession&)>& setupFn) {
            for (const auto& probe : probeKeys) {
                mokz::MokzSession s(rt);
                setupFn(s);
                const bool pred = s.wouldConsume(probe);
                const auto actual = s.handleKeyEvent(probe);
                EXPECT_EQ(pred, actual.consumed);
            }
        };
        checkAllProbes([](mokz::MokzSession& s) { (void)typeString(s, "github"); });
        checkAllProbes([](mokz::MokzSession& s) { (void)typeString(s, "githubni"); });
        checkAllProbes([](mokz::MokzSession& s) { (void)typeString(s, "sudo"); });
        checkAllProbes([](mokz::MokzSession& s) { (void)typeString(s, "mokz_core"); });
        checkAllProbes([](mokz::MokzSession& s) {
            (void)typeString(s, "github");
            (void)s.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        });
    }

    std::error_code ec;
    std::filesystem::remove_all(synDir, ec);
}

// ---------------------------------------------------------------------------
// 2. BIO Tagger 単体性能・非誤爆・OOV 救済・発動ガード 0 回検証・並列安全性
// ---------------------------------------------------------------------------
MOKZ_TEST(Stage5BioTaggerStandaloneAndOovGuard) {
    static_assert(sizeof(hp_ime::BioTaggerHeader) == 64);
    static_assert(sizeof(hp_ime::BeamNode) == 32);

    const auto enDictPath = findDictToolFile("en_dict.bin");
    const auto bioPath    = findDictToolFile("bio_tagger.bin");
    EXPECT_FALSE(enDictPath.empty());
    EXPECT_FALSE(bioPath.empty());

    hp_ime::BioTagger tagger;
    EXPECT_TRUE(tagger.init(bioPath));
    EXPECT_TRUE(tagger.byteSize() <= 350u * 1024u);

    const size_t totalExtraBytes =
        std::filesystem::file_size(enDictPath) + tagger.byteSize();
    EXPECT_TRUE(totalExtraBytes < 1024u * 1024u);

    auto bws = std::make_unique<hp_ime::BioTaggerWorkspace>();
    // 単体 OOV 正例 & 非誤爆（単体英単語の末尾 -no / -to / -de 等）
    {
        auto p1 = tagger.predictBoundary(*bws, "mokzni");
        EXPECT_TRUE(p1.valid);
        EXPECT_EQ(p1.split_raw_offset, uint16_t{4});

        auto p2 = tagger.predictBoundary(*bws, "arclightde");
        EXPECT_TRUE(p2.valid);
        EXPECT_EQ(p2.split_raw_offset, uint16_t{8});

        auto p3 = tagger.predictBoundary(*bws, "my_funcwo");
        EXPECT_TRUE(p3.valid);
        EXPECT_EQ(p3.split_raw_offset, uint16_t{7});

        // 単体英単語・純日本語は分割しないこと
        for (const char* neg : {"piano", "potato", "casino", "proxmox", "arclight",
                                "my_func", "natteinai", "nihongo", "makenai", "nanode"}) {
            auto pn = tagger.predictBoundary(*bws, neg);
            EXPECT_FALSE(pn.valid);
        }
    }

    // 単体推論レイテンシ計測（500 回: P50 < 0.05 ms）
    {
        const char* samples[] = {"mokzni", "arclightde", "my_funcwo", "hyperfinede", "zellijno"};
        for (int w = 0; w < 20; ++w) (void)tagger.predictBoundary(*bws, samples[w % 5]);
        std::vector<double> us;
        us.reserve(500);
        for (int i = 0; i < 500; ++i) {
            auto t0 = std::chrono::steady_clock::now();
            volatile auto p = tagger.predictBoundary(*bws, samples[i % 5]);
            (void)p;
            auto t1 = std::chrono::steady_clock::now();
            us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
        std::sort(us.begin(), us.end());
        const double p50Ms = us[us.size() / 2] / 1000.0;
        const double p95Ms = us[(us.size() * 95) / 100] / 1000.0;
        std::cout << std::fixed << std::setprecision(4)
                  << "  [BIO Tagger Standalone Latency (500 runs)]\n"
                  << "    bio_tagger.bin : " << (tagger.byteSize() / 1024.0) << " KiB ("
                  << tagger.totalParams() << " params)\n"
                  << "    en+bio total   : " << (totalExtraBytes / 1024.0) << " KiB (< 1024 KiB)\n"
                  << "    Latency        : P50=" << p50Ms << " ms, P95=" << p95Ms << " ms\n";
        const bool isCi = (std::getenv("CI") != nullptr || std::getenv("GITHUB_ACTIONS") != nullptr);
        const double maxP50Ms = isCi ? 0.50 : 0.05;
        EXPECT_TRUE(p50Ms < maxP50Ms);
    }

    // 合成モデル + 実 en_dict.bin + 実 bio_tagger.bin での統合 OOV 救済 & 0回ガード検証
    const auto synDir = std::filesystem::temp_directory_path() / "mokz_test_stage5_bio_syn";
    EXPECT_TRUE(createSyntheticModels(synDir));
    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(synDir));
    EXPECT_TRUE(rt.loadEnDict(enDictPath));
    EXPECT_TRUE(rt.loadBioTagger(bioPath));

    mokz::EngineWorkspace ws;
    auto convertAndCount = [&](std::string_view ascii, uint64_t& outBioCalls) {
        ws.stage1().bio_invoke_count = 0;
        auto dual = buildDualFromAscii(ascii);
        auto dv   = dual.view();
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
        outBioCalls = ws.stage1().bio_invoke_count;
        return joinSegments(segs);
    };

    // OOV 3ケース -> 1位救済 & 呼び出し 1 回
    {
        uint64_t calls = 0;
        EXPECT_EQ(convertAndCount("mokzni", calls), std::string("mokzに"));
        EXPECT_EQ(calls, uint64_t{1});

        EXPECT_EQ(convertAndCount("arclightde", calls), std::string("arclightで"));
        EXPECT_EQ(calls, uint64_t{1});

        EXPECT_EQ(convertAndCount("my_funcwo", calls), std::string("my_funcを"));
        EXPECT_EQ(calls, uint64_t{1});
    }

    // 発動ガード検証: 純日本語 & 既知 en_dict 語では呼び出し回数 0 回
    for (const char* zeroCase : {"natteinai", "nihongo", "gakushuu",
                                 "ikkatuhenkandekonomamadouiuzyoukyouka", "githubni"}) {
        uint64_t calls = 99;
        (void)convertAndCount(zeroCase, calls);
        EXPECT_EQ(calls, uint64_t{0});
    }

    // 8 スレッド並列推論（TSan データ競合ゼロ検証）
    {
        std::vector<std::thread> threads;
        const std::vector<std::string> queries = {
            "mokzni", "arclightde", "my_funcwo", "githubni", "natteinai", "nihongo"
        };
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t]() {
                mokz::EngineWorkspace tws;
                for (int it = 0; it < 20; ++it) {
                    const auto& q = queries[(static_cast<size_t>(t + it)) % queries.size()];
                    auto dual = buildDualFromAscii(q);
                    auto dv   = dual.view();
                    auto segs = mokz::ViterbiEngine::convertToSegments(
                        rt, tws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
                    EXPECT_FALSE(segs.empty());
                }
            });
        }
        for (auto& th : threads) th.join();
    }

    std::error_code ec;
    std::filesystem::remove_all(synDir, ec);
}

// ---------------------------------------------------------------------------
// 3. 実モデル（dict.bin + kenlm + reranker + en_dict + bio_tagger）統合検証
// ---------------------------------------------------------------------------
MOKZ_TEST(Stage5RealModelsOovAndGuard) {
    const auto dataDir    = mokz::platform::defaultSystemDataDir();
    const auto enDictPath = findDictToolFile("en_dict.bin");
    const auto bioPath    = findDictToolFile("bio_tagger.bin");
    std::error_code ec;
    if (!std::filesystem::exists(dataDir / "dict.bin", ec) ||
        !std::filesystem::exists(dataDir / "kenlm.binary", ec) ||
        !std::filesystem::exists(dataDir / "reranker.bin", ec) ||
        enDictPath.empty() || bioPath.empty()) {
        std::cout << "  [SKIP] Real models not accessible (" << dataDir << ")\n";
        return;
    }

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(dataDir));
    EXPECT_TRUE(rt.loadEnDict(enDictPath));
    EXPECT_TRUE(rt.loadBioTagger(bioPath));

    mokz::EngineWorkspace ws;
    auto runReal = [&](std::string_view ascii, uint64_t& calls) {
        ws.stage1().bio_invoke_count = 0;
        auto dual = buildDualFromAscii(ascii);
        auto dv   = dual.view();
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
        calls = ws.stage1().bio_invoke_count;
        return joinSegments(segs);
    };

    std::cout << "  [Real Models OOV Rescue & Zero-Call Guard]\n";
    for (const auto& [inp, exp] : std::vector<std::pair<std::string_view, std::string_view>>{
             {"mokzni", "mokzに"},
             {"arclightde", "arclightで"},
             {"my_funcwo", "my_funcを"},
         }) {
        uint64_t calls = 0;
        const std::string out = runReal(inp, calls);
        std::cout << "    " << inp << " -> " << out << " (bio_calls=" << calls << ")\n";
        EXPECT_EQ(out, std::string(exp));
        EXPECT_EQ(calls, uint64_t{1});
    }

    for (const auto& [inp, exp] : std::vector<std::pair<std::string_view, std::string_view>>{
             {"natteinai", "なっていない"},
             {"nihongo", "日本語"},
             {"gakushuu", "学習"},
             {"githubni", "GitHubに"},
         }) {
        uint64_t calls = 99;
        const std::string out = runReal(inp, calls);
        std::cout << "    " << inp << " -> " << out << " (bio_calls=" << calls << ")\n";
        EXPECT_EQ(out, std::string(exp));
        EXPECT_EQ(calls, uint64_t{0});
    }
    {
        uint64_t calls = 99;
        const std::string out = runReal("ikkatuhenkandekonomamadouiuzyoukyouka", calls);
        std::cout << "    ikkatuhenkan... -> " << out << " (bio_calls=" << calls << ")\n";
        EXPECT_EQ(calls, uint64_t{0});
    }
}

MOKZ_TEST_MAIN()
