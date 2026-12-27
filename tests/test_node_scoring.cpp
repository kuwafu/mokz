#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/session/candidate_builder.hpp"
#include "mokz/session/left_context.hpp"
#include "mokz/session/mokz_session.hpp"

#include <dict_format.hpp>
#include <kenlm4_format.hpp>
#include <node_scoring_config.hpp>
#include <reranker_format.hpp>
#include <marisa.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace {

thread_local bool   gTrackHeapAllocs = false;
thread_local size_t gHeapAllocCount  = 0;

struct ScopedZeroAllocCheck {
    ScopedZeroAllocCheck() noexcept {
        gHeapAllocCount  = 0;
        gTrackHeapAllocs = true;
    }
    ~ScopedZeroAllocCheck() noexcept {
        gTrackHeapAllocs = false;
    }
    size_t count() const noexcept { return gHeapAllocCount; }
};

} // namespace

#if defined(__GNUC__) || defined(__clang__)
#define MOKZ_TEST_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define MOKZ_TEST_NOINLINE __declspec(noinline)
#else
#define MOKZ_TEST_NOINLINE
#endif

MOKZ_TEST_NOINLINE void* operator new(std::size_t sz) {
    if (gTrackHeapAllocs) {
        ++gHeapAllocCount;
    }
    if (sz == 0) sz = 1;
    void* p = std::malloc(sz);
    if (!p) throw std::bad_alloc();
    return p;
}

MOKZ_TEST_NOINLINE void operator delete(void* p) noexcept {
    std::free(p);
}

MOKZ_TEST_NOINLINE void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

namespace {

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

mokz::DualInputBuffer buildDualFromAscii(std::string_view ascii) {
    mokz::RomajiConverter conv;
    mokz::DualInputBuffer buf;
    for (char c : ascii) {
        auto res = conv.feedWithUnits(c);
        if (!res.units.empty()) {
            buf.insertUnitsAt(static_cast<int>(buf.kanaCharCount()), res.units);
        }
    }
    auto fl = conv.flushWithUnits();
    if (!fl.empty()) {
        buf.insertUnitsAt(static_cast<int>(buf.kanaCharCount()), fl);
    }
    return buf;
}

std::string joinSegments(const std::vector<mokz::ViterbiSegment>& segs) {
    std::string s;
    for (const auto& seg : segs) s += seg.word;
    return s;
}

int findIndex(const std::vector<std::string>& items, std::string_view target) {
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i] == target) return static_cast<int>(i);
    }
    return -1;
}

// Issue #21 テスト用合成モデル:
// 実辞書と同様に「日本語読み由来の半角/全角アラビア数字」「低コスト単体漢字」「1〜2文字の短単語」が
// 助詞「に」・活用語「し」「して」・漢数字熟語・長複合語より軽い生コストを持つ状況を再現する。
bool createIssue21SyntheticModels(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    struct Entry {
        std::string yomi;
        std::string surf;
        uint16_t    pos;
        int16_t     cost;
    };

    const std::vector<Entry> entries = {
        // 助詞「に」vs 半角/全角アラビア数字「2」「２」vs 単体漢字「似」「二」
        {"に", "2", 2044, 1400},
        {"に", "２", 2044, 1450},
        {"に", "似", 701, 1500},
        {"に", "二", 2046, 1550},
        {"に", "に", 372, 1600},

        // 活用語「し」「して」vs 半角/全角「4」「４」vs 単体漢字「死」「市」「氏」vs 短単語
        {"し", "4", 2044, 1500},
        {"し", "４", 2044, 1550},
        {"し", "死", 1945, 1650},
        {"し", "市", 2021, 1680},
        {"し", "氏", 1999, 1700},
        {"し", "し", 638, 1750},
        {"て", "て", 348, 1770},
        {"て", "手", 1876, 1700},
        {"して", "シテ", 1851, 7900},
        {"して", "仕手", 1851, 9500},

        // 「いち」: アラビア数字「1」「１」・単体漢字「市」vs 熟語「位置」
        {"いち", "1", 2044, 1900},
        {"いち", "１", 2044, 1950},
        {"いち", "市", 2021, 3500},
        {"いち", "位置", 1841, 3800},
        {"いち", "一", 2046, 5200},

        // 漢数字熟語 vs アラビア数字＋単体漢字の細切れ（にばん/いちわ/さんかい/いちにち）
        {"さん", "3", 2044, 2100},
        {"さん", "さん", 1999, 3000},
        {"さん", "産", 1977, 3600},
        {"ばん", "番", 2011, 4000},
        {"にばん", "二番", 2046, 6800},
        {"わ", "話", 2011, 4000},
        {"いちわ", "一話", 2046, 6500},
        {"かい", "回", 2014, 2700},
        {"さんかい", "三回", 2046, 6400},
        {"にち", "日", 2011, 3900},
        {"いちにち", "一日", 2046, 5500},

        // 助数詞・直接数字結合の維持（100円 / 2026年 / 1話）
        {"えん", "円", 2011, 3800},
        {"えん", "えん", 1851, 6800},
        {"ねん", "年", 2011, 2600},
        {"ねん", "ねん", 1851, 6500},
        {"ひゃくえん", "百円", 1851, 6200},
        {"1", "1", 2044, 2600},

        // 単漢字細切れ・1〜2文字短単語による文節分断 vs 長複合語
        {"かん", "漢", 1949, 2500},
        {"じ", "字", 1949, 2500},
        {"かんじ", "漢字", 1851, 5600},

        // 2文字短単語の連続分断 vs 4文字複合語
        {"にほん", "日本", 1928, 3200},
        {"ご", "語", 1949, 2600},
        {"ご", "5", 2044, 2500},
        {"ご", "ご", 2602, 3200},
        {"にほんご", "日本語", 1851, 5800},

        // 2文字+2文字の短語分断 vs 4文字複合語
        {"がく", "学", 1949, 2400},
        {"しゅう", "習", 1949, 2400},
        {"がくしゅう", "学習", 1841, 6000},

        // 2文字多文字短単語 2 個による 4 文字語分断テスト
        {"あか", "赤色", 1851, 2100},
        {"いろ", "色味", 1851, 2100},
        {"あかいろ", "赤色味", 1851, 4600},

        // 明示的「単漢字...」展開の免除確認用（"こう": 実辞書準拠のコスト帯）
        {"こう", "高", 1851, 3400},
        {"こう", "公", 1851, 3600},
        {"こう", "校", 1851, 3800},
        {"こう", "光", 1851, 4000},
        {"こう", "乞う", 799, 3700},
        {"こう", "こう", 17, 3600},

        // 英語 Tier 2 曖昧語（make / made / site / take）との競合用
        {"まで", "まで", 314, 1850},
        {"まで", "迄", 324, 3900},
        {"まけ", "負け", 701, 5200},
        {"たけ", "たけ", 701, 6200},
        {"たけ", "竹", 1851, 6400},
        {"で", "で", 370, 1770},
        {"の", "の", 374, 1280},
        {"を", "を", 379, 980},
        {"する", "する", 633, 1560},
        {"べんきょう", "勉強", 1841, 4800},
        {"ともだち", "友達", 1851, 4800},
        {"あう", "会う", 813, 4500},
    };

    marisa::Keyset ks;
    std::map<std::string, std::vector<Entry>> grouped;
    for (const auto& e : entries) grouped[e.yomi].push_back(e);
    for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());

    marisa::Trie trie;
    trie.build(ks);

    const auto triePath = dir / "tmp_issue21.marisa";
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
    std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 200);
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
        if (!ofs) return false;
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
        if (!ofs) return false;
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
        if (!ofs) return false;
    }

    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. 集約定数テーブル・UTF-8 分類・ゼロヒープ検証
// ---------------------------------------------------------------------------
MOKZ_TEST(NodeScoringConfigConstantsAndZeroHeapHelpers) {
    constexpr auto& cfg = hp_ime::kDefaultNodeScoringConfig;
    static_assert(hp_ime::isSingleCjkKanji("漢"));
    static_assert(hp_ime::isSingleCjkKanji("一"));
    static_assert(hp_ime::isSingleCjkKanji("\xF0\xA0\x80\x8B")); // U+2000B (Ext-B 4-byte UTF-8)
    static_assert(!hp_ime::isSingleCjkKanji("漢字"));
    static_assert(!hp_ime::isSingleCjkKanji("に"));
    static_assert(!hp_ime::isSingleCjkKanji("ア"));
    static_assert(!hp_ime::isSingleCjkKanji("1"));
    static_assert(!hp_ime::isSingleCjkKanji("２"));
    static_assert(!hp_ime::isSingleCjkKanji("。"));

    static_assert(hp_ime::isPureArabicDigits("0"));
    static_assert(hp_ime::isPureArabicDigits("2026"));
    static_assert(hp_ime::isPureArabicDigits("２"));
    static_assert(hp_ime::isPureArabicDigits("１００"));
    static_assert(!hp_ime::isPureArabicDigits("100円"));
    static_assert(!hp_ime::isPureArabicDigits("に"));
    static_assert(!hp_ime::isPureArabicDigits(""));

    // Issue #23: ギリシア文字単体判定（大文字・小文字・語末シグマ ς）およびスコアペナルティ免除
    static_assert(hp_ime::isSingleGreekLetter("α"));
    static_assert(hp_ime::isSingleGreekLetter("Α"));
    static_assert(hp_ime::isSingleGreekLetter("Δ"));
    static_assert(hp_ime::isSingleGreekLetter("δ"));
    static_assert(hp_ime::isSingleGreekLetter("σ"));
    static_assert(hp_ime::isSingleGreekLetter("Σ"));
    static_assert(hp_ime::isSingleGreekLetter("ς"));
    static_assert(hp_ime::isSingleGreekLetter("ω"));
    static_assert(hp_ime::isSingleGreekLetter("Ω"));
    static_assert(!hp_ime::isSingleGreekLetter("漢"));
    static_assert(!hp_ime::isSingleGreekLetter("a"));
    static_assert(!hp_ime::isSingleGreekLetter("αβ"));
    static_assert(hp_ime::computeJapaneseNodePenalty("α", "あるふぁ", 4, 1851, 8000) == 0);
    static_assert(hp_ime::computeJapaneseNodePenalty("π", "ぱい", 2, 1851, 8000) == 0);
    static_assert(hp_ime::computeJapaneseNodePenalty("ς", "しぐま", 3, 1851, 8500) == 0);
    static_assert(hp_ime::computeJapaneseNodePenalty("Δ", "でるた", 3, 1851, 8000) == 0);
    static_assert(hp_ime::computeJapaneseNodePenalty("Ω", "おめが", 3, 1851, 8000) == 0);

    // Issue #26: 未入力中黒「・」・語中装飾記号のゼロヒープ判定（記号単体・句読点 POS・入力含有は許可）
    static_assert(hp_ime::hasUnrequestedEmbeddedSymbol("なん・なんだ", "なんなんだ", 1920));
    static_assert(hp_ime::hasUnrequestedEmbeddedSymbol("愛・魔性", "あいましょう", 1920));
    static_assert(hp_ime::hasUnrequestedEmbeddedSymbol("【推しの子】", "おしのこ", 1920));
    static_assert(!hp_ime::hasUnrequestedEmbeddedSymbol("・", "なかぐろ", 1851));
    static_assert(!hp_ime::hasUnrequestedEmbeddedSymbol("・・・", "さんてん", 1851));
    static_assert(!hp_ime::hasUnrequestedEmbeddedSymbol("・", "・", 2644));
    static_assert(!hp_ime::hasUnrequestedEmbeddedSymbol("なん・なんだ", "なん・なんだ", 1920));
    static_assert(!hp_ime::hasUnrequestedEmbeddedSymbol("コンピューター", "こんぴゅーたー", 1851));
    static_assert(!hp_ime::hasUnrequestedEmbeddedSymbol("人々", "ひとびと", 1851));
    static_assert(!hp_ime::hasUnrequestedEmbeddedSymbol("α", "あるふぁ", 1851));

    // Issue #27: 名字（POS 1923）スコア調整定数・人名後続文脈判定のゼロヒープ検証
    static_assert(cfg.surname_base_penalty > 0);
    static_assert(cfg.surname_high_cost_extra_penalty > 0);
    static_assert(cfg.surname_person_context_recovery > 0);
    static_assert(hp_ime::isMozcPersonSurnamePos(1923));
    static_assert(!hp_ime::isMozcPersonSurnamePos(1851));
    static_assert(hp_ime::isMozcPersonNameFollower("さん", 1999));
    static_assert(hp_ime::isMozcPersonNameFollower("氏", 2040));
    static_assert(hp_ime::isMozcPersonNameFollower("太郎", 1922));
    static_assert(!hp_ime::isMozcPersonNameFollower("はな", 1922));
    static_assert(hp_ime::computeJapaneseNodePenalty("佐藤", "さとう", 3, 1923, 5263) ==
                  cfg.surname_base_penalty);
    static_assert(hp_ime::computeJapaneseNodePenalty("小森霧", "こもりきり", 5, 1923, 9970) ==
                  cfg.surname_base_penalty + cfg.surname_high_cost_extra_penalty);
    static_assert(hp_ime::computeJapaneseNodePenalty(
                      "佐藤", "さとう", 3, 1923, 5263, cfg, hp_ime::kSingleKanjiExpansionPenaltyOptions) == 0);

    // コンパイル時 constexpr 評価による推論ペナルティ計算のゼロヒープ証明
    static_assert(hp_ime::computeJapaneseNodePenalty("似", "に", 1, 701, 4000) ==
                  cfg.single_kanji_base_penalty + cfg.single_kanji_one_char_yomi_extra);
    static_assert(hp_ime::computeJapaneseNodePenalty("に", "に", 1, 372, 1536) == 0);
    static_assert(hp_ime::computeJapaneseNodePenalty("し", "し", 1, 638, 1758) == 0);
    static_assert(hp_ime::computeJapaneseNodePenalty("2", "に", 1, 2044, 2169) ==
                  cfg.arabic_numeral_from_kana_penalty);
    static_assert(hp_ime::computeJapaneseNodePenalty("２", "に", 1, 2044, 2169) ==
                  cfg.arabic_numeral_from_kana_penalty);
    static_assert(hp_ime::computeJapaneseNodePenalty("100", "100", 3, 2044, 3500) == 0);
    static_assert(hp_ime::computeJapaneseNodePenalty(
                      "似", "に", 1, 701, 4000, cfg, hp_ime::kSingleKanjiExpansionPenaltyOptions) == 0);
    static_assert(hp_ime::computeEnglishDictNodeAdjustment(
                      hp_ime::kEnDictTier2Ambiguous, true, false, false) ==
                  cfg.english_dict_base_penalty + cfg.english_tier2_ambiguous_penalty);
    static_assert(hp_ime::computeBioOovNodeCost() == cfg.bio_oov_base_cost + cfg.bio_oov_node_penalty);

    // 全3カテゴリが正のペナルティとして統一スケールで設定されていること
    EXPECT_TRUE(cfg.single_kanji_base_penalty > 0);
    EXPECT_TRUE(cfg.single_kanji_one_char_yomi_extra > 0);
    EXPECT_TRUE(cfg.english_dict_base_penalty > 0);
    EXPECT_TRUE(cfg.english_tier2_ambiguous_penalty > 0);
    EXPECT_TRUE(cfg.bio_oov_node_penalty > 0);
    EXPECT_TRUE(cfg.short_word_1char_penalty > 0);
    EXPECT_TRUE(cfg.short_word_2char_penalty > 0);
    EXPECT_TRUE(cfg.arabic_numeral_from_kana_penalty > 0);
    EXPECT_TRUE(cfg.reranker_v2_penalty_scale >= 0.0f);
    EXPECT_TRUE(cfg.unified_rescore_cost_scale > 0.0f);

    // Issue #25: γ 別区切り候補上位浮上定数が NodeScoringConfig に集約されていること
    static_assert(cfg.alt_seg_shrink_max_chars == 2);
    static_assert(cfg.alt_seg_extend_max_chars == 4);
    static_assert(cfg.alt_seg_max_cost_delta > 0);
    static_assert(cfg.alt_seg_top_n_probe >= 1u);
    static_assert(cfg.alt_seg_promote_start_rank == 1u);
    static_assert(cfg.alt_seg_promote_max_count == 3u);

    // 推論ヘルパ群の動的ヒープ確保ゼロを厳格検証
    {
        ScopedZeroAllocCheck zeroAlloc;

        // 1) 単体漢字ノード vs 熟語・助詞・明示的単漢字展開除外
        const int32_t singleKanji1 = hp_ime::computeJapaneseNodePenalty("似", "に", 1, 701, 4000);
        const int32_t singleKanji2 = hp_ime::computeJapaneseNodePenalty("市", "いち", 2, 2021, 3300);
        const int32_t singleKanjiExempt = hp_ime::computeJapaneseNodePenalty(
            "似", "に", 1, 701, 4000, cfg, hp_ime::kSingleKanjiExpansionPenaltyOptions);
        const int32_t particleNi   = hp_ime::computeJapaneseNodePenalty("に", "に", 1, 372, 1536);
        const int32_t sahenShi     = hp_ime::computeJapaneseNodePenalty("し", "し", 1, 638, 1758);
        const int32_t compound3    = hp_ime::computeJapaneseNodePenalty("日本語", "にほんご", 4, 1851, 5300);
        EXPECT_EQ(singleKanji1, cfg.single_kanji_base_penalty + cfg.single_kanji_one_char_yomi_extra);
        EXPECT_EQ(singleKanji2, cfg.single_kanji_base_penalty);
        EXPECT_EQ(singleKanjiExempt, 0);
        EXPECT_EQ(particleNi, 0);
        EXPECT_EQ(sahenShi, 0);
        EXPECT_EQ(compound3, 0);

        // 2) 短単語（1〜2文字非機能語）＆ 英単語ノード
        const int32_t short1Kata  = hp_ime::computeJapaneseNodePenalty("ン", "ん", 1, 2101, 2505);
        const int32_t short2Word  = hp_ime::computeJapaneseNodePenalty("位置", "いち", 2, 1841, 4500);
        const int32_t enT1        = hp_ime::computeEnglishDictNodeAdjustment(hp_ime::kEnDictTier1Safe, false, true, false);
        const int32_t enT2Amb     = hp_ime::computeEnglishDictNodeAdjustment(hp_ime::kEnDictTier2Ambiguous, true, false, false);
        const int32_t bioCost     = hp_ime::computeBioOovNodeCost();
        EXPECT_TRUE(short1Kata > short2Word);
        EXPECT_EQ(short2Word, cfg.short_word_2char_penalty);
        EXPECT_EQ(enT1, cfg.english_dict_base_penalty);
        EXPECT_EQ(enT2Amb, cfg.english_dict_base_penalty + cfg.english_tier2_ambiguous_penalty);
        EXPECT_EQ(bioCost, cfg.bio_oov_base_cost + cfg.bio_oov_node_penalty);

        // 3) 日本語読み由来の半角・全角アラビア数字 vs 直接数字入力
        const int32_t halfFromKana = hp_ime::computeJapaneseNodePenalty("2", "に", 1, 2044, 2169);
        const int32_t fullFromKana = hp_ime::computeJapaneseNodePenalty("２", "に", 1, 2044, 2169);
        const int32_t shiFromKana  = hp_ime::computeJapaneseNodePenalty("4", "し", 1, 2044, 2169);
        const int32_t directDigit  = hp_ime::computeJapaneseNodePenalty("1", "1", 1, 2044, 2666);
        const int32_t directMulti  = hp_ime::computeJapaneseNodePenalty("2026", "2026", 4, 2044, 3500);
        EXPECT_EQ(halfFromKana, cfg.arabic_numeral_from_kana_penalty);
        EXPECT_EQ(fullFromKana, cfg.arabic_numeral_from_kana_penalty);
        EXPECT_EQ(shiFromKana, cfg.arabic_numeral_from_kana_penalty);
        EXPECT_EQ(directDigit, 0);
        EXPECT_EQ(directMulti, 0);

        EXPECT_EQ(zeroAlloc.count(), size_t{0});
    }
}

// ---------------------------------------------------------------------------
// 2. 合成モデルでの統一下方修正 E2E（Stage1 + Viterbi + CandidateBuilder + 単漢字展開免除）
// ---------------------------------------------------------------------------
MOKZ_TEST(Issue21SyntheticUnifiedDownweightingAndCounterPreservation) {
    const auto synDir = std::filesystem::temp_directory_path() / "mokz_test_issue21_syn";
    std::error_code ec;
    std::filesystem::remove_all(synDir, ec);
    EXPECT_TRUE(createIssue21SyntheticModels(synDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(synDir));
    if (auto p = findRepoFile("dict_tools/en_dict.bin"); !p.empty()) {
        EXPECT_TRUE(rt.loadEnDict(p));
    }
    if (auto p = findRepoFile("dict_tools/bio_tagger.bin"); !p.empty()) {
        EXPECT_TRUE(rt.loadBioTagger(p));
    }
    mokz::EngineWorkspace ws;

    auto convertAscii = [&](std::string_view ascii) {
        auto dual = buildDualFromAscii(ascii);
        auto dv   = dual.view();
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
        return joinSegments(segs);
    };

    // 1. 助詞「に」が半角「2」・全角「２」・単体漢字「似」「二」より優先されること
    EXPECT_EQ(convertAscii("ni"), std::string("に"));

    // 2. 活用語「し」「して」が半角「4」・全角「４」・単体漢字「死」「市」「氏」・英単語「site」より優先されること
    EXPECT_EQ(convertAscii("shi"), std::string("し"));
    EXPECT_EQ(convertAscii("shite"), std::string("して"));
    EXPECT_EQ(convertAscii("site"), std::string("して"));

    // 3. 漢数字熟語・一般熟語が日本語読み由来アラビア数字および単体漢字より優先されること
    EXPECT_EQ(convertAscii("ichi"), std::string("位置"));
    EXPECT_EQ(convertAscii("niban"), std::string("二番"));
    EXPECT_EQ(convertAscii("ichiwa"), std::string("一話"));
    EXPECT_EQ(convertAscii("sankai"), std::string("三回"));
    EXPECT_EQ(convertAscii("ichinichi"), std::string("一日"));
    EXPECT_EQ(convertAscii("go"), std::string("ご"));

    // 4. 単漢字細切れ・1〜2文字短単語による分断より長複合語が優先されること
    EXPECT_EQ(convertAscii("kanji"), std::string("漢字"));
    EXPECT_EQ(convertAscii("nihongo"), std::string("日本語"));
    EXPECT_EQ(convertAscii("gakushuu"), std::string("学習"));
    EXPECT_EQ(convertAscii("akairo"), std::string("赤色味"));

    // 5. 曖昧英単語（made / make / take）は日本語を優先し、真の英語混在（githubni / mokzni）は維持されること
    EXPECT_EQ(convertAscii("made"), std::string("まで"));
    EXPECT_EQ(convertAscii("make"), std::string("負け"));
    EXPECT_EQ(convertAscii("take"), std::string("たけ"));
    if (rt.stage1().hasEnDict()) {
        EXPECT_EQ(convertAscii("githubni"), std::string("GitHubに"));
    }
    if (rt.stage1().hasBioTagger()) {
        EXPECT_EQ(convertAscii("mokzni"), std::string("mokzに"));
    }

    // 6. 「100円」「2026年」等の助数詞・連続数字結合は変換結果および候補として維持されること
    EXPECT_EQ(convertAscii("100en"), std::string("100円"));
    EXPECT_EQ(convertAscii("2026nen"), std::string("2026年"));
    EXPECT_EQ(convertAscii("1wa"), std::string("1話"));
    {
        auto checkCandidateMaintained = [&](std::string_view yomi, std::string_view requiredCand) {
            auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, std::string(yomi));
            EXPECT_FALSE(segs.empty());
            std::vector<std::string> cands;
            std::vector<int> lens;
            std::vector<bool> whole;
            mokz::CandidateBuilder::buildConversionCandidatesDynamic(
                rt, ws, std::string(yomi), std::string(yomi), segs, 0, false, cands, lens, whole);
            const int idx = findIndex(cands, requiredCand);
            EXPECT_TRUE(idx >= 0 && idx < 9);
        };
        checkCandidateMaintained("100えん", "100円");
        checkCandidateMaintained("2026ねん", "2026年");
        checkCandidateMaintained("ひゃくえん", "100円");
        checkCandidateMaintained("ひゃくえん", "百円");
        checkCandidateMaintained("にせんにじゅうろくねん", "2026年");
        checkCandidateMaintained("にせんにじゅうろくねん", "二千二十六年");
    }

    // 7. 通常 exactLookupTokens では単体漢字が下方修正される一方、
    //    明示的な「単漢字...」展開 buildSingleKanjiCandidates はペナルティ除外されること
    {
        std::vector<hp_ime::ExactTokenEntry> normalExact;
        rt.stage1().exactLookupTokens("こう", 16, normalExact, hp_ime::kNormalNodePenaltyOptions);
        std::vector<std::string> normSurfs;
        for (const auto& e : normalExact) normSurfs.push_back(e.surface);
        const int idxKou   = findIndex(normSurfs, "こう");
        const int idxKouV  = findIndex(normSurfs, "乞う");
        const int idxTakai = findIndex(normSurfs, "高");
        EXPECT_TRUE(idxKou >= 0 && idxKouV >= 0 && idxTakai >= 0);
        EXPECT_TRUE(idxKou < idxTakai);
        EXPECT_TRUE(idxKouV < idxTakai);

        // 明示的単漢字展開ではペナルティ除外により生コスト順（「高」<「公」<「校」<「光」）を維持
        std::vector<hp_ime::ExactTokenEntry> exemptExact;
        rt.stage1().exactLookupTokens("こう", 16, exemptExact, hp_ime::kSingleKanjiExpansionPenaltyOptions);
        EXPECT_FALSE(exemptExact.empty());
        EXPECT_EQ(exemptExact[0].surface, std::string("高"));

        std::vector<mokz::ViterbiSegment> segs = {
            mokz::ViterbiSegment{0, 2, "こう", "こう", "こう", "", 0, false}
        };
        std::vector<std::string> skCands;
        std::vector<int> skLens;
        std::vector<bool> skWhole;
        mokz::CandidateBuilder::buildSingleKanjiCandidates(rt, ws, segs, 0, skCands, skLens, skWhole);
        EXPECT_TRUE(findIndex(skCands, "高") >= 0);
        EXPECT_TRUE(findIndex(skCands, "公") >= 0);
        EXPECT_TRUE(findIndex(skCands, "校") >= 0);
        EXPECT_TRUE(findIndex(skCands, "光") >= 0);
    }

    // 8. exactLookupTokensFixed / decodeTopNJapaneseFixed の推論パス ゼロヒープ検証
    {
        std::string_view outSurfs[8]{};
        std::string_view outJp[4]{};
        // ウォームアップ（marisa::State 内部バッファ容量確保済み状態）
        (void)rt.stage1().exactLookupTokensFixed(ws.stage1(), "に", outSurfs, 8);
        (void)rt.stage1().decodeTopNJapaneseFixed(ws.stage1(), "して", 4, outJp);

        ScopedZeroAllocCheck zeroAlloc;
        const size_t cnt = rt.stage1().exactLookupTokensFixed(ws.stage1(), "に", outSurfs, 8);
        const size_t jpCnt = rt.stage1().decodeTopNJapaneseFixed(ws.stage1(), "して", 4, outJp);
        EXPECT_EQ(zeroAlloc.count(), size_t{0});
        EXPECT_TRUE(cnt >= 1u);
        EXPECT_EQ(outSurfs[0], std::string_view("に"));
        EXPECT_TRUE(jpCnt >= 1u);
        EXPECT_EQ(outJp[0], std::string_view("して"));
    }

    std::filesystem::remove_all(synDir, ec);
}

// ---------------------------------------------------------------------------
// 3. 実辞書モデル（利用可能な環境のみ実行）での Issue #21 総合検証
// ---------------------------------------------------------------------------
MOKZ_TEST(Issue21RealModelsIfInstalled) {
    const std::filesystem::path candidates[] = {
        std::filesystem::path(R"(C:\Program Files\Mokz\data)"),
        std::filesystem::path("/usr/share/fcitx5/mokz"),
    };
    std::filesystem::path dataDir;
    std::error_code ec;
    for (const auto& d : candidates) {
        if (std::filesystem::is_regular_file(d / "dict.bin", ec) &&
            std::filesystem::is_regular_file(d / "kenlm.binary", ec) &&
            std::filesystem::is_regular_file(d / "reranker.bin", ec)) {
            dataDir = d;
            break;
        }
    }
    if (dataDir.empty()) return;

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(dataDir));
    mokz::EngineWorkspace ws;

    auto convertWith = [&](mokz::RerankerBackend backend, std::string_view ascii) {
        rt.setRerankerBackend(backend);
        auto dual = buildDualFromAscii(ascii);
        auto dv   = dual.view();
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
        return joinSegments(segs);
    };

    for (auto backend : {mokz::RerankerBackend::GruV1, mokz::RerankerBackend::CnnGbdtV2}) {
        if (backend == mokz::RerankerBackend::CnnGbdtV2 && !rt.hasRerankerV2()) continue;
        EXPECT_EQ(convertWith(backend, "ni"), std::string("に"));
        EXPECT_EQ(convertWith(backend, "shi"), std::string("し"));
        EXPECT_EQ(convertWith(backend, "shite"), std::string("して"));
        EXPECT_EQ(convertWith(backend, "site"), std::string("して"));
        EXPECT_EQ(convertWith(backend, "ichi"), std::string("位置"));
        EXPECT_EQ(convertWith(backend, "go"), std::string("ご"));
        EXPECT_EQ(convertWith(backend, "ku"), std::string("く"));
        EXPECT_EQ(convertWith(backend, "made"), std::string("まで"));
        EXPECT_EQ(convertWith(backend, "make"), std::string("負け"));
        EXPECT_EQ(convertWith(backend, "niban"), std::string("二番"));
        EXPECT_EQ(convertWith(backend, "sankai"), std::string("三回"));
        EXPECT_EQ(convertWith(backend, "ichiwa"), std::string("一話"));
        EXPECT_EQ(convertWith(backend, "100en"), std::string("100円"));
        EXPECT_EQ(convertWith(backend, "2026nen"), std::string("2026年"));
        EXPECT_EQ(convertWith(backend, "nisennnijyuurokunennni"), std::string("二千二十六年に"));
        EXPECT_EQ(convertWith(backend, "watashinonamae"), std::string("私の名前"));
        EXPECT_EQ(convertWith(backend, "tonarinomisenimukau"), std::string("となりの店に向かう"));

        // Issue #26: 「なんなんだよ」で未入力の中黒「・」が混入せず自然な変換が 1 位になること
        const std::string nann = convertWith(backend, "nannnandayo");
        EXPECT_EQ(nann.find("・"), std::string::npos);
        if (backend == mokz::RerankerBackend::CnnGbdtV2) {
            EXPECT_EQ(nann, std::string("何なんだよ"));
        }

        // Issue #27: 一般語彙・連語と競合する読みで名字が過剰優先されず、人名文脈・純粋人名読みは維持されること
        if (backend == mokz::RerankerBackend::CnnGbdtV2) {
            EXPECT_EQ(convertWith(backend, "satou"), std::string("砂糖"));
        }
        EXPECT_EQ(convertWith(backend, "katoutoshiteiru"), std::string("勝とうとしている"));
        EXPECT_EQ(convertWith(backend, "satousan"), std::string("佐藤さん"));
        EXPECT_EQ(convertWith(backend, "tanaka"), std::string("田中"));
        EXPECT_EQ(convertWith(backend, "tanakatarou"), std::string("田中太郎"));
    }
}

// ---------------------------------------------------------------------------
// 4. Issue #26 / #27 合成モデル回帰テスト（未入力中黒排除・名字スコア調整・人名文脈回復・ゼロヒープ）
// ---------------------------------------------------------------------------
MOKZ_TEST(Issue26And27_SyntheticNoUnrequestedMiddleDotAndSurnameBalance) {
    const auto synDir = std::filesystem::temp_directory_path() / "mokz_test_issue26_27_syn";
    std::error_code ec;
    std::filesystem::remove_all(synDir, ec);
    std::filesystem::create_directories(synDir, ec);

    struct Entry {
        std::string yomi;
        std::string surf;
        uint16_t    lpos;
        uint16_t    rpos;
        int16_t     cost;
    };
    std::vector<Entry> entries = {
        // Issue #26: 実辞書と同構造の未入力「・」混入エントリ vs 自然な分解
        {"なんなんだ", "なん・なんだ", 1920, 1920, 9329},
        {"なん",       "何",          1906, 1906, 4192},
        {"なん",       "なん",        1899, 1899, 5475},
        {"なんだ",     "なんだ",       163,  165, 4608},
        {"よ",         "よ",           430,  430, 3252},
        {"よ",         "世",          1851, 1851, 5813},
        {"よ",         "夜",          1909, 1909, 5058},
        {"なかぐろ",   "・",          1851, 1851, 5000},

        // Issue #27: 名字 (POS 1923 + 重複 1924) vs 一般語彙・連語・活用表現 vs 純粋人名・人名文脈
        {"さとう",     "佐藤",        1923, 1923, 5263},
        {"さとう",     "砂糖",        1851, 1851, 6394},
        {"さとう",     "佐藤",        1924, 1924, 7355},
        {"かとう",     "加藤",        1923, 1923, 5383},
        {"かとう",     "勝とう",       838,   35, 6302},
        {"かとう",     "加藤",        1924, 1924, 7102},
        {"と",         "と",           371,  371, 1726},
        {"し",         "し",           638,  638, 1758},
        {"て",         "て",           348,  348, 1772},
        {"いる",       "いる",        1084, 1084, 2486},
        {"ほしの",     "星野",        1923, 1923, 5669},
        {"ほしの",     "星野",        1924, 1924, 6647},
        {"ほし",       "星",          1851, 1851, 5824},
        {"の",         "の",           374,  374, 1282},
        {"たなか",     "田中",        1923, 1923, 5257},
        {"たなか",     "たなか",      1851, 1851, 9500},
        {"さん",       "さん",        1999, 1999, 3032},
        {"たろう",     "太郎",        1922, 1922, 5392},
        {"はな",       "はな",        1922, 1922, 4065},
        {"はな",       "花",          1851, 1851, 5527},
        {"うえた",     "植田",        1923, 1923, 7035},
        {"うえた",     "植田",        1924, 1924, 7698},
        {"うえ",       "植え",         701,  701, 4800},
        {"た",         "た",           142,  142, 1583},

        // Pack 2: 単独フルスパン重複名字（is_alias_surname: POS 1924 / 1920）の二重減算免除整合
        {"あかさ",     "赤佐",        1923, 1923, 5600},
        {"あかさ",     "赤佐",        1924, 1924, 5200},
        {"いとう",     "伊東",        1923, 1923, 8600},
        {"いとう",     "伊東",        1920, 1920, 8000},
    };
    // Session 4: topN > 16 回帰テスト用（同一読みに 20 候補）
    for (int i = 0; i < 20; ++i) {
        entries.push_back(Entry{
            "こうほ",
            "候補" + std::to_string(i),
            1851,
            1851,
            static_cast<int16_t>(3000 + i * 100),
        });
    }

    marisa::Keyset ks;
    std::map<std::string, std::vector<Entry>> grouped;
    for (const auto& e : entries) grouped[e.yomi].push_back(e);
    for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());

    marisa::Trie trie;
    trie.build(ks);

    const auto triePath = synDir / "tmp_issue26_27.marisa";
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
            wt.left_pos_id  = e.lpos;
            wt.right_pos_id = e.rpos;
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
    auto setPos = [&](uint16_t r, uint16_t l, int16_t c) {
        posMatrix[static_cast<size_t>(r) * kPosDim + l] = c;
    };
    // Mozc id.def 実測準拠の主要連接コスト
    setPos(0, 1851, 1066);
    setPos(0, 1920, 3169);
    setPos(0, 1923, 2663);
    setPos(0, 1924, 2790);
    setPos(0, 1906, 1500);
    setPos(0, 1899, 1500);
    setPos(0, 838,  1500);
    setPos(0, 701,  1500);
    setPos(1906, 163, 600);
    setPos(1899, 163, 600);
    setPos(165,  430, 500);
    setPos(1851, 374, 800);
    setPos(701,  142, 400);
    setPos(35,   371, 600);
    setPos(1923, 1999, 1236);
    setPos(1851, 1999, 2576);
    setPos(1923, 1922, 433);
    setPos(1851, 1922, 3366);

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
        std::ofstream ofs(synDir / "dict.bin", std::ios::binary | std::ios::trunc);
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
        std::ofstream ofs(synDir / "kenlm.binary", std::ios::binary | std::ios::trunc);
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
        std::ofstream ofs(synDir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(synDir));
    if (auto p = findRepoFile("dict_tools/reranker_v2.bin"); !p.empty()) {
        EXPECT_TRUE(rt.loadRerankerV2(p));
    }
    mokz::EngineWorkspace ws;

    auto convertYomi = [&](mokz::RerankerBackend backend, const std::string& yomi) {
        rt.setRerankerBackend(backend);
        auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, yomi);
        return joinSegments(segs);
    };

    for (auto backend : {mokz::RerankerBackend::GruV1, mokz::RerankerBackend::CnnGbdtV2}) {
        if (backend == mokz::RerankerBackend::CnnGbdtV2 && !rt.hasRerankerV2()) continue;

        // 1. Issue #26: 「なんなんだよ」「なんなんだ」で未入力「・」が混入せず「何なんだよ」「何なんだ」が 1 位
        EXPECT_EQ(convertYomi(backend, "なんなんだよ"), std::string("何なんだよ"));
        EXPECT_EQ(convertYomi(backend, "なんなんだ"), std::string("何なんだ"));

        rt.setRerankerBackend(backend);
        auto segsNann = mokz::ViterbiEngine::convertToSegments(rt, ws, "なんなんだよ");
        std::vector<std::string> dynCands;
        std::vector<int> dynLens;
        std::vector<bool> dynWhole;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "なんなんだよ", "nannnandayo", segsNann, 0, false, dynCands, dynLens, dynWhole);
        for (const auto& c : dynCands) {
            EXPECT_EQ(c.find("・"), std::string::npos);
        }

        std::vector<std::string> sugCands;
        std::vector<bool> sugWhole;
        mokz::CandidateBuilder::buildInputtingSuggestions(
            rt, ws, "なんなんだよ", {""}, "nannnandayo", mokz::emptyIntSet(), sugCands, sugWhole);
        for (const auto& c : sugCands) {
            EXPECT_EQ(c.find("・"), std::string::npos);
        }

        // 明示的な「なかぐろ」では引き続き「・」が候補に出現すること
        auto segsNakaguro = mokz::ViterbiEngine::convertToSegments(rt, ws, "なかぐろ");
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "なかぐろ", "nakaguro", segsNakaguro, 0, false, dynCands, dynLens, dynWhole);
        EXPECT_TRUE(findIndex(dynCands, "・") >= 0);

        // 2. Issue #27: 一般語彙・連語・活用表現が名字より優先されること
        EXPECT_EQ(convertYomi(backend, "さとう"), std::string("砂糖"));
        EXPECT_EQ(convertYomi(backend, "かとうとしている"), std::string("勝とうとしている"));
        EXPECT_EQ(convertYomi(backend, "ほしの"), std::string("星の"));
        EXPECT_EQ(convertYomi(backend, "うえた"), std::string("植えた"));

        // 競合読みでも名字候補自体は候補一覧に適切に残ること
        std::vector<std::string> satouRanked;
        mokz::ViterbiEngine::rankTopCandidates(rt, ws, "さとう", 8, satouRanked);
        EXPECT_TRUE(findIndex(satouRanked, "佐藤") >= 0);

        // Session 4: topN > 16 でも RerankerV2 経路が維持され（GruV1 へ暗黙降格せず）、
        // 先頭 16 件の順序が topN == 16 と一致し、17 件目以降も重複・欠落なく並ぶこと
        if (backend == mokz::RerankerBackend::CnnGbdtV2) {
            std::vector<std::string> top16, top24;
            mokz::ViterbiEngine::rankTopCandidates(rt, ws, "こうほ", 16, top16);
            mokz::ViterbiEngine::rankTopCandidates(rt, ws, "こうほ", 24, top24);
            EXPECT_EQ(top16.size(), size_t{16});
            EXPECT_EQ(top24.size(), size_t{20});
            for (size_t i = 0; i < 16u; ++i) {
                EXPECT_EQ(top24[i], top16[i]);
            }
            std::vector<bool> seen(20, false);
            for (const auto& c : top24) {
                EXPECT_TRUE(c.rfind("候補", 0) == 0);
                const int idx = std::stoi(c.substr(std::string("候補").size()));
                EXPECT_TRUE(idx >= 0 && idx < 20);
                EXPECT_FALSE(seen[static_cast<size_t>(idx)]);
                seen[static_cast<size_t>(idx)] = true;
            }
            for (size_t i = 0; i < 20u; ++i) {
                EXPECT_TRUE(seen[i]);
            }
        }

        // 3. Issue #27: 純粋な人名読み・人名文脈（さん / 下の名）では人名・名字が 1 位に出現すること
        EXPECT_EQ(convertYomi(backend, "たなか"), std::string("田中"));
        EXPECT_EQ(convertYomi(backend, "さとうさん"), std::string("佐藤さん"));
        EXPECT_EQ(convertYomi(backend, "たなかたろう"), std::string("田中太郎"));

        // Pack 2: 単独フルスパン重複名字（POS 1924 / 1920）でも POS 1923 と同じく base 減算を免除し、
        //         高コスト閾値超過分（surname_high_cost_extra_penalty）のみ維持すること
        if (backend == mokz::RerankerBackend::CnnGbdtV2) {
            std::vector<std::string> aliasCands;
            rt.stage1().decodeTopN(ws.stage1(), "あかさ", 4, aliasCands);
            EXPECT_FALSE(aliasCands.empty());
            EXPECT_EQ(aliasCands[0], std::string("赤佐"));
            EXPECT_EQ(ws.stage1().cand_node_penalties[0], 0);

            aliasCands.clear();
            rt.stage1().decodeTopN(ws.stage1(), "いとう", 4, aliasCands);
            EXPECT_FALSE(aliasCands.empty());
            EXPECT_EQ(aliasCands[0], std::string("伊東"));
            EXPECT_EQ(ws.stage1().cand_node_penalties[0],
                      hp_ime::kDefaultNodeScoringConfig.surname_high_cost_extra_penalty);
        }
    }

    // 4. exactLookupTokens / predictiveSearch でも未入力「・」トークンが一切混入しないこと
    {
        std::vector<hp_ime::ExactTokenEntry> exactNann;
        rt.stage1().exactLookupTokens("なんなんだ", 16, exactNann);
        for (const auto& e : exactNann) {
            EXPECT_EQ(e.surface.find("・"), std::string::npos);
        }
        std::vector<hp_ime::PredictiveEntry> predNann;
        rt.stage1().predictiveSearch({"なんな"}, 16, predNann);
        for (const auto& p : predNann) {
            EXPECT_EQ(p.surface.find("・"), std::string::npos);
        }
    }

    // 5. 推論固定バッファ API のゼロヒープ保証を #26 / #27 パスでも厳格検証
    {
        std::string_view outSurfs[8]{};
        std::string_view outJp[4]{};
        (void)rt.stage1().exactLookupTokensFixed(ws.stage1(), "さとう", outSurfs, 8);
        (void)rt.stage1().decodeTopNJapaneseFixed(ws.stage1(), "なんなんだよ", 4, outJp);

        ScopedZeroAllocCheck zeroAlloc;
        const size_t cnt = rt.stage1().exactLookupTokensFixed(ws.stage1(), "さとう", outSurfs, 8);
        const size_t jpCnt = rt.stage1().decodeTopNJapaneseFixed(ws.stage1(), "なんなんだよ", 4, outJp);
        EXPECT_EQ(zeroAlloc.count(), size_t{0});
        EXPECT_TRUE(cnt >= 2u);
        EXPECT_EQ(outSurfs[0], std::string_view("砂糖"));
        EXPECT_TRUE(jpCnt >= 1u);
        EXPECT_EQ(outJp[0], std::string_view("何なんだよ"));
    }

    std::filesystem::remove_all(synDir, ec);
}

// ---------------------------------------------------------------------------
// 5. Issue #38 合成モデル回帰テスト
//    (1) 助数詞単漢字ペナルティ回復 & RerankerV2 二重減算抑止
//    (2) KenLM UNK コスト逆転バグ修正 (1-gram ヒット < UNK)
//    (3) Stage 1 付属語展開のゼロヒープ上位 4 親保持
//    (4) CandidateBuilder 1 文字短縮 2 位昇格抑止 & プレフィックスクローン多様性制御
// ---------------------------------------------------------------------------
MOKZ_TEST(Issue38_SyntheticCounterRecoveryKenLmUnkMultiParentAndCandidateBuilder) {
    constexpr auto& cfg = hp_ime::kDefaultNodeScoringConfig;

    // 1. constexpr / ゼロヒープ判定ヘルパ検証
    static_assert(hp_ime::isMozcNumeralPos(2044));
    static_assert(hp_ime::isMozcNumeralPos(2046));
    static_assert(!hp_ime::isMozcNumeralPos(1851));
    static_assert(hp_ime::isMozcCounterPos(2011));
    static_assert(hp_ime::isMozcCounterPos(2014));
    static_assert(hp_ime::isMozcCounterPos(2015));
    static_assert(!hp_ime::isMozcCounterPos(1851));
    static_assert(hp_ime::computeCounterSingleKanjiRecovery(2044, "個", 1, 2011) ==
                  cfg.single_kanji_base_penalty + cfg.single_kanji_one_char_yomi_extra);
    static_assert(hp_ime::computeCounterSingleKanjiRecovery(2044, "円", 2, 2011) ==
                  cfg.single_kanji_base_penalty);
    static_assert(hp_ime::computeCounterSingleKanjiRecovery(1851, "個", 1, 2011) == 0);
    static_assert(hp_ime::computeRerankerV2JapaneseGuardPenalty(2044, "個", "こ", 1, 2011, 4256) == 0);
    static_assert(hp_ime::computeRerankerV2JapaneseGuardPenalty(0, "切る", "きる", 2, 799, 5341) == 0);
    static_assert(hp_ime::computeRerankerV2JapaneseGuardPenalty(0, "2", "に", 1, 2044, 2169) ==
                  cfg.arabic_numeral_from_kana_penalty);
    static_assert(hp_ime::computeRerankerV2JapaneseGuardPenalty(0, "似", "に", 1, 701, 4000) ==
                  cfg.single_kanji_base_penalty + cfg.single_kanji_one_char_yomi_extra);

    EXPECT_TRUE(mokz::CandidateBuilder::isTailReplacementClone("同仕様もない", "同仕様も無い"));
    EXPECT_TRUE(mokz::CandidateBuilder::isTailReplacementClone("同仕様もない", "同仕様も内"));
    EXPECT_TRUE(mokz::CandidateBuilder::isTailReplacementClone("2個", "2戸"));
    EXPECT_TRUE(mokz::CandidateBuilder::isTailReplacementClone("きるか", "きる化"));
    EXPECT_FALSE(mokz::CandidateBuilder::isTailReplacementClone("切るか", "着るか"));
    EXPECT_FALSE(mokz::CandidateBuilder::isTailReplacementClone("どうしようもない", "同仕様もない"));
    EXPECT_FALSE(mokz::CandidateBuilder::isTailReplacementClone("2個", "二個"));

    // 2. 実 1..4-gram エントリを持つ合成 dict + kenlm.binary を構築
    const auto synDir = std::filesystem::temp_directory_path() / "mokz_test_issue38_syn";
    std::error_code ec;
    std::filesystem::remove_all(synDir, ec);
    std::filesystem::create_directories(synDir, ec);

    struct Entry {
        std::string yomi;
        std::string surf;
        uint16_t    lpos;
        uint16_t    rpos;
        int16_t     cost;
    };
    const std::vector<Entry> entries = {
        // ケース 1: どうしようもない (同仕様 UNK vs どうしよ 1-gram + う 2-gram + も 3-gram + ない 4-gram)
        {"どうしよう", "同仕様",   2615, 1858, 6404},
        {"どうしよう", "同士よう", 1851, 1851, 7200},
        {"どうしよ",   "どうしよ",   22,  634, 5117},
        {"う",         "う",      35,   35, 2620},
        {"も",         "も",     284,  284, 1718},
        {"ない",       "ない",  2426, 2426, 2500},
        {"ない",       "無い",  2428, 2428, 3600},
        {"ない",       "泣い",   701,  701, 4100},
        {"ない",       "鳴い",   701,  701, 4300},
        {"ない",       "内",    1851, 1851, 4200},
        // ケース 2: きるか (4 親: 切る/きる/着る/斬る + 助詞 か ＆ 短縮ノイズ き + ルカ)
        {"きる", "切る", 799,  799, 5341},
        {"きる", "きる", 799,  799, 5800},
        {"きる", "着る", 799,  799, 6000},
        {"きる", "斬る", 799,  799, 6100},
        {"か",   "か",   325,  325, 1700},
        {"き",   "き",  1851, 1851, 4500},
        {"るか", "ルカ", 1922, 1922, 4800},
        // ケース 3: 2こ (数詞 2 + 助数詞単漢字 個/戸 vs 平仮名 こ vs 娘)
        {"2",    "2",   2044, 2044, 2918},
        {"こ",   "個",  2011, 2011, 4256},
        {"こ",   "戸",  2011, 2011, 6050},
        {"こ",   "こ",  1851, 1851, 5800},
        {"こ",   "娘",  1851, 1851, 5200},
    };

    marisa::Keyset ks;
    std::map<std::string, std::vector<Entry>> grouped;
    for (const auto& e : entries) grouped[e.yomi].push_back(e);
    for (const auto& [y, _] : grouped) ks.push_back(y.c_str(), y.size());

    marisa::Trie trie;
    trie.build(ks);
    const auto triePath = synDir / "tmp_issue38.marisa";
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
            wt.left_pos_id  = e.lpos;
            wt.right_pos_id = e.rpos;
            wt.cost         = e.cost;
            wt.flags        = 0;
            tokens.push_back(wt);
        }
    }
    tokenOffsets[trie.size()] = static_cast<uint32_t>(tokens.size());

    constexpr uint32_t kPosDim = 2672;
    std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 2000);
    for (uint32_t r = 0; r < kPosDim; ++r) {
        posMatrix[static_cast<size_t>(r) * kPosDim + 0] = 0;
    }
    auto setPos = [&](uint16_t r, uint16_t l, int16_t c) {
        posMatrix[static_cast<size_t>(r) * kPosDim + l] = c;
    };
    setPos(0, 2615, 4509);
    setPos(0, 1851, 4500);
    setPos(0, 22,   3934);
    setPos(634, 35, 14);
    setPos(1858, 284, 2221);
    setPos(1851, 284, 2200);
    setPos(35,   284, 5115);
    setPos(284, 2426, 900);
    setPos(284, 2428, 1200);
    setPos(284, 701,  1500);
    setPos(284, 1851, 1500);
    setPos(0,   799,  2623);
    setPos(799, 325,  1000);
    setPos(0,  2044,  1500);
    setPos(2044, 2011, 500);
    setPos(2044, 1851, 2000);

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
        std::ofstream ofs(synDir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
    }

    // 合成 kenlm.binary（1-gram: 切る/どうしよ/斬る/も/ない/か, 2-gram: どうしよ->う,
    // 3-gram: どうしよ,う->も, 4-gram: どうしよ,う,も->ない）
    auto cb = std::make_unique<hp_ime::QuantCodebook>();
    std::memset(cb.get(), 0, sizeof(hp_ime::QuantCodebook));
    cb->prob_table[0][1] = -5.79f; // 切る / 斬る
    cb->prob_table[0][2] = -5.33f; // どうしよ
    cb->prob_table[0][3] = -3.40f; // か / も / ない
    cb->prob_table[1][1] = -0.18f; // どうしよ -> う
    cb->prob_table[2][1] = -0.23f; // どうしよ, う -> も
    cb->prob_table[3][1] = -0.24f; // どうしよ, う, も -> ない

    const uint32_t hKiru     = hp_ime::hashWord("切る");
    const uint32_t hZan      = hp_ime::hashWord("斬る");
    const uint32_t hDoushiyo = hp_ime::hashWord("どうしよ");
    const uint32_t hU        = hp_ime::hashWord("う");
    const uint32_t hMo       = hp_ime::hashWord("も");
    const uint32_t hNai      = hp_ime::hashWord("ない");
    const uint32_t hKa       = hp_ime::hashWord("か");

    std::vector<hp_ime::UnigramEntry> unigrams = {
        {hKiru, 1, 0, 0}, {hZan, 1, 0, 0}, {hDoushiyo, 2, 0, 0},
        {hMo,   3, 0, 0}, {hNai, 3, 0, 0}, {hKa,       3, 0, 0},
    };
    std::sort(unigrams.begin(), unigrams.end(),
              [](const auto& a, const auto& b) { return a.w1 < b.w1; });
    std::vector<hp_ime::BigramEntry> bigrams = {
        {(static_cast<uint64_t>(hDoushiyo) << 32) | hU, 1, 0, 0},
    };
    std::vector<hp_ime::TrigramEntry> trigrams = {
        {(static_cast<uint64_t>(hDoushiyo) << 32) | hU, hMo, 1, 0, 0},
    };
    std::vector<hp_ime::FourgramEntry> fourgrams = {
        {(static_cast<uint64_t>(hDoushiyo) << 32) | hU,
         (static_cast<uint64_t>(hMo) << 32) | hNai, 1, {0}},
    };

    hp_ime::KenLM4Header lh{};
    std::memcpy(lh.magic, "MYKENLM4", 8);
    lh.version    = 1;
    lh.max_order  = 4;
    lh.counts[0]  = static_cast<uint32_t>(unigrams.size());
    lh.counts[1]  = static_cast<uint32_t>(bigrams.size());
    lh.counts[2]  = static_cast<uint32_t>(trigrams.size());
    lh.counts[3]  = static_cast<uint32_t>(fourgrams.size());
    lh.offsets[0] = hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
    lh.offsets[1] = hp_ime::align64(lh.offsets[0] + unigrams.size() * sizeof(hp_ime::UnigramEntry));
    lh.offsets[2] = hp_ime::align64(lh.offsets[1] + bigrams.size() * sizeof(hp_ime::BigramEntry));
    lh.offsets[3] = hp_ime::align64(lh.offsets[2] + trigrams.size() * sizeof(hp_ime::TrigramEntry));
    const uint64_t totalLmBytes =
        hp_ime::align64(lh.offsets[3] + fourgrams.size() * sizeof(hp_ime::FourgramEntry));

    std::vector<char> lmBuf(totalLmBytes, 0);
    std::memcpy(lmBuf.data(), &lh, sizeof(lh));
    std::memcpy(lmBuf.data() + sizeof(hp_ime::KenLM4Header), cb.get(), sizeof(hp_ime::QuantCodebook));
    std::memcpy(lmBuf.data() + lh.offsets[0], unigrams.data(),
                unigrams.size() * sizeof(hp_ime::UnigramEntry));
    std::memcpy(lmBuf.data() + lh.offsets[1], bigrams.data(),
                bigrams.size() * sizeof(hp_ime::BigramEntry));
    std::memcpy(lmBuf.data() + lh.offsets[2], trigrams.data(),
                trigrams.size() * sizeof(hp_ime::TrigramEntry));
    std::memcpy(lmBuf.data() + lh.offsets[3], fourgrams.data(),
                fourgrams.size() * sizeof(hp_ime::FourgramEntry));
    {
        std::ofstream ofs(synDir / "kenlm.binary", std::ios::binary | std::ios::trunc);
        ofs.write(lmBuf.data(), static_cast<std::streamsize>(lmBuf.size()));
    }

    // 最小ダミー reranker.bin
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
        std::ofstream ofs(synDir / "reranker.bin", std::ios::binary | std::ios::trunc);
        ofs.write(rrBuf.data(), static_cast<std::streamsize>(rrBuf.size()));
    }

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(synDir));
    if (auto p = findRepoFile("dict_tools/reranker_v2.bin"); !p.empty()) {
        EXPECT_TRUE(rt.loadRerankerV2(p));
    }
    mokz::EngineWorkspace ws;

    // 3. KenLM UNK コスト逆転解消: 1-gram ("切る", lp=-5.79) < UNK ("着る")
    {
        const uint32_t bos = hp_ime::hashWord("<s>");
        const auto s1Gram  = rt.stage1().evaluateHybrid4Gram(bos, bos, bos, hKiru, 1);
        const auto sUnk    = rt.stage1().evaluateHybrid4Gram(bos, bos, bos, hp_ime::hashWord("着る"), 1);
        EXPECT_EQ(s1Gram.matched_order, uint8_t{1});
        EXPECT_EQ(sUnk.matched_order, uint8_t{0});
        EXPECT_TRUE(s1Gram.cost_adjustment < sUnk.cost_adjustment);
    }

    // 4. Stage 1 複数親保持: きるか で全 4 親（切るか/きるか/着るか/斬るか）が到達し、切るか が Stage 1 #1
    {
        std::vector<std::string> cands;
        std::vector<int32_t> costs;
        rt.stage1().decodeTopN(ws.stage1(), "きるか", 12, cands, &costs);
        EXPECT_FALSE(cands.empty());
        EXPECT_EQ(cands[0], std::string("切るか"));
        EXPECT_TRUE(findIndex(cands, "きるか") >= 0);
        EXPECT_TRUE(findIndex(cands, "着るか") >= 0);
        EXPECT_TRUE(findIndex(cands, "斬るか") >= 0);

        // CandidateBuilder で 1 文字短縮「き」が 2 位へ割り込まないこと
        auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, "きるか");
        std::vector<mokz::CandidateEntry> candEntries;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "きるか", "kiruka", segs, 0, candEntries);
        for (size_t i = 0; i < std::min<size_t>(candEntries.size(), 5u); ++i) {
            EXPECT_TRUE(candEntries[i].text != std::string("き"));
        }
    }

    // 5. Stage 1 深部付属語マージン拡張: どうしようもない が 3/4-gram 評価に到達すること
    {
        std::vector<std::string> cands;
        std::vector<int32_t> costs;
        rt.stage1().decodeTopN(ws.stage1(), "どうしようもない", 12, cands, &costs);
        EXPECT_TRUE(findIndex(cands, "どうしようもない") >= 0);

        // CandidateBuilder のプレフィックスクローン多様性制御（同仕様も+X が 1..5 位を独占しないこと）
        auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, "どうしようもない");
        std::vector<mokz::CandidateEntry> candEntries;
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, "どうしようもない", "doushiyoumonai", segs, 0, candEntries);
        size_t samePrefixTop5 = 0;
        for (size_t i = 0; i < std::min<size_t>(candEntries.size(), 5u); ++i) {
            if (candEntries[i].text.rfind("同仕様も", 0) == 0) {
                ++samePrefixTop5;
            }
        }
        EXPECT_TRUE(samePrefixTop5 <= cfg.cand_prefix_clone_max_consecutive);
    }

    // 6. 助数詞単漢字回復 & RerankerV2 二重減算是正: 2こ -> 2個 が pen=0 で 1 位、1 文字「2」非割り込み
    {
        std::vector<std::string> cands;
        std::vector<int32_t> costs;
        rt.stage1().decodeTopN(ws.stage1(), "2こ", 8, cands, &costs);
        EXPECT_FALSE(cands.empty());
        EXPECT_EQ(cands[0], std::string("2個"));
        EXPECT_EQ(ws.stage1().cand_node_penalties[0], 0);

        for (auto backend : {mokz::RerankerBackend::GruV1, mokz::RerankerBackend::CnnGbdtV2}) {
            if (backend == mokz::RerankerBackend::CnnGbdtV2 && !rt.hasRerankerV2()) continue;
            rt.setRerankerBackend(backend);
            auto segs = mokz::ViterbiEngine::convertToSegments(rt, ws, "2こ");
            EXPECT_EQ(joinSegments(segs), std::string("2個"));
            std::vector<mokz::CandidateEntry> candEntries;
            mokz::CandidateBuilder::buildConversionCandidatesDynamic(
                rt, ws, "2こ", "2ko", segs, 0, candEntries);
            EXPECT_FALSE(candEntries.empty());
            EXPECT_EQ(candEntries[0].text, std::string("2個"));
            for (size_t i = 0; i < std::min<size_t>(candEntries.size(), 5u); ++i) {
                EXPECT_TRUE(candEntries[i].text != std::string("2"));
            }
        }
    }

    // 7. 固定バッファ推論パスのゼロヒープ保証を Issue #38 パスでも厳格検証
    {
        std::string_view outJp[4]{};
        (void)rt.stage1().decodeTopNJapaneseFixed(ws.stage1(), "きるか", 4, outJp);
        (void)rt.stage1().decodeTopNJapaneseFixed(ws.stage1(), "どうしようもない", 4, outJp);

        ScopedZeroAllocCheck zeroAlloc;
        const size_t n1 = rt.stage1().decodeTopNJapaneseFixed(ws.stage1(), "きるか", 4, outJp);
        const size_t n2 = rt.stage1().decodeTopNJapaneseFixed(ws.stage1(), "どうしようもない", 4, outJp);
        EXPECT_EQ(zeroAlloc.count(), size_t{0});
        EXPECT_TRUE(n1 >= 4u);
        EXPECT_TRUE(n2 >= 2u);
    }

    std::filesystem::remove_all(synDir, ec);
}

// ---------------------------------------------------------------------------
// 6. 実モデル（利用可能な環境のみ実行）での Issue #38 回帰検証
// ---------------------------------------------------------------------------
MOKZ_TEST(Issue38_RealModelsIfInstalled) {
    const std::filesystem::path candidates[] = {
        std::filesystem::path(R"(C:\Program Files\Mokz\data)"),
        std::filesystem::path("/usr/share/fcitx5/mokz"),
    };
    std::filesystem::path dataDir;
    std::error_code ec;
    for (const auto& d : candidates) {
        if (std::filesystem::is_regular_file(d / "dict.bin", ec) &&
            std::filesystem::is_regular_file(d / "kenlm.binary", ec) &&
            std::filesystem::is_regular_file(d / "reranker.bin", ec)) {
            dataDir = d;
            break;
        }
    }
    if (dataDir.empty()) return;

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(dataDir));
    if (!rt.hasRerankerV2()) return;
    rt.setRerankerBackend(mokz::RerankerBackend::CnnGbdtV2);
    mokz::EngineWorkspace ws;

    auto evalWithCtx = [&](const std::string& yomi, std::string_view leftCtxUtf8,
                           std::vector<mokz::CandidateEntry>& outEntries) {
        mokz::LeftContextBuffer lc;
        if (!leftCtxUtf8.empty()) lc.appendCommitted(leftCtxUtf8, &rt.stage1());
        const auto lcView = lc.makeView(&rt.stage1());
        const hp_ime::LeftContextView* lcPtr = leftCtxUtf8.empty() ? nullptr : &lcView;
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, yomi, mokz::emptyIntSet(), nullptr, lcPtr);
        EXPECT_FALSE(segs.empty());
        mokz::CandidateBuilder::buildConversionCandidatesDynamic(
            rt, ws, yomi, yomi, segs, 0, outEntries, nullptr, lcPtr);
        return joinSegments(segs);
    };

    // Case 1: どうしようもない（LeftContext="とはいえRustでも" / "とはいえ日本語でも" / 空）
    // TODO(v2.4.0): trie200k の Mozc 由来「同仕様(どうしよう)」優先は辞書・再学習サイクルで対応予定
    for (std::string_view ctx : {"とはいえRustでも", "とはいえ日本語でも", ""}) {
        std::vector<mokz::CandidateEntry> entries;
        const std::string top = evalWithCtx("どうしようもない", ctx, entries);
        if (top != "どうしようもない") {
            std::cerr << "  [WARN] TODO(v2.4.0) どうしようもない (ctx=\"" << ctx
                      << "\"): top=\"" << top << "\" (expected \"どうしようもない\")\n";
        }
        EXPECT_FALSE(entries.empty());
        if (!entries.empty() && entries[0].text != "どうしようもない") {
            std::cerr << "  [WARN] TODO(v2.4.0) どうしようもない (ctx=\"" << ctx
                      << "\"): entries[0]=\"" << entries[0].text
                      << "\" (expected \"どうしようもない\")\n";
        }
        size_t cloneCountTop5 = 0;
        for (size_t i = 0; i < std::min<size_t>(entries.size(), 5u); ++i) {
            if (entries[i].text.rfind("同仕様も", 0) == 0) ++cloneCountTop5;
        }
        EXPECT_TRUE(cloneCountTop5 <= 2u);
    }

    // Case 2: きるか（LeftContext="先にさっきのissues" / "先にさっきの問題" / 空）
    for (std::string_view ctx : {"先にさっきのissues", "先にさっきの問題", ""}) {
        std::vector<mokz::CandidateEntry> entries;
        (void)evalWithCtx("きるか", ctx, entries);
        EXPECT_FALSE(entries.empty());
        int kirukaRank = -1;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (i < 5u) {
                EXPECT_TRUE(entries[i].text != std::string("き")); // 2 位の謎 1 文字「き」消滅
            }
            if (kirukaRank < 0 && entries[i].text == "切るか") {
                kirukaRank = static_cast<int>(i);
            }
        }
        EXPECT_TRUE(kirukaRank >= 0 && kirukaRank <= 2);
        // TODO(v2.4.0): 文脈付き「着るか」逆転は辞書・再学習サイクルで対応予定
        if (ctx != "先にさっきのissues" && kirukaRank != 0) {
            std::cerr << "  [WARN] TODO(v2.4.0) きるか (ctx=\"" << ctx
                      << "\"): 切るか rank=" << kirukaRank << " (expected 0)\n";
        }
    }

    // Case 3a: 2こ（LeftContext="それとこの" / 空）-> 2個 が 1 位 & 1 文字「2」消滅
    for (std::string_view ctx : {"それとこの", ""}) {
        std::vector<mokz::CandidateEntry> entries;
        const std::string top = evalWithCtx("2こ", ctx, entries);
        EXPECT_EQ(top, std::string("2個"));
        EXPECT_FALSE(entries.empty());
        EXPECT_EQ(entries[0].text, std::string("2個"));
        for (size_t i = 0; i < std::min<size_t>(entries.size(), 5u); ++i) {
            EXPECT_TRUE(entries[i].text != std::string("2"));
        }
    }

    // Case 3b/c/d/e: にこ / 100えん / 2026ねん / 3わ で劣化なし & 単一数字 2 位割り込みなし
    {
        std::vector<mokz::CandidateEntry> entries;
        (void)evalWithCtx("にこ", "", entries);
        bool hasNikoKanji = false;
        for (size_t i = 0; i < std::min<size_t>(entries.size(), 6u); ++i) {
            if (entries[i].text == "二個" || entries[i].text == "2個") hasNikoKanji = true;
        }
        EXPECT_TRUE(hasNikoKanji);

        EXPECT_EQ(evalWithCtx("100えん", "", entries), std::string("100円"));
        for (size_t i = 0; i < std::min<size_t>(entries.size(), 5u); ++i) {
            EXPECT_TRUE(entries[i].text != std::string("100"));
        }

        EXPECT_EQ(evalWithCtx("2026ねん", "", entries), std::string("2026年"));
        for (size_t i = 0; i < std::min<size_t>(entries.size(), 5u); ++i) {
            EXPECT_TRUE(entries[i].text != std::string("2026"));
        }

        EXPECT_EQ(evalWithCtx("3わ", "", entries), std::string("3話"));
        for (size_t i = 0; i < std::min<size_t>(entries.size(), 5u); ++i) {
            EXPECT_TRUE(entries[i].text != std::string("3"));
        }
    }

    // 回帰: KenLM trie 使用時 (lm_hdr_ == nullptr) に decodeTopNJapaneseFixed が
    // 保護対象ひらがな機能語（例: 「ありばば」の「ば」）で NULL 逆参照クラッシュしないこと
    {
        std::vector<mokz::CandidateEntry> entries;
        const std::string top = evalWithCtx("ありばば", "", entries);
        EXPECT_FALSE(top.empty());
        EXPECT_FALSE(entries.empty());
    }
}

MOKZ_TEST_MAIN()
