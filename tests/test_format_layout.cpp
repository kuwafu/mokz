#include "test_framework.hpp"

#include "mokz/nlp/viterbi.hpp"
#include "mokz/platform/mapped_file.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/decay_history.hpp"
#include <bio_tagger.hpp>
#include <dict_format.hpp>
#include <en_dict_format.hpp>
#include <kenlm4_format.hpp>
#include <marisa.h>
#include <reranker_engine.hpp>
#include <reranker_format.hpp>
#include <reranker_v2_engine.hpp>
#include <stage1_engine.hpp>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <utility>
#include <vector>

// 内部カーネルの数値一致検証用
#include "../third_party/hp-ime/src/reranker_kernels.hpp"

#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace {

bool cpuHasAvx2Fma() {
#if defined(__x86_64__) || defined(_M_X64)
    auto cpuid = [](int info[4], int leaf, int subleaf) {
#if defined(_MSC_VER)
        __cpuidex(info, leaf, subleaf);
#else
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        __cpuid_count(static_cast<unsigned int>(leaf), static_cast<unsigned int>(subleaf),
                      eax, ebx, ecx, edx);
        info[0] = static_cast<int>(eax);
        info[1] = static_cast<int>(ebx);
        info[2] = static_cast<int>(ecx);
        info[3] = static_cast<int>(edx);
#endif
    };
    int info[4] = {};
    cpuid(info, 0, 0);
    if (info[0] < 7) return false;
    cpuid(info, 1, 0);
    if (((info[2] & (1 << 12)) == 0) || ((info[2] & (1 << 27)) == 0) || ((info[2] & (1 << 28)) == 0)) return false;
    uint64_t xcr0 = 0;
#if defined(_MSC_VER)
    xcr0 = _xgetbv(0);
#else
    uint32_t eax = 0, edx = 0;
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    xcr0 = (static_cast<uint64_t>(edx) << 32) | eax;
#endif
    if ((xcr0 & 0x06ULL) != 0x06ULL) return false;
    cpuid(info, 7, 0);
    return (info[1] & (1 << 5)) != 0;
#else
    return false;
#endif
}

bool cpuHasAvx512() {
#if defined(__x86_64__) || defined(_M_X64)
    if (!cpuHasAvx2Fma()) return false;
    auto cpuid = [](int info[4], int leaf, int subleaf) {
#if defined(_MSC_VER)
        __cpuidex(info, leaf, subleaf);
#else
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        __cpuid_count(static_cast<unsigned int>(leaf), static_cast<unsigned int>(subleaf),
                      eax, ebx, ecx, edx);
        info[0] = static_cast<int>(eax);
        info[1] = static_cast<int>(ebx);
        info[2] = static_cast<int>(ecx);
        info[3] = static_cast<int>(edx);
#endif
    };
    uint64_t xcr0 = 0;
#if defined(_MSC_VER)
    xcr0 = _xgetbv(0);
#else
    uint32_t eax = 0, edx = 0;
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    xcr0 = (static_cast<uint64_t>(edx) << 32) | eax;
#endif
    if ((xcr0 & 0xE6ULL) != 0xE6ULL) return false;
    int info[4] = {};
    cpuid(info, 7, 0);
    return ((info[1] & (1 << 16)) != 0) && ((info[1] & (1 << 30)) != 0);
#else
    return false;
#endif
}

} // namespace

MOKZ_TEST(BinaryFormatLayouts) {
    EXPECT_EQ(sizeof(hp_ime::DictHeader), size_t{64});
    EXPECT_EQ(offsetof(hp_ime::DictHeader, marisa_offset), size_t{16});
    EXPECT_EQ(offsetof(hp_ime::DictHeader, pos_matrix_offset), size_t{56});
    EXPECT_EQ(sizeof(hp_ime::WordToken), size_t{12});

    EXPECT_EQ(sizeof(hp_ime::KenLM4Header), size_t{64});
    EXPECT_EQ(offsetof(hp_ime::KenLM4Header, offsets), size_t{32});
    EXPECT_EQ(sizeof(hp_ime::QuantCodebook), size_t{7168});
    EXPECT_EQ(offsetof(hp_ime::QuantCodebook, bo_table), size_t{4096});
    EXPECT_EQ(sizeof(hp_ime::UnigramEntry), size_t{8});
    EXPECT_EQ(sizeof(hp_ime::BigramEntry), size_t{12});
    EXPECT_EQ(sizeof(hp_ime::TrigramEntry), size_t{16});
    EXPECT_EQ(sizeof(hp_ime::FourgramEntry), size_t{24});

    EXPECT_EQ(sizeof(hp_ime::RerankerHeader), size_t{64});
    EXPECT_EQ(sizeof(hp_ime::CharMapEntry), size_t{8});
    EXPECT_EQ(sizeof(hp_ime::BeamNode), size_t{32});
    EXPECT_EQ(sizeof(mokz::HistoryRecord), size_t{262});
}

MOKZ_TEST(MappedFileLifecycle) {
    mokz::platform::MappedFile mf;
    EXPECT_FALSE(mf.isOpen());
    EXPECT_FALSE(mf.open("/nonexistent/path/mokz_missing_file.bin"));

    const auto tmpFile = std::filesystem::temp_directory_path() / "mokz_test_mapped.bin";
    {
        std::ofstream ofs(tmpFile, std::ios::binary | std::ios::trunc);
        const char payload[] = "MOKZ_MAPPED_FILE_TEST_12345";
        ofs.write(payload, sizeof(payload) - 1);
    }

    EXPECT_TRUE(mf.open(tmpFile, true));
    EXPECT_TRUE(mf.isOpen());
    EXPECT_EQ(mf.size(), size_t{27});
    EXPECT_EQ(std::memcmp(mf.data(), "MOKZ_MAPPED_FILE_TEST_12345", 27), 0);

    mokz::platform::MappedFile moved(std::move(mf));
    EXPECT_FALSE(mf.isOpen());
    EXPECT_TRUE(moved.isOpen());
    EXPECT_EQ(moved.size(), size_t{27});
    moved.close();
    EXPECT_FALSE(moved.isOpen());

    std::error_code ec;
    std::filesystem::remove(tmpFile, ec);
}

MOKZ_TEST(SimdKernelNumericalEquivalence) {
    std::vector<int8_t> w_ih(384 * 64);
    std::vector<int8_t> w_hh(384 * 128);
    std::vector<int8_t> w_proj(64 * 128);
    std::vector<float> s_ih(384), b_ih(384), s_hh(384), b_hh(384);
    std::vector<float> s_proj(64), b_proj(64);
    std::vector<float> x_in(64), h_prev(128);

    for (size_t i = 0; i < w_ih.size(); ++i)   w_ih[i]   = static_cast<int8_t>((static_cast<int>(i * 37) % 127) - 63);
    for (size_t i = 0; i < w_hh.size(); ++i)   w_hh[i]   = static_cast<int8_t>((static_cast<int>(i * 19) % 127) - 63);
    for (size_t i = 0; i < w_proj.size(); ++i) w_proj[i] = static_cast<int8_t>((static_cast<int>(i * 23) % 127) - 63);
    for (size_t i = 0; i < 384; ++i) {
        s_ih[i] = 0.002f + 0.0001f * static_cast<float>(i % 13);
        b_ih[i] = -0.1f + 0.01f * static_cast<float>(i % 21);
        s_hh[i] = 0.0015f + 0.0001f * static_cast<float>(i % 11);
        b_hh[i] = 0.05f - 0.01f * static_cast<float>(i % 17);
    }
    for (size_t i = 0; i < 64; ++i) {
        s_proj[i] = 0.003f;
        b_proj[i] = 0.02f * static_cast<float>(i % 7);
        x_in[i]   = -0.5f + 0.015f * static_cast<float>(i);
    }
    for (size_t i = 0; i < 128; ++i) {
        h_prev[i] = -0.4f + 0.006f * static_cast<float>(i);
    }

    alignas(64) float h_scalar[128] = {};
    alignas(64) float p_scalar[64]  = {};
    hp_ime::detail::gru_step_scalar(
        w_ih.data(), s_ih.data(), b_ih.data(),
        w_hh.data(), s_hh.data(), b_hh.data(),
        x_in.data(), 64, h_prev.data(), h_scalar);
    hp_ime::detail::proj_score_scalar(
        w_proj.data(), s_proj.data(), b_proj.data(), h_scalar, p_scalar);

#if defined(__x86_64__) || defined(_M_X64)
    if (cpuHasAvx2Fma()) {
        alignas(64) float h_avx2[128] = {};
        alignas(64) float p_avx2[64]  = {};
        hp_ime::detail::gru_step_avx2(
            w_ih.data(), s_ih.data(), b_ih.data(),
            w_hh.data(), s_hh.data(), b_hh.data(),
            x_in.data(), 64, h_prev.data(), h_avx2);
        hp_ime::detail::proj_score_avx2(
            w_proj.data(), s_proj.data(), b_proj.data(), h_avx2, p_avx2);
        for (int i = 0; i < 128; ++i) EXPECT_NEAR(h_scalar[i], h_avx2[i], 1e-4f);
        for (int i = 0; i < 64; ++i)  EXPECT_NEAR(p_scalar[i], p_avx2[i], 1e-4f);
    }
    if (cpuHasAvx512()) {
        alignas(64) float h_avx512[128] = {};
        hp_ime::detail::gru_step_avx512(
            w_ih.data(), s_ih.data(), b_ih.data(),
            w_hh.data(), s_hh.data(), b_hh.data(),
            x_in.data(), 64, h_prev.data(), h_avx512);
        for (int i = 0; i < 128; ++i) EXPECT_NEAR(h_scalar[i], h_avx512[i], 1e-4f);
    }
#endif
}

namespace {

struct AlignedBytes {
    // 64B アライン済み連続バイトバッファ（initFromMemory の実ファイル互換レイアウト構築用）
    char*  buf      = nullptr;
    size_t byteSize = 0;

    explicit AlignedBytes(size_t bytes = 0) : byteSize(bytes) {
        if (bytes > 0) {
            buf = static_cast<char*>(::operator new(bytes, std::align_val_t{64}));
            std::memset(buf, 0, bytes);
        }
    }
    AlignedBytes(const AlignedBytes& other) : byteSize(other.byteSize) {
        if (byteSize > 0) {
            buf = static_cast<char*>(::operator new(byteSize, std::align_val_t{64}));
            std::memcpy(buf, other.buf, byteSize);
        }
    }
    AlignedBytes& operator=(const AlignedBytes& other) {
        if (this != &other) {
            AlignedBytes tmp(other);
            std::swap(buf, tmp.buf);
            std::swap(byteSize, tmp.byteSize);
        }
        return *this;
    }
    ~AlignedBytes() {
        if (buf != nullptr) {
            ::operator delete(buf, std::align_val_t{64});
        }
    }

    char* data() noexcept { return buf; }
    const char* data() const noexcept { return buf; }
    size_t size() const noexcept { return byteSize; }
};

std::vector<char> buildSmallMarisaBytes(const std::vector<std::string>& keys, marisa::Trie& outTrie) {
    marisa::Keyset ks;
    for (const auto& k : keys) ks.push_back(k.c_str(), k.size());
    outTrie.build(ks);
    const auto tmpPath = std::filesystem::temp_directory_path() / "mokz_test_batch2_tmp.marisa";
    outTrie.save(tmpPath.string().c_str());
    std::vector<char> bytes;
    {
        std::ifstream ifs(tmpPath, std::ios::binary | std::ios::ate);
        const auto sz = ifs.tellg();
        if (sz > 0) {
            ifs.seekg(0);
            bytes.resize(static_cast<size_t>(sz));
            ifs.read(bytes.data(), sz);
        }
    }
    std::error_code ec;
    std::filesystem::remove(tmpPath, ec);
    return bytes;
}

std::filesystem::path findRepoAsset(const char* relPath) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path cur = fs::current_path(ec);
    for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
        fs::path cand = cur / relPath;
        if (fs::is_regular_file(cand, ec)) return cand;
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return {};
}

} // namespace

MOKZ_TEST(P1P2P3DictAndEnDictParserHardening) {
    marisa::Trie trie;
    const std::vector<char> marisaBytes = buildSmallMarisaBytes({"あ", "い"}, trie);
    EXPECT_FALSE(marisaBytes.empty());
    EXPECT_EQ(trie.size(), size_t{2});

    const std::vector<uint32_t> tokOffsets = {0u, 1u, 2u};
    const std::vector<char> strPool = {'A', '\0', 'B', '\0'};
    hp_ime::WordToken toks[2]{};
    toks[0] = {0u, 1u, 1u, 100, 0u};
    toks[1] = {2u, 1u, 1u, 100, 0u};
    constexpr uint32_t kPosCount = 4u;
    std::vector<int16_t> posMat(kPosCount * kPosCount, 10);

    hp_ime::DictHeader dhdr{};
    std::memcpy(dhdr.magic, "MYIMEDIC", 8);
    dhdr.version            = 1u;
    dhdr.marisa_size        = static_cast<uint32_t>(marisaBytes.size());
    dhdr.marisa_offset      = 64u;
    const uint64_t offPos   = hp_ime::align64(dhdr.marisa_offset + dhdr.marisa_size);
    const uint64_t offLen   = tokOffsets.size() * sizeof(uint32_t);
    dhdr.token_table_offset = hp_ime::align64(offPos + offLen);
    dhdr.token_count        = 2u;
    dhdr.token_stride       = sizeof(hp_ime::WordToken);
    dhdr.string_pool_offset = hp_ime::align64(dhdr.token_table_offset + sizeof(toks));
    dhdr.string_pool_size   = static_cast<uint32_t>(strPool.size());
    dhdr.pos_count          = kPosCount;
    dhdr.pos_matrix_offset  = hp_ime::align64(dhdr.string_pool_offset + dhdr.string_pool_size);
    const uint64_t dictSize = hp_ime::align64(dhdr.pos_matrix_offset + posMat.size() * sizeof(int16_t));

    AlignedBytes validDict(static_cast<size_t>(dictSize));
    std::memcpy(validDict.data(), &dhdr, sizeof(dhdr));
    std::memcpy(validDict.data() + dhdr.marisa_offset, marisaBytes.data(), marisaBytes.size());
    std::memcpy(validDict.data() + offPos, tokOffsets.data(), static_cast<size_t>(offLen));
    std::memcpy(validDict.data() + dhdr.token_table_offset, toks, sizeof(toks));
    std::memcpy(validDict.data() + dhdr.string_pool_offset, strPool.data(), strPool.size());
    std::memcpy(validDict.data() + dhdr.pos_matrix_offset, posMat.data(), posMat.size() * sizeof(int16_t));

    // Minimal valid KenLM4 buffer
    AlignedBytes validLm(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
    hp_ime::KenLM4Header lhdr{};
    std::memcpy(lhdr.magic, "MYKENLM4", 8);
    lhdr.version   = 1u;
    lhdr.max_order = 4u;
    for (int i = 0; i < 4; ++i) {
        lhdr.counts[i]  = 0u;
        lhdr.offsets[i] = validLm.size();
    }
    std::memcpy(validLm.data(), &lhdr, sizeof(lhdr));

    hp_ime::Stage1Engine eng;
    EXPECT_TRUE(eng.initFromMemory(validDict.data(), validDict.size(), validLm.data(), validLm.size()));

    // P-1: pos_count == 0, > 65536, および uint64_t 乗算オーバーフロー相当値を拒否
    for (uint32_t badPos : {0u, 65537u, 0xFFFFFFFFu}) {
        AlignedBytes bad = validDict;
        hp_ime::DictHeader h = dhdr;
        h.pos_count = badPos;
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(eng.initFromMemory(bad.data(), bad.size(), validLm.data(), validLm.size()));
    }

    // P-2: token_offsets_ 逆転（単調性違反）を拒否
    {
        AlignedBytes bad = validDict;
        const uint32_t rev[3] = {2u, 1u, 2u};
        std::memcpy(bad.data() + offPos, rev, sizeof(rev));
        EXPECT_FALSE(eng.initFromMemory(bad.data(), bad.size(), validLm.data(), validLm.size()));
    }

    // P-2: token_offsets_ が token_count を超過する場合を拒否
    {
        AlignedBytes bad = validDict;
        const uint32_t oob[3] = {0u, 1u, 3u};
        std::memcpy(bad.data() + offPos, oob, sizeof(oob));
        EXPECT_FALSE(eng.initFromMemory(bad.data(), bad.size(), validLm.data(), validLm.size()));
    }

    // P-2: tokens_[i].string_offset >= string_pool_size を拒否
    {
        AlignedBytes bad = validDict;
        hp_ime::WordToken badTok = toks[0];
        badTok.string_offset = dhdr.string_pool_size;
        std::memcpy(bad.data() + dhdr.token_table_offset, &badTok, sizeof(badTok));
        EXPECT_FALSE(eng.initFromMemory(bad.data(), bad.size(), validLm.data(), validLm.size()));
    }

    // P-3: str_pool_ 末尾非 NUL 終端を拒否
    {
        AlignedBytes bad = validDict;
        bad.data()[dhdr.string_pool_offset + dhdr.string_pool_size - 1u] = 'X';
        EXPECT_FALSE(eng.initFromMemory(bad.data(), bad.size(), validLm.data(), validLm.size()));
    }

    // P-4: KenLM4 コードブック内 NaN / +Inf / -Inf を拒否
    for (float badVal : {std::numeric_limits<float>::quiet_NaN(),
                         std::numeric_limits<float>::infinity(),
                         -std::numeric_limits<float>::infinity()}) {
        AlignedBytes badLm = validLm;
        std::memcpy(badLm.data() + sizeof(hp_ime::KenLM4Header) + sizeof(float) * 3u, &badVal, sizeof(float));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), badLm.data(), badLm.size()));
    }

    // P-3 / P-2 (en_dict.bin): 正常ロード・非 NUL 終端拒否・canonical_offset 境界外拒否
    marisa::Trie enTrie;
    const std::vector<char> enMarisa = buildSmallMarisaBytes({"github", "rust"}, enTrie);
    EXPECT_EQ(enTrie.size(), size_t{2});
    const std::vector<char> enPool = {'G', 'i', 't', 'H', 'u', 'b', '\0'};
    hp_ime::EnDictEntry enEnts[2]{};
    enEnts[0] = {0u, hp_ime::kEnDictTier1Safe, hp_ime::kEnFlagHasUppercaseCanonical, 100};
    enEnts[1] = {hp_ime::kEnDictCanonicalSameAsKey, hp_ime::kEnDictTier1Safe, 0u, 100};

    hp_ime::EnDictHeader ehdr{};
    std::memcpy(ehdr.magic, "MOKZENDC", 8);
    ehdr.version            = hp_ime::kEnDictFormatVersion;
    ehdr.entry_count        = 2u;
    ehdr.marisa_offset      = 64u;
    ehdr.marisa_size        = static_cast<uint32_t>(enMarisa.size());
    ehdr.entry_stride       = sizeof(hp_ime::EnDictEntry);
    ehdr.entry_table_offset = hp_ime::align64(ehdr.marisa_offset + ehdr.marisa_size);
    ehdr.string_pool_offset = hp_ime::align64(ehdr.entry_table_offset + sizeof(enEnts));
    ehdr.string_pool_size   = static_cast<uint32_t>(enPool.size());
    const uint64_t enSize   = hp_ime::align64(ehdr.string_pool_offset + ehdr.string_pool_size);

    AlignedBytes validEn(static_cast<size_t>(enSize));
    std::memcpy(validEn.data(), &ehdr, sizeof(ehdr));
    std::memcpy(validEn.data() + ehdr.marisa_offset, enMarisa.data(), enMarisa.size());
    std::memcpy(validEn.data() + ehdr.entry_table_offset, enEnts, sizeof(enEnts));
    std::memcpy(validEn.data() + ehdr.string_pool_offset, enPool.data(), enPool.size());
    EXPECT_TRUE(eng.initEnDictFromMemory(validEn.data(), validEn.size()));

    {
        AlignedBytes badEn = validEn;
        badEn.data()[ehdr.string_pool_offset + ehdr.string_pool_size - 1u] = 'Z';
        EXPECT_FALSE(eng.initEnDictFromMemory(badEn.data(), badEn.size()));
    }
    {
        AlignedBytes badEn = validEn;
        hp_ime::EnDictEntry badEnt = enEnts[0];
        badEnt.canonical_offset = ehdr.string_pool_size;
        std::memcpy(badEn.data() + ehdr.entry_table_offset, &badEnt, sizeof(badEnt));
        EXPECT_FALSE(eng.initEnDictFromMemory(badEn.data(), badEn.size()));
    }
}

MOKZ_TEST(P4P5M2M7ModelsAndViterbiHardening) {
    // 1. P-4 ViterbiEngine 飽和コスト合成（NaN / ±Inf / オーバーフロー安全）
    EXPECT_EQ(mokz::ViterbiEngine::saturateCombineGruCost(1000, std::numeric_limits<float>::quiet_NaN(), 140.0f), 1000);
    EXPECT_EQ(mokz::ViterbiEngine::saturateCombineGruCost(1000, std::numeric_limits<float>::infinity(), 140.0f), 1000);
    EXPECT_EQ(mokz::ViterbiEngine::saturateCombineGruCost(mokz::ViterbiEngine::INF_COST, -1e20f, 140.0f),
              mokz::ViterbiEngine::INF_COST);
    EXPECT_EQ(mokz::ViterbiEngine::saturateCombineGruCost(-mokz::ViterbiEngine::INF_COST, 1e20f, 140.0f),
              -mokz::ViterbiEngine::INF_COST);
    EXPECT_TRUE(std::isfinite(mokz::ViterbiEngine::sanitizeRankScore(std::numeric_limits<float>::quiet_NaN())));

    // 2. P-4 / P-5 / M-2 RerankerEngine（正常ロード・インプレース rerankTopN・破損/NaN/オーバーフロー拒否）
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

    size_t off = rhdr.weights_offset;
    const size_t qEmbOff = off; off = align64Sz(off + kVocab * 64u);
    const size_t sEmbOff = off; off = align64Sz(off + kVocab * sizeof(float));
    off = align64Sz(off + 384u * 64u);
    off = align64Sz(off + 384u * sizeof(float));
    off = align64Sz(off + 384u * sizeof(float));
    off = align64Sz(off + 384u * 128u);
    off = align64Sz(off + 384u * sizeof(float));
    off = align64Sz(off + 384u * sizeof(float));
    off = align64Sz(off + 384u * 128u);
    off = align64Sz(off + 384u * sizeof(float));
    off = align64Sz(off + 384u * sizeof(float));
    off = align64Sz(off + 384u * 128u);
    off = align64Sz(off + 384u * sizeof(float));
    off = align64Sz(off + 384u * sizeof(float));
    off = align64Sz(off + 64u * 128u);
    off = align64Sz(off + 64u * sizeof(float));
    off = align64Sz(off + 64u * sizeof(float));
    const size_t bCharOff = off; off = align64Sz(off + kVocab * sizeof(float));
    (void)qEmbOff;

    AlignedBytes validRnk(off);
    std::memcpy(validRnk.data(), &rhdr, sizeof(rhdr));
    hp_ime::CharMapEntry cme{0x4ECA, 4, 0};
    std::memcpy(validRnk.data() + rhdr.char_map_offset, &cme, sizeof(cme));

    hp_ime::RerankerEngine rnk;
    EXPECT_TRUE(rnk.initFromMemory(validRnk.data(), validRnk.size()));
    {
        auto ws = std::make_unique<hp_ime::RerankerWorkspace>();
        std::vector<std::string> cands = {"あ", "い", "う"};
        const int32_t costs[3] = {300, 100, 200};
        rnk.rerankTopN(*ws, cands, costs, 0.0f);
        EXPECT_EQ(cands[0], std::string("い"));
        EXPECT_EQ(cands[1], std::string("う"));
        EXPECT_EQ(cands[2], std::string("あ"));
    }

    // 破損ヘッダ・アラインメント違反・NaN/Inf 拒否
    {
        AlignedBytes bad = validRnk;
        hp_ime::RerankerHeader h = rhdr;
        h.version = 2u;
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(rnk.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validRnk;
        hp_ime::RerankerHeader h = rhdr;
        h.weights_offset = 129u;
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(rnk.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validRnk;
        const float nanVal = std::numeric_limits<float>::quiet_NaN();
        std::memcpy(bad.data() + sEmbOff, &nanVal, sizeof(float));
        EXPECT_FALSE(rnk.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validRnk;
        const float infVal = std::numeric_limits<float>::infinity();
        std::memcpy(bad.data() + bCharOff, &infVal, sizeof(float));
        EXPECT_FALSE(rnk.initFromMemory(bad.data(), bad.size()));
    }

    // 3. P-4 / P-5 RerankerV2Engine（正常ロード + NaN/Inf/32-bit 乗算オーバーフロー拒否）
    hp_ime::RerankerV2Header v2h{};
    std::memcpy(v2h.magic, "MYRNKV2\0", 8);
    v2h.version          = hp_ime::kRerankerV2FormatVersion;
    v2h.flags            = 3u;
    v2h.vocab_size       = 8u;
    v2h.char_map_count   = 1u;
    v2h.emb_dim          = 32u;
    v2h.c1a_out          = 16u;
    v2h.c1b_out          = 16u;
    v2h.c2_out           = 32u;
    v2h.fc1_out          = 16u;
    v2h.cnn_out_dim      = 5u;
    v2h.num_trees        = 1u;
    v2h.gbdt_feature_dim = static_cast<uint16_t>(hp_ime::kGbdtFeatureDim);
    v2h.total_nodes      = 1u;
    v2h.gbdt_base_score  = 0.0f;
    v2h.char_map_offset  = 64u;
    v2h.cnn_blob_offset  = 128u;

    size_t v2off = v2h.cnn_blob_offset;
    auto v2Take = [&](size_t bytes) {
        v2off = hp_ime::align64RnkV2(v2off);
        const size_t start = v2off;
        v2off += bytes;
        return start;
    };
    (void)v2Take(v2h.vocab_size * 32u);
    (void)v2Take(v2h.vocab_size * sizeof(float));
    (void)v2Take(16u * 3u * 32u); (void)v2Take(16u * sizeof(float)); (void)v2Take(16u * sizeof(float));
    (void)v2Take(16u * 5u * 32u); (void)v2Take(16u * sizeof(float)); (void)v2Take(16u * sizeof(float));
    (void)v2Take(32u * 3u * 32u); (void)v2Take(32u * sizeof(float)); (void)v2Take(32u * sizeof(float));
    (void)v2Take(16u * 64u);      (void)v2Take(16u * sizeof(float)); (void)v2Take(16u * sizeof(float));
    (void)v2Take(5u * 16u * sizeof(float));
    const size_t fc2bOff = v2Take(5u * sizeof(float));
    v2h.gbdt_trees_offset = static_cast<uint32_t>(hp_ime::align64RnkV2(v2off));
    v2h.gbdt_nodes_offset = static_cast<uint32_t>(hp_ime::align64RnkV2(v2h.gbdt_trees_offset + sizeof(hp_ime::GbdtTreeMeta)));
    const size_t v2Total  = hp_ime::align64RnkV2(v2h.gbdt_nodes_offset + sizeof(hp_ime::GbdtNode));

    AlignedBytes validV2(v2Total);
    std::memcpy(validV2.data(), &v2h, sizeof(v2h));
    hp_ime::RerankerV2CharEntry v2cm{0x3042, 3, 0};
    std::memcpy(validV2.data() + v2h.char_map_offset, &v2cm, sizeof(v2cm));
    hp_ime::GbdtTreeMeta tm{0u, 1u};
    std::memcpy(validV2.data() + v2h.gbdt_trees_offset, &tm, sizeof(tm));
    hp_ime::GbdtNode leaf{0.5f, -1, -1, 0u, 1u};
    std::memcpy(validV2.data() + v2h.gbdt_nodes_offset, &leaf, sizeof(leaf));

    hp_ime::RerankerV2Engine v2;
    EXPECT_TRUE(v2.initFromMemory(validV2.data(), validV2.size()));

    {
        AlignedBytes bad = validV2;
        hp_ime::RerankerV2Header h = v2h;
        h.gbdt_base_score = std::numeric_limits<float>::quiet_NaN();
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(v2.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validV2;
        hp_ime::RerankerV2Header h = v2h;
        h.total_nodes = 0x20000000u; // 32-bit size_t 乗算オーバーフロー誘発値
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(v2.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validV2;
        hp_ime::GbdtNode badLeaf{std::numeric_limits<float>::infinity(), -1, -1, 0u, 1u};
        std::memcpy(bad.data() + v2h.gbdt_nodes_offset, &badLeaf, sizeof(badLeaf));
        EXPECT_FALSE(v2.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validV2;
        const float negInf = -std::numeric_limits<float>::infinity();
        std::memcpy(bad.data() + fc2bOff, &negInf, sizeof(float));
        EXPECT_FALSE(v2.initFromMemory(bad.data(), bad.size()));
    }

    // 4. M-7 BioTagger SSE4.1 16チャネル端数 (embed_dim=20, hidden_dim=20) & P-4 NaN/Inf 拒否
    hp_ime::BioTaggerHeader bh{};
    std::memcpy(bh.magic, "MOKZBIO1", 8);
    bh.version        = hp_ime::kBioTaggerFormatVersion;
    bh.vocab_size     = 128u;
    bh.max_len        = 16u;
    bh.embed_dim      = 20u; // 16 + 4 端数チャネル
    bh.hidden_dim     = 20u;
    bh.num_layers     = 1u;
    bh.num_classes    = 4u;
    bh.kernel_sizes[0] = 1u;
    bh.weights_offset = 64u;

    size_t boff = bh.weights_offset;
    auto bTake = [&](size_t bytes) {
        boff = static_cast<size_t>(hp_ime::align64(boff));
        const size_t start = boff;
        boff += bytes;
        return start;
    };
    const size_t bEqOff = bTake(128u * 20u);
    const size_t bEsOff = bTake(128u * sizeof(float));
    const size_t bWqOff = bTake(20u * 1u * 20u);
    const size_t bWsOff = bTake(20u * sizeof(float));
    const size_t bWbOff = bTake(20u * sizeof(float));
    const size_t bHqOff = bTake(4u * 20u);
    const size_t bHsOff = bTake(4u * sizeof(float));
    const size_t bHbOff = bTake(4u * sizeof(float));
    const size_t bTotal = static_cast<size_t>(hp_ime::align64(boff));

    AlignedBytes validBio(bTotal);
    std::memcpy(validBio.data(), &bh, sizeof(bh));
    // 端数チャネル 16..19 のみに信号を配置:
    //   'a' -> ch16 (B-EN), 'b' -> ch17 (I-EN), 'c' -> ch18 (B-JA), 'd' -> ch19 (I-JA)
    auto* eq = reinterpret_cast<int8_t*>(validBio.data() + bEqOff);
    auto* es = reinterpret_cast<float*>(validBio.data() + bEsOff);
    auto* wq = reinterpret_cast<int8_t*>(validBio.data() + bWqOff);
    auto* ws = reinterpret_cast<float*>(validBio.data() + bWsOff);
    auto* hq = reinterpret_cast<int8_t*>(validBio.data() + bHqOff);
    auto* hs = reinterpret_cast<float*>(validBio.data() + bHsOff);
    for (uint32_t v = 0; v < 128u; ++v) es[v] = 1.0f;
    eq[static_cast<size_t>('a') * 20u + 16u] = 100;
    eq[static_cast<size_t>('b') * 20u + 17u] = 100;
    eq[static_cast<size_t>('c') * 20u + 18u] = 100;
    eq[static_cast<size_t>('d') * 20u + 19u] = 100;
    // Conv1d: 出力チャネル 0..3 が入力端数チャネル 16..19 をそのまま読み出す (SSE4.1 4チャネルタイル経路を通る!)
    for (uint32_t o = 0; o < 4u; ++o) {
        wq[o * 20u + (16u + o)] = 100;
        ws[o] = 0.01f;
        hq[o * 20u + o] = 100;
        hs[o] = 0.1f;
    }
    (void)bWbOff;
    (void)bHbOff;

    hp_ime::BioTagger bio;
    EXPECT_TRUE(bio.initFromMemory(validBio.data(), validBio.size()));
    {
        auto bws = std::make_unique<hp_ime::BioTaggerWorkspace>();
        // "abbbcd": pos0=B-EN('a'), pos1..3=I-EN('b'), pos4=B-JA('c'), pos5=I-JA('d') -> split=4
        const hp_ime::BioPrediction pred = bio.predictBoundary(*bws, "abbbcd", 0.5f);
        EXPECT_TRUE(pred.valid);
        EXPECT_EQ(pred.split_raw_offset, uint16_t{4});
    }
    {
        AlignedBytes bad = validBio;
        const float nanVal = std::numeric_limits<float>::quiet_NaN();
        std::memcpy(bad.data() + bEsOff, &nanVal, sizeof(float));
        EXPECT_FALSE(bio.initFromMemory(bad.data(), bad.size()));
    }
}

MOKZ_TEST(RealModelsCompatibilityAndIntMaxGuard) {
    // M-4: 64bit 環境での INT_MAX 超過長ガード（MappedFile::openUtf8 / platform::pathFromUtf8）
    if constexpr (sizeof(size_t) > sizeof(int)) {
        static constexpr char kDummy[] = "x";
        const size_t overIntMax = static_cast<size_t>((std::numeric_limits<int>::max)()) + 1u;
        mokz::platform::MappedFile mf;
        EXPECT_FALSE(mf.openUtf8(std::string_view(kDummy, overIntMax)));
        EXPECT_TRUE(mokz::platform::pathFromUtf8(std::string_view(kDummy, overIntMax)).empty());
    }

    // 既存実モデルアセット（リポジトリ内 + ローカル配置済み）が新パーサ検証を 100% 通過すること
    const auto enDictPath = findRepoAsset("dict_tools/en_dict.bin");
    const auto bioPath    = findRepoAsset("dict_tools/bio_tagger.bin");
    const auto rnkV2Path  = findRepoAsset("dict_tools/reranker_v2.bin");

    hp_ime::Stage1Engine s1;
    if (!enDictPath.empty()) {
        EXPECT_TRUE(s1.initEnDict(enDictPath));
        EXPECT_TRUE(s1.hasEnDict());
    }
    if (!bioPath.empty()) {
        EXPECT_TRUE(s1.initBioTagger(bioPath));
        EXPECT_TRUE(s1.hasBioTagger());
    }
    if (!rnkV2Path.empty()) {
        hp_ime::RerankerV2Engine v2;
        EXPECT_TRUE(v2.init(rnkV2Path));
        EXPECT_TRUE(v2.isInitialized());
    }

    // ローカル配置済みの全モデル（dict.bin / kenlm.binary / reranker.bin 等）が存在する場合は全件ロード検証
    const std::vector<std::filesystem::path> candidateDirs = {
        mokz::platform::defaultSystemDataDir(),
        std::filesystem::path("C:/Program Files/Mokz/data"),
    };
    std::error_code ec;
    for (const auto& dir : candidateDirs) {
        if (dir.empty()) continue;
        const auto dPath = dir / "dict.bin";
        const auto lPath = dir / "kenlm.binary";
        const auto rPath = dir / "reranker.bin";
        if (std::filesystem::is_regular_file(dPath, ec) &&
            std::filesystem::is_regular_file(lPath, ec)) {
            EXPECT_TRUE(s1.init(dPath, lPath));
            EXPECT_TRUE(s1.isInitialized());
            if (std::filesystem::is_regular_file(rPath, ec)) {
                hp_ime::RerankerEngine rnk;
                EXPECT_TRUE(rnk.init(rPath));
                EXPECT_TRUE(rnk.isInitialized());
            }
            break;
        }
    }
}

MOKZ_TEST(Aud09SortedBinaryValidationHardening) {
    // 1. Minimal valid dict.bin
    marisa::Trie trie;
    const std::vector<char> marisaBytes = buildSmallMarisaBytes({"あ"}, trie);
    EXPECT_EQ(trie.size(), size_t{1});
    const std::vector<uint32_t> tokOffsets = {0u, 1u};
    const std::vector<char> strPool = {'A', '\0'};
    hp_ime::WordToken tok{0u, 1u, 1u, 100, 0u};
    constexpr uint32_t kPosCount = 2u;
    std::vector<int16_t> posMat(kPosCount * kPosCount, 0);

    hp_ime::DictHeader dhdr{};
    std::memcpy(dhdr.magic, "MYIMEDIC", 8);
    dhdr.version            = 1u;
    dhdr.marisa_size        = static_cast<uint32_t>(marisaBytes.size());
    dhdr.marisa_offset      = 64u;
    const uint64_t offPos   = hp_ime::align64(dhdr.marisa_offset + dhdr.marisa_size);
    const uint64_t offLen   = tokOffsets.size() * sizeof(uint32_t);
    dhdr.token_table_offset = hp_ime::align64(offPos + offLen);
    dhdr.token_count        = 1u;
    dhdr.token_stride       = sizeof(hp_ime::WordToken);
    dhdr.string_pool_offset = hp_ime::align64(dhdr.token_table_offset + sizeof(tok));
    dhdr.string_pool_size   = static_cast<uint32_t>(strPool.size());
    dhdr.pos_count          = kPosCount;
    dhdr.pos_matrix_offset  = hp_ime::align64(dhdr.string_pool_offset + dhdr.string_pool_size);
    const uint64_t dictSize = hp_ime::align64(dhdr.pos_matrix_offset + posMat.size() * sizeof(int16_t));

    AlignedBytes validDict(static_cast<size_t>(dictSize));
    std::memcpy(validDict.data(), &dhdr, sizeof(dhdr));
    std::memcpy(validDict.data() + dhdr.marisa_offset, marisaBytes.data(), marisaBytes.size());
    std::memcpy(validDict.data() + offPos, tokOffsets.data(), static_cast<size_t>(offLen));
    std::memcpy(validDict.data() + dhdr.token_table_offset, &tok, sizeof(tok));
    std::memcpy(validDict.data() + dhdr.string_pool_offset, strPool.data(), strPool.size());
    std::memcpy(validDict.data() + dhdr.pos_matrix_offset, posMat.data(), posMat.size() * sizeof(int16_t));

    // 2. MYKENLM4 with sorted 1/2/3/4-gram tables (2 entries each)
    const hp_ime::UnigramEntry uSorted[2] = {
        {10u, 0u, 0u, 0u},
        {20u, 0u, 0u, 0u},
    };
    const hp_ime::BigramEntry bSorted[2] = {
        {100ULL, 0u, 0u, 0u},
        {200ULL, 0u, 0u, 0u},
    };
    const hp_ime::TrigramEntry tSorted[2] = {
        {100ULL, 10u, 0u, 0u, 0u},
        {100ULL, 20u, 0u, 0u, 0u},
    };
    const hp_ime::FourgramEntry fSorted[2] = {
        {100ULL, 10ULL, 0u, {0}},
        {100ULL, 20ULL, 0u, {0}},
    };

    hp_ime::KenLM4Header lhdr{};
    std::memcpy(lhdr.magic, "MYKENLM4", 8);
    lhdr.version    = 1u;
    lhdr.max_order  = 4u;
    lhdr.counts[0]  = 2u;
    lhdr.counts[1]  = 2u;
    lhdr.counts[2]  = 2u;
    lhdr.counts[3]  = 2u;
    lhdr.offsets[0] = hp_ime::align64(sizeof(hp_ime::KenLM4Header) + sizeof(hp_ime::QuantCodebook));
    lhdr.offsets[1] = hp_ime::align64(lhdr.offsets[0] + sizeof(uSorted));
    lhdr.offsets[2] = hp_ime::align64(lhdr.offsets[1] + sizeof(bSorted));
    lhdr.offsets[3] = hp_ime::align64(lhdr.offsets[2] + sizeof(tSorted));
    const uint64_t lmSize = hp_ime::align64(lhdr.offsets[3] + sizeof(fSorted));

    AlignedBytes validLm(static_cast<size_t>(lmSize));
    std::memcpy(validLm.data(), &lhdr, sizeof(lhdr));
    std::memcpy(validLm.data() + lhdr.offsets[0], uSorted, sizeof(uSorted));
    std::memcpy(validLm.data() + lhdr.offsets[1], bSorted, sizeof(bSorted));
    std::memcpy(validLm.data() + lhdr.offsets[2], tSorted, sizeof(tSorted));
    std::memcpy(validLm.data() + lhdr.offsets[3], fSorted, sizeof(fSorted));

    hp_ime::Stage1Engine eng;
    EXPECT_TRUE(eng.initFromMemory(validDict.data(), validDict.size(), validLm.data(), validLm.size()));

    // Unsorted Unigram / Bigram / Trigram / Fourgram must fail safely
    {
        AlignedBytes bad = validLm;
        const hp_ime::UnigramEntry rev[2] = {uSorted[1], uSorted[0]};
        std::memcpy(bad.data() + lhdr.offsets[0], rev, sizeof(rev));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validLm;
        const hp_ime::BigramEntry rev[2] = {bSorted[1], bSorted[0]};
        std::memcpy(bad.data() + lhdr.offsets[1], rev, sizeof(rev));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validLm;
        const hp_ime::TrigramEntry rev[2] = {tSorted[1], tSorted[0]};
        std::memcpy(bad.data() + lhdr.offsets[2], rev, sizeof(rev));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validLm;
        const hp_ime::TrigramEntry revHi[2] = {
            {200ULL, 10u, 0u, 0u, 0u},
            {100ULL, 20u, 0u, 0u, 0u},
        };
        std::memcpy(bad.data() + lhdr.offsets[2], revHi, sizeof(revHi));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validLm;
        const hp_ime::FourgramEntry rev[2] = {fSorted[1], fSorted[0]};
        std::memcpy(bad.data() + lhdr.offsets[3], rev, sizeof(rev));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validLm;
        const hp_ime::FourgramEntry revHi[2] = {
            {200ULL, 10ULL, 0u, {0}},
            {100ULL, 20ULL, 0u, {0}},
        };
        std::memcpy(bad.data() + lhdr.offsets[3], revHi, sizeof(revHi));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }
    // Header contract violations: max_order == 0, counts beyond max_order, table overlapping codebook
    {
        AlignedBytes bad = validLm;
        hp_ime::KenLM4Header h = lhdr;
        h.max_order = 0u;
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validLm;
        hp_ime::KenLM4Header h = lhdr;
        h.max_order = 2u; // counts[2], counts[3] are non-zero
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validLm;
        hp_ime::KenLM4Header h = lhdr;
        h.offsets[0] = sizeof(hp_ime::KenLM4Header); // overlaps QuantCodebook
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(eng.initFromMemory(validDict.data(), validDict.size(), bad.data(), bad.size()));
    }

    // 3. RerankerEngine (MYGRULM1): strict ascending char_map & token_id range
    constexpr uint32_t kVocab = 16u;
    auto align64Sz = [](size_t v) { return (v + 63u) & ~size_t(63u); };
    hp_ime::RerankerHeader rhdr{};
    std::memcpy(rhdr.magic, "MYGRULM1", 8);
    rhdr.version         = 1u;
    rhdr.vocab_size      = kVocab;
    rhdr.embed_dim       = 64u;
    rhdr.hidden_dim      = 128u;
    rhdr.num_layers      = 2u;
    rhdr.char_map_count  = 2u;
    rhdr.char_map_offset = 64u;
    rhdr.weights_offset  = 128u;
    size_t roff = rhdr.weights_offset;
    roff = align64Sz(roff + kVocab * 64u);
    roff = align64Sz(roff + kVocab * sizeof(float));
    roff = align64Sz(roff + 384u * 64u);
    roff = align64Sz(roff + 384u * sizeof(float));
    roff = align64Sz(roff + 384u * sizeof(float));
    roff = align64Sz(roff + 384u * 128u);
    roff = align64Sz(roff + 384u * sizeof(float));
    roff = align64Sz(roff + 384u * sizeof(float));
    roff = align64Sz(roff + 384u * 128u);
    roff = align64Sz(roff + 384u * sizeof(float));
    roff = align64Sz(roff + 384u * sizeof(float));
    roff = align64Sz(roff + 384u * 128u);
    roff = align64Sz(roff + 384u * sizeof(float));
    roff = align64Sz(roff + 384u * sizeof(float));
    roff = align64Sz(roff + 64u * 128u);
    roff = align64Sz(roff + 64u * sizeof(float));
    roff = align64Sz(roff + 64u * sizeof(float));
    roff = align64Sz(roff + kVocab * sizeof(float));

    AlignedBytes validRnk(roff);
    std::memcpy(validRnk.data(), &rhdr, sizeof(rhdr));
    const hp_ime::CharMapEntry cmSorted[2] = {{0x3042u, 4u, 0u}, {0x3044u, 5u, 0u}};
    std::memcpy(validRnk.data() + rhdr.char_map_offset, cmSorted, sizeof(cmSorted));

    hp_ime::RerankerEngine rnk;
    EXPECT_TRUE(rnk.initFromMemory(validRnk.data(), validRnk.size()));

    {
        AlignedBytes bad = validRnk;
        const hp_ime::CharMapEntry rev[2] = {{0x3044u, 5u, 0u}, {0x3042u, 4u, 0u}};
        std::memcpy(bad.data() + rhdr.char_map_offset, rev, sizeof(rev));
        EXPECT_FALSE(rnk.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validRnk;
        const hp_ime::CharMapEntry dup[2] = {{0x3042u, 4u, 0u}, {0x3042u, 5u, 0u}};
        std::memcpy(bad.data() + rhdr.char_map_offset, dup, sizeof(dup));
        EXPECT_FALSE(rnk.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validRnk;
        const hp_ime::CharMapEntry oob[2] = {{0x3042u, 4u, 0u}, {0x3044u, static_cast<uint16_t>(kVocab), 0u}};
        std::memcpy(bad.data() + rhdr.char_map_offset, oob, sizeof(oob));
        EXPECT_FALSE(rnk.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validRnk;
        hp_ime::RerankerHeader h = rhdr;
        h.char_map_offset = 0u; // overlaps header
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(rnk.initFromMemory(bad.data(), bad.size()));
    }

    // 4. RerankerV2Engine (MYRNKV2): strict ascending char_map & header offset guard
    hp_ime::RerankerV2Header v2h{};
    std::memcpy(v2h.magic, "MYRNKV2\0", 8);
    v2h.version          = hp_ime::kRerankerV2FormatVersion;
    v2h.flags            = 3u;
    v2h.vocab_size       = 8u;
    v2h.char_map_count   = 2u;
    v2h.emb_dim          = 32u;
    v2h.c1a_out          = 16u;
    v2h.c1b_out          = 16u;
    v2h.c2_out           = 32u;
    v2h.fc1_out          = 16u;
    v2h.cnn_out_dim      = 5u;
    v2h.num_trees        = 1u;
    v2h.gbdt_feature_dim = static_cast<uint16_t>(hp_ime::kGbdtFeatureDim);
    v2h.total_nodes      = 1u;
    v2h.gbdt_base_score  = 0.0f;
    v2h.char_map_offset  = 64u;
    v2h.cnn_blob_offset  = 128u;
    size_t v2off = v2h.cnn_blob_offset;
    auto v2Take = [&](size_t bytes) {
        v2off = hp_ime::align64RnkV2(v2off);
        v2off += bytes;
    };
    v2Take(v2h.vocab_size * 32u);
    v2Take(v2h.vocab_size * sizeof(float));
    v2Take(16u * 3u * 32u); v2Take(16u * sizeof(float)); v2Take(16u * sizeof(float));
    v2Take(16u * 5u * 32u); v2Take(16u * sizeof(float)); v2Take(16u * sizeof(float));
    v2Take(32u * 3u * 32u); v2Take(32u * sizeof(float)); v2Take(32u * sizeof(float));
    v2Take(16u * 64u);      v2Take(16u * sizeof(float)); v2Take(16u * sizeof(float));
    v2Take(5u * 16u * sizeof(float));
    v2Take(5u * sizeof(float));
    v2h.gbdt_trees_offset = static_cast<uint32_t>(hp_ime::align64RnkV2(v2off));
    v2h.gbdt_nodes_offset = static_cast<uint32_t>(hp_ime::align64RnkV2(v2h.gbdt_trees_offset + sizeof(hp_ime::GbdtTreeMeta)));
    const size_t v2Total  = hp_ime::align64RnkV2(v2h.gbdt_nodes_offset + sizeof(hp_ime::GbdtNode));

    AlignedBytes validV2(v2Total);
    std::memcpy(validV2.data(), &v2h, sizeof(v2h));
    const hp_ime::RerankerV2CharEntry v2cmSorted[2] = {{0x3042u, 3u, 0u}, {0x3044u, 4u, 0u}};
    std::memcpy(validV2.data() + v2h.char_map_offset, v2cmSorted, sizeof(v2cmSorted));
    hp_ime::GbdtTreeMeta tm{0u, 1u};
    std::memcpy(validV2.data() + v2h.gbdt_trees_offset, &tm, sizeof(tm));
    hp_ime::GbdtNode leaf{0.5f, -1, -1, 0u, 1u};
    std::memcpy(validV2.data() + v2h.gbdt_nodes_offset, &leaf, sizeof(leaf));

    hp_ime::RerankerV2Engine v2;
    EXPECT_TRUE(v2.initFromMemory(validV2.data(), validV2.size()));

    {
        AlignedBytes bad = validV2;
        const hp_ime::RerankerV2CharEntry rev[2] = {{0x3044u, 4u, 0u}, {0x3042u, 3u, 0u}};
        std::memcpy(bad.data() + v2h.char_map_offset, rev, sizeof(rev));
        EXPECT_FALSE(v2.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validV2;
        const hp_ime::RerankerV2CharEntry dup[2] = {{0x3042u, 3u, 0u}, {0x3042u, 4u, 0u}};
        std::memcpy(bad.data() + v2h.char_map_offset, dup, sizeof(dup));
        EXPECT_FALSE(v2.initFromMemory(bad.data(), bad.size()));
    }
    {
        AlignedBytes bad = validV2;
        hp_ime::RerankerV2Header h = v2h;
        h.char_map_offset = 0u;
        std::memcpy(bad.data(), &h, sizeof(h));
        EXPECT_FALSE(v2.initFromMemory(bad.data(), bad.size()));
    }
}

MOKZ_TEST_MAIN()
