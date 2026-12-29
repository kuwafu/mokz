#include "test_framework.hpp"

#include "key_translator.hpp"
#include "mokz/engine_runtime.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/session/mokz_session.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <marisa.h>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace mokz::ibus_fe;

std::filesystem::path findRepoFile(const char* rel) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path cur = fs::current_path(ec);
    for (int depth = 0; depth < 6; ++depth) {
        fs::path cand = cur / rel;
        if (fs::is_regular_file(cand, ec)) return cand;
        if (!cur.has_parent_path() || cur == cur.parent_path()) break;
        cur = cur.parent_path();
    }
    return {};
}

// CI / サンドボックス環境（/usr/share/fcitx5/mokz 未配置時）でも
// IBus E2E パイプラインを 100% 実実行するための軽量自己完結モデルを生成する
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
        {"は", "は", 376, 2200},
        {"か", "か", 371, 2200},
        {"する", "する", 633, 2500},
        {"でーた", "データ", 1851, 3500},
        {"がくしゅう", "学習", 1841, 3500},
        {"なっていない", "なっていない", 500, 2500},
        {"いっかつへんかん", "一括変換", 1851, 3000},
        {"このまま", "このまま", 1000, 2600},
        {"どういう", "どういう", 1000, 2600},
        {"じょうきょう", "状況", 1851, 3000},
        {"わたし", "私", 1851, 3000},
        {"にほんご", "日本語", 1851, 3500},
        {"かんじ", "漢字", 1851, 3200},
        {"かんじ", "感じ", 1851, 3400},
        {"かんじ", "幹事", 1851, 3600},
        {"ぎ", "ぎ", 1851, 7000},
        {"てゅ", "てゅ", 1851, 8000},
        {"も", "も", 284, 3000},
        {"あ", "あ", 1851, 6000},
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
    std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)),
                                std::istreambuf_iterator<char>());
    tif.close();
    std::filesystem::remove(triePath, ec);

    std::vector<uint32_t>            tokenOffsets(trie.size() + 1, 0);
    std::vector<hp_ime::WordToken>   tokens;
    std::string                      strPool;
    marisa::Agent                    ag;
    std::vector<std::vector<Entry>>  byId(trie.size());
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
    for (uint32_t r = 0; r < kPosDim; ++r) {
        posMatrix[static_cast<size_t>(r) * kPosDim + 0] = 0;
    }

    hp_ime::DictHeader dh{};
    std::memcpy(dh.magic, "MYIMEDIC", 8);
    dh.version                 = 1;
    dh.marisa_size             = static_cast<uint32_t>(trieBytes.size());
    dh.marisa_offset           = hp_ime::align64(sizeof(hp_ime::DictHeader));
    const uint64_t tokOff      = hp_ime::align64(dh.marisa_offset + dh.marisa_size);
    const uint64_t tokOffBytes = (static_cast<uint64_t>(trie.size()) + 1ULL) * sizeof(uint32_t);
    dh.token_table_offset      = hp_ime::align64(tokOff + tokOffBytes);
    dh.token_count             = static_cast<uint32_t>(tokens.size());
    dh.token_stride            = sizeof(hp_ime::WordToken);
    dh.string_pool_offset =
        hp_ime::align64(dh.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
    dh.string_pool_size   = static_cast<uint32_t>(strPool.size());
    dh.pos_count          = kPosDim;
    dh.pos_matrix_offset  = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);
    const uint64_t totalDictSize = dh.pos_matrix_offset + posMatrix.size() * sizeof(int16_t);

    std::vector<char> dictBuf(totalDictSize, 0);
    std::memcpy(dictBuf.data(), &dh, sizeof(dh));
    std::memcpy(dictBuf.data() + dh.marisa_offset, trieBytes.data(), trieBytes.size());
    std::memcpy(dictBuf.data() + tokOff, tokenOffsets.data(), tokOffBytes);
    std::memcpy(dictBuf.data() + dh.token_table_offset, tokens.data(),
                tokens.size() * sizeof(hp_ime::WordToken));
    std::memcpy(dictBuf.data() + dh.string_pool_offset, strPool.data(), strPool.size());
    std::memcpy(dictBuf.data() + dh.pos_matrix_offset, posMatrix.data(),
                posMatrix.size() * sizeof(int16_t));
    {
        std::ofstream ofs(dir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
    }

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
    {
        std::ofstream ofs(dir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }
    return true;
}

// IBus の process_key_event と同一のパイプラインをヘッドレスで再現する
struct IBusDispatchResult {
    bool                consumed = false;
    mokz::SessionOutput output;
};

IBusDispatchResult sendIBusKey(mokz::MokzSession& session,
                               std::uint32_t      keyval,
                               std::uint32_t      keycode = 0,
                               std::uint32_t      state   = 0) {
    IBusDispatchResult res;
    const mokz::KeyEvent ev = translateIBusKey(keyval, keycode, state);
    if (ev.code == mokz::KeyCode::Unknown) {
        res.consumed = false;
        return res;
    }
    const bool predicted = session.wouldConsume(ev);
    res.output           = session.handleKeyEvent(ev);
    EXPECT_EQ(predicted, res.output.consumed);
    EXPECT_EQ(session.dualBuffer().kanaText(), session.currentPreedit());
    EXPECT_EQ(session.dualBuffer().kanaCharCount(),
              mokz::KanaUtils::countUtf8Chars(session.currentPreedit()));
    res.consumed = res.output.consumed;
    return res;
}

IBusDispatchResult typeIBusAscii(mokz::MokzSession& session, std::string_view text) {
    IBusDispatchResult last;
    for (char c : text) {
        const std::uint32_t state = (c >= 'A' && c <= 'Z') ? kShiftMask : 0u;
        last = sendIBusKey(session, static_cast<std::uint32_t>(static_cast<unsigned char>(c)), 0, state);
        EXPECT_TRUE(last.consumed);
    }
    return last;
}

std::string joinPreedit(const mokz::SessionOutput& out) {
    std::string s;
    for (const auto& seg : out.preeditSegments) {
        s += seg.text;
    }
    return s;
}

struct TestRuntimeHolder {
    mokz::EngineRuntime   rt;
    std::filesystem::path syntheticDir;
    bool                  usingProductionModels = false;

    TestRuntimeHolder() {
        const auto sysDir = resolveSystemDataDir();
        if (rt.initEnginesOnly(sysDir)) {
            usingProductionModels = true;
        } else {
            syntheticDir = std::filesystem::temp_directory_path() / "mokz_test_ibus_models";
            (void)createSyntheticModels(syntheticDir);
            (void)rt.initEnginesOnly(syntheticDir);
        }

        // dict_tools 配下に第2〜6段でビルド済みの最新バイナリアセットをロード
        if (auto p = findRepoFile("dict_tools/en_dict.bin"); !p.empty()) {
            (void)rt.loadEnDict(p);
        }
        if (auto p = findRepoFile("dict_tools/bio_tagger.bin"); !p.empty()) {
            (void)rt.loadBioTagger(p);
        }
        if (auto p = findRepoFile("dict_tools/reranker_v2.bin"); !p.empty()) {
            (void)rt.loadRerankerV2(p);
        }
    }

    ~TestRuntimeHolder() {
        if (!syntheticDir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(syntheticDir, ec);
        }
    }
};

TestRuntimeHolder& sharedTestHolder() {
    static TestRuntimeHolder holder;
    return holder;
}

mokz::EngineRuntime& sharedTestRuntime() {
    return sharedTestHolder().rt;
}

} // namespace

MOKZ_TEST(IBusKeyTranslator_PrintableLettersAndShift) {
    // 小文字 a-z
    for (char c = 'a'; c <= 'z'; ++c) {
        const auto ev = translateIBusKey(static_cast<std::uint32_t>(c), 0, 0);
        EXPECT_EQ(ev.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(ev.ascii, c);
        EXPECT_EQ(ev.modifiers, mokz::KeyMod_None);
    }

    // 大文字 A-Z + Shift
    for (char c = 'A'; c <= 'Z'; ++c) {
        const auto ev = translateIBusKey(static_cast<std::uint32_t>(c), 0, kShiftMask);
        EXPECT_EQ(ev.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(ev.ascii, c);
        EXPECT_TRUE(ev.hasShift());
        EXPECT_FALSE(ev.hasCtrl());
        EXPECT_FALSE(ev.hasAlt());
    }

    // CapsLock 等で Shift なし大文字 keyval が届いた場合も大文字保持
    {
        const auto ev = translateIBusKey('N', 0, kLockMask);
        EXPECT_EQ(ev.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(ev.ascii, 'N');
        EXPECT_FALSE(ev.hasShift());
    }

    // Shift + 小文字 keyval（XKB 差異）も Shift フラグ保持
    {
        const auto ev = translateIBusKey('g', 0, kShiftMask);
        EXPECT_EQ(ev.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(ev.ascii, 'g');
        EXPECT_TRUE(ev.hasShift());
    }
}

MOKZ_TEST(IBusKeyTranslator_SymbolsDigitsAndSpecialKeys) {
    // 記号キー（長音 '-'、英語連結 '.' '/' '_' 等）
    const std::string_view symbols = "-.,/_():'\"@#!?+*=<>[]{}~`\\|;$%^&";
    for (char c : symbols) {
        const auto ev = translateIBusKey(static_cast<std::uint32_t>(static_cast<unsigned char>(c)), 0, 0);
        EXPECT_EQ(ev.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(ev.ascii, c);
    }

    // 数字キー 0..9 & テンキー KP_0..KP_9
    for (int d = 0; d <= 9; ++d) {
        const char expected = static_cast<char>('0' + d);
        const auto evMain   = translateIBusKey(static_cast<std::uint32_t>(expected), 0, 0);
        EXPECT_EQ(evMain.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(evMain.ascii, expected);

        const auto evKp = translateIBusKey(kKeyKP0 + static_cast<std::uint32_t>(d), 0, 0);
        EXPECT_EQ(evKp.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(evKp.ascii, expected);
    }

    // 制御キー・ファンクションキー
    EXPECT_EQ(translateIBusKey(kKeySpace, 0, 0).code, mokz::KeyCode::Space);
    EXPECT_EQ(translateIBusKey(kKeyKPSpace, 0, 0).code, mokz::KeyCode::Space);
    EXPECT_EQ(translateIBusKey(kKeyReturn, 0, 0).code, mokz::KeyCode::Enter);
    EXPECT_EQ(translateIBusKey(kKeyKPEnter, 0, 0).code, mokz::KeyCode::Enter);
    EXPECT_EQ(translateIBusKey(kKeyBackSpace, 0, 0).code, mokz::KeyCode::BackSpace);
    EXPECT_EQ(translateIBusKey(kKeyDelete, 0, 0).code, mokz::KeyCode::Delete);
    EXPECT_EQ(translateIBusKey(kKeyKPDelete, 0, 0).code, mokz::KeyCode::Delete);
    EXPECT_EQ(translateIBusKey(kKeyEscape, 0, 0).code, mokz::KeyCode::Escape);
    EXPECT_EQ(translateIBusKey(kKeyTab, 0, 0).code, mokz::KeyCode::Tab);

    {
        const auto evShiftTab = translateIBusKey(kKeyISOLeftTab, 0, kShiftMask);
        EXPECT_EQ(evShiftTab.code, mokz::KeyCode::Tab);
        EXPECT_TRUE(evShiftTab.hasShift());
    }

    EXPECT_EQ(translateIBusKey(kKeyLeft, 0, 0).code, mokz::KeyCode::Left);
    EXPECT_EQ(translateIBusKey(kKeyRight, 0, 0).code, mokz::KeyCode::Right);
    EXPECT_EQ(translateIBusKey(kKeyUp, 0, 0).code, mokz::KeyCode::Up);
    EXPECT_EQ(translateIBusKey(kKeyDown, 0, 0).code, mokz::KeyCode::Down);
    EXPECT_EQ(translateIBusKey(kKeyPageUp, 0, 0).code, mokz::KeyCode::PageUp);
    EXPECT_EQ(translateIBusKey(kKeyKPPageUp, 0, 0).code, mokz::KeyCode::PageUp);
    EXPECT_EQ(translateIBusKey(kKeyPageDown, 0, 0).code, mokz::KeyCode::PageDown);
    EXPECT_EQ(translateIBusKey(kKeyKPPageDown, 0, 0).code, mokz::KeyCode::PageDown);

    EXPECT_EQ(translateIBusKey(kKeyF6, 0, 0).code, mokz::KeyCode::F6);
    EXPECT_EQ(translateIBusKey(kKeyF7, 0, 0).code, mokz::KeyCode::F7);
    EXPECT_EQ(translateIBusKey(kKeyF8, 0, 0).code, mokz::KeyCode::F8);
    EXPECT_EQ(translateIBusKey(kKeyF9, 0, 0).code, mokz::KeyCode::F9);
    EXPECT_EQ(translateIBusKey(kKeyF10, 0, 0).code, mokz::KeyCode::F10);

    // テンキー記号
    EXPECT_EQ(translateIBusKey(kKeyKPSubtract, 0, 0).ascii, '-');
    EXPECT_EQ(translateIBusKey(kKeyKPDecimal, 0, 0).ascii, '.');
    EXPECT_EQ(translateIBusKey(kKeyKPDivide, 0, 0).ascii, '/');

    // Issue #14 パリティ: Tab 同時押し中の 1..9 / KP_1..KP_9 に KeyMod_Tab 付与（単体数字・0・Shift 併用は非付与）
    {
        const auto evBare1 = translateIBusKey('1', 0, 0, false);
        EXPECT_FALSE(evBare1.hasTab());

        const auto evTab1 = translateIBusKey('1', 0, 0, true);
        EXPECT_EQ(evTab1.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(evTab1.ascii, '1');
        EXPECT_TRUE(evTab1.hasTab());

        const auto evTabKp9 = translateIBusKey(kKeyKP9, 0, 0, true);
        EXPECT_EQ(evTabKp9.ascii, '9');
        EXPECT_TRUE(evTabKp9.hasTab());

        const auto evTab0 = translateIBusKey('0', 0, 0, true);
        EXPECT_FALSE(evTab0.hasTab());

        const auto evTabShift1 = translateIBusKey('1', 0, kShiftMask, true);
        EXPECT_FALSE(evTabShift1.hasTab());
    }
}

MOKZ_TEST(IBusKeyTranslator_ReleaseModifiersAndPassthrough) {
    // IBUS_RELEASE_MASK はすべて非消費 (KeyCode::Unknown)
    EXPECT_EQ(translateIBusKey('a', 0, kReleaseMask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey('A', 0, kShiftMask | kReleaseMask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(kKeySpace, 0, kReleaseMask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(kKeyReturn, 0, kReleaseMask).code, mokz::KeyCode::Unknown);

    // Super (Mod4) / Hyper (Mod3 / HyperMask) / Meta はすべて透過
    EXPECT_EQ(translateIBusKey(kKeySpace, 0, kMod4Mask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey('a', 0, kSuperMask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(kKeyTab, 0, kHyperMask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey('a', 0, kMod3Mask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(kKeyTab, 0, kMod3Mask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey('a', 0, kMetaMask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(kKeySpace, 0, kMetaMask).code, mokz::KeyCode::Unknown);

    // IME 切替トグル・純粋修飾キーは非消費（Home/End は Phase 2 で KeyCode::Home/End として正式対応）
    EXPECT_EQ(translateIBusKey(kKeyZenkakuHankaku, 0, 0).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(kKeyKanji, 0, 0).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(kKeyMuhenkan, 0, 0).code, mokz::KeyCode::NonConvert);
    EXPECT_EQ(translateIBusKey(kKeyHenkan, 0, 0).code, mokz::KeyCode::Convert);
    EXPECT_EQ(translateIBusKey(kKeyEisuToggle, 0, 0).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(kKeyHome, 0, 0).code, mokz::KeyCode::Home);
    EXPECT_EQ(translateIBusKey(kKeyEnd, 0, 0).code, mokz::KeyCode::End);
    EXPECT_EQ(translateIBusKey(0xffe1u /* Shift_L */, 0, kShiftMask).code, mokz::KeyCode::Unknown);
    EXPECT_EQ(translateIBusKey(0xffe3u /* Control_L */, 0, kControlMask).code, mokz::KeyCode::Unknown);

    // Ctrl+C / Ctrl+V / Alt+` は修飾キー付きで変換され、MokzSession 側で確実に透過される
    mokz::EngineRuntime rt;
    mokz::MokzSession   session(rt);

    const auto evCtrlC = translateIBusKey('c', 0, kControlMask);
    EXPECT_EQ(evCtrlC.code, mokz::KeyCode::PrintableAscii);
    EXPECT_EQ(evCtrlC.ascii, 'c');
    EXPECT_TRUE(evCtrlC.hasCtrl());

    // 未入力中も入力中も Ctrl+C / Ctrl+V / Alt+a は非消費
    EXPECT_FALSE(sendIBusKey(session, 'c', 0, kControlMask).consumed);
    EXPECT_FALSE(sendIBusKey(session, 'v', 0, kControlMask).consumed);
    EXPECT_FALSE(sendIBusKey(session, '`', 0, kMod1Mask).consumed);

    (void)typeIBusAscii(session, "nihon");
    EXPECT_TRUE(session.hasComposition());
    EXPECT_FALSE(sendIBusKey(session, 'c', 0, kControlMask).consumed);
    EXPECT_FALSE(sendIBusKey(session, 'v', 0, kControlMask).consumed);
    EXPECT_FALSE(sendIBusKey(session, 'a', 0, kControlMask).consumed);
    EXPECT_FALSE(sendIBusKey(session, 'f', 0, kMod1Mask).consumed);
    EXPECT_FALSE(sendIBusKey(session, kKeySpace, 0, kMod4Mask).consumed);
    EXPECT_FALSE(sendIBusKey(session, 'a', 0, kReleaseMask).consumed);
}

MOKZ_TEST(IBusPreeditLayout_Utf8CharIndicesAndHighlight) {
    // 入力中: カーソルが文中にあっても UTF-8 バイト位置ではなく UTF-8 文字位置へ正確に変換される
    {
        mokz::SessionOutput out;
        out.mode              = mokz::ImeMode::INPUTTING;
        out.hasComposition    = true;
        out.preeditSegments   = {{"あいう", mokz::PreeditStyle::Underline}};
        out.preeditCursorByte = 6; // "あい" (6 bytes = 2 UTF-8 chars)

        const PreeditLayout layout = buildPreeditLayout(out);
        EXPECT_EQ(layout.text, std::string("あいう"));
        EXPECT_EQ(layout.totalChars, 3u);
        EXPECT_EQ(layout.cursorChar, 2u);
        EXPECT_TRUE(layout.showCaret);
        EXPECT_EQ(layout.spans.size(), 1u);
        EXPECT_EQ(layout.spans[0].startChar, 0u);
        EXPECT_EQ(layout.spans[0].endChar, 3u);
        EXPECT_EQ(layout.spans[0].style, mokz::PreeditStyle::Underline);
    }

    // 状態 β (一括変換・候補窓非表示):
    // 縦棒キャレット表示 (showCaret == true)、コンポジション全体末尾 (totalChars == 9)、フォーカス文節のみ Highlight
    {
        mokz::SessionOutput out;
        out.mode               = mokz::ImeMode::CONVERT_STAGE2;
        out.hasComposition     = true;
        out.candidates.visible = false;
        out.preeditCursorByte  = 6; // 途中バイトが渡されても状態 β では全体末尾へ統一
        out.preeditSegments    = {
            {"GitHub", mokz::PreeditStyle::Highlight},
            {"に", mokz::PreeditStyle::Underline},
            {"登録", mokz::PreeditStyle::Underline},
        };

        const PreeditLayout layout = buildPreeditLayout(out);
        EXPECT_EQ(layout.text, std::string("GitHubに登録"));
        EXPECT_EQ(layout.totalChars, 9u);
        EXPECT_TRUE(layout.showCaret);
        EXPECT_EQ(layout.cursorChar, 9u);
        EXPECT_EQ(layout.spans.size(), 3u);
        EXPECT_EQ(layout.spans[0].style, mokz::PreeditStyle::Highlight);
        EXPECT_EQ(layout.spans[1].style, mokz::PreeditStyle::Underline);
        EXPECT_EQ(layout.spans[2].style, mokz::PreeditStyle::Underline);
    }

    // 状態 γ (個別変換・候補窓表示):
    // 候補窓表示中もコンポジション全体末尾 (totalChars == 9) へ縦棒キャレットを配置し、フォーカス文節のみ Highlight スパンを返すこと
    {
        mokz::SessionOutput out;
        out.mode               = mokz::ImeMode::CONVERT_STAGE2;
        out.hasComposition     = true;
        out.candidates.visible = true;
        out.candidates.items   = {"GitHub", "ぎてゅb"};
        out.preeditCursorByte  = 3; // 途中バイトが渡されても状態 γ では全体末尾へ統一
        out.preeditSegments    = {
            {"GitHub", mokz::PreeditStyle::Highlight},
            {"に", mokz::PreeditStyle::Underline},
            {"登録", mokz::PreeditStyle::Underline},
        };

        const PreeditLayout layout = buildPreeditLayout(out);
        EXPECT_EQ(layout.text, std::string("GitHubに登録"));
        EXPECT_EQ(layout.totalChars, 9u);
        EXPECT_TRUE(layout.showCaret);
        EXPECT_EQ(layout.cursorChar, 9u);
        EXPECT_EQ(layout.spans.size(), 3u);
        EXPECT_EQ(layout.spans[0].startChar, 0u);
        EXPECT_EQ(layout.spans[0].endChar, 6u);
        EXPECT_EQ(layout.spans[0].style, mokz::PreeditStyle::Highlight);
        EXPECT_EQ(layout.spans[1].startChar, 6u);
        EXPECT_EQ(layout.spans[1].endChar, 7u);
        EXPECT_EQ(layout.spans[1].style, mokz::PreeditStyle::Underline);
        EXPECT_EQ(layout.spans[2].startChar, 7u);
        EXPECT_EQ(layout.spans[2].endChar, 9u);
        EXPECT_EQ(layout.spans[2].style, mokz::PreeditStyle::Underline);
    }
}

MOKZ_TEST(IBusE2E_JapaneseConversionPipeline) {
    mokz::EngineRuntime& rt = sharedTestRuntime();
    EXPECT_TRUE(rt.enginesReady());

    auto convertAndCommit = [&](std::string_view romaji) -> std::string {
        mokz::MokzSession session(rt);
        (void)typeIBusAscii(session, romaji);
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(conv.consumed);
        const std::string preview = joinPreedit(conv.output);
        const auto        commit  = sendIBusKey(session, kKeyReturn);
        EXPECT_TRUE(commit.consumed);
        EXPECT_EQ(commit.output.committedText, preview);
        EXPECT_FALSE(session.hasComposition());
        return commit.output.committedText;
    };

    // de-ta -> データ（日本語モード中の '-' -> 'ー' 変換を含む）
    {
        mokz::MokzSession session(rt);
        (void)typeIBusAscii(session, "de-ta");
        EXPECT_EQ(session.currentPreedit(), std::string("でーた"));
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(conv.consumed);
        EXPECT_EQ(joinPreedit(conv.output), std::string("データ"));
    }

    // gakushuu -> 1 位「学習」
    EXPECT_EQ(convertAndCommit("gakushuu"), std::string("学習"));

    // natteinai -> なっていない
    EXPECT_EQ(convertAndCommit("natteinai"), std::string("なっていない"));

    // ikkatuhenkandekonomamadouiuzyoukyouka -> 破綻せず日本語変換されること
    {
        mokz::MokzSession session(rt);
        (void)typeIBusAscii(session, "ikkatuhenkandekonomamadouiuzyoukyouka");
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(conv.consumed);
        const std::string converted = joinPreedit(conv.output);
        EXPECT_FALSE(converted.empty());
        EXPECT_TRUE(converted.find("一括変換") != std::string::npos);
        EXPECT_TRUE(converted.find("状況") != std::string::npos);
        std::cout << "  [INFO] ikkatuhenkandekonomamadouiuzyoukyouka -> " << converted << "\n";
    }
}

MOKZ_TEST(IBusE2E_MixedEnglishAndUxLayer) {
    mokz::EngineRuntime& rt = sharedTestRuntime();
    EXPECT_TRUE(rt.enginesReady());

    // 1. githubni -> GitHubに
    {
        mokz::MokzSession session(rt);
        const auto typed = typeIBusAscii(session, "githubni");
        EXPECT_EQ(joinPreedit(typed.output), std::string("GitHubに"));
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(conv.consumed);
        EXPECT_EQ(joinPreedit(conv.output), std::string("GitHubに"));
        const auto commit = sendIBusKey(session, kKeyReturn);
        EXPECT_TRUE(commit.consumed);
        EXPECT_EQ(commit.output.committedText, std::string("GitHubに"));
    }

    // 2. Issue #24: github + Space -> 半角スペース即確定せず α -> β (CONVERT_STAGE2) へ遷移し Enter で "GitHub" 確定
    {
        mokz::MokzSession session(rt);
        const auto typed = typeIBusAscii(session, "github");
        EXPECT_EQ(joinPreedit(typed.output), std::string("GitHub"));
        const auto sp = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(sp.consumed);
        EXPECT_EQ(sp.output.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(sp.output.committedText.empty());
        EXPECT_TRUE(sp.output.hasComposition);
        EXPECT_FALSE(sp.output.candidates.visible);
        EXPECT_EQ(joinPreedit(sp.output), std::string("GitHub"));

        const auto commit = sendIBusKey(session, kKeyReturn);
        EXPECT_TRUE(commit.consumed);
        EXPECT_EQ(commit.output.committedText, std::string("GitHub"));
        EXPECT_FALSE(commit.output.hasComposition);
        EXPECT_FALSE(session.hasComposition());
    }

    // 3. NAT / Shift+大文字 判定:
    //    - NATwo (Shift+N,A,T + wo) -> tempAsciiMode_ から自動境界分離で「NATを」
    //    - GitHubwo (Shift+G..H.. + wo) -> tempAsciiMode_ から自動境界分離で「GitHubを」
    //    - NATde の IBus キー列を DualInputBuffer 経由で Stage1/Viterbi 変換 ->「NATで」
    {
        mokz::MokzSession session(rt);
        (void)typeIBusAscii(session, "NATwo");
        EXPECT_FALSE(session.tempAsciiMode());
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(conv.consumed);
        EXPECT_EQ(joinPreedit(conv.output), std::string("NATを"));
    }
    {
        mokz::MokzSession session(rt);
        (void)typeIBusAscii(session, "GitHubwo");
        EXPECT_FALSE(session.tempAsciiMode());
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(conv.consumed);
        EXPECT_EQ(joinPreedit(conv.output), std::string("GitHubを"));
    }
    {
        // translateIBusKey で Shift+大文字 keyval を保持し、Viterbi/Stage1 で NATde -> NATで
        mokz::RomajiConverter conv;
        mokz::DualInputBuffer dual;
        std::string           kana;
        for (char c : std::string_view("NATde")) {
            const std::uint32_t st = (c >= 'A' && c <= 'Z') ? kShiftMask : 0u;
            const auto ev = translateIBusKey(static_cast<std::uint32_t>(c), 0, st);
            EXPECT_EQ(ev.code, mokz::KeyCode::PrintableAscii);
            EXPECT_EQ(ev.ascii, c);
            auto r = conv.feedWithUnits(ev.ascii);
            if (!r.units.empty()) {
                dual.insertUnitsAt(static_cast<int>(dual.kanaCharCount()), r.units);
                for (const auto& u : r.units) kana += u.kana;
            }
        }
        auto fl = conv.flushWithUnits();
        if (!fl.empty()) {
            dual.insertUnitsAt(static_cast<int>(dual.kanaCharCount()), fl);
            for (const auto& u : fl) kana += u.kana;
        }
        mokz::EngineWorkspace ws;
        const auto view = dual.view("", "");
        const auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, kana, {}, &view, nullptr);
        std::string merged;
        for (const auto& s : segs) merged += s.word;
        EXPECT_EQ(merged, std::string("NATで"));
    }

    // 4. mokzni (OOV BIO Tagger) -> mokzに
    {
        mokz::MokzSession session(rt);
        (void)typeIBusAscii(session, "mokzni");
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(conv.consumed);
        EXPECT_EQ(joinPreedit(conv.output), std::string("mokzに"));
    }

    // 5. 英語コンテキスト中の記号連結 ('.' / '_' / '/') が壊れず届き、Issue #24 で Space は α -> β 遷移すること
    {
        mokz::MokzSession session(rt);
        const auto typed = typeIBusAscii(session, "main.cpp");
        EXPECT_EQ(joinPreedit(typed.output), std::string("main.cpp"));
        const auto sp = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(sp.consumed);
        EXPECT_EQ(sp.output.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_TRUE(sp.output.committedText.empty());
        EXPECT_TRUE(sp.output.hasComposition);
        EXPECT_EQ(joinPreedit(sp.output), std::string("main.cpp"));

        const auto commit = sendIBusKey(session, kKeyReturn);
        EXPECT_TRUE(commit.consumed);
        EXPECT_EQ(commit.output.committedText, std::string("main.cpp"));
    }
    {
        mokz::MokzSession session(rt);
        const auto typed = typeIBusAscii(session, "mokz_core");
        EXPECT_EQ(joinPreedit(typed.output), std::string("mokz_core"));
    }
    // 6. Issue #24: IBus 経路でも途中タイポ子音混入で先行ひらがながローマ字へ巻き戻らないこと
    {
        mokz::MokzSession session(rt);
        const auto typed = typeIBusAscii(session, "kyouhagtesuto");
        EXPECT_EQ(typed.output.mode, mokz::ImeMode::INPUTTING);
        EXPECT_EQ(joinPreedit(typed.output), std::string("きょうはgてすと"));
    }
}

MOKZ_TEST(IBusE2E_FocusOutAndResetIsolation) {
    mokz::EngineRuntime& rt = sharedTestRuntime();
    EXPECT_TRUE(rt.enginesReady());

    // focus_out (commitOnDeactivate) で未確定文字と左文脈が完全クリアされ次回入力へ漏れないこと
    {
        mokz::MokzSession session(rt);
        // 1 文確定して左文脈を積む
        (void)typeIBusAscii(session, "watashiha");
        (void)sendIBusKey(session, kKeySpace);
        (void)sendIBusKey(session, kKeyReturn);
        EXPECT_FALSE(session.leftContext().empty());

        // 未確定文字を入力途中で focus_out
        (void)typeIBusAscii(session, "nihon");
        EXPECT_TRUE(session.hasComposition());
        const auto deactivated = session.commitOnDeactivate();
        EXPECT_FALSE(deactivated.committedText.empty());
        EXPECT_FALSE(session.hasComposition());
        EXPECT_TRUE(session.leftContext().empty());

        // 次回入力に前回の未確定文字・左文脈が一切混入しない
        const auto next = typeIBusAscii(session, "de-ta");
        EXPECT_EQ(joinPreedit(next.output), std::string("でーた"));
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_EQ(joinPreedit(conv.output), std::string("データ"));
    }

    // reset で未確定文字・左文脈が確定なしに完全破棄されること
    {
        mokz::MokzSession session(rt);
        (void)typeIBusAscii(session, "gakushuu");
        (void)sendIBusKey(session, kKeySpace);
        (void)sendIBusKey(session, kKeyReturn);
        EXPECT_FALSE(session.leftContext().empty());

        (void)typeIBusAscii(session, "github");
        EXPECT_TRUE(session.hasComposition());
        const auto resetOut = session.reset();
        EXPECT_TRUE(resetOut.committedText.empty());
        EXPECT_FALSE(resetOut.hasComposition);
        EXPECT_FALSE(session.hasComposition());
        EXPECT_TRUE(session.leftContext().empty());

        const auto next = typeIBusAscii(session, "gakushuu");
        EXPECT_EQ(joinPreedit(next.output), std::string("がくしゅう"));
        const auto conv = sendIBusKey(session, kKeySpace);
        EXPECT_EQ(joinPreedit(conv.output), std::string("学習"));
    }
}

MOKZ_TEST(IBusE2E_MultiSessionSingletonIndependence) {
    mokz::EngineRuntime& rt = sharedTestRuntime();
    EXPECT_TRUE(rt.enginesReady());

    // 単一 EngineRuntime を 2 つの独立した MokzSession（別ウィンドウ相当）で共有
    mokz::MokzSession sessionA(rt);
    mokz::MokzSession sessionB(rt);

    // 交互に IBus キーを投入しても互いのプレエディット・モード・候補・左文脈が完全に独立
    (void)typeIBusAscii(sessionA, "git");
    (void)typeIBusAscii(sessionB, "de-");
    EXPECT_EQ(sessionA.currentPreedit(), std::string("ぎ"));
    EXPECT_EQ(sessionB.currentPreedit(), std::string("でー"));

    (void)typeIBusAscii(sessionA, "hubni");
    (void)typeIBusAscii(sessionB, "ta");

    const auto convA = sendIBusKey(sessionA, kKeySpace);
    EXPECT_TRUE(convA.consumed);
    EXPECT_EQ(joinPreedit(convA.output), std::string("GitHubに"));
    EXPECT_EQ(sessionB.mode(), mokz::ImeMode::INPUTTING);
    EXPECT_EQ(sessionB.currentPreedit(), std::string("でーた"));

    // sessionA を確定しても sessionB に一切影響しない
    const auto commitA = sendIBusKey(sessionA, kKeyReturn);
    EXPECT_EQ(commitA.output.committedText, std::string("GitHubに"));
    EXPECT_FALSE(sessionA.hasComposition());
    EXPECT_FALSE(sessionA.leftContext().empty());
    EXPECT_TRUE(sessionB.hasComposition());
    EXPECT_TRUE(sessionB.leftContext().empty());

    // sessionB を変換（β）・候補窓展開（γ）・候補クリック選択（selectCandidate）しても sessionA に影響しない
    const auto convB = sendIBusKey(sessionB, kKeySpace);
    EXPECT_TRUE(convB.consumed);
    EXPECT_EQ(joinPreedit(convB.output), std::string("データ"));
    const auto gammaB = sendIBusKey(sessionB, kKeySpace);
    EXPECT_TRUE(gammaB.consumed);
    EXPECT_TRUE(gammaB.output.candidates.visible);
    const auto clickedB = sessionB.selectCandidate(0);
    EXPECT_TRUE(clickedB.consumed);
    EXPECT_EQ(clickedB.committedText, std::string("データ"));
    EXPECT_FALSE(sessionB.hasComposition());
    EXPECT_FALSE(sessionA.leftContext().empty());
}

MOKZ_TEST(IBusE2E_CandidateNavigationAndDataDirResolution) {
    // MOKZ_DATA_DIR による探索パス解決を検証
    const auto& holder = sharedTestHolder();
    if (!holder.syntheticDir.empty()) {
        const char* prevEnv = std::getenv("MOKZ_DATA_DIR");
        std::string saved   = prevEnv ? prevEnv : "";
        ::setenv("MOKZ_DATA_DIR", holder.syntheticDir.c_str(), 1);
        EXPECT_EQ(resolveSystemDataDir(), holder.syntheticDir);
        if (prevEnv) {
            ::setenv("MOKZ_DATA_DIR", saved.c_str(), 1);
        } else {
            ::unsetenv("MOKZ_DATA_DIR");
        }
    } else {
        EXPECT_FALSE(resolveSystemDataDir().empty());
    }

    mokz::EngineRuntime& rt = sharedTestRuntime();
    EXPECT_TRUE(rt.enginesReady());

    mokz::MokzSession session(rt);
    (void)typeIBusAscii(session, "kanji");
    const auto conv = sendIBusKey(session, kKeySpace);
    EXPECT_TRUE(conv.consumed);
    EXPECT_EQ(conv.output.mode, mokz::ImeMode::CONVERT_STAGE2);

    // Down / Up / PageDown / PageUp / Escape の一連の操作が wouldConsume と完全一致
    const auto down = sendIBusKey(session, kKeyDown);
    EXPECT_TRUE(down.consumed);
    EXPECT_TRUE(down.output.candidates.visible);
    const int afterDown = down.output.candidates.selectedIndex;

    const auto up = sendIBusKey(session, kKeyUp);
    EXPECT_TRUE(up.consumed);
    if (down.output.candidates.items.size() > 1) {
        EXPECT_TRUE(afterDown != up.output.candidates.selectedIndex);
    }

    const auto pgDown = sendIBusKey(session, kKeyPageDown);
    EXPECT_TRUE(pgDown.consumed);
    const auto pgUp = sendIBusKey(session, kKeyPageUp);
    EXPECT_TRUE(pgUp.consumed);

    // Escape でキャンセル → 入力中へ戻る
    const auto esc1 = sendIBusKey(session, kKeyEscape);
    EXPECT_TRUE(esc1.consumed);

    // Issue #23: IBus 経路での JSIME IDLE 単体 Space（全角 "\u3000"）と Shift + Space（半角 " "）の出し分け
    session.reset();
    const auto spFull = sendIBusKey(session, kKeySpace, 0u, 0u);
    EXPECT_TRUE(spFull.consumed);
    EXPECT_EQ(spFull.output.committedText, std::string("\xE3\x80\x80"));
    EXPECT_FALSE(spFull.output.hasComposition);

    const auto spHalf = sendIBusKey(session, kKeySpace, 0u, kShiftMask);
    EXPECT_TRUE(spHalf.consumed);
    EXPECT_EQ(spHalf.output.committedText, std::string(" "));
    EXPECT_FALSE(spHalf.output.hasComposition);

    // IBus 経路での α ⇄ β ⇄ γ → Δ 遷移および縦棒キャレット（常にコンポジション全体末尾 totalChars）
    (void)typeIBusAscii(session, "nihongogakushuu");
    const auto conv2 = sendIBusKey(session, kKeySpace);
    EXPECT_TRUE(conv2.consumed);
    EXPECT_EQ(conv2.output.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(conv2.output.candidates.visible);
    EXPECT_TRUE(conv2.output.candidates.items.empty());
    EXPECT_EQ(conv2.output.activeSegmentIndex, 0);
    const PreeditLayout l0 = buildPreeditLayout(conv2.output);
    EXPECT_TRUE(l0.showCaret);
    EXPECT_EQ(l0.cursorChar, l0.totalChars);

    // 2回目 Space -> 状態 γ: 文節 0 の候補窓を展開し、縦棒はコンポジション全体末尾へ同期
    const auto conv3 = sendIBusKey(session, kKeySpace);
    EXPECT_TRUE(conv3.consumed);
    EXPECT_TRUE(conv3.output.candidates.visible);
    EXPECT_EQ(conv3.output.activeSegmentIndex, 0);
    const PreeditLayout l1 = buildPreeditLayout(conv3.output);
    EXPECT_TRUE(l1.showCaret);
    EXPECT_EQ(l1.cursorChar, l1.totalChars);

    // Phase 3 確定仕様: γ (1列リスト) で Right -> Enter を挟まず候補窓を開いたまま (γ維持)
    // 複数文節時は即座に隣文節へ移行 (縦棒は全体末尾を維持)
    if (conv3.output.preeditSegments.size() > 1u) {
        const auto mvRightGamma = sendIBusKey(session, kKeyRight);
        EXPECT_TRUE(mvRightGamma.consumed);
        EXPECT_TRUE(mvRightGamma.output.candidates.visible);
        EXPECT_TRUE(mvRightGamma.output.committedText.empty());
        EXPECT_EQ(mvRightGamma.output.activeSegmentIndex, 1);
        const PreeditLayout lGammaR = buildPreeditLayout(mvRightGamma.output);
        EXPECT_TRUE(lGammaR.showCaret);
        EXPECT_EQ(lGammaR.cursorChar, lGammaR.totalChars);

        // γ のまま Space で候補選択継続、既定 mozc プロファイルの Enter で Δ 確定 -> IDLE
        const auto reGamma = sendIBusKey(session, kKeySpace);
        EXPECT_TRUE(reGamma.output.candidates.visible);
        const auto committed = sendIBusKey(session, kKeyReturn);
        EXPECT_TRUE(committed.consumed);
        EXPECT_FALSE(committed.output.candidates.visible);
        EXPECT_FALSE(committed.output.hasComposition);
        EXPECT_FALSE(committed.output.committedText.empty());
    } else {
        // 単一文節時も既定 mozc プロファイルの Enter で Δ 確定 -> IDLE
        const auto committed = sendIBusKey(session, kKeyReturn);
        EXPECT_TRUE(committed.consumed);
        EXPECT_FALSE(committed.output.candidates.visible);
        EXPECT_FALSE(committed.output.hasComposition);
        EXPECT_FALSE(committed.output.committedText.empty());
    }

    // Issue #20: IBus 経路での英語文節フォールバック候補注入＆F6..F8 貫通
    session.reset();
    (void)typeIBusAscii(session, "Site");
    const auto ibF6 = sendIBusKey(session, kKeyF6);
    EXPECT_TRUE(ibF6.consumed);
    EXPECT_EQ(joinPreedit(ibF6.output), std::string("して"));
    const auto ibF7 = sendIBusKey(session, kKeyF7);
    EXPECT_TRUE(ibF7.consumed);
    EXPECT_EQ(joinPreedit(ibF7.output), std::string("シテ"));
    const auto ibF8 = sendIBusKey(session, kKeyF8);
    EXPECT_TRUE(ibF8.consumed);
    EXPECT_EQ(joinPreedit(ibF8.output), std::string("ｼﾃ"));

    session.reset();
    (void)typeIBusAscii(session, "mokzni");
    const auto convEn = sendIBusKey(session, kKeySpace);
    EXPECT_TRUE(convEn.consumed);
    EXPECT_EQ(convEn.output.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(convEn.output.candidates.visible);
    EXPECT_TRUE(joinPreedit(convEn.output).find("mokz") != std::string::npos);
    const auto convEnCand = sendIBusKey(session, kKeyDown);
    EXPECT_TRUE(convEnCand.consumed);
    EXPECT_TRUE(convEnCand.output.candidates.visible);
    EXPECT_TRUE(std::find(convEnCand.output.candidates.items.begin(),
                          convEnCand.output.candidates.items.end(), "日本語で再変換...") !=
                convEnCand.output.candidates.items.end());
    const auto ibBioF6 = sendIBusKey(session, kKeyF6);
    EXPECT_TRUE(ibBioF6.consumed);
    EXPECT_TRUE(joinPreedit(ibBioF6.output).find("もkz") != std::string::npos);
}

MOKZ_TEST(IBusE2E_SingleColumnCapabilitiesDirectSegmentMove) {
    mokz::EngineRuntime& rt = sharedTestRuntime();
    EXPECT_TRUE(rt.enginesReady());

    // IBus フロントエンドと同一の 1 列リスト能力設定 (supportsGridNavigation=false, pageSize=9, maxGridCols=1)
    mokz::MokzSession session(rt, mokz::FrontendCapabilities::singleColumnList());
    EXPECT_FALSE(session.capabilities().supportsGridNavigation);
    EXPECT_EQ(session.capabilities().maxGridCols, 1);

    // "nihongoa" -> 複数文節 ("日本語" + "あ") + 末尾文節 "あ" で単漢字展開 (10 件超)
    (void)typeIBusAscii(session, "nihongoa");
    auto conv = sendIBusKey(session, kKeySpace);
    EXPECT_TRUE(conv.consumed);
    EXPECT_TRUE(conv.output.preeditSegments.size() >= 2u);

    // 末尾文節 ("あ") へ移動し γ で型付き ExpandSingleKanji トリガーを展開
    const int lastSeg = static_cast<int>(conv.output.preeditSegments.size()) - 1;
    while (conv.output.activeSegmentIndex < lastSeg) {
        conv = sendIBusKey(session, kKeyRight);
    }
    EXPECT_EQ(conv.output.activeSegmentIndex, lastSeg);

    auto gamma = sendIBusKey(session, kKeySpace);
    EXPECT_TRUE(gamma.output.candidates.visible);
    int skTriggerIdx = -1;
    for (std::size_t i = 0; i < gamma.output.candidates.itemKinds.size(); ++i) {
        if (gamma.output.candidates.itemKinds[i] == mokz::CandidateKind::ExpandSingleKanji) {
            skTriggerIdx = static_cast<int>(i);
            break;
        }
    }
    EXPECT_TRUE(skTriggerIdx >= 0);
    if (skTriggerIdx >= 0) {
        auto skOut = session.selectCandidate(skTriggerIdx);
        EXPECT_TRUE(skOut.singleKanjiExpanded);
        EXPECT_TRUE(skOut.candidates.items.size() >= 10u);
        EXPECT_FALSE(session.isGridColumnNavigationActive());

        // PageDown で 2 ページ目へ進めても、1 列 UI の Left は -9 ジャンプではなく前文節へ直接移行する
        auto pg = sendIBusKey(session, kKeyPageDown);
        EXPECT_TRUE(pg.output.candidates.selectedIndex >= 9);
        EXPECT_FALSE(session.isGridColumnNavigationActive());

        auto leftMove = sendIBusKey(session, kKeyLeft);
        EXPECT_TRUE(leftMove.output.candidates.visible);
        EXPECT_FALSE(leftMove.output.singleKanjiExpanded);
        EXPECT_EQ(leftMove.output.activeSegmentIndex, lastSeg - 1);
    }
}

MOKZ_TEST(Issue34_IBusCandidateClickBoundsAndSegmentEditingCaret) {
    // I-8: 正常ページ内クリック（page 0 / page 1 / pageSize=0 フォールバック）
    {
        const auto r0 = resolveCandidateClickIndex(9u, 0u, 0u);
        EXPECT_TRUE(r0.has_value());
        EXPECT_EQ(*r0, 0);

        const auto r1 = resolveCandidateClickIndex(9u, 9u, 8u);
        EXPECT_TRUE(r1.has_value());
        EXPECT_EQ(*r1, 17);

        const auto rFallback = resolveCandidateClickIndex(0u, 18u, 2u);
        EXPECT_TRUE(rFallback.has_value());
        EXPECT_EQ(*rFallback, 20);
    }

    // I-8: index >= pageSize および符号なしラップアラウンド拒否
    EXPECT_FALSE(resolveCandidateClickIndex(9u, 0u, 9u).has_value());
    EXPECT_FALSE(resolveCandidateClickIndex(9u, 0u, 100u).has_value());
    EXPECT_FALSE(resolveCandidateClickIndex(9u, 9u, std::numeric_limits<std::uint32_t>::max()).has_value());
    EXPECT_FALSE(resolveCandidateClickIndex(0u, 0u, kDefaultLookupPageSize).has_value());

    // I-8: INT_MAX 境界（ちょうど INT_MAX は許容、INT_MAX + 1 以上および UINT32_MAX カーソルは拒否）
    constexpr std::uint32_t kIntMax = static_cast<std::uint32_t>(std::numeric_limits<int>::max());
    // kIntMax == 2147483647 = 9 * 238609294 + 1 -> pageStart = 2147483646
    {
        const auto exactMax = resolveCandidateClickIndex(9u, kIntMax, 1u);
        EXPECT_TRUE(exactMax.has_value());
        EXPECT_EQ(*exactMax, std::numeric_limits<int>::max());

        const auto overMax = resolveCandidateClickIndex(9u, kIntMax, 2u);
        EXPECT_FALSE(overMax.has_value());

        const auto hugeCursor = resolveCandidateClickIndex(9u, std::numeric_limits<std::uint32_t>::max(), 0u);
        EXPECT_FALSE(hugeCursor.has_value());
    }

    // #39 互換: SEGMENT_EDITING モードでも buildPreeditLayout が文節内キャレットを正確に反映すること
    {
        mokz::SessionOutput out;
        out.mode              = mokz::ImeMode::SEGMENT_EDITING;
        out.hasComposition    = true;
        out.preeditSegments   = {{"今日", mokz::PreeditStyle::Underline}, {"天気", mokz::PreeditStyle::Underline}};
        out.activeSegmentIndex = 0;
        out.preeditCursorByte = static_cast<int>(std::string("今日").size());
        const auto layout     = buildPreeditLayout(out);
        EXPECT_TRUE(layout.showCaret);
        EXPECT_EQ(layout.totalChars, 4u);
        EXPECT_EQ(layout.cursorChar, 2u);
    }
}

// #55 (AUD-06): IBus translateIBusKey の出力を直接 MokzSession::handleKeyEvent へ流した結合検証
// - CapsLock ON (kLockMask, Shift なし) の大文字 keyval 'N','I','H','O','N' が通常ローマ字「にほん」になること
// - CapsLock ON + Shift の小文字 keyval ('g', kLockMask | kShiftMask) は引き続き一時英数モードに入ること
// - GAMMA の Shift+Space が前候補 (ConvertPrev) として動作し、IDLE の Shift+Space は半角スペースを維持すること
MOKZ_TEST(Issue55_IBusCapsLockRomajiAndGammaShiftSpace) {
    mokz::EngineRuntime& rt = sharedTestRuntime();
    EXPECT_TRUE(rt.enginesReady());
    mokz::MokzSession session(rt, mokz::FrontendCapabilities::singleColumnList());

    // 1. CapsLock ON (Shift なし): IBusKeyTranslator_PrintableLettersAndShift と同一の
    //    translateIBusKey('N', 0, kLockMask) 出力列をそのまま handleKeyEvent へ流す
    IBusDispatchResult last;
    for (char c : std::string_view("NIHON")) {
        const auto ev = translateIBusKey(static_cast<std::uint32_t>(c), 0, kLockMask);
        EXPECT_EQ(ev.code, mokz::KeyCode::PrintableAscii);
        EXPECT_EQ(ev.ascii, c);
        EXPECT_FALSE(ev.hasShift());
        last = sendIBusKey(session, static_cast<std::uint32_t>(c), 0, kLockMask);
        EXPECT_TRUE(last.consumed);
    }
    EXPECT_FALSE(session.tempAsciiMode());
    EXPECT_EQ(joinPreedit(last.output), std::string("にほn"));
    EXPECT_EQ(session.rawInputForTest(), std::string("nihon"));
    const auto committed = sendIBusKey(session, kKeyReturn, 0, 0);
    EXPECT_TRUE(committed.consumed);
    EXPECT_EQ(committed.output.committedText, std::string("にほん"));

    // 2. CapsLock ON + Shift で XKB が小文字 keyval を送るケースは一時英数モードへ遷移
    session.reset();
    const auto shiftWithCaps = sendIBusKey(session, 'g', 0, kLockMask | kShiftMask);
    EXPECT_TRUE(shiftWithCaps.consumed);
    EXPECT_TRUE(session.tempAsciiMode());
    EXPECT_EQ(joinPreedit(shiftWithCaps.output), std::string("G"));

    // 3. GAMMA の Shift+Space で前候補 (ConvertPrev) へ戻れること
    session.reset();
    (void)typeIBusAscii(session, "kanji");
    const auto beta = sendIBusKey(session, kKeySpace, 0, 0);
    EXPECT_EQ(session.state(), mokz::SessionState::BETA);
    EXPECT_FALSE(beta.output.candidates.visible);

    const auto gamma0 = sendIBusKey(session, kKeySpace, 0, 0);
    EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
    EXPECT_TRUE(gamma0.output.candidates.visible);
    EXPECT_TRUE(gamma0.output.candidates.items.size() >= 2u);
    const int idx0 = gamma0.output.candidates.selectedIndex;

    const auto gamma1 = sendIBusKey(session, kKeySpace, 0, 0);
    EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
    EXPECT_EQ(gamma1.output.candidates.selectedIndex, idx0 + 1);

    const auto gammaPrev = sendIBusKey(session, kKeySpace, 0, kShiftMask);
    EXPECT_TRUE(gammaPrev.consumed);
    EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
    EXPECT_TRUE(gammaPrev.output.candidates.visible);
    EXPECT_EQ(gammaPrev.output.candidates.selectedIndex, idx0);

    // 4. IDLE の Shift+Space は従来通り半角スペースを出力すること
    session.reset();
    const auto idleShiftSpace = sendIBusKey(session, kKeySpace, 0, kShiftMask);
    EXPECT_TRUE(idleShiftSpace.consumed);
    EXPECT_EQ(idleShiftSpace.output.committedText, std::string(" "));
    EXPECT_EQ(session.state(), mokz::SessionState::IDLE);
}

// #47: IBus 経路での純粋修飾キー判定と IDLE 時 canUndoLastCommit クリア条件の統一検証
MOKZ_TEST(Issue47_IBusPureModifierAndIdleUndoInvalidation) {
    // 1. isPureModifierKeyval 契約
    EXPECT_TRUE(isPureModifierKeyval(0xffe1u)); // Shift_L
    EXPECT_TRUE(isPureModifierKeyval(0xffe3u)); // Control_L
    EXPECT_TRUE(isPureModifierKeyval(0xffe5u)); // Caps_Lock
    EXPECT_TRUE(isPureModifierKeyval(0xffe9u)); // Alt_L
    EXPECT_TRUE(isPureModifierKeyval(0xffebu)); // Super_L
    EXPECT_TRUE(isPureModifierKeyval(0xffeeu)); // Hyper_R
    EXPECT_TRUE(isPureModifierKeyval(kKeyISOLevel3Shift));
    EXPECT_TRUE(isPureModifierKeyval(kKeyScrollLock));
    EXPECT_TRUE(isPureModifierKeyval(kKeyNumLock));

    EXPECT_FALSE(isPureModifierKeyval('c'));
    EXPECT_FALSE(isPureModifierKeyval(kKeySpace));
    EXPECT_FALSE(isPureModifierKeyval(kKeyReturn));
    EXPECT_FALSE(isPureModifierKeyval(kKeyZenkakuHankaku));
    EXPECT_FALSE(isPureModifierKeyval(kKeyKanji));

    // 2. ibus_mokz_engine.cpp::process_key_event と同等の Unknown 経路クリア動作を検証
    mokz::EngineRuntime& rt = sharedTestRuntime();
    mokz::MokzSession    session(rt, mokz::FrontendCapabilities::singleColumnList());

    auto dispatchLikeIBusEngine = [&](std::uint32_t keyval, std::uint32_t state) {
        const mokz::KeyEvent ev = translateIBusKey(keyval, 0, state);
        if (ev.code == mokz::KeyCode::Unknown) {
            if ((state & kReleaseMask) == 0u &&
                !session.hasComposition() &&
                !isPureModifierKeyval(keyval)) {
                session.clearLastCommit();
            }
            return IBusDispatchResult{false, {}};
        }
        IBusDispatchResult r;
        r.output   = session.handleKeyEvent(ev);
        r.consumed = r.output.consumed;
        return r;
    };

    auto commitKana = [&]() {
        session.reset();
        (void)typeIBusAscii(session, "kanji");
        const auto ent = sendIBusKey(session, kKeyReturn, 0, 0);
        EXPECT_EQ(ent.output.committedText, std::string("かんじ"));
        EXPECT_TRUE(session.canUndoLastCommit());
    };

    // 純粋修飾キー (Control_L) 押下だけでは Undo 権利が消えないこと（Ctrl+BackSpace 前段）
    commitKana();
    EXPECT_FALSE(dispatchLikeIBusEngine(0xffe3u /* Control_L */, 0).consumed);
    EXPECT_TRUE(session.canUndoLastCommit());

    // Ctrl+C / Ctrl+A / Ctrl+V は IDLE で即 canUndoLastCommit をクリアし、続く Ctrl+BackSpace が透過になること
    for (char c : {'c', 'a', 'v'}) {
        commitKana();
        const auto pass = dispatchLikeIBusEngine(static_cast<std::uint32_t>(c), kControlMask);
        EXPECT_FALSE(pass.consumed);
        EXPECT_FALSE(session.canUndoLastCommit());
        const auto undoAttempt = dispatchLikeIBusEngine(kKeyBackSpace, kControlMask);
        EXPECT_FALSE(undoAttempt.consumed);
        EXPECT_FALSE(undoAttempt.output.undoCommit.active);
    }

        // KeyCode::Unknown へ落ちる非修飾キー（Super+C / Zenkaku_Hankaku）も IDLE ではクリアされること
    for (const auto& [kv, st] : std::vector<std::pair<std::uint32_t, std::uint32_t>>{
             {'c', kSuperMask},
             {kKeyZenkakuHankaku, 0u},
         }) {
        commitKana();
        EXPECT_FALSE(dispatchLikeIBusEngine(kv, st).consumed);
        EXPECT_FALSE(session.canUndoLastCommit());
        const auto undoAttempt = dispatchLikeIBusEngine(kKeyBackSpace, kControlMask);
        EXPECT_FALSE(undoAttempt.consumed);
        EXPECT_FALSE(undoAttempt.output.undoCommit.active);
    }
}

// #60 (AUD-15): focus_out (commitOnDeactivate) 時の末尾 'n' フラッシュ確定とパス解決共通化検証
MOKZ_TEST(Issue60_IBusFocusOutTrailingNAndUnifiedUserDataDir) {
    mokz::EngineRuntime& rt = sharedTestRuntime();
    EXPECT_TRUE(rt.enginesReady());

    // 1. "nihon" (末尾未確定 'n') -> commitOnDeactivate() で "にほん" が返り未確定・左文脈が消去される
    {
        mokz::MokzSession session(rt, mokz::FrontendCapabilities::singleColumnList());
        (void)typeIBusAscii(session, "nihon");
        EXPECT_TRUE(session.hasComposition());
        const auto out = session.commitOnDeactivate();
        EXPECT_EQ(out.committedText, std::string("にほん"));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_TRUE(session.leftContext().empty());
    }

    // 2. "nihonnn" (確定済み "ん" + 末尾未確定 'n') -> commitOnDeactivate() で "にほんん" が返る
    {
        mokz::MokzSession session(rt, mokz::FrontendCapabilities::singleColumnList());
        (void)typeIBusAscii(session, "nihonnn");
        EXPECT_TRUE(session.hasComposition());
        const auto out = session.commitOnDeactivate();
        EXPECT_EQ(out.committedText, std::string("にほんん"));
        EXPECT_FALSE(out.hasComposition);
        EXPECT_TRUE(session.leftContext().empty());
    }

    // 3. IBus resolveUserDataDir() が mokz::platform::defaultUserDataDir() と完全一致すること
    {
        const char* prevUser = std::getenv("MOKZ_USER_DATA_DIR");
        std::string savedUser = prevUser ? prevUser : "";
        const std::filesystem::path customDir = "/tmp/mokz_test_ibus_unified_user_dir";
        ::setenv("MOKZ_USER_DATA_DIR", customDir.c_str(), 1);
        EXPECT_EQ(resolveUserDataDir(), customDir);
        EXPECT_EQ(resolveUserDataDir(), mokz::platform::defaultUserDataDir());
        if (prevUser) {
            ::setenv("MOKZ_USER_DATA_DIR", savedUser.c_str(), 1);
        } else {
            ::unsetenv("MOKZ_USER_DATA_DIR");
        }
    }
}

MOKZ_TEST_MAIN()
