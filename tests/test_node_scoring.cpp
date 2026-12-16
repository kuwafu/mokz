#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/viterbi.hpp"
#include "mokz/session/candidate_builder.hpp"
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
    EXPECT_TRUE(cfg.reranker_v2_penalty_scale > 0.0f);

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
    const std::vector<Entry> entries = {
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
    };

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

        // 3. Issue #27: 純粋な人名読み・人名文脈（さん / 下の名）では人名・名字が 1 位に出現すること
        EXPECT_EQ(convertYomi(backend, "たなか"), std::string("田中"));
        EXPECT_EQ(convertYomi(backend, "さとうさん"), std::string("佐藤さん"));
        EXPECT_EQ(convertYomi(backend, "たなかたろう"), std::string("田中太郎"));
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

MOKZ_TEST_MAIN()
