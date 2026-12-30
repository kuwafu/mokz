#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/server/server_dispatcher.hpp"
#include "mokz/server/session_manager.hpp"
#include "mokz/session/candidate_builder.hpp"
#include "mokz/session/mokz_session.hpp"
#include "mokz/tsf/candidate_layout.hpp"
#include "mokz/tsf/edit_session_queue.hpp"
#include "mokz/tsf/key_translator.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <marisa.h>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::filesystem::path findRepoFile(const char* rel) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path cur = fs::current_path(ec);
    for (int depth = 0; depth < 6; ++depth) {
        fs::path cand = cur / rel;
        if (std::filesystem::is_regular_file(cand, ec)) return cand;
        if (!cur.has_parent_path() || cur == cur.parent_path()) break;
        cur = cur.parent_path();
    }
    return {};
}

bool createSyntheticDictForIssues(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    struct Entry {
        std::string yomi;
        std::string surf;
        uint16_t    pos;
        int16_t     cost;
    };
    const std::vector<Entry> entries = {
        {"に", "2", 2044, 1400},
        {"に", "２", 2044, 1450},
        {"に", "に", 372, 2200},
        {"し", "4", 2044, 1500},
        {"し", "死", 1945, 1600},
        {"し", "し", 638, 1750},
        {"て", "て", 348, 1770},
        {"えん", "円", 2011, 3800},
        {"ねん", "年", 2011, 2600},
        {"で", "で", 370, 2200},
        {"の", "の", 374, 2200},
        {"を", "を", 379, 2200},
        {"は", "は", 376, 2200},
        {"する", "する", 633, 2100},
        {"ばん", "版", 2011, 2400},
        {"かく", "書く", 500, 2600},
        {"たけ", "竹", 1851, 3200},
        {"かんじ", "漢字", 1851, 3000},
        {"かんじ", "感じ", 1851, 3300},
        {"かんじ", "幹事", 1851, 3600},
        {"にほんご", "日本語", 1851, 3100},
        {"がくしゅう", "学習", 1841, 3100},
        {"ぎ", "ぎ", 1851, 7000},
        {"てゅ", "てゅ", 1851, 8000},
        {"ちい", "小い", 1851, 5000},
        {"こう", "高", 1851, 3200},
        {"こう", "公", 1851, 3400},
        {"こう", "校", 1851, 3600},
        // Issue #26: 未入力中黒「・」混入トークン vs 自然な分解
        {"なんなんだ", "なん・なんだ", 1920, 9329},
        {"なん", "何", 1906, 4192},
        {"なん", "なん", 1899, 5475},
        {"なんだ", "なんだ", 163, 4608},
        {"よ", "よ", 430, 3252},
        {"よ", "世", 1851, 5813},
        {"よ", "夜", 1909, 5058},
        // Issue #27: 名字 vs 一般語彙・連語 ＆ 純粋人名・人名文脈
        {"さとう", "佐藤", 1923, 5263},
        {"さとう", "砂糖", 1851, 6394},
        {"さとう", "佐藤", 1924, 7355},
        {"たなか", "田中", 1923, 5257},
        {"さん", "さん", 1999, 3032},
        {"たろう", "太郎", 1922, 5392},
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

    std::vector<uint32_t>           tokenOffsets(trie.size() + 1, 0);
    std::vector<hp_ime::WordToken>  tokens;
    std::string                     strPool;
    marisa::Agent                   ag;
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
    for (uint32_t r = 0; r < kPosDim; ++r) {
        posMatrix[static_cast<size_t>(r) * kPosDim + 0] = 0;
    }
    posMatrix[static_cast<size_t>(0) * kPosDim + 1851]    = 1066;
    posMatrix[static_cast<size_t>(0) * kPosDim + 1923]    = 2663;
    posMatrix[static_cast<size_t>(0) * kPosDim + 1924]    = 2790;
    posMatrix[static_cast<size_t>(1923) * kPosDim + 1999] = 1236;
    posMatrix[static_cast<size_t>(1851) * kPosDim + 1999] = 2576;
    posMatrix[static_cast<size_t>(1923) * kPosDim + 1922] = 433;
    posMatrix[static_cast<size_t>(1851) * kPosDim + 1922] = 3366;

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

struct SharedIssueRuntime {
    mokz::EngineRuntime   rt;
    std::filesystem::path dir;

    SharedIssueRuntime() {
        dir = std::filesystem::temp_directory_path() / "mokz_test_issue_regressions";
        (void)createSyntheticDictForIssues(dir);
        (void)rt.initEnginesOnly(dir);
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

    ~SharedIssueRuntime() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

mokz::EngineRuntime& issueRuntime() {
    static SharedIssueRuntime holder;
    return holder.rt;
}

mokz::KeyEvent asciiEv(char c, uint8_t mods = mokz::KeyMod_None) {
    mokz::KeyEvent ev;
    ev.code      = mokz::KeyCode::PrintableAscii;
    ev.ascii     = c;
    ev.modifiers = mods;
    return ev;
}

mokz::KeyEvent specialEv(mokz::KeyCode code, uint8_t mods = mokz::KeyMod_None) {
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

mokz::SessionOutput sendVerified(mokz::MokzSession& s, const mokz::KeyEvent& ev) {
    const bool pred = s.wouldConsume(ev);
    const auto out  = s.handleKeyEvent(ev);
    EXPECT_EQ(pred, out.consumed);
    return out;
}

} // namespace

// Issue #3 & #4: 確定前次文字入力の強制確定・候補インデックス 0 リセット・変換後 BackSpace 末尾削除確定
MOKZ_TEST(Issue3And4_ForcedCommitIndexResetAndConvertedBackSpace) {
    mokz::EngineRuntime& rt = issueRuntime();
    mokz::MokzSession    s(rt);

    for (char c : std::string_view("nihongo")) {
        (void)sendVerified(s, asciiEv(c));
    }
    const auto conv = sendVerified(s, specialEv(mokz::KeyCode::Space));
    EXPECT_TRUE(conv.consumed);
    EXPECT_EQ(conv.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_EQ(conv.candidates.selectedIndex, 0);
    EXPECT_EQ(joinPreedit(conv), std::string("日本語"));

    // 変換中に次文字 'a' を打鍵 -> 「日本語」を強制確定して新規 INPUTTING 「あ」開始
    const auto nextChar = sendVerified(s, asciiEv('a'));
    EXPECT_TRUE(nextChar.consumed);
    EXPECT_EQ(nextChar.committedText, std::string("日本語"));
    EXPECT_EQ(nextChar.mode, mokz::ImeMode::INPUTTING);
    EXPECT_EQ(joinPreedit(nextChar), std::string("あ"));

    // B2 フラット編集 (msime): リセット後、「日本語」変換状態 (β) で BackSpace ->
    // 漢字混じりフラットバッファ (ALPHA) で末尾 1 文字を削除（「日本」、charPos=2）し、
    // その後の Space で「日本」を再変換すること
    s.setProfile(mokz::KeymapProfile::MsIme);
    (void)s.reset();
    for (char c : std::string_view("nihongo")) {
        (void)sendVerified(s, asciiEv(c));
    }
    (void)sendVerified(s, specialEv(mokz::KeyCode::Space));
    const auto bs = sendVerified(s, specialEv(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(bs.consumed);
    EXPECT_EQ(bs.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(bs.candidates.visible);
    EXPECT_TRUE(bs.committedText.empty());
    EXPECT_TRUE(bs.hasComposition);
    EXPECT_EQ(joinPreedit(bs), std::string("日本"));
    EXPECT_EQ(bs.charPos, 2);
    EXPECT_EQ(bs.preeditCursorByte, static_cast<int>(joinPreedit(bs).size()));
    const auto reconv = sendVerified(s, specialEv(mokz::KeyCode::Space));
    EXPECT_TRUE(reconv.consumed);
    EXPECT_EQ(reconv.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(reconv.candidates.visible);
    EXPECT_TRUE(reconv.committedText.empty());
    EXPECT_EQ(reconv.preeditCursorByte, static_cast<int>(joinPreedit(reconv).size()));

    // mozc プロファイルでは β の BackSpace は CancelToComposition (α) へ全戻しし ε へ入らない
    s.setProfile(mokz::KeymapProfile::Mozc);
    (void)s.reset();
    for (char c : std::string_view("nihongo")) {
        (void)sendVerified(s, asciiEv(c));
    }
    (void)sendVerified(s, specialEv(mokz::KeyCode::Space));
    const auto mozcBs = sendVerified(s, specialEv(mokz::KeyCode::BackSpace));
    EXPECT_TRUE(mozcBs.consumed);
    EXPECT_EQ(mozcBs.mode, mokz::ImeMode::INPUTTING);
    EXPECT_FALSE(s.conversionPopupVisible());
    EXPECT_TRUE(mozcBs.committedText.empty());
    EXPECT_EQ(joinPreedit(mozcBs), std::string("にほんご"));
}

// Issue #12 & #13: Ctrl+Shift での半角カタカナ非遷移と EMPTYCONTEXT でのトグルキー保護仕様
MOKZ_TEST(Issue12And13_NoKatakanaLockAndElevatedToggleKeys) {
    // Issue #12: 変換モード定義に TF_CONVERSIONMODE_KATAKANA (0x0002) が一切混入していないこと
    constexpr std::uint32_t kTfConversionModeKatakana = 0x0002u;
    EXPECT_EQ((mokz::tsf::kConvModeJapanese & kTfConversionModeKatakana), 0u);
    EXPECT_EQ((mokz::tsf::kConvModeAlphanumeric & kTfConversionModeKatakana), 0u);

    // Ctrl+Shift+任意キーは TSF キー変換で必ず透過されモード破壊しない
    mokz::tsf::LocalMirrorState mirror;
    mirror.imeOpen        = true;
    mirror.hasComposition = true;
    mokz::ipc::KeyEvent outKey;
    for (std::uint16_t vk : std::vector<std::uint16_t>{'A', 'C', 'D', 'K', mokz::tsf::kVkSpace, mokz::tsf::kVkShift}) {
        mokz::tsf::RawKeyInput raw{};
        raw.vk        = vk;
        raw.ctrlDown  = true;
        raw.shiftDown = true;
        EXPECT_EQ(mokz::tsf::classifyKeyEvent(mirror, raw, outKey), mokz::tsf::KeyDecision::PassThrough);
    }

    // Issue #13: 半角/全角キー群が TF_MOD_IGNORE_ALL_MODIFIER で登録対象に含まれること
    const auto& specs = mokz::tsf::imeTogglePreservedKeys();
    bool hasAuto = false;
    bool hasEnlw = false;
    bool hasKanji = false;
    for (const auto& sp : specs) {
        if (sp.vk == mokz::tsf::kVkOemAuto && sp.modifiers == mokz::tsf::kTfModIgnoreAllModifier) hasAuto = true;
        if (sp.vk == mokz::tsf::kVkOemEnlw && sp.modifiers == mokz::tsf::kTfModIgnoreAllModifier) hasEnlw = true;
        if (sp.vk == mokz::tsf::kVkKanji && sp.modifiers == mokz::tsf::kTfModIgnoreAllModifier) hasKanji = true;
    }
    EXPECT_TRUE(hasAuto);
    EXPECT_TRUE(hasEnlw);
    EXPECT_TRUE(hasKanji);
}

// Stage 5 UX 層 (GitHub + Space 即確定) × Windows TSF FIFO キュー / キャレット / 候補窓チラつき抑止回帰
MOKZ_TEST(Stage5AndWindowsTsf_SpaceImmediateCommitNoFlickerAndCaretSync) {
    mokz::EngineRuntime& rt = issueRuntime();
    mokz::server::SessionManager sm(rt);
    sm.registerConnection(1);

    mokz::ipc::CreateSessionRequest creq{};
    creq.clientPid  = 1234;
    creq.clientName = "notepad.exe";

    std::uint64_t       sid = 0;
    mokz::SessionOutput initOut;
    bool                imeOpen = true;
    EXPECT_EQ(sm.createSession(1, creq, sid, initOut, &imeOpen), mokz::ipc::Status::Ok);

    mokz::tsf::LocalMirrorState mirror;
    mirror.imeOpen = true;
    mokz::tsf::EditSessionQueue<int> queue;

    // 1. "github" を打鍵して Stage 5 UX プレエディット "GitHub" + UTF-16 キャレット同期を確認
    mokz::ipc::SessionSnapshot snapBeforeSpace;
    for (char c : std::string_view("github")) {
        mokz::SessionOutput out;
        EXPECT_EQ(sm.handleKeyEvent(1, sid, asciiEv(c), out, &imeOpen), mokz::ipc::Status::Ok);
        snapBeforeSpace = mokz::server::toIpcSnapshot(out, imeOpen);
        mirror.updateFromSnapshot(snapBeforeSpace);
    }
    EXPECT_TRUE(snapBeforeSpace.hasComposition);
    EXPECT_EQ(snapBeforeSpace.preedit.size(), 1u);
    EXPECT_EQ(snapBeforeSpace.preedit[0].text, std::string("GitHub"));
    EXPECT_EQ(mokz::tsf::computePreeditCaretUtf16Offset(snapBeforeSpace), 6u);

    // 2. Issue #24: github + Space は半角スペース即確定にせず α -> β (CONVERT_STAGE2・候補窓非表示) へ遷移
    mokz::SessionOutput spaceOut;
    EXPECT_EQ(sm.handleKeyEvent(1, sid, specialEv(mokz::KeyCode::Space), spaceOut, &imeOpen),
              mokz::ipc::Status::Ok);
    const mokz::ipc::SessionSnapshot snapSpace = mokz::server::toIpcSnapshot(spaceOut, imeOpen);
    EXPECT_TRUE(snapSpace.consumed);
    EXPECT_EQ(snapSpace.mode, mokz::ipc::ImeMode::ConvertStage2);
    EXPECT_TRUE(snapSpace.committedText.empty());
    EXPECT_TRUE(snapSpace.hasComposition);
    EXPECT_FALSE(snapSpace.candidates.visible);
    EXPECT_EQ(snapSpace.preedit.size(), 1u);
    EXPECT_EQ(snapSpace.preedit[0].text, std::string("GitHub"));
    mirror.updateFromSnapshot(snapSpace);
    EXPECT_TRUE(mirror.hasComposition);
    EXPECT_FALSE(mirror.candidateVisible);

    // 3. 先行スナップショット（候補可視）が inFlight 待機中に Enter 確定 ("GitHub") が到着したシナリオ
    snapBeforeSpace.candidates.visible = true;
    snapBeforeSpace.candidates.items   = {"GitHub"};
    EXPECT_TRUE(queue.enqueueSnapshot(100, snapBeforeSpace));

    mokz::SessionOutput enterOut;
    EXPECT_EQ(sm.handleKeyEvent(1, sid, specialEv(mokz::KeyCode::Enter), enterOut, &imeOpen),
              mokz::ipc::Status::Ok);
    const mokz::ipc::SessionSnapshot snapCommit = mokz::server::toIpcSnapshot(enterOut, imeOpen);
    EXPECT_TRUE(snapCommit.consumed);
    EXPECT_EQ(snapCommit.committedText, std::string("GitHub"));
    EXPECT_FALSE(snapCommit.hasComposition);
    EXPECT_FALSE(snapCommit.candidates.visible);
    mirror.updateFromSnapshot(snapCommit);
    EXPECT_FALSE(mirror.hasComposition);
    EXPECT_FALSE(mirror.candidateVisible);

    // 確定境界はコアレスされず厳密 FIFO で保持され、バッチ最終要素のみが候補窓 UI を更新する
    EXPECT_FALSE(queue.enqueueSnapshot(100, snapCommit));
    const auto batch = queue.drainForContext(100);
    EXPECT_EQ(batch.size(), 2u);
    EXPECT_TRUE(batch[0].snapshot.candidates.visible);
    EXPECT_EQ(batch[1].snapshot.committedText, std::string("GitHub"));
    EXPECT_FALSE(batch[1].snapshot.candidates.visible);

    // drainEditSessionQueueInEditSession と同一のバッチ最終更新ルールを検証:
    // 中間スナップショットで show されず、最終スナップショットのみで hide が確定する
    int showCalls = 0;
    int hideCalls = 0;
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const bool isLastInBatch = (i + 1 == batch.size());
        if (isLastInBatch) {
            if (batch[i].snapshot.candidates.visible && !batch[i].snapshot.candidates.items.empty()) {
                ++showCalls;
            } else {
                ++hideCalls;
            }
        }
    }
    EXPECT_EQ(showCalls, 0);
    EXPECT_EQ(hideCalls, 1);
    EXPECT_FALSE(queue.finishEditSession().has_value());
}

// Stage 6 × Windows TSF フォーカス移動: 未確定なし状態でも CommitAction::Commit が左文脈を安全クリア
MOKZ_TEST(Stage6AndWindowsTsf_FocusLossClearsLeftContextWithoutEdit) {
    mokz::EngineRuntime& rt = issueRuntime();
    mokz::server::SessionManager sm(rt);
    sm.registerConnection(2);

    mokz::ipc::CreateSessionRequest creq{};
    creq.clientPid  = 5678;
    creq.clientName = "win_app.exe";

    std::uint64_t       sid = 0;
    mokz::SessionOutput initOut;
    bool                imeOpen = true;
    EXPECT_EQ(sm.createSession(2, creq, sid, initOut, &imeOpen), mokz::ipc::Status::Ok);

    // テキストボックス A で「日本語」を確定（左文脈が積まれるが hasComposition == false）
    mokz::SessionOutput out;
    for (char c : std::string_view("nihongo")) {
        EXPECT_EQ(sm.handleKeyEvent(2, sid, asciiEv(c), out, &imeOpen), mokz::ipc::Status::Ok);
    }
    EXPECT_EQ(sm.handleKeyEvent(2, sid, specialEv(mokz::KeyCode::Space), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_EQ(sm.handleKeyEvent(2, sid, specialEv(mokz::KeyCode::Enter), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_EQ(out.committedText, std::string("日本語"));
    EXPECT_FALSE(out.hasComposition);

    // 別テキストボックスへフォーカス移動時に TSF が送る CommitAction::Commit で
    // 余計な確定テキストを出さず（空文字・consumed=false）サーバー側左文脈のみ安全クリアする
    mokz::SessionOutput focusOutSnap;
    EXPECT_EQ(sm.commitAction(2, sid, mokz::ipc::CommitActionKind::Commit, focusOutSnap, &imeOpen),
              mokz::ipc::Status::Ok);
    EXPECT_TRUE(focusOutSnap.committedText.empty());
    EXPECT_FALSE(focusOutSnap.hasComposition);
    EXPECT_FALSE(focusOutSnap.consumed);

    // 続けて別テキストボックスで新規入力しても正常に変換できる
    for (char c : std::string_view("gakushuu")) {
        EXPECT_EQ(sm.handleKeyEvent(2, sid, asciiEv(c), out, &imeOpen), mokz::ipc::Status::Ok);
    }
    EXPECT_EQ(sm.handleKeyEvent(2, sid, specialEv(mokz::KeyCode::Space), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_EQ(joinPreedit(out), std::string("学習"));
}

// Multi-Monitor / 4K 200% DPI クランプ＆Issue #15 グリッド境界配置の検証
MOKZ_TEST(WindowsUi_4kMultiMonitorCandidatePopupClamping) {
    // 左側サブモニタ（負座標: -1920..0）かつ下端付近のキャレット -> 上側反転＆左端クランプ
    const mokz::tsf::ScreenRect leftWork{-1920, 0, 0, 1040};
    const mokz::tsf::ScreenRect caretBottomLeft{-1910, 1010, -1908, 1034};
    const auto pos1 = mokz::tsf::computeCandidatePopupPosition(caretBottomLeft, 320, 260, leftWork, 4);
    EXPECT_TRUE(pos1.x >= leftWork.left && pos1.x + 320 <= leftWork.right);
    EXPECT_TRUE(pos1.y >= leftWork.top && pos1.y + 260 <= leftWork.bottom);
    EXPECT_TRUE(pos1.y < caretBottomLeft.top); // 上側へフリップ

    // 4K 200% モニタ（3840x2100）の右端付近で 4 列グリッド展開 -> 画面外に飛び出さないこと
    const mokz::tsf::ScreenRect uhdWork{0, 0, 3840, 2100};
    const mokz::tsf::ScreenRect caretRightEdge{3750, 200, 3752, 248};
    const auto grid = mokz::tsf::computeCandidateGridLayout(40, 12, 9, 4, false);
    EXPECT_TRUE(grid.expanded);
    EXPECT_EQ(grid.columns, 4u);
    mokz::tsf::CandidateWindowStyleMetrics m200{};
    m200.padding       = 8;
    m200.rowHeight     = 50;
    m200.footerHeight  = 36;
    m200.minSingleColW = 280;
    m200.maxSingleColW = 840;
    m200.minGridColW   = 160;
    m200.maxGridColW   = 360;
    m200.minGridWinW   = 440;
    m200.cellChromeW   = 76;
    m200.footerPadW    = 40;
    const auto dims = mokz::tsf::computeCandidatePopupDimensions(grid.columns, grid.rows, 200, 180, m200);
    const auto pos2 = mokz::tsf::computeCandidatePopupPosition(caretRightEdge, dims.popupWidth, dims.popupHeight, uhdWork, 8);
    EXPECT_TRUE(pos2.x >= uhdWork.left && pos2.x + dims.popupWidth <= uhdWork.right);
    EXPECT_TRUE(pos2.y >= uhdWork.top && pos2.y + dims.popupHeight <= uhdWork.bottom);
}

// Issue #20: Windows サーバー (SessionManager) 経路での英語文節日本語フォールバック＆F6..F8 貫通回帰
MOKZ_TEST(Issue20_WindowsServerEnglishFallbackAndFnKeyPenetration) {
    mokz::EngineRuntime& rt = issueRuntime();
    mokz::server::SessionManager sm(rt);
    sm.registerConnection(3);

    mokz::ipc::CreateSessionRequest creq{};
    creq.clientPid  = 9012;
    creq.clientName = "win_issue20.exe";

    std::uint64_t       sid = 0;
    mokz::SessionOutput out;
    bool                imeOpen = true;
    EXPECT_EQ(sm.createSession(3, creq, sid, out, &imeOpen), mokz::ipc::Status::Ok);

    // 1. Shift+大文字 "Made" (tempAsciiMode) に F6/F7/F8 が英語スパン貫通でひらがな・カナへ変換されること
    const char* word = "Made";
    for (int i = 0; word[i] != '\0'; ++i) {
        const uint8_t mod = (word[i] >= 'A' && word[i] <= 'Z') ? mokz::KeyMod_Shift : mokz::KeyMod_None;
        EXPECT_EQ(sm.handleKeyEvent(3, sid, asciiEv(word[i], mod), out, &imeOpen), mokz::ipc::Status::Ok);
    }
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::F6), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_EQ(joinPreedit(out), std::string("まで"));
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::F7), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_EQ(joinPreedit(out), std::string("マデ"));
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::F8), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_EQ(joinPreedit(out), std::string("ﾏﾃﾞ"));
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::Escape), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::Escape), out, &imeOpen), mokz::ipc::Status::Ok);

    // 2. BIO Tagger 未知英語文節 "mokzni" -> Space 変換で英語文節にかな/カナ/再変換候補が注入され F6..F8 も貫通すること
    for (char c : std::string_view("mokzni")) {
        EXPECT_EQ(sm.handleKeyEvent(3, sid, asciiEv(c), out, &imeOpen), mokz::ipc::Status::Ok);
    }
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::Space), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_EQ(out.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(out.candidates.visible);
    EXPECT_TRUE(joinPreedit(out).find("mokz") != std::string::npos);
    // 2回目 Space / Down で候補窓展開（フェーズ 3）し、かな/カナ/再変換候補が注入されていること
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::Down), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_TRUE(out.candidates.visible);
    const bool hasHiraFallback =
        std::find(out.candidates.items.begin(), out.candidates.items.end(), "もkz") != out.candidates.items.end() ||
        std::find(out.candidates.items.begin(), out.candidates.items.end(), "もkzに") != out.candidates.items.end();
    const bool hasKataFallback =
        std::find(out.candidates.items.begin(), out.candidates.items.end(), "モkz") != out.candidates.items.end() ||
        std::find(out.candidates.items.begin(), out.candidates.items.end(), "モkzニ") != out.candidates.items.end();
    EXPECT_TRUE(hasHiraFallback);
    EXPECT_TRUE(hasKataFallback);
    EXPECT_TRUE(std::find(out.candidates.items.begin(), out.candidates.items.end(), "日本語で再変換...") !=
                out.candidates.items.end());

    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::F6), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_TRUE(joinPreedit(out).find("もkz") != std::string::npos);
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::F7), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_TRUE(joinPreedit(out).find("モkz") != std::string::npos);
    EXPECT_EQ(sm.handleKeyEvent(3, sid, specialEv(mokz::KeyCode::F8), out, &imeOpen), mokz::ipc::Status::Ok);
    EXPECT_TRUE(joinPreedit(out).find("ﾓkz") != std::string::npos);
}

// Issue #21: 単体漢字・短単語・日本語読み由来アラビア数字の統一下方修正回帰
MOKZ_TEST(Issue21_UnifiedNodeScoreDownweightingRegression) {
    mokz::EngineRuntime& rt = issueRuntime();
    mokz::MokzSession    s(rt);

    auto convertWord = [&](std::string_view romaji) {
        (void)s.reset();
        for (char c : romaji) {
            (void)sendVerified(s, asciiEv(c));
        }
        return sendVerified(s, specialEv(mokz::KeyCode::Space));
    };

    // 助詞「に」・活用語「し」「して」が半角/全角アラビア数字・単体漢字・英単語より優先されること
    EXPECT_EQ(joinPreedit(convertWord("ni")), std::string("に"));
    EXPECT_EQ(joinPreedit(convertWord("shi")), std::string("し"));
    EXPECT_EQ(joinPreedit(convertWord("shite")), std::string("して"));
    EXPECT_EQ(joinPreedit(convertWord("site")), std::string("して"));

    // 「100円」「2026年」等の助数詞付き連続数字は維持されること
    EXPECT_EQ(joinPreedit(convertWord("100en")), std::string("100円"));
    EXPECT_EQ(joinPreedit(convertWord("2026nen")), std::string("2026年"));

    // 明示的「単漢字...」展開は単体漢字ペナルティの対象外で単漢字一覧を展開すること
    (void)convertWord("kou");
    auto listOut = sendVerified(s, specialEv(mokz::KeyCode::Space));
    EXPECT_TRUE(listOut.candidates.visible);
    EXPECT_FALSE(listOut.candidates.items.empty());
    EXPECT_EQ(listOut.candidates.items.back(), std::string(mokz::CandidateBuilder::kSingleKanjiTriggerLabel));
    const int triggerIdx = static_cast<int>(listOut.candidates.items.size()) - 1;
    auto expanded = s.selectCandidate(triggerIdx);
    EXPECT_TRUE(expanded.candidates.visible);
    EXPECT_TRUE(std::find(expanded.candidates.items.begin(), expanded.candidates.items.end(), "高") !=
                expanded.candidates.items.end());
}

// Issue #22: 英語候補の名詞限定化および Trie 途切れバックトラック戻り目回帰
MOKZ_TEST(Issue22_EnglishNounFilterAndTrieBacktrackBoundaryRegression) {
    mokz::EngineRuntime& rt = issueRuntime();
    if (!rt.stage1().hasEnDict()) return;
    mokz::MokzSession s(rt);

    auto convertWord = [&](std::string_view romaji) {
        (void)s.reset();
        for (char c : romaji) {
            (void)sendVerified(s, asciiEv(c));
        }
        return sendVerified(s, specialEv(mokz::KeyCode::Space));
    };

    // 助詞付き・助詞なし戻り目分割（linuxwo / buildsuru / windowsban / pythonkaku）
    EXPECT_EQ(joinPreedit(convertWord("linuxwo")), std::string("Linuxを"));
    EXPECT_EQ(joinPreedit(convertWord("buildsuru")), std::string("buildする"));
    EXPECT_EQ(joinPreedit(convertWord("windowsban")), std::string("Windows版"));
    EXPECT_EQ(joinPreedit(convertWord("pythonkaku")), std::string("Python書く"));

    // 連続英語名詞（buildtool）は日本語化されず英語のまま維持
    EXPECT_EQ(joinPreedit(convertWord("buildtool")), std::string("buildtool"));

    // 非名詞機能語・一般動詞の抑制（takeni -> 竹に、from/with/this は en_dict 非採用）
    EXPECT_EQ(joinPreedit(convertWord("takeni")), std::string("竹に"));
    EXPECT_FALSE(rt.stage1().lookupEnDictExact("from").found);
    EXPECT_FALSE(rt.stage1().lookupEnDictExact("with").found);
    EXPECT_FALSE(rt.stage1().lookupEnDictExact("this").found);
}

// Issue #26 & #27: セッション E2E での未入力「・」非混入・名字過剰優先抑止・純粋人名維持
MOKZ_TEST(Issue26And27_SessionNoMiddleDotAndSurnameBalanceRegression) {
    mokz::EngineRuntime& rt = issueRuntime();
    mokz::MokzSession    s(rt);

    auto convertWord = [&](std::string_view romaji) {
        (void)s.reset();
        for (char c : romaji) {
            (void)sendVerified(s, asciiEv(c));
        }
        return sendVerified(s, specialEv(mokz::KeyCode::Space));
    };

    // 1. Issue #26: 「なんなんだよ」-> β で「何なんだよ」が 1 位、γ 候補窓にも未入力「・」が一切混入しないこと
    const auto nannBeta = convertWord("nannnandayo");
    EXPECT_EQ(nannBeta.mode, mokz::ImeMode::CONVERT_STAGE2);
    EXPECT_FALSE(nannBeta.candidates.visible);
    EXPECT_EQ(joinPreedit(nannBeta), std::string("何なんだよ"));
    EXPECT_EQ(nannBeta.charPos, 5); // 縦棒キャレットはコンポジション全体末尾

    const auto nannGamma = sendVerified(s, specialEv(mokz::KeyCode::Space));
    EXPECT_TRUE(nannGamma.candidates.visible);
    for (const auto& item : nannGamma.candidates.items) {
        EXPECT_EQ(item.find("・"), std::string::npos);
    }
    // mozc では γ の Enter は Commit -> IDLE（選択中候補を即確定。msime では β 復帰を維持）
    const std::string expectedGammaChoice =
        nannGamma.candidates.items[static_cast<size_t>(nannGamma.candidates.selectedIndex)];
    const auto nannCommit = sendVerified(s, specialEv(mokz::KeyCode::Enter));
    EXPECT_EQ(nannCommit.committedText, expectedGammaChoice);
    EXPECT_FALSE(nannCommit.candidates.visible);
    EXPECT_FALSE(nannCommit.hasComposition);

    s.setProfile(mokz::KeymapProfile::MsIme);
    (void)convertWord("nannnandayo");
    const auto nannGammaMs = sendVerified(s, specialEv(mokz::KeyCode::Space));
    EXPECT_TRUE(nannGammaMs.candidates.visible);
    const auto nannBackBeta = sendVerified(s, specialEv(mokz::KeyCode::Enter));
    EXPECT_TRUE(nannBackBeta.committedText.empty());
    EXPECT_FALSE(nannBackBeta.candidates.visible);
    EXPECT_EQ(nannBackBeta.mode, mokz::ImeMode::CONVERT_STAGE2);
    s.setProfile(mokz::KeymapProfile::Mozc);

    // 2. Issue #27: 競合読み「さとう」は一般語「砂糖」が 1 位かつ γ 候補に「佐藤」が出現
    const auto satouBeta = convertWord("satou");
    EXPECT_EQ(joinPreedit(satouBeta), std::string("砂糖"));
    const auto satouGamma = sendVerified(s, specialEv(mokz::KeyCode::Space));
    EXPECT_TRUE(satouGamma.candidates.visible);
    EXPECT_TRUE(std::find(satouGamma.candidates.items.begin(), satouGamma.candidates.items.end(), "佐藤") !=
                satouGamma.candidates.items.end());

    // 3. Issue #27: 純粋人名読み「たなか」および人名文脈「さとうさん」「たなかたろう」は人名・名字が 1 位
    EXPECT_EQ(joinPreedit(convertWord("tanaka")), std::string("田中"));
    EXPECT_EQ(joinPreedit(convertWord("satousan")), std::string("佐藤さん"));
    EXPECT_EQ(joinPreedit(convertWord("tanakatarou")), std::string("田中太郎"));
}

// Issue #56 (AUD-03): FallbackScratch 容量拡張と固定長バッファ超過ガード（85/86/120/121/171/500+ 文字の濁音・清音 F6/F7/F8）
MOKZ_TEST(Issue56_Aud03_FallbackScratchCapacityAndOverflowGuards) {
    static_assert(mokz::FallbackScratch::kBufCap >= mokz::kMaxPreeditBytes * 2u + 64u,
                  "FallbackScratch::kBufCap must accommodate full-preedit voiced halfwidth kana");
    EXPECT_TRUE(mokz::FallbackScratch::kBufCap >= mokz::kMaxPreeditBytes * 2u + 64u);

    // 1. 固定長変換ヘルパのオーバーフロー検知（outTruncated）ガード検証
    {
        char tinyBuf[12]{};
        bool trunc = false;
        const size_t nKata = mokz::KanaUtils::toFullWidthKatakanaFixed("がぎぐげご", tinyBuf, sizeof(tinyBuf), &trunc);
        EXPECT_TRUE(trunc);
        EXPECT_EQ(nKata, size_t{12});
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(std::string_view(tinyBuf, nKata)));

        trunc = false;
        const size_t nHalf = mokz::KanaUtils::toHalfWidthKanaFixed("がぎぐ", tinyBuf, sizeof(tinyBuf), &trunc);
        EXPECT_TRUE(trunc);
        EXPECT_EQ(nHalf, size_t{12}); // 「ｶﾞｷﾞ」の 2 文字 12B で安全打ち切り
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(std::string_view(tinyBuf, nHalf)));

        trunc = false;
        const size_t nRom = mokz::RomajiConverter::convertAsciiToKanaFixed("gagigugego", tinyBuf, sizeof(tinyBuf), &trunc);
        EXPECT_TRUE(trunc);
        EXPECT_EQ(nRom, size_t{12});
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(std::string_view(tinyBuf, nRom)));

        char okBuf[64]{};
        trunc = true;
        const size_t nHalfOk = mokz::KanaUtils::toHalfWidthKanaFixed("がぎぐ", okBuf, sizeof(okBuf), &trunc);
        EXPECT_FALSE(trunc);
        EXPECT_EQ(std::string(okBuf, nHalfOk), mokz::KanaUtils::toHalfWidthKana("がぎぐ"));
    }

    mokz::EngineRuntime& rt = issueRuntime();
    mokz::MokzSession    s(rt);

    auto makeRepeatedKana = [](std::string_view unit, size_t targetChars) {
        std::string out;
        while (mokz::KanaUtils::countUtf8Chars(out) < targetChars) {
            out += unit;
        }
        return mokz::KanaUtils::substrByUtf8Char(out, 0, static_cast<int>(targetChars));
    };

    // 2. 85 / 86 / 120 / 121 / 171 / 504 文字の濁音かな（半角膨張 3B->6B）および清音かなで
    //    ALPHA からの F6 / F7 / F8 と BETA 経由の F6 / F7 / F8 が一切切り捨てられないこと
    const size_t kBoundaryLens[] = {85u, 86u, 120u, 121u, 171u, 504u};
    const std::string_view kPatterns[] = {"がぎぐげごばびぶべぼ", "あいうえおかきくけこ"};

    for (std::string_view pat : kPatterns) {
        for (size_t len : kBoundaryLens) {
            const std::string hira = makeRepeatedKana(pat, len);
            EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(hira), len);
            const std::string expectedKata = mokz::KanaUtils::toFullWidthKatakana(hira);
            const std::string expectedHalf = mokz::KanaUtils::toHalfWidthKana(hira);

            // ALPHA -> F6 / F7 / F8
            s.restoreInputtingText(hira, static_cast<int>(len));
            const auto outF6 = sendVerified(s, specialEv(mokz::KeyCode::F6));
            EXPECT_EQ(outF6.mode, mokz::ImeMode::CONVERT_STAGE2);
            EXPECT_EQ(joinPreedit(outF6), hira);

            s.restoreInputtingText(hira, static_cast<int>(len));
            const auto outF7 = sendVerified(s, specialEv(mokz::KeyCode::F7));
            EXPECT_EQ(outF7.mode, mokz::ImeMode::CONVERT_STAGE2);
            EXPECT_EQ(joinPreedit(outF7), expectedKata);

            s.restoreInputtingText(hira, static_cast<int>(len));
            const auto outF8 = sendVerified(s, specialEv(mokz::KeyCode::F8));
            EXPECT_EQ(outF8.mode, mokz::ImeMode::CONVERT_STAGE2);
            EXPECT_EQ(joinPreedit(outF8), expectedHalf);

            // BETA 単一文節状態からの連続 F7 -> F8 -> F6
            const auto outF8AfterF7 = sendVerified(s, specialEv(mokz::KeyCode::F7));
            EXPECT_EQ(joinPreedit(outF8AfterF7), expectedKata);
            const auto outF8Again = sendVerified(s, specialEv(mokz::KeyCode::F8));
            EXPECT_EQ(joinPreedit(outF8Again), expectedHalf);
            const auto outF6Again = sendVerified(s, specialEv(mokz::KeyCode::F6));
            EXPECT_EQ(joinPreedit(outF6Again), hira);
        }
    }

    // 3. 長大生 ASCII ローマ字（tempAsciiMode_、400 ASCII -> 200 濁音かな = 600B かな / 1200B 半角カナ）での
    //    F6 / F7 / F8 強制かな化および reconvertFocusedAsJapanese() が旧 512B 境界を超えて切り捨てられないこと
    {
        (void)s.reset();
        EXPECT_TRUE(sendVerified(s, asciiEv('G', mokz::KeyMod_Shift)).consumed);
        EXPECT_TRUE(s.tempAsciiMode());
        // "Ga" + "gigugego" + ("gagigugego" * 39) = 400 ASCII -> 200 濁音かな文字
        std::string tailAscii = "agigugego";
        for (int i = 0; i < 39; ++i) tailAscii += "gagigugego";
        for (char c : tailAscii) {
            EXPECT_TRUE(sendVerified(s, asciiEv(c)).consumed);
        }
        std::string expected200Voiced;
        for (int i = 0; i < 40; ++i) expected200Voiced += "がぎぐげご";
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(expected200Voiced), size_t{200});
        EXPECT_TRUE(expected200Voiced.size() > 512u);

        const auto f8Out = sendVerified(s, specialEv(mokz::KeyCode::F8));
        EXPECT_EQ(f8Out.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(f8Out), mokz::KanaUtils::toHalfWidthKana(expected200Voiced));
        EXPECT_TRUE(joinPreedit(f8Out).size() == 1200u);

        const auto f7Out = sendVerified(s, specialEv(mokz::KeyCode::F7));
        EXPECT_EQ(joinPreedit(f7Out), mokz::KanaUtils::toFullWidthKatakana(expected200Voiced));

        const auto f6Out = sendVerified(s, specialEv(mokz::KeyCode::F6));
        EXPECT_EQ(joinPreedit(f6Out), expected200Voiced);

        // msime EPSILON からの長文 F8 も切り捨てゼロ
        s.setProfile(mokz::KeymapProfile::MsIme);
        const auto epsOut = sendVerified(s, specialEv(mokz::KeyCode::Escape));
        EXPECT_EQ(epsOut.mode, mokz::ImeMode::SEGMENT_EDITING);
        const auto epsF8 = sendVerified(s, specialEv(mokz::KeyCode::F8));
        EXPECT_EQ(epsF8.mode, mokz::ImeMode::CONVERT_STAGE2);
        EXPECT_EQ(joinPreedit(epsF8), mokz::KanaUtils::toHalfWidthKana(expected200Voiced));
        s.setProfile(mokz::KeymapProfile::Mozc);
    }
}

// Issue #56 (AUD-04): 120 文字超の長大かなスパンでのチャンク分割・非崩壊・UserDict 境界整合
MOKZ_TEST(Issue56_Aud04_LongKanaSpanChunkingAndUserDictIntegrity) {
    namespace fs = std::filesystem;
    const fs::path workDir = fs::temp_directory_path() / "mokz_test_issue56_aud04";
    std::error_code ec;
    fs::remove_all(workDir, ec);
    EXPECT_TRUE(createSyntheticDictForIssues(workDir));

    const fs::path userDir = workDir / "user";
    fs::create_directories(userDir, ec);
    const fs::path udPath = userDir / "user_dict.tsv";
    {
        std::ofstream ofs(udPath, std::ios::binary | std::ios::trunc);
        ofs << "あるごりずむ\t超特殊アルゴリズム\t名詞\n";
        ofs << "ぱらめーた\t特殊パラメータ\t名詞\n";
    }

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(workDir, userDir));
    rt.userDict().setEnabledNoLoad(true);
    rt.userDict().setPathNoLoad(udPath);
    const auto udWarnings = rt.userDict().loadFromFile(udPath);
    EXPECT_TRUE(udWarnings.empty());
    EXPECT_EQ(rt.userDict().size(), size_t{2});

    mokz::EngineWorkspace ws;

    auto verifySegmentInvariants = [](const std::string& preedit,
                                      const std::vector<mokz::ViterbiSegment>& segs) {
        const int totalChars = static_cast<int>(mokz::KanaUtils::countUtf8Chars(preedit));
        EXPECT_TRUE(segs.size() > 1u);
        int expectedStart = 0;
        std::string joinedYomi;
        for (const auto& seg : segs) {
            EXPECT_EQ(seg.startChar, expectedStart);
            EXPECT_TRUE(seg.endChar > seg.startChar);
            EXPECT_EQ(seg.endChar - seg.startChar,
                      static_cast<int>(mokz::KanaUtils::countUtf8Chars(seg.yomi)));
            EXPECT_EQ(seg.yomi,
                      mokz::KanaUtils::substrByUtf8Char(preedit, seg.startChar, seg.endChar - seg.startChar));
            EXPECT_FALSE(seg.word.empty());
            joinedYomi += seg.yomi;
            expectedStart = seg.endChar;
        }
        EXPECT_EQ(expectedStart, totalChars);
        EXPECT_EQ(joinedYomi, preedit);
    };

    auto makeSentenceOfExactChars = [](std::string_view unit, size_t targetChars) {
        std::string out;
        while (mokz::KanaUtils::countUtf8Chars(out) < targetChars) {
            out += unit;
        }
        return mokz::KanaUtils::substrByUtf8Char(out, 0, static_cast<int>(targetChars));
    };

    // 1. 85 / 120 / 121 / 171 / 505 文字（濁音「が」含有・清音のみ双方、句読点なし単一かなスパン）で
    //    1 巨大文節へ崩壊せず、startChar/endChar/yomi が厳密連続かつ末尾まで正しく漢字変換されること
    const size_t kSpanLens[] = {85u, 120u, 121u, 171u, 505u};
    // 濁音含む文: "にほんごのがくしゅうをする" (13文字) -> "日本語の学習をする"
    // 清音のみ文: "かんじをかく" (6文字) -> "漢字を書く"
    const std::pair<std::string_view, std::string_view> kSentences[] = {
        {"にほんごのがくしゅうをする", "日本語の学習をする"},
        {"かんじをかく", "漢字を書く"},
    };

    mokz::MokzSession session(rt);
    for (const auto& [unitYomi, expectedChunkKanji] : kSentences) {
        for (size_t targetLen : kSpanLens) {
            const std::string span = makeSentenceOfExactChars(unitYomi, targetLen);
            EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(span), targetLen);

            const auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, span);
            verifySegmentInvariants(span, segs);

            std::string fullConverted;
            for (const auto& seg : segs) fullConverted += seg.word;
            EXPECT_TRUE(fullConverted.find(expectedChunkKanji) != std::string::npos);
            // 120 文字を超えた後半チャンクでも正しく漢字変換されていること（先頭のみ変換して末尾が崩壊していないこと）
            if (targetLen > hp_ime::Stage1Engine::kMaxChars) {
                const size_t firstPos = fullConverted.find(expectedChunkKanji);
                const size_t lastPos  = fullConverted.rfind(expectedChunkKanji);
                EXPECT_TRUE(firstPos != std::string::npos);
                EXPECT_TRUE(lastPos != std::string::npos);
                EXPECT_TRUE(lastPos > firstPos);
            }

            // MokzSession 経由（Space -> β -> Enter 確定）でも複数文節かつ全文一致
            session.restoreInputtingText(span, static_cast<int>(targetLen));
            const auto beta = sendVerified(session, specialEv(mokz::KeyCode::Space));
            EXPECT_EQ(beta.mode, mokz::ImeMode::CONVERT_STAGE2);
            EXPECT_FALSE(beta.candidates.visible);
            EXPECT_TRUE(beta.preeditSegments.size() > 1u);
            EXPECT_EQ(joinPreedit(beta), fullConverted);
            const auto committed = sendVerified(session, specialEv(mokz::KeyCode::Enter));
            EXPECT_EQ(committed.committedText, fullConverted);
        }
    }

    // 2. チャンク境界（120 文字付近）を跨ぐ位置に配置された UserDictSnapshot 単語が分断されず、
    //    Stage 1 注入＋統一リスコア（Delta_user）で正しく変換されること
    {
        // "にほんごのがくしゅうを" (11文字) * 10 = 110文字 + "かんじを" (4文字) = 114文字 + "かくは" (3文字) = 117文字
        // -> char [117, 123) に "あるごりずむ" (6文字) が 120 文字境界を跨いで配置される
        std::string boundarySpan;
        for (int i = 0; i < 10; ++i) boundarySpan += "にほんごのがくしゅうを";
        boundarySpan += "かんじを";
        boundarySpan += "かくは";
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(boundarySpan), size_t{117});
        boundarySpan += "あるごりずむ"; // [117, 123) — 120 文字境界を跨ぐ
        boundarySpan += "をかく";
        for (int i = 0; i < 8; ++i) boundarySpan += "にほんごのがくしゅうをする";
        // さらに 230 文字付近にも 2 つ目の UserDict 単語 "ぱらめーた" を配置し 500 文字超へ拡張
        boundarySpan += "ぱらめーた";
        while (mokz::KanaUtils::countUtf8Chars(boundarySpan) < 510u) {
            boundarySpan += "にほんごのがくしゅうをする";
        }
        EXPECT_TRUE(mokz::KanaUtils::countUtf8Chars(boundarySpan) >= 510u);

        const auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, boundarySpan);
        verifySegmentInvariants(boundarySpan, segs);

        std::string joined;
        for (const auto& seg : segs) joined += seg.word;
        EXPECT_TRUE(joined.find("超特殊アルゴリズム") != std::string::npos);
        EXPECT_TRUE(joined.find("特殊パラメータ") != std::string::npos);

        // rankTopCandidates に 120 文字超スパンを渡しても 120 文字切り捨てにならず全文変換を返すこと
        std::vector<std::string> topRanked;
        mokz::ViterbiEngine::rankTopCandidates(rt, ws, boundarySpan, 4, topRanked);
        EXPECT_FALSE(topRanked.empty());
        EXPECT_EQ(topRanked[0], joined);
    }

    fs::remove_all(workDir, ec);
}

// #45 (ETA Ctrl+* 9種), #62 (ETA+BS 予測選択解除), #55 (CapsLock 正規化 & GAMMA Shift+Space)
MOKZ_TEST(Issue45And62And55_EtaCtrlKeysBackSpaceCancelAndShiftSpace) {
    namespace fs = std::filesystem;
    const fs::path workDir = fs::temp_directory_path() / "mokz_test_issue45_62_55";
    std::error_code ec;
    fs::remove_all(workDir, ec);
    EXPECT_TRUE(createSyntheticDictForIssues(workDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.init(workDir, workDir / "user"));
    // "にほん" プレフィクスで複数の予測候補が出るよう学習履歴を投入
    rt.history().recordCommit("にほん", "日本");
    rt.history().recordCommit("にほんご", "日本語");
    rt.history().recordCommit("にほんじん", "日本人");
    rt.history().recordCommit("にほんばし", "日本橋");

    for (mokz::KeymapProfile prof : {mokz::KeymapProfile::Mozc, mokz::KeymapProfile::MsIme}) {
        mokz::MokzSession s(rt);
        s.setProfile(prof);

        auto enterEta = [&]() {
            (void)s.reset();
            for (char c : std::string_view("nihonn")) {
                EXPECT_TRUE(sendVerified(s, asciiEv(c)).consumed);
            }
            auto eta = sendVerified(s, specialEv(mokz::KeyCode::Tab));
            EXPECT_EQ(s.state(), mokz::SessionState::ETA);
            EXPECT_TRUE(eta.candidates.visible);
            EXPECT_TRUE(eta.candidates.items.size() >= 3u);
            return eta;
        };

        // 1. #62: ETA + BackSpace / Shift+BackSpace は誤確定せず予測選択解除して ALPHA へ戻る
        for (const auto& bsEv : {
                 specialEv(mokz::KeyCode::BackSpace),
                 specialEv(mokz::KeyCode::BackSpace, mokz::KeyMod_Shift),
             }) {
            (void)enterEta();
            const auto out = sendVerified(s, bsEv);
            EXPECT_TRUE(out.consumed);
            EXPECT_EQ(s.state(), mokz::SessionState::ALPHA);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_TRUE(out.hasComposition);
            EXPECT_EQ(joinPreedit(out), std::string("にほん"));
        }

        // 2. #45: ETA の Ctrl+* 全 9 種（mozc / msime 差含む）
        // (a) Ctrl+Enter -> 選択中予測候補を確定 (PredictEnterCommit -> IDLE)
        {
            const auto eta = enterEta();
            const std::string chosen = eta.candidates.items[static_cast<size_t>(eta.candidates.selectedIndex)];
            const auto out = sendVerified(s, specialEv(mokz::KeyCode::Enter, mokz::KeyMod_Ctrl));
            EXPECT_TRUE(out.consumed);
            EXPECT_EQ(s.state(), mokz::SessionState::IDLE);
            EXPECT_EQ(out.committedText, chosen);
            EXPECT_FALSE(out.hasComposition);
        }

        // (b) Ctrl+BackSpace -> 予測選択解除して ALPHA 復帰
        {
            (void)enterEta();
            const auto out = sendVerified(s, specialEv(mokz::KeyCode::BackSpace, mokz::KeyMod_Ctrl));
            EXPECT_TRUE(out.consumed);
            EXPECT_EQ(s.state(), mokz::SessionState::ALPHA);
            EXPECT_TRUE(out.committedText.empty());
            EXPECT_EQ(joinPreedit(out), std::string("にほん"));
        }

        // (c) Ctrl+Z -> mozc は ALPHA 復帰 (consumed=true)、msime は PassThrough (consumed=false, ETA 維持)
        {
            (void)enterEta();
            const auto out = sendVerified(s, asciiEv('z', mokz::KeyMod_Ctrl));
            if (prof == mokz::KeymapProfile::Mozc) {
                EXPECT_TRUE(out.consumed);
                EXPECT_EQ(s.state(), mokz::SessionState::ALPHA);
                EXPECT_EQ(joinPreedit(out), std::string("にほん"));
            } else {
                EXPECT_FALSE(out.consumed);
                EXPECT_EQ(s.state(), mokz::SessionState::ETA);
            }
        }

        // (d) Ctrl+Down / Ctrl+N -> 次予測候補 (PredictNext), Ctrl+Right -> 末尾 (CandidateLast), Ctrl+Left -> 先頭 (CandidateFirst)
        {
            const auto eta = enterEta();
            const int total = static_cast<int>(eta.candidates.items.size());
            EXPECT_EQ(eta.candidates.selectedIndex, 0);

            const auto d1 = sendVerified(s, specialEv(mokz::KeyCode::Down, mokz::KeyMod_Ctrl));
            EXPECT_TRUE(d1.consumed);
            EXPECT_EQ(s.state(), mokz::SessionState::ETA);
            EXPECT_EQ(d1.candidates.selectedIndex, 1);

            const auto n2 = sendVerified(s, asciiEv('n', mokz::KeyMod_Ctrl));
            EXPECT_TRUE(n2.consumed);
            EXPECT_EQ(s.state(), mokz::SessionState::ETA);
            EXPECT_EQ(n2.candidates.selectedIndex, 2);

            const auto lastOut = sendVerified(s, specialEv(mokz::KeyCode::Right, mokz::KeyMod_Ctrl));
            EXPECT_TRUE(lastOut.consumed);
            EXPECT_EQ(s.state(), mokz::SessionState::ETA);
            EXPECT_EQ(lastOut.candidates.selectedIndex, total - 1);

            const auto firstOut = sendVerified(s, specialEv(mokz::KeyCode::Left, mokz::KeyMod_Ctrl));
            EXPECT_TRUE(firstOut.consumed);
            EXPECT_EQ(s.state(), mokz::SessionState::ETA);
            EXPECT_EQ(firstOut.candidates.selectedIndex, 0);
        }

        // (e) Ctrl+D / Ctrl+Delete -> 学習候補削除 (PurgeCandidate) が両プロファイルで消費されること
        {
            rt.history().recordCommit("にほんてすと1", "日本テスト1");
            rt.history().recordCommit("にほんてすと2", "日本テスト2");
            (void)s.reset();
            for (char c : std::string_view("nihontesuto")) {
                EXPECT_TRUE(sendVerified(s, asciiEv(c)).consumed);
            }
            const auto eta1 = sendVerified(s, specialEv(mokz::KeyCode::Tab));
            EXPECT_EQ(s.state(), mokz::SessionState::ETA);
            EXPECT_TRUE(eta1.candidates.items.size() >= 2u);
            const auto purgedD = sendVerified(s, asciiEv('d', mokz::KeyMod_Ctrl));
            EXPECT_TRUE(purgedD.consumed);

            if (s.state() != mokz::SessionState::ETA) {
                (void)s.reset();
                for (char c : std::string_view("nihontesuto")) {
                    EXPECT_TRUE(sendVerified(s, asciiEv(c)).consumed);
                }
                (void)sendVerified(s, specialEv(mokz::KeyCode::Tab));
            }
            EXPECT_EQ(s.state(), mokz::SessionState::ETA);
            const auto purgedDel = sendVerified(s, specialEv(mokz::KeyCode::Delete, mokz::KeyMod_Ctrl));
            EXPECT_TRUE(purgedDel.consumed);
        }

        // 3. #55: CapsLock ON (!hasShift, 'N','I','H','O','N' + Enter) は通常ローマ字「にほん」になること
        {
            (void)s.reset();
            mokz::SessionOutput out;
            for (char c : std::string_view("NIHON")) {
                out = sendVerified(s, asciiEv(c, mokz::KeyMod_None));
                EXPECT_TRUE(out.consumed);
            }
            EXPECT_FALSE(s.tempAsciiMode());
            EXPECT_EQ(joinPreedit(out), std::string("にほn"));
            const auto ent = sendVerified(s, specialEv(mokz::KeyCode::Enter));
            EXPECT_EQ(ent.committedText, std::string("にほん"));
        }

        // 4. #55: GAMMA の Shift+Space（KeyCode::Space と PrintableAscii(' ') 双方）で前候補移動、
        //         IDLE の Shift+Space は半角スペースを維持すること
        for (const auto& shiftSpaceEv : {
                 specialEv(mokz::KeyCode::Space, mokz::KeyMod_Shift),
                 asciiEv(' ', mokz::KeyMod_Shift),
             }) {
            (void)s.reset();
            const auto idleSp = sendVerified(s, shiftSpaceEv);
            EXPECT_TRUE(idleSp.consumed);
            EXPECT_EQ(idleSp.committedText, std::string(" "));

            for (char c : std::string_view("kanji")) {
                (void)sendVerified(s, asciiEv(c));
            }
            (void)sendVerified(s, specialEv(mokz::KeyCode::Space)); // BETA
            const auto g0 = sendVerified(s, specialEv(mokz::KeyCode::Space)); // GAMMA idx 0
            EXPECT_EQ(s.state(), mokz::SessionState::GAMMA);
            EXPECT_TRUE(g0.candidates.items.size() >= 2u);
            const int idx0 = g0.candidates.selectedIndex;
            const auto g1 = sendVerified(s, specialEv(mokz::KeyCode::Space));
            EXPECT_EQ(g1.candidates.selectedIndex, idx0 + 1);
            const auto gPrev = sendVerified(s, shiftSpaceEv);
            EXPECT_TRUE(gPrev.consumed);
            EXPECT_EQ(s.state(), mokz::SessionState::GAMMA);
            EXPECT_EQ(gPrev.candidates.selectedIndex, idx0);
        }
    }

    fs::remove_all(workDir, ec);
}

// Issue #64: 未登録カタカナ＋長音「ー」分裂防止（語幹吸収・1文字カタカナ片結合・非結合境界・candidates 整合）
MOKZ_TEST(Issue64_KatakanaFragmentAndProlongedMarkMerge) {
    using mokz::POS_ADJ;
    using mokz::POS_NOUN;
    using mokz::POS_PARTICLE;
    using mokz::ViterbiEngine;
    using RawSeg = ViterbiEngine::RawSegment;

    auto mkRaw = [](int s, int e, std::string w, std::string y, mokz::POS p = POS_NOUN,
                    uint16_t lpos = 1851u, uint16_t rpos = 1851u) {
        return RawSeg{s, e, std::move(w), y, y, "", p, false, lpos, rpos, rpos, 0u};
    };

    // 1. ワ|ン|ラ|イ|ナ|ー|という|最適な -> ワンライナーという | 最適な
    {
        const std::vector<RawSeg> input = {
            mkRaw(0, 1, "ワ", "わ"),
            mkRaw(1, 2, "ン", "ん"),
            mkRaw(2, 3, "ラ", "ら"),
            mkRaw(3, 4, "イ", "い"),
            mkRaw(4, 5, "ナ", "な"),
            mkRaw(5, 6, "ー", "ー"),
            mkRaw(6, 9, "という", "という", POS_PARTICLE, 300u, 300u),
            mkRaw(9, 12, "最適な", "さいてきな", POS_ADJ, 2200u, 2200u),
        };
        const auto merged = ViterbiEngine::mergeRawSegments(input, {});
        EXPECT_EQ(merged.size(), size_t{2});
        EXPECT_EQ(merged[0].word, std::string("ワンライナーという"));
        EXPECT_EQ(merged[0].yomi, std::string("わんらいなーという"));
        EXPECT_EQ(merged[0].stemYomi, std::string("わんらいなー"));
        EXPECT_EQ(merged[0].suffixWord, std::string("という"));
        EXPECT_EQ(merged[0].suffixLeftPosId, static_cast<uint16_t>(300u));
        EXPECT_EQ(merged[1].word, std::string("最適な"));

        // CandidateBuilder 側でも候補 0 が "ワ" に戻らず "ワンライナーという" を維持すること
        mokz::EngineRuntime rt;
        mokz::EngineWorkspace ws;
        std::vector<mokz::ViterbiSegment> vSegs = {
            mokz::ViterbiSegment{
                merged[0].startChar, merged[0].endChar,
                merged[0].word, merged[0].yomi, merged[0].stemYomi, merged[0].suffixWord,
                0, false, merged[0].stemRightPosId, merged[0].suffixLeftPosId},
            mokz::ViterbiSegment{
                merged[1].startChar, merged[1].endChar,
                merged[1].word, merged[1].yomi, merged[1].stemYomi, merged[1].suffixWord,
                0, false, merged[1].stemRightPosId, merged[1].suffixLeftPosId},
        };
        std::vector<mokz::CandidateEntry> entries;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "わんらいなーというさいてきな", "", vSegs, 0, entries);
        EXPECT_TRUE(!entries.empty());
        EXPECT_EQ(entries[0].text, std::string("ワンライナーという"));
    }

    // 2. 先頭長音「ー」が後続助詞に付いたノード ("ーという") でも「ー」だけ語幹へ吸収し、
    //    "という" を接尾付属語として分離維持すること
    {
        const std::vector<RawSeg> input = {
            mkRaw(0, 5, "ワンライナ", "わんらいな"),
            mkRaw(5, 9, "ーという", "ーという", POS_PARTICLE, 300u, 300u),
        };
        const auto merged = ViterbiEngine::mergeRawSegments(input, {});
        EXPECT_EQ(merged.size(), size_t{1});
        EXPECT_EQ(merged[0].word, std::string("ワンライナーという"));
        EXPECT_EQ(merged[0].stemYomi, std::string("わんらいなー"));
        EXPECT_EQ(merged[0].suffixWord, std::string("という"));
    }

    // 3. コンテ|ナ|ー -> コンテナー / ブロック|チェ|ー|ン -> ブロック | チェーン
    {
        const auto c1 = ViterbiEngine::mergeRawSegments({
            mkRaw(0, 3, "コンテ", "こんて"),
            mkRaw(3, 4, "ナ", "な"),
            mkRaw(4, 5, "ー", "ー"),
        }, {});
        EXPECT_EQ(c1.size(), size_t{1});
        EXPECT_EQ(c1[0].word, std::string("コンテナー"));
        EXPECT_EQ(c1[0].stemYomi, std::string("こんてなー"));

        const auto c2 = ViterbiEngine::mergeRawSegments({
            mkRaw(0, 4, "ブロック", "ぶろっく"),
            mkRaw(4, 6, "チェ", "ちぇ"),
            mkRaw(6, 7, "ー", "ー"),
            mkRaw(7, 8, "ン", "ん"),
        }, {});
        EXPECT_EQ(c2.size(), size_t{2});
        EXPECT_EQ(c2[0].word, std::string("ブロック"));
        EXPECT_EQ(c2[1].word, std::string("チェーン"));
    }

    // 4. カメラ|ケース（2文字以上同士）は非結合
    {
        const auto merged = ViterbiEngine::mergeRawSegments({
            mkRaw(0, 3, "カメラ", "かめら"),
            mkRaw(3, 6, "ケース", "けーす"),
        }, {});
        EXPECT_EQ(merged.size(), size_t{2});
        EXPECT_EQ(merged[0].word, std::string("カメラ"));
        EXPECT_EQ(merged[1].word, std::string("ケース"));
    }

    // 5. localFbSet（強制境界）が指定されている場合は「ー」も 1 文字カタカナも非結合
    {
        const std::vector<RawSeg> input = {
            mkRaw(0, 5, "ワンライナ", "わんらいな"),
            mkRaw(5, 6, "ー", "ー"),
        };
        const auto merged = ViterbiEngine::mergeRawSegments(input, {5});
        EXPECT_EQ(merged.size(), size_t{2});
        EXPECT_EQ(merged[0].word, std::string("ワンライナ"));
        EXPECT_EQ(merged[1].word, std::string("ー"));
    }

    // 6. 「 / 。 / ・ 直後の「ー」非吸収、中黒「・」非結合
    {
        for (const char* punct : {"「", "。", "・"}) {
            const auto merged = ViterbiEngine::mergeRawSegments({
                mkRaw(0, 1, punct, punct, mokz::POS_PUNCT, 2643u, 2643u),
                mkRaw(1, 2, "ー", "ー"),
            }, {});
            EXPECT_EQ(merged.size(), size_t{2});
            EXPECT_EQ(merged[0].word, std::string(punct));
            EXPECT_EQ(merged[1].word, std::string("ー"));
        }
        const auto dotKata = ViterbiEngine::mergeRawSegments({
            mkRaw(0, 1, "ワ", "わ"),
            mkRaw(1, 2, "・", "・", mokz::POS_PUNCT, 2643u, 2643u),
            mkRaw(2, 3, "ン", "ん"),
        }, {});
        EXPECT_EQ(dotKata.size(), size_t{3});
    }
}

// Issue #65: 複数文節・助詞付き文節での exactLookupTokens Recall 補完と非文法結合ガード
MOKZ_TEST(Issue65_MultiSegmentAndSuffixExactLookupRecall) {
    namespace fs = std::filesystem;
    const fs::path workDir = fs::temp_directory_path() / "mokz_test_issue65_recall";
    std::error_code ec;
    fs::remove_all(workDir, ec);
    fs::create_directories(workDir, ec);

    struct DictItem {
        std::string yomi;
        std::string surf;
        uint16_t    pos;
        int16_t     cost;
    };
    const std::vector<DictItem> entries = {
        {"きがい", "危害", 1851u, 2400},
        {"きがい", "きがい", 1851u, 2500},
        {"きがい", "機外", 1851u, 2520},
        {"きがい", "候0", 1851u, 2530},
        {"きがい", "候1", 1851u, 2540},
        {"きがい", "候2", 1851u, 2550},
        {"きがい", "候3", 1851u, 2560},
        {"きがい", "候4", 1851u, 2570},
        {"きがい", "候5", 1851u, 2580},
        {"きがい", "候6", 1851u, 2590},
        {"きがい", "候7", 1851u, 2600},
        {"きがい", "候8", 1851u, 2610},
        {"きがい", "気概", 1851u, 3200},
        {"きがい", "己亥", 1851u, 3300},
        {"きがい", "木飼", 1923u, 3400},
        {"きがい", "期外NG", 12u, 3500},    // 副詞相当: が(369) への接続コスト差 4000 > 2000 で除外されるべき
        {"きがい", "、NG", 2643u, 3550},     // 句読点 POS: 接尾結合から除外されるべき
        {"が", "が", 369u, 1000},
        {"ある", "ある", 500u, 1200},
        {"です", "です", 172u, 1200},
    };

    marisa::Keyset ks;
    std::map<std::string, std::vector<DictItem>> grouped;
    for (const auto& e : entries) grouped[e.yomi].push_back(e);
    for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());
    marisa::Trie trie;
    trie.build(ks);

    const fs::path triePath = workDir / "tmp.marisa";
    trie.save(triePath.string().c_str());
    std::ifstream tif(triePath, std::ios::binary);
    std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)),
                                std::istreambuf_iterator<char>());
    tif.close();
    fs::remove(triePath, ec);

    std::vector<uint32_t> tokenOffsets(trie.size() + 1u, 0u);
    std::vector<hp_ime::WordToken> tokens;
    std::string strPool;
    marisa::Agent ag;
    std::vector<std::vector<DictItem>> byId(trie.size());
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
            wt.flags        = 0u;
            tokens.push_back(wt);
        }
    }
    tokenOffsets[trie.size()] = static_cast<uint32_t>(tokens.size());

    constexpr uint32_t kPosDim = 2672u;
    std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 500);
    for (uint32_t r = 0; r < kPosDim; ++r) {
        posMatrix[static_cast<size_t>(r) * kPosDim + 0u] = 0;
    }
    posMatrix[static_cast<size_t>(1851u) * kPosDim + 369u] = 500;
    posMatrix[static_cast<size_t>(1923u) * kPosDim + 369u] = 900;  // 差分 +400 <= 2000 (許可)
    posMatrix[static_cast<size_t>(12u)   * kPosDim + 369u] = 4500; // 差分 +4000 > 2000 (拒否)

    hp_ime::DictHeader dh{};
    std::memcpy(dh.magic, "MYIMEDIC", 8);
    dh.version                 = 1u;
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
        std::ofstream ofs(workDir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
    }

    hp_ime::KenLM4Header lh{};
    std::memcpy(lh.magic, "MYKENLM4", 8);
    lh.version = 1u;
    const uint64_t lmOff =
        hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
    for (int i = 0; i < 4; ++i) {
        lh.counts[i]  = 0u;
        lh.offsets[i] = lmOff;
    }
    std::vector<char> lmBuf(lmOff, 0);
    std::memcpy(lmBuf.data(), &lh, sizeof(lh));
    {
        std::ofstream ofs(workDir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        ofs.write(lmBuf.data(), static_cast<std::streamsize>(lmBuf.size()));
    }

    constexpr uint32_t kVocab = 16u;
    auto align64Sz = [](size_t v) { return (v + 63u) & ~size_t(63u); };
    hp_ime::RerankerHeader rhdr{};
    std::memcpy(rhdr.magic, "MYGRULM1", 8);
    rhdr.version         = 1u;
    rhdr.vocab_size      = kVocab;
    rhdr.embed_dim       = 64u;
    rhdr.hidden_dim      = 128u;
    rhdr.num_layers      = 2u;
    rhdr.char_map_count  = 1u;
    rhdr.char_map_offset = 64u;
    rhdr.weights_offset  = 128u;
    size_t off           = rhdr.weights_offset;
    auto advance         = [&](size_t len) { off = align64Sz(off + len); };
    advance(kVocab * 64u); advance(kVocab * sizeof(float));
    advance(384u * 64u); advance(384u * sizeof(float)); advance(384u * sizeof(float));
    advance(384u * 128u); advance(384u * sizeof(float)); advance(384u * sizeof(float));
    advance(384u * 128u); advance(384u * sizeof(float)); advance(384u * sizeof(float));
    advance(384u * 128u); advance(384u * sizeof(float)); advance(384u * sizeof(float));
    advance(64u * 128u); advance(64u * sizeof(float)); advance(64u * sizeof(float));
    advance(kVocab * sizeof(float));
    std::vector<char> rrBuf(off, 0);
    std::memcpy(rrBuf.data(), &rhdr, sizeof(rhdr));
    {
        std::ofstream ofs(workDir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(workDir));
    mokz::EngineWorkspace ws;

    auto containsText = [](const std::vector<mokz::CandidateEntry>& entries, std::string_view target) {
        for (const auto& e : entries) {
            if (e.text == target) return true;
        }
        return false;
    };

    // 1. convertToSegments が stemRightPosId / suffixLeftPosId を保持すること
    {
        const auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, "きがいがある", mokz::emptyIntSet());
        EXPECT_TRUE(segs.size() >= 2u);
        EXPECT_EQ(segs[0].stemYomi, std::string("きがい"));
        EXPECT_EQ(segs[0].suffixWord, std::string("が"));
        EXPECT_EQ(segs[0].stemRightPosId, static_cast<uint16_t>(1851u));
        EXPECT_EQ(segs[0].suffixLeftPosId, static_cast<uint16_t>(369u));
    }

    // 2. 複数文節 + 助詞付き (size()==2, stemYomi+suffixWord):
    //    nbestStem (上位8件) から漏れた「気概が」「己亥が」「木飼が」が復元され、
    //    1 位「危害が」は崩れず、非文法・句読点 POS の「期外NGが」「、NGが」は除外されること
    {
        const std::vector<mokz::ViterbiSegment> segs = {
            mokz::ViterbiSegment{0, 4, "危害が", "きがいが", "きがい", "が", 0, false, 1851u, 369u},
            mokz::ViterbiSegment{4, 6, "ある", "ある", "ある", "", 0, false, 500u, 0u},
        };
        std::vector<mokz::CandidateEntry> candEntries;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "きがいがある", "", segs, 0, candEntries);
        EXPECT_TRUE(!candEntries.empty());
        EXPECT_EQ(candEntries[0].text, std::string("危害が"));
        EXPECT_TRUE(containsText(candEntries, "気概が"));
        EXPECT_TRUE(containsText(candEntries, "己亥が"));
        EXPECT_TRUE(containsText(candEntries, "木飼が"));
        EXPECT_FALSE(containsText(candEntries, "期外NGが"));
        EXPECT_FALSE(containsText(candEntries, "、NGが"));
    }

    // 3. 複数文節 + 助詞なし (size()==2, suffixWord.empty()): ステップ 6 で「気概」が復元されること
    {
        const std::vector<mokz::ViterbiSegment> segs = {
            mokz::ViterbiSegment{0, 3, "危害", "きがい", "きがい", "", 0, false, 1851u, 0u},
            mokz::ViterbiSegment{3, 5, "です", "です", "です", "", 0, false, 172u, 0u},
        };
        std::vector<mokz::CandidateEntry> candEntries;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "きがいです", "", segs, 0, candEntries);
        EXPECT_TRUE(!candEntries.empty());
        EXPECT_EQ(candEntries[0].text, std::string("危害"));
        EXPECT_TRUE(containsText(candEntries, "気概"));
    }

    fs::remove_all(workDir, ec);
}

// Issue #67: BETA/GAMMA キー整合・複数文節照合・Step 6 復活候補への履歴反映
MOKZ_TEST(Issue67_MultiSegStemGammaCommitAndStep6History) {
    namespace fs = std::filesystem;
    const fs::path workDir = fs::temp_directory_path() / "mokz_test_issue67_session";
    const fs::path userDir = workDir / "user";
    std::error_code ec;
    fs::remove_all(workDir, ec);
    fs::create_directories(userDir, ec);

    struct DictItem {
        std::string yomi;
        std::string surf;
        uint16_t    pos;
        int16_t     cost;
    };
    std::vector<DictItem> dictEntries = {
        {"きがい", "危害", 1851u, 2400},
        {"きがい", "機外", 1851u, 2480},
    };
    for (int i = 0; i < 16; ++i) {
        dictEntries.push_back({"きがい", "候" + std::to_string(i), 1851u,
                               static_cast<int16_t>(2500 + i * 10)});
    }
    dictEntries.push_back({"きがい", "気概", 1851u, 3000});
    dictEntries.push_back({"きがい", "己亥", 1851u, 3100});
    dictEntries.push_back({"きがい", "期外NG", 12u, 3200});
    dictEntries.push_back({"きがい", "、NG", 2643u, 3250});
    dictEntries.push_back({"が", "が", 369u, 1000});
    dictEntries.push_back({"を", "を", 369u, 1000});
    dictEntries.push_back({"ある", "ある", 500u, 1200});

    marisa::Keyset ks;
    std::map<std::string, std::vector<DictItem>> grouped;
    for (const auto& e : dictEntries) grouped[e.yomi].push_back(e);
    for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());
    marisa::Trie trie;
    trie.build(ks);

    const fs::path triePath = workDir / "tmp.marisa";
    trie.save(triePath.string().c_str());
    std::ifstream tif(triePath, std::ios::binary);
    std::vector<char> trieBytes((std::istreambuf_iterator<char>(tif)),
                                std::istreambuf_iterator<char>());
    tif.close();
    fs::remove(triePath, ec);

    std::vector<uint32_t> tokenOffsets(trie.size() + 1u, 0u);
    std::vector<hp_ime::WordToken> tokens;
    std::string strPool;
    marisa::Agent ag;
    std::vector<std::vector<DictItem>> byId(trie.size());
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
            wt.flags        = 0u;
            tokens.push_back(wt);
        }
    }
    tokenOffsets[trie.size()] = static_cast<uint32_t>(tokens.size());

    constexpr uint32_t kPosDim = 2672u;
    std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 500);
    for (uint32_t r = 0; r < kPosDim; ++r) {
        posMatrix[static_cast<size_t>(r) * kPosDim + 0u] = 0;
    }
    posMatrix[static_cast<size_t>(1851u) * kPosDim + 369u] = 500;
    posMatrix[static_cast<size_t>(12u)   * kPosDim + 369u] = 4500;

    hp_ime::DictHeader dh{};
    std::memcpy(dh.magic, "MYIMEDIC", 8);
    dh.version                 = 1u;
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
        std::ofstream ofs(workDir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
    }

    hp_ime::KenLM4Header lh{};
    std::memcpy(lh.magic, "MYKENLM4", 8);
    lh.version = 1u;
    const uint64_t lmOff =
        hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
    for (int i = 0; i < 4; ++i) {
        lh.counts[i]  = 0u;
        lh.offsets[i] = lmOff;
    }
    std::vector<char> lmBuf(lmOff, 0);
    std::memcpy(lmBuf.data(), &lh, sizeof(lh));
    {
        std::ofstream ofs(workDir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        ofs.write(lmBuf.data(), static_cast<std::streamsize>(lmBuf.size()));
    }

    constexpr uint32_t kVocab = 16u;
    auto align64Sz = [](size_t v) { return (v + 63u) & ~size_t(63u); };
    hp_ime::RerankerHeader rhdr{};
    std::memcpy(rhdr.magic, "MYGRULM1", 8);
    rhdr.version         = 1u;
    rhdr.vocab_size      = kVocab;
    rhdr.embed_dim       = 64u;
    rhdr.hidden_dim      = 128u;
    rhdr.num_layers      = 2u;
    rhdr.char_map_count  = 1u;
    rhdr.char_map_offset = 64u;
    rhdr.weights_offset  = 128u;
    size_t off           = rhdr.weights_offset;
    auto advance         = [&](size_t len) { off = align64Sz(off + len); };
    advance(kVocab * 64u); advance(kVocab * sizeof(float));
    advance(384u * 64u); advance(384u * sizeof(float)); advance(384u * sizeof(float));
    advance(384u * 128u); advance(384u * sizeof(float)); advance(384u * sizeof(float));
    advance(384u * 128u); advance(384u * sizeof(float)); advance(384u * sizeof(float));
    advance(384u * 128u); advance(384u * sizeof(float)); advance(384u * sizeof(float));
    advance(64u * 128u); advance(64u * sizeof(float)); advance(64u * sizeof(float));
    advance(kVocab * sizeof(float));
    std::vector<char> rrBuf(off, 0);
    std::memcpy(rrBuf.data(), &rhdr, sizeof(rhdr));
    {
        std::ofstream ofs(workDir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }

    auto findIndex = [](const std::vector<mokz::CandidateEntry>& list, std::string_view target) -> int {
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i].text == target) return static_cast<int>(i);
        }
        return -1;
    };

    auto rtPtr = std::make_unique<mokz::EngineRuntime>();
    auto& rt = *rtPtr;
    EXPECT_TRUE(rt.init(workDir, userDir));
    mokz::EngineWorkspace ws;

    // 1. Step 6 復活候補（Top-16 外の「気概」）が履歴ありで 2 位へ昇格し、
    //    learning_rescore=false 時は Step 6 元の後方位置へ戻ること（#65 ガード維持含む）
    {
        const std::vector<mokz::ViterbiSegment> segs = {
            mokz::ViterbiSegment{0, 4, "危害が", "きがいが", "きがい", "が", 0, false, 1851u, 369u},
            mokz::ViterbiSegment{4, 6, "ある", "ある", "ある", "", 0, false, 500u, 0u},
        };
        std::vector<mokz::CandidateEntry> before;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "きがいがある", "", segs, 0, before);
        const int idxBefore = findIndex(before, "気概が");
        EXPECT_TRUE(idxBefore >= 10);

        rt.history().recordCommit("きがい", "気概");
        rt.history().recordCommit("きがい", "期外NG");
        rt.history().recordCommit("きがい", "、NG");

        std::vector<mokz::CandidateEntry> after;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "きがいがある", "", segs, 0, after);
        EXPECT_TRUE(!after.empty());
        if (!after.empty()) EXPECT_EQ(after[0].text, std::string("危害が"));
        EXPECT_EQ(findIndex(after, "気概が"), 1);
        EXPECT_EQ(findIndex(after, "期外NGが"), -1);
        EXPECT_EQ(findIndex(after, "、NGが"), -1);

        // learning_rescore=false では Step 6 昇格が無効
        rt.setLearningRescoreEnabled(false);
        std::vector<mokz::CandidateEntry> disabled;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "きがいがある", "", segs, 0, disabled);
        EXPECT_EQ(findIndex(disabled, "気概が"), idxBefore);
        rt.setLearningRescoreEnabled(true);
    }

    // 2. BETA 助詞付き確定 (stemYomi, stemWord) -> 次回「きがいが」「きがい」「きがいを」「きがいがある」で
    //    Stage 2 の segLists 走査により履歴スコアが乗ること
    {
        const auto segsGa = mokz::ViterbiEngine::convertToSegments(
            rt, ws, "きがいが", mokz::emptyIntSet());
        EXPECT_TRUE(segsGa.size() == 1u);
        if (!segsGa.empty()) {
            EXPECT_EQ(segsGa[0].stemYomi, std::string("きがい"));
            EXPECT_EQ(segsGa[0].suffixWord, std::string("が"));
        }

        // 機外(2480) は 危害(2400) と差 80 (0.096 log-odds) -> 1回確定 (+0.589) で全パターン逆転
        rt.history().recordCommit("きがい", "機外");
        const auto sGa = mokz::ViterbiEngine::convertToSegments(rt, ws, "きがいが", mokz::emptyIntSet());
        const auto sStem = mokz::ViterbiEngine::convertToSegments(rt, ws, "きがい", mokz::emptyIntSet());
        const auto sWo = mokz::ViterbiEngine::convertToSegments(rt, ws, "きがいを", mokz::emptyIntSet());
        const auto sMulti = mokz::ViterbiEngine::convertToSegments(rt, ws, "きがいがある", mokz::emptyIntSet());
        EXPECT_TRUE(!sGa.empty() && !sStem.empty() && !sWo.empty() && !sMulti.empty());
        if (!sGa.empty()) EXPECT_EQ(sGa[0].word, std::string("機外が"));
        if (!sStem.empty()) EXPECT_EQ(sStem[0].word, std::string("機外"));
        if (!sWo.empty()) EXPECT_EQ(sWo[0].word, std::string("機外を"));
        if (!sMulti.empty()) EXPECT_EQ(sMulti[0].word, std::string("機外が"));

        // 既存ユーザー互換: 旧 (yomi, chosen) 形式で入っている履歴も読取側 wholeDelta で引き続き効く
        rt.history().recordCommit("きがいが", "危害が");
        rt.history().recordCommit("きがいが", "危害が");
        rt.history().recordCommit("きがいが", "危害が");
        const auto sLegacy = mokz::ViterbiEngine::convertToSegments(rt, ws, "きがいが", mokz::emptyIntSet());
        EXPECT_TRUE(!sLegacy.empty());
        if (!sLegacy.empty()) EXPECT_EQ(sLegacy[0].word, std::string("危害が"));
    }

    // 3. GAMMA 単文節全体確定も BETA と同様に (stemYomi, stemWord) で記録されること
    {
        const fs::path gDir = workDir / "gamma_user";
        fs::create_directories(gDir, ec);
        auto grtPtr = std::make_unique<mokz::EngineRuntime>();
        auto& grt = *grtPtr;
        EXPECT_TRUE(grt.init(workDir, gDir));
        auto sessionPtr = std::make_unique<mokz::MokzSession>(grt);
        auto& session = *sessionPtr;

        auto pressAscii = [&](char c) {
            mokz::KeyEvent ev{};
            ev.code = mokz::KeyCode::PrintableAscii;
            ev.ascii = c;
            return session.handleKeyEvent(ev);
        };
        auto pressCode = [&](mokz::KeyCode code) {
            mokz::KeyEvent ev{};
            ev.code = code;
            return session.handleKeyEvent(ev);
        };

        for (char c : std::string("kigaiga")) (void)pressAscii(c);
        (void)pressCode(mokz::KeyCode::Space); // ALPHA -> BETA
        auto gammaOut = pressCode(mokz::KeyCode::Space); // BETA -> GAMMA (ポップアップ開)
        EXPECT_EQ(session.state(), mokz::SessionState::GAMMA);
        const int targetIdx = [&]() {
            for (size_t i = 0; i < gammaOut.candidates.items.size(); ++i) {
                if (gammaOut.candidates.items[i] == "機外が") return static_cast<int>(i);
            }
            return -1;
        }();
        EXPECT_TRUE(targetIdx >= 0);
        const auto selOut = session.selectCandidate(targetIdx);
        EXPECT_EQ(selOut.committedText, std::string("機外が"));

        // GAMMA 単文節全体確定でも語幹キー ("きがい", "機外") で保存され、助詞付き全体キーは作られない
        EXPECT_TRUE(grt.history().lookupHistoryBin("きがい", "機外").found);
        EXPECT_FALSE(grt.history().lookupHistoryBin("きがいが", "機外が").found);

        // 単体読み「きがい」・別助詞「きがいを」でも 1 位へ反映される
        mokz::EngineWorkspace gws;
        const auto gStem = mokz::ViterbiEngine::convertToSegments(grt, gws, "きがい", mokz::emptyIntSet());
        const auto gWo = mokz::ViterbiEngine::convertToSegments(grt, gws, "きがいを", mokz::emptyIntSet());
        EXPECT_TRUE(!gStem.empty() && !gWo.empty());
        if (!gStem.empty()) EXPECT_EQ(gStem[0].word, std::string("機外"));
        if (!gWo.empty()) EXPECT_EQ(gWo[0].word, std::string("機外を"));

        // Undo 確定時は語幹キーに記録されること
        const auto undoOut = [&]() {
            mokz::KeyEvent ev{};
            ev.code = mokz::KeyCode::BackSpace;
            ev.modifiers = mokz::KeyMod_Ctrl;
            return session.handleKeyEvent(ev);
        }();
        EXPECT_TRUE(undoOut.undoCommit.active);
        session.confirmUndoCommit();
        EXPECT_EQ(grt.history().lookupHistoryBin("きがい", "機外").undoCount, uint16_t{1u});
    }

    fs::remove_all(workDir, ec);
}

MOKZ_TEST_MAIN()
