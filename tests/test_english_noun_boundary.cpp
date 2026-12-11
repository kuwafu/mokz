#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/input/dual_input_buffer.hpp"
#include "mokz/input/romaji_converter.hpp"
#include "mokz/nlp/en_jp_splitter.hpp"
#include "mokz/nlp/engine_workspace.hpp"
#include "mokz/nlp/viterbi.hpp"

#include <dict_format.hpp>
#include <en_dict_format.hpp>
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
#define MOKZ_EN_TEST_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define MOKZ_EN_TEST_NOINLINE __declspec(noinline)
#else
#define MOKZ_EN_TEST_NOINLINE
#endif

MOKZ_EN_TEST_NOINLINE void* operator new(std::size_t sz) {
    if (gTrackHeapAllocs) {
        ++gHeapAllocCount;
    }
    if (sz == 0) sz = 1;
    void* p = std::malloc(sz);
    if (!p) throw std::bad_alloc();
    return p;
}

MOKZ_EN_TEST_NOINLINE void operator delete(void* p) noexcept {
    std::free(p);
}

MOKZ_EN_TEST_NOINLINE void operator delete(void* p, std::size_t) noexcept {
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

bool createIssue22SyntheticModels(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    // 1. 合成日本語 dict.bin（助詞・サ変・一般名詞・接尾名詞・動詞・競合日本語語彙を網羅）
    struct JaEntry {
        std::string yomi;
        std::string surf;
        uint16_t    pos;
        int16_t     cost;
    };
    const std::vector<JaEntry> jaEntries = {
        {"を", "を", 379, 980},
        {"に", "に", 372, 1500},
        {"で", "で", 370, 1700},
        {"の", "の", 374, 1280},
        {"は", "は", 283, 1400},
        {"する", "する", 633, 1560},
        {"ばん", "版", 2011, 2400},
        {"かく", "書く", 500, 2600},
        {"うる", "売る", 500, 4800},
        {"ご", "ご", 2602, 2200},
        {"ご", "語", 2011, 2600},
        {"どう", "どう", 12, 2400},
        {"いに", "いに", 1851, 3500},
        {"ので", "ので", 314, 1800},
        {"こで", "こで", 1851, 3200},
        {"たけ", "竹", 1851, 3200},
        {"たけ", "たけ", 1851, 4800},
        {"まで", "まで", 314, 1850},
        {"げみに", "げみに", 1851, 9500},
        {"せってい", "設定", 1841, 2400},
        {"つかう", "使う", 500, 2500},
        {"ふろむ", "ふろむ", 1851, 6500},
        {"はぶ", "ハブ", 1851, 4200},
        {"はぶ", "省", 1851, 4500},
        {"はべ", "はべ", 1851, 4200},
        {"こめ", "米", 1851, 2800},
        {"こめ", "こめ", 1851, 4800},
    };

    marisa::Keyset jaKs;
    std::map<std::string, std::vector<JaEntry>> jaGrouped;
    for (const auto& e : jaEntries) jaGrouped[e.yomi].push_back(e);
    for (const auto& [y, _] : jaGrouped) jaKs.push_back(y.c_str(), y.size());

    marisa::Trie jaTrie;
    jaTrie.build(jaKs);
    const auto jaTmp = dir / "tmp_ja22.marisa";
    jaTrie.save(jaTmp.string().c_str());
    std::ifstream jtif(jaTmp, std::ios::binary);
    std::vector<char> jaTrieBytes((std::istreambuf_iterator<char>(jtif)),
                                  std::istreambuf_iterator<char>());
    jtif.close();
    std::filesystem::remove(jaTmp, ec);

    std::vector<uint32_t>             tokOffsets(jaTrie.size() + 1, 0);
    std::vector<hp_ime::WordToken>    tokens;
    std::string                       jaStrPool;
    marisa::Agent                     ag;
    std::vector<std::vector<JaEntry>> byId(jaTrie.size());
    for (const auto& [y, vec] : jaGrouped) {
        ag.set_query(y.c_str(), y.size());
        if (jaTrie.lookup(ag)) byId[ag.key().id()] = vec;
    }
    for (size_t id = 0; id < jaTrie.size(); ++id) {
        tokOffsets[id] = static_cast<uint32_t>(tokens.size());
        for (const auto& e : byId[id]) {
            hp_ime::WordToken wt{};
            wt.string_offset = static_cast<uint32_t>(jaStrPool.size());
            jaStrPool.append(e.surf);
            jaStrPool.push_back('\0');
            wt.left_pos_id  = e.pos;
            wt.right_pos_id = e.pos;
            wt.cost         = e.cost;
            wt.flags        = 0;
            tokens.push_back(wt);
        }
    }
    tokOffsets[jaTrie.size()] = static_cast<uint32_t>(tokens.size());

    constexpr uint32_t kPosDim = 2672;
    std::vector<int16_t> posMatrix(static_cast<size_t>(kPosDim) * kPosDim, 600);
    for (uint32_t r = 0; r < kPosDim; ++r) {
        posMatrix[static_cast<size_t>(r) * kPosDim + 0] = 0;
    }
    // 英語名詞 (POS 1841 サ変接続) から サ変・スル (633) / 助詞 (379,374,372,370) / 接尾 (2011) への自然接続
    posMatrix[static_cast<size_t>(1841) * kPosDim + 633]  = -400;
    posMatrix[static_cast<size_t>(1841) * kPosDim + 379]  = -200;
    posMatrix[static_cast<size_t>(1841) * kPosDim + 374]  = -200;
    posMatrix[static_cast<size_t>(1841) * kPosDim + 372]  = -200;
    posMatrix[static_cast<size_t>(1841) * kPosDim + 370]  = -200;
    posMatrix[static_cast<size_t>(1841) * kPosDim + 2011] = 100;
    posMatrix[static_cast<size_t>(1841) * kPosDim + 500]  = 400;

    hp_ime::DictHeader dh{};
    std::memcpy(dh.magic, "MYIMEDIC", 8);
    dh.version                 = 1;
    dh.marisa_size             = static_cast<uint32_t>(jaTrieBytes.size());
    dh.marisa_offset           = hp_ime::align64(sizeof(hp_ime::DictHeader));
    const uint64_t tokOff      = hp_ime::align64(dh.marisa_offset + dh.marisa_size);
    const uint64_t tokOffBytes = (static_cast<uint64_t>(jaTrie.size()) + 1ULL) * sizeof(uint32_t);
    dh.token_table_offset      = hp_ime::align64(tokOff + tokOffBytes);
    dh.token_count             = static_cast<uint32_t>(tokens.size());
    dh.token_stride            = sizeof(hp_ime::WordToken);
    dh.string_pool_offset =
        hp_ime::align64(dh.token_table_offset + tokens.size() * sizeof(hp_ime::WordToken));
    dh.string_pool_size   = static_cast<uint32_t>(jaStrPool.size());
    dh.pos_count          = kPosDim;
    dh.pos_matrix_offset  = hp_ime::align64(dh.string_pool_offset + dh.string_pool_size);
    const uint64_t totalDictSize = dh.pos_matrix_offset + posMatrix.size() * sizeof(int16_t);

    std::vector<char> dictBuf(totalDictSize, 0);
    std::memcpy(dictBuf.data(), &dh, sizeof(dh));
    std::memcpy(dictBuf.data() + dh.marisa_offset, jaTrieBytes.data(), jaTrieBytes.size());
    std::memcpy(dictBuf.data() + tokOff, tokOffsets.data(), tokOffBytes);
    std::memcpy(dictBuf.data() + dh.token_table_offset, tokens.data(),
                tokens.size() * sizeof(hp_ime::WordToken));
    std::memcpy(dictBuf.data() + dh.string_pool_offset, jaStrPool.data(), jaStrPool.size());
    std::memcpy(dictBuf.data() + dh.pos_matrix_offset, posMatrix.data(),
                posMatrix.size() * sizeof(int16_t));
    {
        std::ofstream ofs(dir / "dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(dictBuf.data(), static_cast<std::streamsize>(dictBuf.size()));
        if (!ofs) return false;
    }

    // 2. minimal kenlm.binary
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

    // 3. minimal reranker.bin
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

    // 4. 合成 en_dict.bin（長い英語名詞＋短い競合プレフィックス＋非名詞機能語を意図的に同居させて検証）
    struct EnItem {
        std::string key;
        std::string canonical;
        uint8_t     tier;
        uint8_t     flags;
        int16_t     cost;
    };
    const uint8_t fTech = hp_ime::kEnFlagAllowSuffixParticle | hp_ime::kEnFlagCliOrTechTerm;
    const uint8_t fProp = fTech | hp_ime::kEnFlagHasUppercaseCanonical;
    const uint8_t fCs   = hp_ime::kEnFlagCaseSensitiveOnly | hp_ime::kEnFlagCliOrTechTerm |
                          hp_ime::kEnFlagHasUppercaseCanonical;
    const std::vector<EnItem> enItems = {
        // 戻り目テスト対象名詞（+ builds で最長一致 vs バックトラック検証）
        {"linux",   "Linux",   1, fProp, 2200},
        {"build",   "build",   1, fTech, 2495},
        {"builds",  "builds",  1, fTech, 3203},
        {"tool",    "tool",    1, fTech, 2732},
        {"windows", "Windows", 1, fProp, 2200},
        {"window",  "window",  1, fTech, 2473},
        {"wind",    "wind",    1, fTech, 2482},
        {"win",     "win",     1, fTech, 2500}, // 意図的な短いプレフィックス（window と競合）
        {"python",  "Python",  1, fProp, 2200},
        {"github",  "GitHub",  1, fProp, 2200},
        // 偽陽性防止対象（短いプレフィックス car / gem / alp も意図的に同居）
        {"cargo",   "Cargo",   1, fProp, 2210},
        {"car",     "car",     1, fTech, 2400},
        {"node",    "node",    2, fTech, 7800},
        {"code",    "code",    2, fTech, 7800},
        {"gemini",  "Gemini",  2, fProp, 7800},
        {"gem",     "gem",     1, fTech, 2500},
        {"cache",   "cache",   1, fTech, 3942},
        {"alpha",   "alpha",   1, fTech, 2688},
        {"alp",     "alp",     1, fTech, 2500},
        // 大文字略語
        {"ui",      "UI",      2, fCs,   7800},
        {"api",     "API",     2, fCs,   7900},
        // 意図的に低コスト Tier 1 で混入させた非名詞機能語・一般動詞（実行時フィルタで全除外されるべき）
        {"from",    "from",    1, fTech, 2400},
        {"with",    "with",    1, fTech, 2400},
        {"this",    "this",    1, fTech, 2400},
        {"that",    "that",    1, fTech, 2400},
        {"have",    "have",    1, fTech, 2400},
        {"were",    "were",    1, fTech, 2400},
        {"they",    "they",    1, fTech, 2400},
        {"about",   "about",   1, fTech, 2400},
        {"after",   "after",   1, fTech, 2400},
        {"take",    "take",    1, fTech, 2400},
        {"made",    "made",    1, fTech, 2400},
        {"come",    "come",    1, fTech, 2400},
        {"give",    "give",    1, fTech, 2400},
        {"know",    "know",    1, fTech, 2400},
        {"want",    "want",    1, fTech, 2400},
        {"very",    "very",    1, fTech, 2400},
        {"only",    "only",    1, fTech, 2400},
        {"also",    "also",    1, fTech, 2400},
    };

    marisa::Keyset enKs;
    for (const auto& e : enItems) enKs.push_back(e.key.c_str(), e.key.size());
    marisa::Trie enTrie;
    enTrie.build(enKs);
    const auto enTmp = dir / "tmp_en22.marisa";
    enTrie.save(enTmp.string().c_str());
    std::ifstream etif(enTmp, std::ios::binary);
    std::vector<char> enTrieBytes((std::istreambuf_iterator<char>(etif)),
                                  std::istreambuf_iterator<char>());
    etif.close();
    std::filesystem::remove(enTmp, ec);

    std::vector<hp_ime::EnDictEntry> enTable(enTrie.size());
    std::string enStrPool;
    uint32_t t1Cnt = 0, t2Cnt = 0;
    for (const auto& e : enItems) {
        ag.set_query(e.key.c_str(), e.key.size());
        if (!enTrie.lookup(ag)) return false;
        hp_ime::EnDictEntry ent{};
        if (e.canonical == e.key) {
            ent.canonical_offset = hp_ime::kEnDictCanonicalSameAsKey;
        } else {
            ent.canonical_offset = static_cast<uint32_t>(enStrPool.size());
            enStrPool.append(e.canonical);
            enStrPool.push_back('\0');
        }
        ent.tier      = e.tier;
        ent.flags     = e.flags;
        ent.base_cost = e.cost;
        enTable[ag.key().id()] = ent;
        if (e.tier == 1) ++t1Cnt;
        else ++t2Cnt;
    }

    hp_ime::EnDictHeader eh{};
    std::memcpy(eh.magic, "MOKZENDC", 8);
    eh.version            = hp_ime::kEnDictFormatVersion;
    eh.entry_count        = static_cast<uint32_t>(enTable.size());
    eh.marisa_offset      = hp_ime::align64(sizeof(hp_ime::EnDictHeader));
    eh.marisa_size        = static_cast<uint32_t>(enTrieBytes.size());
    eh.entry_stride       = sizeof(hp_ime::EnDictEntry);
    eh.entry_table_offset = hp_ime::align64(eh.marisa_offset + eh.marisa_size);
    eh.string_pool_offset =
        hp_ime::align64(eh.entry_table_offset + enTable.size() * sizeof(hp_ime::EnDictEntry));
    eh.string_pool_size   = static_cast<uint32_t>(enStrPool.size());
    eh.tier1_count        = t1Cnt;
    eh.tier2_count        = t2Cnt;
    const uint64_t totalEnSize = eh.string_pool_offset + eh.string_pool_size;

    std::vector<char> enBuf(totalEnSize, 0);
    std::memcpy(enBuf.data(), &eh, sizeof(eh));
    std::memcpy(enBuf.data() + eh.marisa_offset, enTrieBytes.data(), enTrieBytes.size());
    std::memcpy(enBuf.data() + eh.entry_table_offset, enTable.data(),
                enTable.size() * sizeof(hp_ime::EnDictEntry));
    std::memcpy(enBuf.data() + eh.string_pool_offset, enStrPool.data(), enStrPool.size());
    {
        std::ofstream ofs(dir / "en_dict.bin", std::ios::binary | std::ios::trunc);
        ofs.write(enBuf.data(), static_cast<std::streamsize>(enBuf.size()));
        if (!ofs) return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. 名詞限定フィルタ・厳格ローマ字変換・NodeScoringConfig 集約定数・ゼロヒープ検証
// ---------------------------------------------------------------------------
MOKZ_TEST(Issue22NounFilterAndStrictRomajiZeroHeap) {
    constexpr auto& cfg = hp_ime::kDefaultNodeScoringConfig;
    static_assert(cfg.english_subspan_split_penalty > 0);
    static_assert(cfg.english_after_non_particle_penalty > 0);
    static_assert(cfg.english_compound_chain_penalty > 0);
    static_assert(cfg.bio_tagger_min_confidence > 0.0f);

    // 冠詞・前置詞・代名詞・接続詞・助動詞・一般動詞・副詞・日本語短文節衝突語は除外
    static_assert(hp_ime::isExcludedNonNounEnglishWord("the"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("from"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("with"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("this"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("that"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("they"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("have"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("been"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("were"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("would"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("because"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("take"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("made"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("come"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("give"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("know"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("want"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("very"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("only"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("also"));
    static_assert(hp_ime::isExcludedNonNounEnglishWord("kono"));

    // 固有名詞・一般名詞・略語・技術用語は許可
    static_assert(hp_ime::isAllowedEnglishNounCandidate("linux", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("windows", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("python", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("build", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("tool", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("cargo", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("window", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("node", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("code", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("gemini", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("cache", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("alpha", 0u, false));
    static_assert(hp_ime::isAllowedEnglishNounCandidate("ui", hp_ime::kEnFlagCaseSensitiveOnly, true));
    static_assert(!hp_ime::isAllowedEnglishNounCandidate("ui", hp_ime::kEnFlagCaseSensitiveOnly, false));
    static_assert(!hp_ime::isAllowedEnglishNounCandidate("from", hp_ime::kEnFlagCliOrTechTerm, false));

    // 途中分割ペナルティの統一算出検証
    static_assert(
        hp_ime::computeEnglishDictNodeAdjustment(hp_ime::kEnDictTier1Safe, false, false, false, cfg, true) ==
        cfg.english_dict_base_penalty + cfg.english_subspan_split_penalty);

    // 厳格ローマ字変換のゼロヒープ検証
    {
        ScopedZeroAllocCheck zeroAlloc;
        char buf[64]{};
        size_t len = 0;
        EXPECT_TRUE(hp_ime::convertRomajiStrictToKanaFixed("wo", buf, sizeof(buf), len));
        EXPECT_EQ(std::string_view(buf, len), std::string_view("を"));
        EXPECT_TRUE(hp_ime::convertRomajiStrictToKanaFixed("suru", buf, sizeof(buf), len));
        EXPECT_EQ(std::string_view(buf, len), std::string_view("する"));
        EXPECT_TRUE(hp_ime::convertRomajiStrictToKanaFixed("ban", buf, sizeof(buf), len));
        EXPECT_EQ(std::string_view(buf, len), std::string_view("ばん"));
        EXPECT_TRUE(hp_ime::convertRomajiStrictToKanaFixed("kaku", buf, sizeof(buf), len));
        EXPECT_EQ(std::string_view(buf, len), std::string_view("かく"));
        EXPECT_FALSE(hp_ime::convertRomajiStrictToKanaFixed("tool", buf, sizeof(buf), len));
        EXPECT_FALSE(hp_ime::convertRomajiStrictToKanaFixed("sban", buf, sizeof(buf), len));
        EXPECT_FALSE(hp_ime::convertRomajiStrictToKanaFixed("nn", buf, sizeof(buf), len));
        EXPECT_FALSE(hp_ime::convertRomajiStrictToKanaFixed("tta", buf, sizeof(buf), len));
        EXPECT_EQ(zeroAlloc.count(), size_t{0});
    }
}

// ---------------------------------------------------------------------------
// 2. Trie 前方一致途切れ＋バックトラック・ラティス合流・偽陽性防止・連続英語名詞・ゼロヒープ検証
// ---------------------------------------------------------------------------
MOKZ_TEST(Issue22TrieBacktrackAndLongestEnglishSynthetic) {
    const auto synDir = std::filesystem::temp_directory_path() / "mokz_test_issue22_syn";
    std::error_code ec;
    std::filesystem::remove_all(synDir, ec);
    EXPECT_TRUE(createIssue22SyntheticModels(synDir));

    mokz::EngineRuntime rt;
    EXPECT_TRUE(rt.initEnginesOnly(synDir));
    EXPECT_TRUE(rt.stage1().hasEnDict());
    mokz::EngineWorkspace ws;

    auto convertAscii = [&](std::string_view ascii) {
        auto dual = buildDualFromAscii(ascii);
        auto dv   = dual.view();
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
        return joinSegments(segs);
    };

    // (A) 偽陽性防止: 単一英単語が途中分割されないこと（短い競合プレフィックス win/car/gem/alp があっても）
    {
        char kbuf[128]{};
        for (const char* singleEn : {
                 "node", "code", "gemini", "cache", "alpha", "window", "cargo",
                 "Node", "Code", "Gemini", "Cache", "Alpha", "Window", "Cargo",
                 "linux", "windows", "python", "build", "tool", "buildtool", "Buildtool"
             }) {
            const auto b = rt.stage1().detectEnglishToJapaneseBoundary(
                ws.stage1(), singleEn, kbuf, sizeof(kbuf), false);
            EXPECT_FALSE(b.found);
            mokz::EnglishJapaneseSplitter::SplitResult sr;
            EXPECT_FALSE(mokz::EnglishJapaneseSplitter::splitMixedToken(singleEn, rt, ws, sr, false));
        }

        // ラティス変換でも最長英語スパンを優先し途中分割しないこと
        EXPECT_EQ(convertAscii("window"), std::string("window"));
        EXPECT_EQ(convertAscii("cargo"), std::string("Cargo"));
        EXPECT_EQ(convertAscii("alpha"), std::string("alpha"));
        EXPECT_EQ(convertAscii("cache"), std::string("cache"));
        EXPECT_EQ(convertAscii("Gemini"), std::string("Gemini"));

        const std::string nodeOut = convertAscii("node");
        EXPECT_TRUE(nodeOut == "node" || nodeOut == "ので");
        const std::string codeOut = convertAscii("code");
        EXPECT_TRUE(codeOut == "code" || codeOut == "こで");
        const std::string gemOut = convertAscii("gemini");
        EXPECT_TRUE(gemOut == "Gemini" || gemOut == "げみに");
    }

    // (B) 助詞付き・助詞なし双方の戻り目分割（ハードコード助詞リスト不使用）
    {
        EXPECT_EQ(convertAscii("linuxwo"), std::string("Linuxを"));
        EXPECT_EQ(convertAscii("buildsuru"), std::string("buildする"));
        EXPECT_EQ(convertAscii("windowsban"), std::string("Windows版"));
        EXPECT_EQ(convertAscii("pythonkaku"), std::string("Python書く"));
        EXPECT_EQ(convertAscii("pythonno"), std::string("Pythonの"));

        mokz::EnglishJapaneseSplitter::SplitResult sr;
        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedToken("linuxwo", rt, ws, sr, false));
        EXPECT_EQ(sr.englishPart, std::string("linux"));
        EXPECT_EQ(sr.kanaPart, std::string("を"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedToken("buildsuru", rt, ws, sr, false));
        EXPECT_EQ(sr.englishPart, std::string("build"));
        EXPECT_EQ(sr.kanaPart, std::string("する"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedToken("windowsban", rt, ws, sr, false));
        EXPECT_EQ(sr.englishPart, std::string("windows"));
        EXPECT_EQ(sr.kanaPart, std::string("ばん"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedToken("pythonkaku", rt, ws, sr, false));
        EXPECT_EQ(sr.englishPart, std::string("python"));
        EXPECT_EQ(sr.kanaPart, std::string("かく"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedToken("Windows11nosettei", rt, ws, sr, false));
        EXPECT_EQ(sr.englishPart, std::string("Windows11"));
        EXPECT_EQ(sr.kanaPart, std::string("のせってい"));

        EXPECT_TRUE(mokz::EnglishJapaneseSplitter::splitMixedToken("UIwo", rt, ws, sr, true));
        EXPECT_EQ(sr.englishPart, std::string("UI"));
        EXPECT_EQ(sr.kanaPart, std::string("を"));
    }

    // (C) 連続英語名詞（buildtool）は日本語化せず英語のまま維持されること
    {
        auto dual = buildDualFromAscii("buildtool");
        auto dv   = dual.view();
        auto segs = mokz::ViterbiEngine::convertToSegments(
            rt, ws, std::string(dv.kanaText()), mokz::emptyIntSet(), &dv);
        EXPECT_EQ(joinSegments(segs), std::string("buildtool"));
        EXPECT_EQ(segs.size(), size_t{1});
    }

    // (D) 非名詞機能語・一般動詞の抑制（en_dict 内に低コストで入っていても除外されること）
    {
        for (const char* nonNoun : {
                 "from", "with", "this", "that", "have", "were", "they",
                 "about", "after", "take", "made", "come", "give", "know",
                 "want", "very", "only", "also"
             }) {
            EXPECT_FALSE(rt.stage1().lookupEnDictExact(ws.stage1(), nonNoun).found);
        }
        EXPECT_EQ(convertAscii("takeni"), std::string("竹に"));
        EXPECT_EQ(convertAscii("made"), std::string("まで"));
        EXPECT_TRUE(convertAscii("comeno").find("come") == std::string::npos);
        EXPECT_TRUE(convertAscii("fromwo").find("from") == std::string::npos);
        EXPECT_TRUE(convertAscii("withwo").find("with") == std::string::npos);
    }

    // (E) 推論パス（Trie 検索・戻り目検出）の動的ヒープ確保ゼロを厳格検証
    {
        char kbuf[128]{};
        // ウォームアップ（Stage1Workspace 内 marisa::Agent の内部 State 容量確保済み状態）
        (void)rt.stage1().lookupEnDictExact(ws.stage1(), "window");
        (void)rt.stage1().hasAllowedEnDictPrefix(ws.stage1(), "windo");
        (void)rt.stage1().detectEnglishToJapaneseBoundary(ws.stage1(), "windowsban", kbuf, sizeof(kbuf), false);
        (void)rt.stage1().detectEnglishToJapaneseBoundary(ws.stage1(), "buildsuru", kbuf, sizeof(kbuf), false);

        ScopedZeroAllocCheck zeroAlloc;
        const auto r1 = rt.stage1().detectEnglishToJapaneseBoundary(ws.stage1(), "linuxwo", kbuf, sizeof(kbuf), false);
        const auto r2 = rt.stage1().detectEnglishToJapaneseBoundary(ws.stage1(), "buildsuru", kbuf, sizeof(kbuf), false);
        const auto r3 = rt.stage1().detectEnglishToJapaneseBoundary(ws.stage1(), "windowsban", kbuf, sizeof(kbuf), false);
        const auto r4 = rt.stage1().detectEnglishToJapaneseBoundary(ws.stage1(), "pythonkaku", kbuf, sizeof(kbuf), false);
        const auto r5 = rt.stage1().detectEnglishToJapaneseBoundary(ws.stage1(), "buildtool", kbuf, sizeof(kbuf), false);
        const auto r6 = rt.stage1().detectEnglishToJapaneseBoundary(ws.stage1(), "cargo", kbuf, sizeof(kbuf), false);
        const auto r7 = rt.stage1().lookupEnDictExact(ws.stage1(), "from");
        EXPECT_EQ(zeroAlloc.count(), size_t{0});
        EXPECT_TRUE(r1.found && r1.split_raw_offset == 5u);
        EXPECT_TRUE(r2.found && r2.split_raw_offset == 5u);
        EXPECT_TRUE(r3.found && r3.split_raw_offset == 7u);
        EXPECT_TRUE(r4.found && r4.split_raw_offset == 6u);
        EXPECT_FALSE(r5.found);
        EXPECT_FALSE(r6.found);
        EXPECT_FALSE(r7.found);
    }

    std::filesystem::remove_all(synDir, ec);
}

// ---------------------------------------------------------------------------
// 3. 実モデル（利用可能環境のみ実行）での Issue #22 総合検証（GruV1 & CnnGbdtV2）
// ---------------------------------------------------------------------------
MOKZ_TEST(Issue22RealModelsIfInstalled) {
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
    if (auto p = findRepoFile("dict_tools/en_dict.bin"); !p.empty()) {
        EXPECT_TRUE(rt.loadEnDict(p));
    }
    if (auto p = findRepoFile("dict_tools/bio_tagger.bin"); !p.empty()) {
        EXPECT_TRUE(rt.loadBioTagger(p));
    }
    if (auto p = findRepoFile("dict_tools/reranker_v2.bin"); !p.empty()) {
        EXPECT_TRUE(rt.loadRerankerV2(p));
    }
    mokz::EngineWorkspace ws;

    // 実 en_dict.bin 上での非名詞機能語フィルタ確認
    for (const char* nonNoun : {
             "from", "with", "this", "that", "have", "been", "were", "they",
             "about", "after", "take", "made", "come", "give", "know", "want",
             "would", "could", "should", "which", "where", "when", "what", "while"
         }) {
        EXPECT_FALSE(rt.stage1().lookupEnDictExact(ws.stage1(), nonNoun).found);
    }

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

        // 戻り目分割（助詞付き・助詞なし）＆ 連続英語名詞
        EXPECT_EQ(convertWith(backend, "linuxwo"), std::string("Linuxを"));
        EXPECT_EQ(convertWith(backend, "buildsuru"), std::string("buildする"));
        EXPECT_EQ(convertWith(backend, "windowsban"), std::string("Windows版"));
        const std::string pyKaku = convertWith(backend, "pythonkaku");
        if (backend == mokz::RerankerBackend::CnnGbdtV2) {
            EXPECT_EQ(pyKaku, std::string("Python書く"));
        } else {
            EXPECT_TRUE(pyKaku == "Python書く" || pyKaku == "Python各");
        }
        EXPECT_EQ(convertWith(backend, "buildtool"), std::string("buildtool"));
        EXPECT_EQ(convertWith(backend, "pythonno"), std::string("Pythonの"));

        // 偽陽性防止（途中分割されないこと）
        EXPECT_EQ(convertWith(backend, "window"), std::string("window"));
        EXPECT_EQ(convertWith(backend, "cargo"), std::string("Cargo"));
        EXPECT_EQ(convertWith(backend, "alpha"), std::string("alpha"));
        EXPECT_EQ(convertWith(backend, "cache"), std::string("cache"));
        EXPECT_EQ(convertWith(backend, "Gemini"), std::string("Gemini"));

        const std::string nodeOut = convertWith(backend, "node");
        EXPECT_TRUE(nodeOut == "ので" || nodeOut == "node");
        const std::string codeOut = convertWith(backend, "code");
        EXPECT_TRUE(codeOut == "こで" || codeOut == "code" || codeOut == "小手");
        const std::string gemOut = convertWith(backend, "gemini");
        EXPECT_TRUE(gemOut.find("GEM") == std::string::npos && gemOut.find("gem") == std::string::npos);
    }
}

MOKZ_TEST_MAIN()
