#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/session/mokz_session.hpp"
#include "mokz/storage/user_dict.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

mokz::KeyEvent asciiKey(char c, uint8_t mods = mokz::KeyMod_None) {
    return mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mods, c};
}

mokz::KeyEvent specialKey(mokz::KeyCode code, uint8_t mods = mokz::KeyMod_None) {
    return mokz::KeyEvent{code, mods, 0};
}

std::string joinPreedit(const mokz::SessionOutput& out) {
    std::string s;
    for (const auto& seg : out.preeditSegments) s += seg.text;
    return s;
}

bool buildPhase3SyntheticModels(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    struct Entry {
        std::string yomi;
        std::string surface;
        uint16_t    lid;
        uint16_t    rid;
        int16_t     cost;
    };
    const std::vector<Entry> entries = {
        {"きょう", "今日", 1, 1, 100},
        {"きょう", "京", 1, 1, 400},
        {"は", "は", 2, 2, 50},
        {"きょうは", "今日は", 1, 1, 90},
        {"きょうは", "京は", 1, 1, 400},
        {"いい", "良い", 3, 3, 120},
        {"いい", "好い", 3, 3, 350},
        {"てんき", "天気", 1, 1, 110},
        {"てんき", "転機", 1, 1, 380},
        {"あ", "あ", 1, 1, 100},
        {"あ", "亜", 1, 1, 350},
        {"も", "も", 2, 2, 4500},
        {"くず", "屑", 1, 1, 4500},
        {"もくず", "藻屑", 1, 1, 9000},
        {"を", "を", 2, 2, 50},
        {"つかう", "使う", 3, 3, 120},
        {"さいしょ", "最初", 1, 1, 100},
        {"の", "の", 2, 2, 50},
        {"ぶんせつ", "文節", 1, 1, 100},
    };

    std::map<std::string, std::vector<Entry>> grouped;
    for (const auto& e : entries) grouped[e.yomi].push_back(e);

    marisa::Keyset ks;
    for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());
    marisa::Trie trie;
    trie.build(ks);

    const auto tmpTrie = dir / "_tmp_p3.marisa";
    trie.save(tmpTrie.string().c_str());
    std::ifstream tif(tmpTrie, std::ios::binary);
    std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)),
                                std::istreambuf_iterator<char>());
    tif.close();
    std::filesystem::remove(tmpTrie, ec);

    std::vector<std::vector<Entry>> byId(trie.size());
    marisa::Agent ag;
    for (const auto& [y, vec] : grouped) {
        ag.set_query(y.c_str(), y.size());
        if (trie.lookup(ag)) byId[ag.key().id()] = vec;
    }

    std::vector<uint32_t>          tokOffs(trie.size() + 1, 0);
    std::vector<hp_ime::WordToken> toks;
    std::string                    pool;
    for (size_t id = 0; id < trie.size(); ++id) {
        tokOffs[id] = static_cast<uint32_t>(toks.size());
        for (const auto& e : byId[id]) {
            hp_ime::WordToken wt{};
            wt.string_offset = static_cast<uint32_t>(pool.size());
            pool.append(e.surface);
            pool.push_back('\0');
            wt.left_pos_id  = e.lid;
            wt.right_pos_id = e.rid;
            wt.cost         = e.cost;
            toks.push_back(wt);
        }
    }
    tokOffs[trie.size()] = static_cast<uint32_t>(toks.size());

    constexpr uint32_t kPosDim = 8;
    std::vector<int16_t> pm(kPosDim * kPosDim, 200);
    for (uint32_t r = 0; r < kPosDim; ++r) pm[r * kPosDim + 0] = 0;
    pm[0 * kPosDim + 2] = 2500;
    pm[1 * kPosDim + 2] = 50;
    pm[2 * kPosDim + 1] = 80;
    pm[2 * kPosDim + 3] = 80;
    pm[3 * kPosDim + 1] = 80;
    pm[1 * kPosDim + 1] = 120;

    hp_ime::DictHeader dh{};
    std::memcpy(dh.magic, "MYIMEDIC", 8);
    dh.version            = 1;
    dh.marisa_size        = static_cast<uint32_t>(trieBytes.size());
    dh.marisa_offset      = hp_ime::align64(sizeof(hp_ime::DictHeader));
    const uint64_t tokOff = hp_ime::align64(dh.marisa_offset + dh.marisa_size);
    const uint64_t tokOffBytes = (static_cast<uint64_t>(trie.size()) + 1ULL) * sizeof(uint32_t);
    dh.token_table_offset = hp_ime::align64(tokOff + tokOffBytes);
    dh.token_count        = static_cast<uint32_t>(toks.size());
    dh.token_stride       = sizeof(hp_ime::WordToken);
    dh.string_pool_offset = hp_ime::align64(dh.token_table_offset + toks.size() * sizeof(hp_ime::WordToken));
    dh.string_pool_size   = static_cast<uint32_t>(pool.size());
    dh.pos_count          = kPosDim;
    dh.pos_matrix_offset  = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);

    std::vector<char> db(dh.pos_matrix_offset + pm.size() * sizeof(int16_t), 0);
    std::memcpy(db.data(), &dh, sizeof(dh));
    std::memcpy(db.data() + dh.marisa_offset, trieBytes.data(), trieBytes.size());
    std::memcpy(db.data() + tokOff, tokOffs.data(), tokOffBytes);
    std::memcpy(db.data() + dh.token_table_offset, toks.data(), toks.size() * sizeof(hp_ime::WordToken));
    std::memcpy(db.data() + dh.string_pool_offset, pool.data(), pool.size());
    std::memcpy(db.data() + dh.pos_matrix_offset, pm.data(), pm.size() * sizeof(int16_t));
    {
        std::ofstream ofs(dir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(db.data(), static_cast<std::streamsize>(db.size()));
    }

    // Minimal KenLM4 binary
    {
        hp_ime::KenLM4Header lh{};
        std::memcpy(lh.magic, "MYKENLM4", 8);
        lh.version = 1;
        const uint64_t lmOff =
            hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
        for (int i = 0; i < 4; ++i) {
            lh.counts[i]  = 0;
            lh.offsets[i] = lmOff;
        }
        std::vector<char> lmBuf(lmOff, 0);
        std::memcpy(lmBuf.data(), &lh, sizeof(lh));
        std::ofstream ofs(dir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        ofs.write(lmBuf.data(), static_cast<std::streamsize>(lmBuf.size()));
    }

    // Minimal Reranker binary
    {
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
        size_t off           = rhdr.weights_offset;
        auto advance         = [&](size_t len) { off = align64Sz(off + len); };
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
        std::ofstream ofs(dir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }

    return true;
}

} // namespace

MOKZ_TEST(Phase3MsImeTableDeltasAndGammaFollowNonResidual) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_p3_msime_table";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildPhase3SyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(rt);
    session.setProfile(mokz::KeymapProfile::MsIme);

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, pred);
        return out;
    };
    auto typeRaw = [&](std::string_view s) {
        for (char c : s) (void)sendChecked(asciiKey(c));
    };

    // 1. Esc in β -> RevertSegmentToEdit (editPreedit = 読み、末尾カーソル)
    {
        session.reset();
        typeRaw("kyouhaiitenki");
        auto beta = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(beta.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_FALSE(beta.candidates.visible);
        EXPECT_EQ(beta.preeditSegments[0].text, std::string("今日は"));

        auto rev = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_EQ(rev.preeditSegments[0].text, std::string("きょうは"));
        EXPECT_EQ(rev.charPos, 4);

        // Esc in ε -> ロールバックで元の β 復元
        auto back = sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(back.preeditSegments[0].text, std::string("今日は"));

        // Ctrl+BS / Shift+BS in β -> RevertSegmentToEdit (ε)
        for (const auto& ev : {
                 specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl),
                 specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift),
             }) {
            auto r = sendChecked(ev);
            EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
            EXPECT_EQ(r.preeditSegments[0].text, std::string("きょうは"));
            EXPECT_EQ(r.charPos, 4);
            // Shift+Esc in ε -> α 全戻し（残留ゼロ）
            auto alpha = sendChecked(specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Shift));
            EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
            EXPECT_EQ(joinPreedit(alpha), std::string("きょうはいいてんき"));
            (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β 復帰
        }
    }

    // 2. ↑ / ↓ / PgUp / PgDn / Shift+↑ / Shift+↓ in β -> NoOp (consumed = true、β 維持)
    {
        session.reset();
        typeRaw("kyouhaiitenki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        for (const auto& ev : {
                 specialKey(mokz::KeyCode::Up),
                 specialKey(mokz::KeyCode::Down),
                 specialKey(mokz::KeyCode::PageUp),
                 specialKey(mokz::KeyCode::PageDown),
                 specialKey(mokz::KeyCode::Up, mokz::KeyMod_Shift),
                 specialKey(mokz::KeyCode::Down, mokz::KeyMod_Shift),
             }) {
            auto out = sendChecked(ev);
            EXPECT_TRUE(out.consumed);
            EXPECT_EQ(session.state(), mokz::SessionState::BETA);
            EXPECT_FALSE(out.candidates.visible);
        }
    }

    // 3. Delete in β (案 A): 全読みを editPreedit へ展開し先頭 1 文字削除・cursorInSeg = 0
    //    1 文字文節ならそのまま §3.3 の 0 文字待機 ε へ入る
    {
        session.reset();
        typeRaw("kyouhaiitenki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto del = sendChecked(specialKey(mokz::KeyCode::Delete));
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_EQ(del.preeditSegments[0].text, std::string("ょうは"));
        EXPECT_EQ(del.charPos, 0);

        // 1 文字文節 "あ" -> Delete in β -> 0 文字待機 ε
        session.reset();
        typeRaw("a");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto del1 = sendChecked(specialKey(mokz::KeyCode::Delete));
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_TRUE(del1.hasComposition);
        EXPECT_EQ(del1.preeditSegments.size(), size_t{1});
        EXPECT_TRUE(del1.preeditSegments[0].text.empty());
        EXPECT_EQ(del1.charPos, 0);
    }

    // 4. γ で Esc / BS / Delete -> ClosePopup（β へ閉じ選択候補保持、巻き戻しなし）
    //    γ で Ctrl+BS / Shift+BS -> RevertSegmentToEdit (ε)
    //    γ で Home / End / Ctrl+← / Ctrl+→ -> 候補先頭 / 末尾
    {
        for (const auto& closeEv : {
                 specialKey(mokz::KeyCode::Escape),
                 specialKey(mokz::KeyCode::BackSpace),
                 specialKey(mokz::KeyCode::Delete),
             }) {
            session.reset();
            typeRaw("kyouhaiitenki");
            (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
            auto gamma = sendChecked(specialKey(mokz::KeyCode::Space)); // γ (候補 1: "京は")
            EXPECT_TRUE(gamma.candidates.visible);
            const std::string chosen = gamma.preeditSegments[0].text;
            EXPECT_TRUE(chosen != "今日は");
            auto closed = sendChecked(closeEv);
            EXPECT_EQ(session.state(), mokz::SessionState::BETA);
            EXPECT_FALSE(closed.candidates.visible);
            EXPECT_EQ(closed.preeditSegments[0].text, chosen);
        }

        for (const auto& revEv : {
                 specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl),
                 specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift),
             }) {
            session.reset();
            typeRaw("kyouhaiitenki");
            (void)sendChecked(specialKey(mokz::KeyCode::Space));
            (void)sendChecked(specialKey(mokz::KeyCode::Space)); // γ
            auto rev = sendChecked(revEv);
            EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
            EXPECT_EQ(rev.preeditSegments[0].text, std::string("きょうは"));
            EXPECT_EQ(rev.charPos, 4);
        }

        session.reset();
        typeRaw("kyouhaiitenki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto gamma = sendChecked(specialKey(mokz::KeyCode::Space));
        const int lastIdx = static_cast<int>(gamma.candidates.items.size()) - 1;
        EXPECT_EQ(sendChecked(specialKey(mokz::KeyCode::End)).candidates.selectedIndex, lastIdx);
        EXPECT_EQ(sendChecked(specialKey(mokz::KeyCode::Home)).candidates.selectedIndex, 0);
        EXPECT_EQ(sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Ctrl)).candidates.selectedIndex, lastIdx);
        EXPECT_EQ(sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Ctrl)).candidates.selectedIndex, 0);
    }

    // 5. γ 通過後の遷移無傷（mozc / msime 両方で γ + → が γ 維持追従・一時状態非残留）
    for (mokz::KeymapProfile prof : {mokz::KeymapProfile::Mozc, mokz::KeymapProfile::MsIme}) {
        session.setProfile(prof);
        session.reset();
        typeRaw("kyouhaiitenki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
        auto g0 = sendChecked(specialKey(mokz::KeyCode::Space)); // γ (seg 0)
        EXPECT_TRUE(g0.candidates.visible);
        const std::string chosen0 = g0.preeditSegments[0].text;

        auto g1 = sendChecked(specialKey(mokz::KeyCode::Right)); // γ (seg 1 追従)
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        EXPECT_TRUE(session.conversionPopupVisible());
        EXPECT_TRUE(g1.candidates.visible);
        EXPECT_FALSE(g1.singleKanjiExpanded);
        EXPECT_EQ(g1.activeSegmentIndex, 1);
        EXPECT_EQ(g1.preeditSegments[0].text, chosen0);
        EXPECT_EQ(g1.candidates.items[static_cast<size_t>(g1.candidates.selectedIndex)],
                  g1.preeditSegments[1].text);
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Phase3EpsilonZeroCharWaitEscapeAndFixedPrefixExpand) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_p3_eps_zero";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildPhase3SyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(rt);
    session.setProfile(mokz::KeymapProfile::MsIme);

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, pred);
        return out;
    };
    auto enterMiddleZeroChar = [&]() {
        session.reset();
        for (char c : std::string("kyouhaiitenki")) (void)sendChecked(asciiKey(c));
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β: ["今日は", "良い", "天気"]
        (void)sendChecked(specialKey(mokz::KeyCode::Right)); // seg 1: "良い"
        // β+BS は常に末尾文節対象のため、中間文節の 0 文字待機 ε は Shift+BS (RevertSegmentToEdit) で入る
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // "いい"
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "い"
        auto z = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "" (0-char waiting ε)
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_TRUE(z.hasComposition);
        EXPECT_EQ(z.preeditSegments.size(), size_t{3});
        EXPECT_EQ(z.preeditSegments[0].text, std::string("今日は"));
        EXPECT_EQ(z.preeditSegments[0].style, mokz::PreeditStyle::Underline);
        EXPECT_EQ(z.preeditSegments[1].text, std::string(""));
        EXPECT_EQ(z.preeditSegments[1].style, mokz::PreeditStyle::Underline);
        EXPECT_EQ(z.preeditSegments[2].text, std::string("天気"));
        EXPECT_EQ(z.preeditSegments[2].style, mokz::PreeditStyle::Underline);
        EXPECT_EQ(z.activeSegmentIndex, 1);
        EXPECT_EQ(z.charPos, 3);
        return z;
    };

    // 1. 0 文字待機中の BS / Delete / Ctrl+← / Ctrl+→ は無反応（consumed = true、隣接文節を削らない）
    {
        (void)enterMiddleZeroChar();
        for (const auto& noopEv : {
                 specialKey(mokz::KeyCode::BackSpace),
                 specialKey(mokz::KeyCode::Delete),
                 specialKey(mokz::KeyCode::Left, mokz::KeyMod_Ctrl),
                 specialKey(mokz::KeyCode::Right, mokz::KeyMod_Ctrl),
             }) {
            auto r = sendChecked(noopEv);
            EXPECT_TRUE(r.consumed);
            EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
            EXPECT_EQ(r.preeditSegments.size(), size_t{3});
            EXPECT_EQ(r.preeditSegments[0].text, std::string("今日は"));
            EXPECT_EQ(r.preeditSegments[2].text, std::string("天気"));
        }
    }

    // 2. 0 文字待機中の印字文字 -> 同位置へ打ち直し（ε 継続）、Space -> β
    {
        (void)enterMiddleZeroChar();
        (void)sendChecked(asciiKey('i'));
        auto retyped = sendChecked(asciiKey('i'));
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_EQ(retyped.preeditSegments[1].text, std::string("いい"));
        auto beta = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_FALSE(beta.candidates.visible);
        EXPECT_EQ(joinPreedit(beta), std::string("今日は良い天気"));
    }

    // 3. 0 文字待機中の → / ← / Shift+→ / Shift+← -> 空破棄して β 脱出＋着地先検証
    {
        (void)enterMiddleZeroChar();
        auto r = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(r.preeditSegments.size(), size_t{2});
        EXPECT_EQ(r.activeSegmentIndex, 1); // 旧右先頭 "天気"

        (void)enterMiddleZeroChar();
        auto l = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(l.preeditSegments.size(), size_t{2});
        EXPECT_EQ(l.activeSegmentIndex, 0); // 旧左末尾 "今日は"

        (void)enterMiddleZeroChar();
        auto sr = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(sr.activeSegmentIndex, 1);

        (void)enterMiddleZeroChar();
        auto sl = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(sl.activeSegmentIndex, 0);
    }

    // 4. 0 文字待機中の Enter / Ctrl+Enter / Space / Shift+Space / Ctrl+↓ / Ctrl+N / F7
    {
        (void)enterMiddleZeroChar();
        auto ent = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
        EXPECT_EQ(ent.committedText, std::string("今日は天気"));

        (void)enterMiddleZeroChar();
        auto cent = sendChecked(specialKey(mokz::KeyCode::Enter, mokz::KeyMod_Ctrl));
        EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
        EXPECT_EQ(cent.committedText, std::string("今日は天気"));

        (void)enterMiddleZeroChar();
        auto sp = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(joinPreedit(sp), std::string("今日は天気"));

        (void)enterMiddleZeroChar();
        auto ssp = sendChecked(specialKey(mokz::KeyCode::Space, mokz::KeyMod_Shift));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(joinPreedit(ssp), std::string("今日は天気"));

        (void)enterMiddleZeroChar();
        auto cd = sendChecked(specialKey(mokz::KeyCode::Down, mokz::KeyMod_Ctrl));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(cd.committedText, std::string("今日は"));
        EXPECT_EQ(joinPreedit(cd), std::string("天気"));
        EXPECT_EQ(cd.activeSegmentIndex, 0);

        (void)enterMiddleZeroChar();
        auto cn = sendChecked(asciiKey('n', mokz::KeyMod_Ctrl));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(cn.committedText, std::string("今日は"));
        EXPECT_EQ(joinPreedit(cn), std::string("天気"));

        (void)enterMiddleZeroChar();
        auto fn = sendChecked(specialKey(mokz::KeyCode::F7));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(fn.preeditSegments.size(), size_t{2});
    }

    // 5. 単一文節 0 文字待機 ε -> 各脱出キーで無出力 / 空破棄 IDLE
    for (const auto& exitEv : {
             specialKey(mokz::KeyCode::Left),
             specialKey(mokz::KeyCode::Right),
             specialKey(mokz::KeyCode::Enter),
             specialKey(mokz::KeyCode::Space),
             specialKey(mokz::KeyCode::Down, mokz::KeyMod_Ctrl),
             asciiKey('n', mokz::KeyMod_Ctrl),
             specialKey(mokz::KeyCode::F7),
         }) {
        session.reset();
        (void)sendChecked(asciiKey('a'));
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // ε: "あ"
        auto z = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // 0 文字待機 ε
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_TRUE(z.hasComposition);
        auto out = sendChecked(exitEv);
        EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
        EXPECT_FALSE(out.hasComposition);
        EXPECT_TRUE(out.committedText.empty());
    }

    // 6. B2 フラット編集 (β+BS) は漢字のままフラットカーソル移動し、Shift+BS (ε) は全読み展開する
    {
        session.reset();
        for (char c : std::string("kyouha")) (void)sendChecked(asciiKey(c));
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β: "今日は"
        auto flat = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // ALPHA フラット: "今日"
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_TRUE(session.isFlatConvertedEdit());
        EXPECT_EQ(flat.preeditSegments.size(), size_t{1});
        EXPECT_EQ(flat.preeditSegments[0].text, std::string("今日"));
        EXPECT_EQ(flat.charPos, 2);
        auto moved = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_EQ(moved.preeditSegments[0].text, std::string("今日"));
        EXPECT_EQ(moved.charPos, 1);

        session.reset();
        for (char c : std::string("kyouha")) (void)sendChecked(asciiKey(c));
        (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β: "今日は"
        auto eps = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // ε: "きょうは"
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_EQ(eps.preeditSegments[0].text, std::string("きょうは"));
        EXPECT_EQ(eps.charPos, 4);
    }

    // 7. 回帰: 3 文節 (今日は | 良い | 天気) の中間/先頭を 0 文字化して脱出した後も
    //    rightSegments の startChar / endChar が二重加算されず、再選択・伸縮・文字種変換が破綻しないこと
    {
        const std::vector<mokz::KeyEvent> exitKeys = {
            specialKey(mokz::KeyCode::Left),
            specialKey(mokz::KeyCode::Right),
            specialKey(mokz::KeyCode::Space),
            specialKey(mokz::KeyCode::F6),
            specialKey(mokz::KeyCode::F7),
            specialKey(mokz::KeyCode::F8),
            specialKey(mokz::KeyCode::F9),
            specialKey(mokz::KeyCode::F10),
        };
        for (const auto& exitEv : exitKeys) {
            (void)enterMiddleZeroChar();
            auto exited = sendChecked(exitEv);
            EXPECT_EQ(session.state(), mokz::SessionState::BETA);
            EXPECT_EQ(exited.preeditSegments.size(), size_t{2});
            if (exitEv.code == mokz::KeyCode::Left) {
                EXPECT_EQ(exited.activeSegmentIndex, 0);
                // 右文節 ("天気") へ移動して境界整合を検証
                exited = sendChecked(specialKey(mokz::KeyCode::Right));
            }
            EXPECT_EQ(exited.activeSegmentIndex, 1);
            EXPECT_EQ(exited.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(joinPreedit(exited))));
            EXPECT_EQ(exited.preeditCursorByte, static_cast<int>(joinPreedit(exited).size()));

            // F9 / F10 は "てんき" のローマ字/全角英数表現になるため、伸縮テストはかな系脱出で確認
            if (exitEv.code != mokz::KeyCode::F9 && exitEv.code != mokz::KeyCode::F10) {
                // Shift+Left で "天気"(yomi "てんき": [4,7)) を 1 文字縮小 -> [4,6) + [6,7)("き") へ分割できること
                auto shrunk = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
                EXPECT_EQ(session.state(), mokz::SessionState::BETA);
                EXPECT_EQ(shrunk.preeditSegments.size(), size_t{3});
                EXPECT_EQ(shrunk.preeditSegments[0].text, std::string("今日は"));
                EXPECT_EQ(shrunk.preeditSegments[2].text, std::string("き"));
                EXPECT_EQ(shrunk.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(joinPreedit(shrunk))));
                EXPECT_EQ(shrunk.preeditCursorByte, static_cast<int>(joinPreedit(shrunk).size()));
            }

            // γ 再選択で右文節候補 ("転機") が引けること（startChar/endChar 破損時は空になる）
            if (exitEv.code != mokz::KeyCode::F9 && exitEv.code != mokz::KeyCode::F10) {
                // 縮小後を戻して再選択
                auto restored = sendChecked(specialKey(mokz::KeyCode::Right, mokz::KeyMod_Shift));
                EXPECT_EQ(restored.preeditSegments.size(), size_t{2});
            }
            auto gamma = sendChecked(specialKey(mokz::KeyCode::Space));
            EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
            EXPECT_TRUE(gamma.candidates.visible);
            EXPECT_TRUE(std::find(gamma.candidates.items.begin(),
                                  gamma.candidates.items.end(),
                                  "転機") != gamma.candidates.items.end());
        }

        // 非空 ε + F7 (handleFnKey 経路) でも rightSegments が二重加算されないこと
        {
            session.reset();
            for (char c : std::string("kyouhaiitenki")) (void)sendChecked(asciiKey(c));
            (void)sendChecked(specialKey(mokz::KeyCode::Space)); // ["今日は", "良い", "天気"]
            (void)sendChecked(specialKey(mokz::KeyCode::Right)); // seg 1: "良い"
            (void)sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // ε: editPreedit="いい"
            (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // ε: editPreedit="い"
            auto fn = sendChecked(specialKey(mokz::KeyCode::F7)); // β: ["今日は", "イ", "天気"]
            EXPECT_EQ(session.state(), mokz::SessionState::BETA);
            EXPECT_EQ(fn.preeditSegments.size(), size_t{3});
            EXPECT_EQ(fn.preeditSegments[1].text, std::string("イ"));
            EXPECT_EQ(fn.preeditSegments[2].text, std::string("天気"));
            auto mv = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_EQ(mv.activeSegmentIndex, 2);
            auto shrunk = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
            EXPECT_EQ(shrunk.preeditSegments.size(), size_t{4});
            EXPECT_EQ(shrunk.preeditSegments[3].text, std::string("き"));
        }

        // 先頭文節 ("今日は") を 0 文字化して → 脱出した場合も後続 ("良い" / "天気") の境界が壊れないこと
        {
            session.reset();
            for (char c : std::string("kyouhaiitenki")) (void)sendChecked(asciiKey(c));
            (void)sendChecked(specialKey(mokz::KeyCode::Space)); // ["今日は", "良い", "天気"]
            (void)sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // "きょうは"
            (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "きょう"
            (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "きょ"
            (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "き"
            auto z0 = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // ""
            EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
            EXPECT_EQ(z0.preeditSegments[0].text, std::string(""));
            auto ex0 = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_EQ(session.state(), mokz::SessionState::BETA);
            EXPECT_EQ(ex0.preeditSegments.size(), size_t{2});
            EXPECT_EQ(ex0.activeSegmentIndex, 0);
            EXPECT_EQ(ex0.preeditSegments[0].text, std::string("良い"));
            EXPECT_EQ(ex0.preeditSegments[1].text, std::string("天気"));
            // seg 0 ("良い") を 1 文字縮小 -> "い" + "いてんき" 系で境界が保たれること
            auto sh0 = sendChecked(specialKey(mokz::KeyCode::Left, mokz::KeyMod_Shift));
            EXPECT_EQ(sh0.preeditSegments[0].text, std::string("い"));
            auto mv1 = sendChecked(specialKey(mokz::KeyCode::Right));
            EXPECT_EQ(mv1.activeSegmentIndex, 1);
        }
    }

    // 8. 回帰: 0 文字待機 ε（および B2 フラット編集末尾）で pending ローマ字 ('n' / 'sh') を入力した際、
    //    charPos / preeditCursorByte が pending の末尾を指すこと
    {
        // 中間 0 文字待機 ε: "今日は" (3 chars / 9 bytes) | [] | "天気"
        (void)enterMiddleZeroChar();
        auto pn = sendChecked(asciiKey('n'));
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_EQ(pn.preeditSegments[1].text, std::string("n"));
        EXPECT_EQ(pn.charPos, 4);
        EXPECT_EQ(pn.preeditCursorByte, 10);
        // BS で pending を消すと 0 文字待機位置 (3 / 9) に戻る
        auto cleared = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_EQ(cleared.preeditSegments[1].text, std::string(""));
        EXPECT_EQ(cleared.charPos, 3);
        EXPECT_EQ(cleared.preeditCursorByte, 9);
        // 複数バイト ASCII pending ("sh") でも末尾を指すこと
        (void)sendChecked(asciiKey('s'));
        auto psh = sendChecked(asciiKey('h'));
        EXPECT_EQ(psh.preeditSegments[1].text, std::string("sh"));
        EXPECT_EQ(psh.charPos, 5);
        EXPECT_EQ(psh.preeditCursorByte, 11);

        // B2 フラット編集末尾 ("今日は良い天": 6 / 18) + pending 'n' -> 7 / 19
        session.reset();
        for (char c : std::string("kyouhaiitenki")) (void)sendChecked(asciiKey(c));
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto fp = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_EQ(fp.preeditSegments[0].text, std::string("今日は良い天"));
        EXPECT_EQ(fp.charPos, 6);
        EXPECT_EQ(fp.preeditCursorByte, 18);
        auto fpn = sendChecked(asciiKey('n'));
        EXPECT_EQ(fpn.preeditSegments[0].text, std::string("今日は良い天n"));
        EXPECT_EQ(fpn.charPos, 7);
        EXPECT_EQ(fpn.preeditCursorByte, 19);

        // 末尾文節 0 文字待機 ε (Shift+BS 発): "今日は" (3/9) | "良い" (2/6) | [] + 'n' -> 6 / 16
        session.reset();
        for (char c : std::string("kyouhaiitenki")) (void)sendChecked(asciiKey(c));
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::Right));
        (void)sendChecked(specialKey(mokz::KeyCode::Right));
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)); // "てんき"
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "てん"
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "て"
        auto tailZero = sendChecked(specialKey(mokz::KeyCode::BackSpace)); // ""
        EXPECT_EQ(session.state(), mokz::SessionState::EPSILON);
        EXPECT_EQ(tailZero.charPos, 5);
        EXPECT_EQ(tailZero.preeditCursorByte, 15);
        auto tailN = sendChecked(asciiKey('n'));
        EXPECT_EQ(tailN.preeditSegments[2].text, std::string("n"));
        EXPECT_EQ(tailN.charPos, 6);
        EXPECT_EQ(tailN.preeditCursorByte, 16);
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(MsImeBetaBackSpaceFlatEditCrossesBoundaryAndKeepsKanji) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_msime_tail_bs";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildPhase3SyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    mokz::MokzSession session(rt);
    session.setProfile(mokz::KeymapProfile::MsIme);

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, pred);
        return out;
    };
    auto typeRaw = [&](std::string_view s) {
        for (char c : s) (void)sendChecked(asciiKey(c));
    };

    // 1. 「さいしょのぶんせつ」 -> Space (β, focus=0: [最初の] | 文節) -> BS 連打:
    //    B2 フラット編集 (ALPHA) で「最初の」の境界を突き抜けて全消し (IDLE) まで連続削除できること
    {
        session.reset();
        typeRaw("saishonobunsetsu");
        auto beta = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(beta.preeditSegments.size(), size_t{2});
        EXPECT_EQ(beta.preeditSegments[0].text, std::string("最初の"));
        EXPECT_EQ(beta.preeditSegments[1].text, std::string("文節"));
        EXPECT_EQ(beta.activeSegmentIndex, 0);
        EXPECT_EQ(beta.charPos, 5);
        EXPECT_EQ(beta.preeditCursorByte, 15);

        const std::vector<std::string> expected = {"最初の文", "最初の", "最初", "最", ""};
        for (const auto& exp : expected) {
            auto out = sendChecked(specialKey(mokz::KeyCode::BackSpace));
            EXPECT_EQ(out.mode, mokz::ImeMode::INPUTTING);
            EXPECT_FALSE(out.candidates.visible);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(joinPreedit(out), exp);
            EXPECT_EQ(out.hasComposition, !exp.empty());
            if (!exp.empty()) {
                EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
                EXPECT_TRUE(session.isFlatConvertedEdit());
                EXPECT_EQ(out.preeditSegments.size(), size_t{1});
                EXPECT_EQ(out.preeditSegments[0].style, mokz::PreeditStyle::Underline);
                EXPECT_EQ(out.charPos, static_cast<int>(mokz::KanaUtils::countUtf8Chars(exp)));
                EXPECT_EQ(out.preeditCursorByte, static_cast<int>(exp.size()));
            } else {
                EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
                EXPECT_FALSE(session.isFlatConvertedEdit());
            }
        }
    }

    // 2. → -> ← で focus=0 に戻してから BS -> 同じ B2 フラット編集「最初の文」(ALPHA)
    {
        session.reset();
        typeRaw("saishonobunsetsu");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto mvR = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(mvR.activeSegmentIndex, 1);
        auto mvL = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(mvL.activeSegmentIndex, 0);

        auto flat = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_TRUE(session.isFlatConvertedEdit());
        EXPECT_EQ(joinPreedit(flat), std::string("最初の文"));
        EXPECT_EQ(flat.charPos, 4);
        EXPECT_EQ(flat.preeditCursorByte, 12);
    }

    // 3. 途中編集時の漢字保持・追加入力・←/→・Space 再変換・F7・Enter 確定・学習データ非汚染
    {
        session.reset();
        typeRaw("saishonobunsetsu");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "最初の文"
        // 追加入力 ("ji") -> 漢字保持のまま "最初の文じ"、不要な予測ポップアップは出ない
        typeRaw("ji");
        auto typed = sendChecked(specialKey(mokz::KeyCode::Left)); // "最初の文じ", charPos=4
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_FALSE(typed.candidates.visible);
        EXPECT_EQ(joinPreedit(typed), std::string("最初の文じ"));
        EXPECT_EQ(typed.charPos, 4);
        EXPECT_EQ(sendChecked(specialKey(mokz::KeyCode::Right)).charPos, 5);
        // Tab でも不要な予測ポップアップを抑止
        auto tabOut = sendChecked(specialKey(mokz::KeyCode::Tab));
        EXPECT_FALSE(tabOut.candidates.visible);
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        // Space 再変換で破綻せず β 遷移
        auto conv = sendChecked(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(joinPreedit(conv), std::string("最初の文じ"));
        // Enter 確定しても漢字混じりバッファは学習履歴へ記録されない
        auto ent = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(ent.committedText, std::string("最初の文じ"));
        EXPECT_TRUE(rt.history().getHistorySnapshot().empty());

        // B2 フラット編集から直接 Enter 確定しても学習データ非汚染
        session.reset();
        typeRaw("saishonobunsetsu");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "最初の文"
        auto flatEnt = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(flatEnt.committedText, std::string("最初の文"));
        EXPECT_TRUE(rt.history().getHistorySnapshot().empty());

        // B2 フラット編集からの F7 も破綻せず遷移
        session.reset();
        typeRaw("saishonobunsetsu");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "最初の文"
        auto f7Out = sendChecked(specialKey(mokz::KeyCode::F7));
        EXPECT_TRUE(f7Out.consumed);
        EXPECT_TRUE(f7Out.hasComposition);
        EXPECT_FALSE(joinPreedit(f7Out).empty());
    }

    // 4. 3 文節 (今日は | 良い | 天気) で focus=0/1/2 から BS -> 常にフラット "今日は良い天"
    for (int origFocus : {0, 1, 2}) {
        session.reset();
        typeRaw("kyouhaiitenki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        for (int m = 0; m < origFocus; ++m) {
            (void)sendChecked(specialKey(mokz::KeyCode::Right));
        }
        auto flat = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_EQ(flat.preeditSegments.size(), size_t{1});
        EXPECT_EQ(joinPreedit(flat), std::string("今日は良い天"));
        EXPECT_EQ(flat.charPos, 6);
        EXPECT_EQ(flat.preeditCursorByte, static_cast<int>(std::string("今日は良い天").size()));
    }

    // 5. mozc プロファイルでは β / γ + BS 1 発目が依然全ひらがな戻し（非削除）
    session.setProfile(mokz::KeymapProfile::Mozc);
    for (int spaces : {1, 2}) {
        session.reset();
        typeRaw("saishonobunsetsu");
        for (int i = 0; i < spaces; ++i) {
            (void)sendChecked(specialKey(mokz::KeyCode::Space));
        }
        auto back = sendChecked(specialKey(mokz::KeyCode::BackSpace));
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_EQ(back.mode, mokz::ImeMode::INPUTTING);
        EXPECT_FALSE(session.conversionPopupVisible());
        EXPECT_TRUE(back.committedText.empty());
        EXPECT_EQ(joinPreedit(back), std::string("さいしょのぶんせつ"));
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(Phase3UserDictTsvLoaderAndViterbiIntegration) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_p3_user_dict";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    EXPECT_TRUE(buildPhase3SyntheticModels(tmpDir));

    const auto userDir = tmpDir / "user";
    std::filesystem::create_directories(userDir, ec);
    const auto tsvPath = userDir / "user_dict.tsv";

    // BOM + コメント + 空行 + CRLF + 各種品詞 + 未知品詞 + 重複 + 不正行
    {
        std::string tsv = "\xEF\xBB\xBF";
        tsv += "# user dict comment\r\n";
        tsv += "\r\n";
        tsv += "もくず\tMokz\t固有名詞\r\n";
        tsv += "さへんてすと\tサ変試\tサ変名詞\r\n";
        tsv += "やまだ\t山田\t姓\r\n";
        tsv += "たろう\t太郎\t名\r\n";
        tsv += "おおさか\t大阪\t地名\r\n";
        tsv += "にじゅう\t20\t数詞\r\n";
        tsv += "でふぉると\t既定語\r\n";
        tsv += "みちひんし\t未知品詞語\t副詞\r\n";
        tsv += "もくず\tMokz\t名詞\r\n";         // 重複
        tsv += "tabなし不正行\r\n";             // タブ欠落
        tsv += "a\tb\tc\td\r\n";                // 4 列
        tsv += "\t空読み\t名詞\r\n";            // 空読み
        tsv += "あ\t\t名詞\r\n";                // 空表記
        tsv += "わるい\t\xFF\xFE\t名詞\r\n";    // 不正 UTF-8
        std::ofstream ofs(tsvPath, std::ios::binary | std::ios::trunc);
        ofs.write(tsv.data(), static_cast<std::streamsize>(tsv.size()));
    }

    // 品詞マップ検証
    EXPECT_EQ(mokz::UserDict::mapPosCategoryToId("名詞").value_or(0), uint16_t{1851u});
    EXPECT_EQ(mokz::UserDict::mapPosCategoryToId("サ変名詞").value_or(0), uint16_t{1841u});
    EXPECT_EQ(mokz::UserDict::mapPosCategoryToId("固有名詞").value_or(0), uint16_t{1920u});
    EXPECT_EQ(mokz::UserDict::mapPosCategoryToId("姓").value_or(0), uint16_t{1923u});
    EXPECT_EQ(mokz::UserDict::mapPosCategoryToId("名").value_or(0), uint16_t{1922u});
    EXPECT_EQ(mokz::UserDict::mapPosCategoryToId("地名").value_or(0), uint16_t{1924u});
    EXPECT_EQ(mokz::UserDict::mapPosCategoryToId("数").value_or(0), uint16_t{2044u});
    EXPECT_FALSE(mokz::UserDict::mapPosCategoryToId("副詞").has_value());

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(tmpDir, userDir));
    const auto warns = rt.loadUserDictFile(tsvPath);
    EXPECT_TRUE(warns.size() >= 6u);
    EXPECT_EQ(rt.userDict().size(), size_t{8});
    const auto udMokuzu = rt.userDict().getExact("もくず");
    EXPECT_FALSE(udMokuzu.empty());
    EXPECT_EQ(udMokuzu[0], std::string("Mokz"));
    const auto udUnknownPos = rt.userDict().getExact("みちひんし");
    EXPECT_FALSE(udUnknownPos.empty());
    EXPECT_EQ(udUnknownPos[0], std::string("未知品詞語"));

    // 1. 通常変換（Viterbi 注入）で "もくず" -> "Mokz" が勝つこと + 連文節 "もくずをつかう"
    mokz::MokzSession session(rt);
    for (char c : std::string("mokuzuwotsukau")) (void)session.handleKeyEvent(asciiKey(c));
    auto conv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(joinPreedit(conv).find("Mokz") != std::string::npos);

    // 2. α サジェストにも前方一致で出る
    session.reset();
    for (char c : std::string("moku")) (void)session.handleKeyEvent(asciiKey(c));
    auto sug = session.snapshot(true);
    EXPECT_TRUE(std::find(sug.candidates.items.begin(), sug.candidates.items.end(), "Mokz") !=
                sug.candidates.items.end());

    // 3. user_dict = false でファイル非破壊・メモリから除外 / true 復帰で再読込
    rt.setUserDictEnabled(false);
    EXPECT_TRUE(std::filesystem::exists(tsvPath, ec));
    EXPECT_EQ(rt.userDict().size(), size_t{0});
    session.reset();
    for (char c : std::string("mokuzu")) (void)session.handleKeyEvent(asciiKey(c));
    auto disabledConv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_TRUE(joinPreedit(disabledConv) != std::string("Mokz"));

    rt.setUserDictEnabled(true);
    EXPECT_EQ(rt.userDict().size(), size_t{8});

    // 4. learning = false 併用時も user_dict は有効、学習読込/書込のみ遮断
    rt.history().recordCommit("もくず", "学習語優先");
    rt.setLearningEnabled(false);
    EXPECT_TRUE(rt.history().getExact("もくず").empty());
    session.reset();
    for (char c : std::string("mokuzu")) (void)session.handleKeyEvent(asciiKey(c));
    auto comboConv = session.handleKeyEvent(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(joinPreedit(comboConv), std::string("Mokz"));
    EXPECT_TRUE(rt.history().getExact("もくず").empty());

    // 5. サイズ上限 (> 2 MiB) 防御
    {
        const auto hugePath = tmpDir / "huge_user_dict.tsv";
        std::ofstream ofs(hugePath, std::ios::binary | std::ios::trunc);
        std::string chunk(65536, '#');
        chunk.back() = '\n';
        for (size_t i = 0; i < 34u; ++i) ofs.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        ofs.close();
        mokz::UserDict ud;
        const auto hugeWarns = ud.loadFromFile(hugePath);
        EXPECT_FALSE(hugeWarns.empty());
        EXPECT_EQ(ud.size(), size_t{0});
    }

    // 6. 辞書なし（initHistoryOnly、学習履歴なしの一時ディレクトリ）でも user_dict が候補へ出ること
    {
        const auto histOnlyDir = tmpDir / "user_hist_only";
        std::filesystem::create_directories(histOnlyDir, ec);
        std::filesystem::copy_file(tsvPath, histOnlyDir / "user_dict.tsv",
                                   std::filesystem::copy_options::overwrite_existing, ec);
        auto histRt = std::make_unique<mokz::EngineRuntime>();
        histRt->initHistoryOnly(histOnlyDir);
        EXPECT_EQ(histRt->userDict().size(), size_t{8});
        mokz::MokzSession hs(*histRt);
        for (char c : std::string("mokuzu")) (void)hs.handleKeyEvent(asciiKey(c));
        auto hc = hs.handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(joinPreedit(hc), std::string("Mokz"));
    }

    // 7. 同一開始位置に 16 件超の前方一致エントリがある user_dict でも長い読みが切り詰められないこと（ud_idx[64]）
    {
        const auto manyDir = tmpDir / "user_many_prefix";
        std::filesystem::create_directories(manyDir, ec);
        {
            std::ofstream ofs(manyDir / "user_dict.tsv", std::ios::binary | std::ios::trunc);
            for (int i = 0; i < 20; ++i) {
                ofs << "て\t手候補" << i << "\t名詞\n";
            }
            ofs << "てすとご\tテスト語長\t名詞\n";
        }
        auto manyRt = std::make_unique<mokz::EngineRuntime>();
        EXPECT_TRUE(manyRt->init(tmpDir, manyDir));
        EXPECT_EQ(manyRt->userDict().size(), size_t{21});
        auto udSnap = manyRt->userDict().snapshot();
        EXPECT_TRUE(udSnap != nullptr && !udSnap->empty());
        const auto udView = udSnap->makeStage1View();
        mokz::EngineWorkspace ws;
        std::vector<std::string> cands;
        manyRt->stage1().decodeTopN(
            ws.stage1(), "てすとご", 16, cands, nullptr, nullptr, nullptr, nullptr, false, &udView);
        const bool foundLong =
            std::find(cands.begin(), cands.end(), std::string("テスト語長")) != cands.end();
        EXPECT_TRUE(foundLong);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(Phase3MsImeWouldConsumeMatchesHandleKeyEvent) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_p3_would_consume";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildPhase3SyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));

    const std::vector<mokz::KeyEvent> probes = {
        asciiKey('a'),
        asciiKey('A', mokz::KeyMod_Shift),
        asciiKey('z', mokz::KeyMod_Ctrl),
        asciiKey('n', mokz::KeyMod_Ctrl),
        asciiKey('d', mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Space),
        specialKey(mokz::KeyCode::Space, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::Enter),
        specialKey(mokz::KeyCode::Enter, mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Escape),
        specialKey(mokz::KeyCode::Escape, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::BackSpace),
        specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift),
        specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::Delete),
        specialKey(mokz::KeyCode::Delete, mokz::KeyMod_Ctrl),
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
        specialKey(mokz::KeyCode::Down, mokz::KeyMod_Ctrl),
        specialKey(mokz::KeyCode::PageUp),
        specialKey(mokz::KeyCode::PageDown),
        specialKey(mokz::KeyCode::Home),
        specialKey(mokz::KeyCode::End),
        specialKey(mokz::KeyCode::F7),
    };

    const std::vector<std::vector<mokz::KeyEvent>> setups = {
        {},
        {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a')},
        {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a'),
         specialKey(mokz::KeyCode::Space)}, // β
        {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a'),
         specialKey(mokz::KeyCode::Space), specialKey(mokz::KeyCode::Space)}, // γ
        {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a'),
         specialKey(mokz::KeyCode::Space), specialKey(mokz::KeyCode::BackSpace)}, // B2 flat edit ALPHA
        {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a'),
         specialKey(mokz::KeyCode::Space), specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift)}, // ε
        {asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'), asciiKey('h'), asciiKey('a'),
         asciiKey('i'), asciiKey('i'), asciiKey('t'), asciiKey('e'), asciiKey('n'), asciiKey('k'), asciiKey('i'),
         specialKey(mokz::KeyCode::Space), specialKey(mokz::KeyCode::Right),
         specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift),
         specialKey(mokz::KeyCode::BackSpace), specialKey(mokz::KeyCode::BackSpace)}, // 0-char waiting ε
        {asciiKey('a'), specialKey(mokz::KeyCode::Enter)}, // IDLE with lastCommit valid
    };

    for (const auto& setup : setups) {
        for (const auto& probe : probes) {
            mokz::MokzSession s(rt);
            s.setProfile(mokz::KeymapProfile::MsIme);
            for (const auto& ev : setup) (void)s.handleKeyEvent(ev);
            const bool pred = s.wouldConsume(probe);
            const auto act  = s.handleKeyEvent(probe);
            EXPECT_EQ(pred, act.consumed);
        }
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(V222CommitOnSegmentMoveGridColsSwitch) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_v222_commit_move";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildPhase3SyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));
    // "てんき" に 11 候補以上用意するため user_dict.tsv へ注入（gridCols >= 2 を生成）
    {
        const auto udPath = synthDir / "user" / "user_dict.tsv";
        std::filesystem::create_directories(udPath.parent_path(), ec);
        std::ofstream ofs(udPath, std::ios::binary | std::ios::trunc);
        for (int i = 1; i <= 12; ++i) {
            ofs << "てんき\t天気" << i << "\t名詞\n";
        }
    }
    EXPECT_TRUE(rt.loadUserDictFile(synthDir / "user" / "user_dict.tsv").empty());

    mokz::MokzSession session(rt, mokz::FrontendCapabilities::windowsTsfGrid());

    auto sendChecked = [&](const mokz::KeyEvent& ev) {
        const bool pred = session.wouldConsume(ev);
        auto out = session.handleKeyEvent(ev);
        EXPECT_EQ(out.consumed, pred);
        return out;
    };
    auto typeRaw = [&](std::string_view s) {
        for (char c : s) (void)sendChecked(asciiKey(c));
    };

    // 1. 既定 false では → / ← で左文節確定しない
    EXPECT_FALSE(session.commitOnSegmentMove());
    typeRaw("kyouhaiitenki");
    auto beta = sendChecked(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(beta.preeditSegments.size(), size_t{3});
    auto mvR = sendChecked(specialKey(mokz::KeyCode::Right));
    EXPECT_TRUE(mvR.committedText.empty());
    EXPECT_EQ(mvR.activeSegmentIndex, 1);
    auto mvL = sendChecked(specialKey(mokz::KeyCode::Left));
    EXPECT_TRUE(mvL.committedText.empty());
    EXPECT_EQ(mvL.activeSegmentIndex, 0);

    // 2. commit_on_segment_move = true (β): → で左文節確定＋前進、← / Home は no-op
    session.setCommitOnSegmentMove(true);
    session.reset();
    typeRaw("kyouhaiitenki");
    beta = sendChecked(specialKey(mokz::KeyCode::Space));
    EXPECT_EQ(beta.preeditSegments[0].text, std::string("今日は"));
    auto betaL = sendChecked(specialKey(mokz::KeyCode::Left));
    EXPECT_TRUE(betaL.committedText.empty());
    EXPECT_EQ(betaL.activeSegmentIndex, 0);
    EXPECT_EQ(joinPreedit(betaL), std::string("今日は良い天気"));
    auto betaCommit = sendChecked(specialKey(mokz::KeyCode::Right));
    EXPECT_EQ(betaCommit.committedText, std::string("今日は"));
    EXPECT_EQ(betaCommit.activeSegmentIndex, 0);
    EXPECT_EQ(joinPreedit(betaCommit), std::string("良い天気"));
    auto betaHome = sendChecked(specialKey(mokz::KeyCode::Home));
    EXPECT_TRUE(betaHome.committedText.empty());
    EXPECT_EQ(betaHome.activeSegmentIndex, 0);

    // 3. commit_on_segment_move = true (γ, gridCols == 1): → で左文節確定＋前進、← は no-op
    session.reset();
    typeRaw("kyouhaiitenki");
    (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
    auto g1 = sendChecked(specialKey(mokz::KeyCode::Space)); // γ (seg 0 "今日は": <= 9 件 -> gridCols == 1)
    EXPECT_TRUE(g1.candidates.visible);
    EXPECT_EQ(g1.candidates.gridCols, 1);
    EXPECT_EQ(session.currentGridCols(), 1);
    const std::string chosenSeg0 = g1.preeditSegments[0].text;
    auto g1L = sendChecked(specialKey(mokz::KeyCode::Left));
    EXPECT_TRUE(g1L.committedText.empty());
    EXPECT_EQ(g1L.activeSegmentIndex, 0);
    auto g1R = sendChecked(specialKey(mokz::KeyCode::Right));
    EXPECT_EQ(g1R.committedText, chosenSeg0);
    EXPECT_EQ(g1R.activeSegmentIndex, 0);
    EXPECT_EQ(joinPreedit(g1R), std::string("良い天気"));

    // 4. commit_on_segment_move = true (γ, gridCols >= 2): ← / → はグリッド内列移動継続＋端列クランプ（誤確定しない）
    session.reset();
    typeRaw("tenki");
    (void)sendChecked(specialKey(mokz::KeyCode::Space)); // β
    auto gMulti = sendChecked(specialKey(mokz::KeyCode::Space)); // γ
    EXPECT_TRUE(gMulti.candidates.visible);
    EXPECT_TRUE(gMulti.candidates.items.size() > size_t{9});
    // 2 ページ目 (selectedIndex >= 9) へ進めて gridCols >= 2 展開を発火
    for (int i = 0; i < 9; ++i) {
        gMulti = sendChecked(specialKey(mokz::KeyCode::Space));
    }
    const int expectedCols = mokz::computeCandidateGridCols(
        static_cast<int>(gMulti.candidates.items.size()),
        gMulti.candidates.selectedIndex,
        mokz::kDefaultCandidatePageSize,
        mokz::FrontendCapabilities::windowsTsfGrid(),
        gMulti.singleKanjiExpanded);
    EXPECT_TRUE(expectedCols >= 2);
    EXPECT_EQ(gMulti.candidates.gridCols, expectedCols);
    EXPECT_EQ(session.currentGridCols(), expectedCols);

    // 左列へ移動 -> そのまま左端列でも確定せず γ 維持
    const int idxBeforeLeft = gMulti.candidates.selectedIndex;
    auto colLeft = sendChecked(specialKey(mokz::KeyCode::Left));
    EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
    EXPECT_TRUE(colLeft.committedText.empty());
    EXPECT_TRUE(colLeft.candidates.selectedIndex < idxBeforeLeft);
    for (int i = 0; i < 4; ++i) {
        colLeft = sendChecked(specialKey(mokz::KeyCode::Left));
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        EXPECT_TRUE(colLeft.committedText.empty());
    }
    // 右端列まで移動 -> さらに → でも誤確定せず γ 維持
    auto colRight = colLeft;
    for (int i = 0; i < 4; ++i) {
        colRight = sendChecked(specialKey(mokz::KeyCode::Right));
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        EXPECT_TRUE(colRight.committedText.empty());
    }
    EXPECT_TRUE(colRight.candidates.selectedIndex > colLeft.candidates.selectedIndex);

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST(V222CtrlBackSpaceUndoAndInvalidation) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_v222_undo";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildPhase3SyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));

    for (mokz::KeymapProfile prof : {mokz::KeymapProfile::Mozc, mokz::KeymapProfile::MsIme}) {
        mokz::MokzSession session(rt);
        session.setProfile(prof);

        auto sendChecked = [&](const mokz::KeyEvent& ev) {
            const bool pred = session.wouldConsume(ev);
            auto out = session.handleKeyEvent(ev);
            EXPECT_EQ(out.consumed, pred);
            return out;
        };
        auto typeRaw = [&](std::string_view s) {
            for (char c : s) (void)sendChecked(asciiKey(c));
        };

        // 初期 IDLE では Ctrl+BackSpace は透過 (consumed = false)
        EXPECT_FALSE(session.canUndoLastCommit());
        auto noop0 = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl));
        EXPECT_FALSE(noop0.consumed);
        EXPECT_FALSE(noop0.undoCommit.active);

        // 1. ALPHA 確定 -> Undo で ALPHA 復元
        typeRaw("kyouha");
        auto alphaCommit = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(alphaCommit.committedText, std::string("きょうは"));
        EXPECT_TRUE(alphaCommit.canUndoLastCommit);
        EXPECT_TRUE(session.canUndoLastCommit());

        auto alphaUndo = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl));
        EXPECT_TRUE(alphaUndo.consumed);
        EXPECT_TRUE(alphaUndo.undoCommit.active);
        EXPECT_EQ(alphaUndo.undoCommit.expectedText, std::string("きょうは"));
        EXPECT_EQ(alphaUndo.undoCommit.utf8Chars, 4u);
        EXPECT_EQ(alphaUndo.undoCommit.utf16Units, 4u);
        EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
        EXPECT_EQ(joinPreedit(alphaUndo), std::string("きょうは"));
        EXPECT_FALSE(alphaUndo.canUndoLastCommit);

        // 単発なので連続 Undo は透過
        (void)sendChecked(specialKey(mokz::KeyCode::Escape));
        EXPECT_FALSE(sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl)).consumed);

        // 2. BETA 確定 -> Undo で BETA（文節分割＋focus 維持）復元
        typeRaw("kyouhaiitenki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        (void)sendChecked(specialKey(mokz::KeyCode::Right));
        auto betaCommit = sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_EQ(betaCommit.committedText, std::string("今日は良い天気"));
        EXPECT_TRUE(betaCommit.canUndoLastCommit);

        auto betaUndo = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl));
        EXPECT_TRUE(betaUndo.undoCommit.active);
        EXPECT_EQ(betaUndo.undoCommit.expectedText, std::string("今日は良い天気"));
        EXPECT_EQ(betaUndo.undoCommit.utf8Chars, 7u);
        EXPECT_EQ(betaUndo.undoCommit.utf16Units, 7u);
        EXPECT_EQ(session.state(), mokz::SessionState::BETA);
        EXPECT_EQ(betaUndo.activeSegmentIndex, 1);
        EXPECT_EQ(betaUndo.preeditSegments.size(), size_t{3});
        EXPECT_EQ(joinPreedit(betaUndo), std::string("今日は良い天気"));

        // 3. B2 フラット編集確定 (msime) -> Undo でも flatConvertedEdit_ 保持で復元
        if (prof == mokz::KeymapProfile::MsIme) {
            (void)sendChecked(specialKey(mokz::KeyCode::BackSpace)); // "今日は良い天"
            auto flatCommit = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_EQ(flatCommit.committedText, std::string("今日は良い天"));
            EXPECT_TRUE(flatCommit.canUndoLastCommit);
            auto flatUndo = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl));
            EXPECT_TRUE(flatUndo.undoCommit.active);
            EXPECT_EQ(flatUndo.undoCommit.expectedText, std::string("今日は良い天"));
            EXPECT_EQ(session.state(), mokz::SessionState::ALPHA);
            EXPECT_TRUE(session.isFlatConvertedEdit());
            EXPECT_EQ(joinPreedit(flatUndo), std::string("今日は良い天"));
        }

        // 4. 無効化チェック: 別キー・Ctrl+C/A/V/X・Alt+Left・Space・フォーカス喪失 (commitOnDeactivate)・reset・部分確定 (Ctrl+Down)
        for (const auto& invalidateEv : {
                 asciiKey('a'),
                 asciiKey('c', mokz::KeyMod_Ctrl),
                 asciiKey('a', mokz::KeyMod_Ctrl),
                 asciiKey('v', mokz::KeyMod_Ctrl),
                 asciiKey('x', mokz::KeyMod_Ctrl),
                 specialKey(mokz::KeyCode::Left),
                 specialKey(mokz::KeyCode::Left, mokz::KeyMod_Alt),
                 specialKey(mokz::KeyCode::Home),
                 specialKey(mokz::KeyCode::End),
                 specialKey(mokz::KeyCode::BackSpace),
                 specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl | mokz::KeyMod_Shift),
                 specialKey(mokz::KeyCode::Enter),
                 specialKey(mokz::KeyCode::Space),
             }) {
            session.reset();
            typeRaw("a");
            auto c = sendChecked(specialKey(mokz::KeyCode::Enter));
            EXPECT_TRUE(c.canUndoLastCommit);
            (void)sendChecked(invalidateEv);
            EXPECT_FALSE(session.canUndoLastCommit());
            if (session.state() == mokz::SessionState::IDLE) {
                auto u = sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl));
                EXPECT_FALSE(u.consumed);
                EXPECT_FALSE(u.undoCommit.active);
            }
        }

        session.reset();
        typeRaw("a");
        (void)sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(session.canUndoLastCommit());
        (void)session.commitOnDeactivate();
        EXPECT_FALSE(session.canUndoLastCommit());
        EXPECT_FALSE(sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl)).consumed);

        session.reset();
        typeRaw("a");
        (void)sendChecked(specialKey(mokz::KeyCode::Enter));
        EXPECT_TRUE(session.canUndoLastCommit());
        (void)session.reset();
        EXPECT_FALSE(session.canUndoLastCommit());
        EXPECT_FALSE(sendChecked(specialKey(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl)).consumed);

        // 部分確定 (Ctrl+Down) 後は単発 Undo がクリアされる
        session.reset();
        typeRaw("kyouhaiitenki");
        (void)sendChecked(specialKey(mokz::KeyCode::Space));
        auto partial = sendChecked(specialKey(mokz::KeyCode::Down, mokz::KeyMod_Ctrl));
        EXPECT_EQ(partial.committedText, std::string("今日は"));
        EXPECT_FALSE(partial.canUndoLastCommit);
        EXPECT_FALSE(session.canUndoLastCommit());
    }

    std::filesystem::remove_all(synthDir, ec);
}

// #62 (AUD-19 / AUD-20): JIS 変換/無変換・F9/F10 サイクル・Ctrl+H/M/G/U/I/O/P/T・mozc 限定 z 記号
MOKZ_TEST(Issue62_JisKeysFnCycleCtrlEmacsAndProfileZSymbols) {
    const auto synthDir = std::filesystem::temp_directory_path() / "mokz_test_issue62";
    std::error_code ec;
    std::filesystem::remove_all(synthDir, ec);
    EXPECT_TRUE(buildPhase3SyntheticModels(synthDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(synthDir, synthDir / "user"));

    auto makeSession = [&](mokz::KeymapProfile profile) {
        auto s = std::make_unique<mokz::MokzSession>(rt);
        s->setProfile(profile);
        return s;
    };
    auto typeRaw = [](mokz::MokzSession& s, std::string_view text) {
        mokz::SessionOutput out;
        for (char c : text) {
            out = s.handleKeyEvent(asciiKey(c));
        }
        return out;
    };
    auto ctrlChar = [](char c) {
        return mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_Ctrl, c};
    };

    // 1. IDLE では Convert / NonConvert / Ctrl+H/M/G/U/I/O/P/T すべて PassThrough
    for (mokz::KeymapProfile prof : {mokz::KeymapProfile::Mozc, mokz::KeymapProfile::MsIme}) {
        auto s = makeSession(prof);
        EXPECT_FALSE(s->wouldConsume(specialKey(mokz::KeyCode::Convert)));
        EXPECT_FALSE(s->wouldConsume(specialKey(mokz::KeyCode::NonConvert)));
        for (char c : std::string("hmguiopt")) {
            EXPECT_FALSE(s->wouldConsume(ctrlChar(c)));
        }
    }

    // 2. JIS 無変換サイクル (ひらがな -> 全角カナ -> 半角カナ -> ひらがな) と 変換キー
    {
        auto s = makeSession(mokz::KeymapProfile::Mozc);
        typeRaw(*s, "aiu");
        auto n1 = s->handleKeyEvent(specialKey(mokz::KeyCode::NonConvert));
        EXPECT_EQ(n1.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(n1), std::string("あいう"));
        auto n2 = s->handleKeyEvent(specialKey(mokz::KeyCode::NonConvert));
        EXPECT_EQ(joinPreedit(n2), std::string("アイウ"));
        auto n3 = s->handleKeyEvent(specialKey(mokz::KeyCode::NonConvert));
        EXPECT_EQ(joinPreedit(n3), std::string("ｱｲｳ"));
        auto n4 = s->handleKeyEvent(specialKey(mokz::KeyCode::NonConvert));
        EXPECT_EQ(joinPreedit(n4), std::string("あいう"));

        s->reset();
        typeRaw(*s, "aiu");
        auto cv = s->handleKeyEvent(specialKey(mokz::KeyCode::Convert));
        EXPECT_EQ(cv.mode, mokz::ImeMode::CONVERT_STAGE2);
    }

    // 3. F9 / F10 連打サイクル（Ctrl+P / Ctrl+T も同一経路でサイクル）
    {
        auto s = makeSession(mokz::KeymapProfile::Mozc);
        typeRaw(*s, "abc");
        EXPECT_EQ(joinPreedit(s->handleKeyEvent(specialKey(mokz::KeyCode::F9))), std::string("ａｂｃ"));
        EXPECT_EQ(joinPreedit(s->handleKeyEvent(specialKey(mokz::KeyCode::F9))), std::string("ＡＢＣ"));
        EXPECT_EQ(joinPreedit(s->handleKeyEvent(ctrlChar('p'))),                  std::string("Ａｂｃ"));
        EXPECT_EQ(joinPreedit(s->handleKeyEvent(specialKey(mokz::KeyCode::F9))), std::string("ａｂｃ"));

        s->reset();
        typeRaw(*s, "abc");
        EXPECT_EQ(joinPreedit(s->handleKeyEvent(specialKey(mokz::KeyCode::F10))), std::string("abc"));
        EXPECT_EQ(joinPreedit(s->handleKeyEvent(specialKey(mokz::KeyCode::F10))), std::string("ABC"));
        EXPECT_EQ(joinPreedit(s->handleKeyEvent(ctrlChar('t'))),                   std::string("Abc"));
        EXPECT_EQ(joinPreedit(s->handleKeyEvent(specialKey(mokz::KeyCode::F10))), std::string("abc"));
    }

    // 4. Ctrl+U/I/O = F6/F7/F8 および Ctrl+H/M/G (mozc vs msime)
    {
        auto mozc = makeSession(mokz::KeymapProfile::Mozc);
        typeRaw(*mozc, "aiu");
        EXPECT_EQ(joinPreedit(mozc->handleKeyEvent(ctrlChar('i'))), std::string("アイウ"));
        EXPECT_EQ(joinPreedit(mozc->handleKeyEvent(ctrlChar('o'))), std::string("ｱｲｳ"));
        EXPECT_EQ(joinPreedit(mozc->handleKeyEvent(ctrlChar('u'))), std::string("あいう"));
        // mozc BETA + Ctrl+H / Ctrl+G -> ALPHA
        EXPECT_EQ(mozc->handleKeyEvent(ctrlChar('h')).mode, mokz::ImeMode::INPUTTING);
        mozc->handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(mozc->handleKeyEvent(ctrlChar('g')).mode, mokz::ImeMode::INPUTTING);
        // mozc ALPHA + Ctrl+M -> Commit
        auto c = mozc->handleKeyEvent(ctrlChar('m'));
        EXPECT_EQ(c.committedText, std::string("あいう"));
        EXPECT_FALSE(c.hasComposition);

        // msime BETA + Ctrl+G -> EPSILON / ALPHA+Ctrl+H -> BackSpace
        auto ms = makeSession(mokz::KeymapProfile::MsIme);
        typeRaw(*ms, "aiu");
        EXPECT_EQ(joinPreedit(ms->handleKeyEvent(ctrlChar('h'))), std::string("あい"));
        ms->handleKeyEvent(specialKey(mokz::KeyCode::Space));
        EXPECT_EQ(ms->handleKeyEvent(ctrlChar('g')).mode, mokz::ImeMode::SEGMENT_EDITING);
        EXPECT_EQ(ms->handleKeyEvent(ctrlChar('g')).mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(ms->handleKeyEvent(ctrlChar('m')).committedText, std::string("あい"));
    }

    // 5. z 記号のプロファイル分離 (mozc: "…", msime: "z。")
    {
        auto mozc = makeSession(mokz::KeymapProfile::Mozc);
        EXPECT_EQ(joinPreedit(typeRaw(*mozc, "z.")), std::string("…"));

        auto ms = makeSession(mokz::KeymapProfile::MsIme);
        EXPECT_EQ(joinPreedit(typeRaw(*ms, "z.")), std::string("z。"));
    }

    std::filesystem::remove_all(synthDir, ec);
}

MOKZ_TEST_MAIN()
