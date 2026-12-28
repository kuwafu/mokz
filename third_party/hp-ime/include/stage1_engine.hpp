#pragma once
#include "bio_tagger.hpp"
#include "dict_format.hpp"
#include "en_dict_format.hpp"
#include "kenlm4_format.hpp"
#include "mapped_file.hpp"
#include "node_scoring_config.hpp"
#include "stage1_features.hpp"
#include <marisa.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef MOKZ_USE_KENLM_TRIE
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wdeprecated-copy"
#endif
#include <lm/binary_format.hh>
#include <lm/config.hh>
#include <lm/model.hh>
#include <lm/state.hh>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

namespace hp_ime {

struct ExactTokenEntry {
    std::string surface;
    int16_t     cost;
    uint16_t    left_pos_id;
    uint16_t    right_pos_id;
};

struct PredictiveEntry {
    std::string yomi;
    std::string surface;
    int32_t     score;
};

struct WordSegment {
    std::string yomi;
    std::string surface;
    int start_char;
    int char_length;
    uint16_t left_pos_id;
    uint16_t right_pos_id;
    int32_t cost;
    uint8_t flags = 0; // kBeamFlagEnglish / kBeamFlagBioOov
};

static constexpr uint8_t kBeamFlagEnglish          = 0x01u;
static constexpr uint8_t kBeamFlagBioOov           = 0x02u;
static constexpr uint8_t kBeamFlagEnReturnBoundary = 0x04u; // Issue #22: Trie 途切れバックトラック戻り目境界
static constexpr uint8_t kBeamFlagEnStrong         = 0x08u; // Issue #22: Tier 1 / 破綻 / 大文字の強い英語名詞
static constexpr uint8_t kBeamFlagEnSubspanSplit   = 0x10u; // Issue #22: より長い英語名詞に包含される途中分割ノード
static constexpr uint8_t kBeamFlagUserDict         = 0x20u; // Phase 3: 手動 TSV ユーザー辞書 (user_dict.tsv) 注入ノード

struct UserDictNode {
    std::string_view surface;
    uint16_t         left_pos_id  = 1851u;
    uint16_t         right_pos_id = 1851u;
    int16_t          cost         = 1500;
};

struct UserDictView {
    const void* ctx = nullptr;
    size_t (*match_prefixes)(const void* ctx,
                             std::string_view yomi_tail,
                             uint32_t* out_idx,
                             size_t* out_yomi_bytes,
                             size_t max_out) noexcept = nullptr;
    UserDictNode (*get_node)(const void* ctx, uint32_t idx) noexcept = nullptr;

    bool isValid() const noexcept {
        return ctx != nullptr && match_prefixes != nullptr && get_node != nullptr;
    }
};

struct alignas(32) BeamNode {
    uint32_t token_idx;      // WordToken index (UINT32_MAX = BOS or OOV; when English = en_dict key ID)
    int32_t  prev_node_idx;  // Arena 内の親ノードインデックス
    int32_t  cum_cost;       // 累積合成コスト
    uint32_t w_hash[3];      // 直近3単語のFNV-1aハッシュ [w_{t-2}, w_{t-1}, w_t]
    uint16_t right_pos_id;   // 右文脈POS ID
    uint8_t  start_char;     // 開始文字インデックス
    uint8_t  end_char;       // 終了文字インデックス
    uint8_t  depth;          // BOSからの単語ステップ数
    uint8_t  flags;          // bit0 = kBeamFlagEnglish (旧 pad[0])
    uint8_t  en_raw_len;     // 英語ノードの生 ASCII 長（融合境界復元用、旧 pad[1]）
    uint8_t  pad;            // 合計 32 バイト厳守
};
static_assert(sizeof(BeamNode) == 32, "BeamNode must be 32 bytes for cache efficiency");

// スレッド毎（または呼び出し毎）にヒープ確保して再利用する探索ワークスペース。
// 旧来スタック上に確保されていた buckets[121][96] (約 363 KiB) と
// メンバ変数の arena_[8192] (256 KiB) をここへ分離することで、
// スタックオーバーフロー防止と Stage1Engine の完全な const / スレッド安全化を実現する。
struct Stage1Workspace {
    static constexpr size_t kMaxChars        = 120;
    static constexpr size_t kMaxArenaNodes   = 8192;
    static constexpr size_t kBucketCap       = 96;
    static constexpr size_t kMaxExactRefs    = 256;
    static constexpr size_t kFallbackTextCap = 1024;
    static constexpr size_t kPrePruneWidth   = 36;

    struct ExactTokRef {
        uint32_t tok_idx;
        int32_t  eff_cost;
    };

    Stage1Workspace() {
        ja_agent.init_state();
        en_agent.init_state();
        part_agent.init_state();
    }

    alignas(64) BeamNode arena[kMaxArenaNodes];
    alignas(64) BeamNode buckets[kMaxChars + 1][kBucketCap];
    BioTaggerWorkspace      bio_ws;
    Stage1CandidateFeatures cand_features[kMaxRankCandidates];
    int32_t                 cand_node_penalties[kMaxRankCandidates];
    ExactTokRef             exact_tok_buf[kMaxExactRefs];
    char                    fallback_text_buf[kFallbackTextCap];
    size_t                  fallback_char_offsets[kMaxChars + 1];
    uint16_t                fallback_active_start[kMaxChars + 1];
    uint16_t                fallback_active_count[kMaxChars + 1];
    uint16_t                fallback_bucket_sz[kMaxChars + 1];
    int32_t                 fallback_node_chain[kMaxChars];
    marisa::Agent           ja_agent;
    marisa::Agent           en_agent;
    marisa::Agent           part_agent;
    size_t                  cand_feature_count = 0;
    size_t                  arena_size         = 0;
    uint64_t                bio_invoke_count   = 0; // BIO Tagger 発動回数カウンタ（テスト検証用）
#ifdef MOKZ_USE_KENLM_TRIE
    lm::ngram::State        lm_states[kMaxArenaNodes]{};
    lm::ngram::State        step_lm_states[kPrePruneWidth]{};
#endif
};

namespace detail {
// M-3: KanaUtils::stepUtf8 と同一規則の厳格ゼロヒープ UTF-8 ステッパ（RFC 3629 準拠）
struct Utf8StepStrict {
    uint32_t codepoint = 0xFFFDu;
    size_t   bytes     = 0;
    bool     valid     = false;
};

inline constexpr Utf8StepStrict stepUtf8Strict(std::string_view s, size_t pos) noexcept {
    if (pos >= s.size()) return {0u, 0u, false};
    const unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80u) {
        return {static_cast<uint32_t>(c0), 1u, true};
    }
    if (c0 >= 0xC2u && c0 <= 0xDFu) {
        if (pos + 1u < s.size()) {
            const unsigned char c1 = static_cast<unsigned char>(s[pos + 1u]);
            if ((c1 & 0xC0u) == 0x80u) {
                const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x1Fu) << 6) |
                                    (static_cast<uint32_t>(c1) & 0x3Fu);
                return {cp, 2u, true};
            }
        }
        return {0xFFFDu, 1u, false};
    }
    if (c0 >= 0xE0u && c0 <= 0xEFu) {
        if (pos + 2u < s.size()) {
            const unsigned char c1 = static_cast<unsigned char>(s[pos + 1u]);
            const unsigned char c2 = static_cast<unsigned char>(s[pos + 2u]);
            if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u) {
                const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x0Fu) << 12) |
                                    ((static_cast<uint32_t>(c1) & 0x3Fu) << 6) |
                                    (static_cast<uint32_t>(c2) & 0x3Fu);
                if (cp >= 0x800u && (cp < 0xD800u || cp > 0xDFFFu)) {
                    return {cp, 3u, true};
                }
            }
        }
        return {0xFFFDu, 1u, false};
    }
    if (c0 >= 0xF0u && c0 <= 0xF4u) {
        if (pos + 3u < s.size()) {
            const unsigned char c1 = static_cast<unsigned char>(s[pos + 1u]);
            const unsigned char c2 = static_cast<unsigned char>(s[pos + 2u]);
            const unsigned char c3 = static_cast<unsigned char>(s[pos + 3u]);
            if ((c1 & 0xC0u) == 0x80u && (c2 & 0xC0u) == 0x80u && (c3 & 0xC0u) == 0x80u) {
                const uint32_t cp = ((static_cast<uint32_t>(c0) & 0x07u) << 18) |
                                    ((static_cast<uint32_t>(c1) & 0x3Fu) << 12) |
                                    ((static_cast<uint32_t>(c2) & 0x3Fu) << 6) |
                                    (static_cast<uint32_t>(c3) & 0x3Fu);
                if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                    return {cp, 4u, true};
                }
            }
        }
        return {0xFFFDu, 1u, false};
    }
    return {0xFFFDu, 1u, false};
}

inline constexpr uint32_t decodeUtf8Strict(std::string_view s, size_t& pos) noexcept {
    const Utf8StepStrict st = stepUtf8Strict(s, pos);
    pos += st.bytes;
    return st.codepoint;
}

inline constexpr int countUtf8CharsStrict(std::string_view s) noexcept {
    int count = 0;
    for (size_t i = 0; i < s.size();) {
        const size_t step = stepUtf8Strict(s, i).bytes;
        if (step == 0u) break;
        i += step;
        ++count;
    }
    return count;
}

inline constexpr uint16_t kMozcPosCount = 2672;
constexpr std::array<uint8_t, kMozcPosCount> buildAllowedAfterEnglishPosTable() noexcept {
    std::array<uint8_t, kMozcPosCount> t{};
    // Mozc dictionary_oss/id.def (2,672 POS ID) 実測範囲:
    //   0          : BOS/EOS (<EOS>)
    //   29 .. 267  : 助動詞（だ・です・な・た 等）
    //   268 .. 433 : 助詞（並立・係・副・接続・格・特殊・終・連体化）
    //   617 .. 638 : 動詞,自立,サ変 / サ変・スル（する・した・し・さ・せ・すれ・しろ・せよ）
    //   2643..2658 : 記号・句読点
    t[0] = 1;
    for (uint16_t id = 29; id <= 267; ++id) t[id] = 1;
    for (uint16_t id = 268; id <= 433; ++id) t[id] = 1;
    for (uint16_t id = 617; id <= 638; ++id) t[id] = 1;
    for (uint16_t id = 2643; id <= 2658; ++id) t[id] = 1;
    return t;
}
} // namespace detail

class Stage1Engine {
public:
    static constexpr const NodeScoringConfig& scoringConfig() noexcept {
        return kDefaultNodeScoringConfig;
    }

    static inline bool isDigitChar(std::string_view s) noexcept {
        return isSingleArabicDigitChar(s);
    }

    static inline bool isPureKatakana(std::string_view s) noexcept {
        return hp_ime::isPureKatakana(s);
    }

    static inline int32_t nodePenalty(
        std::string_view surface,
        std::string_view yomi,
        int char_len,
        uint16_t left_pos_id,
        int16_t tok_cost,
        NodePenaltyOptions opts = kNormalNodePenaltyOptions
    ) noexcept {
        return computeJapaneseNodePenalty(
            surface, yomi, char_len, left_pos_id, tok_cost, kDefaultNodeScoringConfig, opts);
    }

    static inline int32_t shortTokenPenalty(std::string_view surface, int char_len, int16_t tok_cost) noexcept {
        return computeJapaneseNodePenalty(
            surface, std::string_view{}, char_len, 1851u, tok_cost, kDefaultNodeScoringConfig,
            kNormalNodePenaltyOptions);
    }

    static constexpr size_t   kMaxChars          = Stage1Workspace::kMaxChars;
    static constexpr size_t   kMaxArenaNodes     = Stage1Workspace::kMaxArenaNodes;
    static constexpr size_t   kBucketCap         = Stage1Workspace::kBucketCap;
    static constexpr size_t   kPrePruneWidth      = 36;   // Stage 1a: POS粗削り幅
    static_assert(kPrePruneWidth <= Stage1Workspace::kPrePruneWidth,
                  "Stage1Workspace::step_lm_states must cover kPrePruneWidth");
    static constexpr size_t   kBeamWidth          = 20;   // Stage 1b: 4-gram確定ビーム幅
    static constexpr size_t   kMaxTokensPerSlice       = 24;   // 同一読みスライスあたり最大展開語数
    static constexpr size_t   kMaxUserDictMatchesPerPos = 64u; // 同一開始位置あたり user_dict 最大接頭辞展開数
    static constexpr size_t   kMaxParentsPerToken      = 4u;   // Issue #38: トークンあたりゼロヒープ最大親保持数
    static constexpr int32_t  kMarginCutoff       = 5500; // 相対マージン足切り閾値
    static constexpr int32_t  kInfCost           = 1000000000;
    static constexpr uint32_t kDictFormatVersion = 1u;
    static constexpr uint32_t kKenLmFormatVersion = 1u;
    static constexpr uint32_t kKenLmMaxOrder     = 4u;
    static constexpr uint32_t kMaxPosCount       = 65536u; // uint16_t POS 次元上限（乗算オーバーフロー防止）
    static constexpr uint16_t kMozcPosCount      = detail::kMozcPosCount;

    static inline int32_t saturateFloatToInt32(float v, int32_t min_v = -kInfCost, int32_t max_v = kInfCost) noexcept {
        if (!std::isfinite(v)) return 0;
        if (v <= static_cast<float>(min_v)) return min_v;
        if (v >= static_cast<float>(max_v)) return max_v;
        return static_cast<int32_t>(v);
    }

    static inline int32_t saturateAddInt32(int32_t a, int32_t b) noexcept {
        const int64_t sum = static_cast<int64_t>(a) + static_cast<int64_t>(b);
        if (sum > static_cast<int64_t>(kInfCost)) return kInfCost;
        if (sum < -static_cast<int64_t>(kInfCost)) return -kInfCost;
        return static_cast<int32_t>(sum);
    }
    // Mozc id.def 実測値: 1841 = 名詞,サ変接続 (助詞・助動詞・サ変「する/し」全てに正規連接)
    static constexpr uint16_t kEnNounPosId       = 1841;

    static inline constexpr auto kAllowedAfterEnglishPosTable = detail::buildAllowedAfterEnglishPosTable();

    static inline bool isAllowedAfterEnglishPos(uint16_t lid) noexcept {
        return lid < kMozcPosCount && kAllowedAfterEnglishPosTable[lid] != 0u;
    }

    Stage1Engine() = default;
    ~Stage1Engine() = default;

    Stage1Engine(const Stage1Engine&) = delete;
    Stage1Engine& operator=(const Stage1Engine&) = delete;

    enum class KenLmScoreMode : uint8_t {
        HybridOrderAdjusted = 0, // NodeScoringConfig の次数別重み・ボーナス・backoff 罰則を適用
        PureLogProb         = 1, // KenLM Kneser-Ney log10 prob に単一重みのみ適用
    };

    void setKenLmPopulate(bool populate) noexcept { kenlm_populate_ = populate; }
    void setKenLmScoreMode(
        KenLmScoreMode mode,
        float pure_weight = kDefaultNodeScoringConfig.kenlm_pure_logprob_weight
    ) noexcept {
        kenlm_score_mode_  = mode;
        kenlm_pure_weight_ = pure_weight;
    }
    bool isKenLmTrie() const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        return kenlm_trie_ != nullptr;
#else
        return false;
#endif
    }
    uint32_t kenLmOrder() const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        if (kenlm_trie_) return static_cast<uint32_t>(kenlm_trie_->Order());
#endif
        return (lm_hdr_ != nullptr) ? lm_hdr_->max_order : 0u;
    }
    uint32_t bosWordId() const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        if (kenlm_trie_) return static_cast<uint32_t>(kenlm_trie_->GetVocabulary().BeginSentence());
#endif
        return bos_hash_;
    }
    uint32_t eosWordId() const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        if (kenlm_trie_) return static_cast<uint32_t>(kenlm_trie_->GetVocabulary().EndSentence());
#endif
        return hashWord("</s>");
    }
    uint32_t unkWordId() const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        if (kenlm_trie_) return static_cast<uint32_t>(kenlm_trie_->GetVocabulary().NotFound());
#endif
        return 0u;
    }
    uint32_t lookupWordId(std::string_view word) const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        if (kenlm_trie_) {
            if (word.empty()) return static_cast<uint32_t>(kenlm_trie_->GetVocabulary().NotFound());
            return static_cast<uint32_t>(
                kenlm_trie_->GetVocabulary().Index(StringPiece(word.data(), word.size())));
        }
#endif
        return hashWord(word);
    }

    bool init(const std::filesystem::path& dict_path, const std::filesystem::path& kenlm_path) {
        resetState();
        if (!dict_file_.open(dict_path, true)) return false;
#ifdef MOKZ_USE_KENLM_TRIE
        if (!isMyKenLm4File(kenlm_path)) {
            if (!initDictFromMemory(dict_file_.data(), dict_file_.size())) {
                resetState();
                return false;
            }
            if (!tryInitKenLmTrie(kenlm_path.string().c_str())) {
                resetState();
                return false;
            }
            return true;
        }
#endif
        if (!lm_file_.open(kenlm_path, true)) {
            dict_file_.close();
            return false;
        }
        if (!initFromMemory(dict_file_.data(), dict_file_.size(), lm_file_.data(), lm_file_.size())) {
            resetState();
            return false;
        }
        return true;
    }

    bool init(const char* dict_path_utf8, const char* kenlm_path_utf8) {
        resetState();
        if (!dict_path_utf8 || !*dict_path_utf8 || !kenlm_path_utf8 || !*kenlm_path_utf8) {
            return false;
        }
        if (!dict_file_.openUtf8(dict_path_utf8, true)) return false;
#ifdef MOKZ_USE_KENLM_TRIE
        if (!isMyKenLm4File(std::filesystem::path(kenlm_path_utf8))) {
            if (!initDictFromMemory(dict_file_.data(), dict_file_.size())) {
                resetState();
                return false;
            }
            if (!tryInitKenLmTrie(kenlm_path_utf8)) {
                resetState();
                return false;
            }
            return true;
        }
#endif
        if (!lm_file_.openUtf8(kenlm_path_utf8, true)) {
            dict_file_.close();
            return false;
        }
        if (!initFromMemory(dict_file_.data(), dict_file_.size(), lm_file_.data(), lm_file_.size())) {
            resetState();
            return false;
        }
        return true;
    }

    bool initFromMemory(const void* dict_data, size_t dict_size, const void* lm_data, size_t lm_size) {
        resetPointers();
        if (!initDictFromMemory(dict_data, dict_size)) return false;
        if (!initLmFromMemory(lm_data, lm_size)) {
            resetPointers();
            return false;
        }
        return true;
    }

private:
    bool initDictFromMemory(const void* dict_data, size_t dict_size) {
        if (!dict_data || dict_size < sizeof(DictHeader)) return false;

        auto inBounds = [](uint64_t off, uint64_t len, size_t total) noexcept -> bool {
            return off <= static_cast<uint64_t>(total) && len <= static_cast<uint64_t>(total) - off;
        };
        auto safeMulU64 = [](uint64_t a, uint64_t b, uint64_t& out) noexcept -> bool {
            if (a != 0u && b > (std::numeric_limits<uint64_t>::max)() / a) return false;
            out = a * b;
            return true;
        };
        auto isPtrAligned = [](const void* p, size_t align) noexcept -> bool {
            return (reinterpret_cast<uintptr_t>(p) & (align - 1u)) == 0u;
        };

        // 1. dict.bin のゼロコピーマッピング＋厳格境界・整合性検証（P-1 / P-2 / P-3）
        const char* d_ptr = static_cast<const char*>(dict_data);
        DictHeader d_hdr{};
        std::memcpy(&d_hdr, d_ptr, sizeof(d_hdr));
        if (std::memcmp(d_hdr.magic, "MYIMEDIC", 8) != 0) return false;
        if (d_hdr.version != kDictFormatVersion) return false;
        if (d_hdr.token_stride != sizeof(WordToken)) return false;
        if (d_hdr.pos_count == 0u || d_hdr.pos_count > kMaxPosCount) return false;

        if (!inBounds(d_hdr.marisa_offset, d_hdr.marisa_size, dict_size)) return false;
        const uint64_t marisa_end = d_hdr.marisa_offset + d_hdr.marisa_size;
        if (marisa_end > (std::numeric_limits<uint64_t>::max)() - 63ULL) return false;
        const uint64_t offsets_off = align64(marisa_end);

        uint64_t token_table_bytes = 0;
        if (!safeMulU64(static_cast<uint64_t>(d_hdr.token_count), sizeof(WordToken), token_table_bytes) ||
            !inBounds(d_hdr.token_table_offset, token_table_bytes, dict_size)) {
            return false;
        }
        if (!inBounds(d_hdr.string_pool_offset, d_hdr.string_pool_size, dict_size)) return false;
        // P-3: トークンが存在する場合は文字列プール非空かつ末尾 NUL 終端を必須とする
        if (d_hdr.token_count > 0u && d_hdr.string_pool_size == 0u) return false;
        if (d_hdr.string_pool_size > 0u &&
            d_ptr[d_hdr.string_pool_offset + d_hdr.string_pool_size - 1u] != '\0') {
            return false;
        }

        // P-1: pos_count * pos_count * sizeof(int16_t) の除算ベース乗算オーバーフロー検証
        uint64_t pos_cells = 0;
        uint64_t pos_bytes = 0;
        if (!safeMulU64(static_cast<uint64_t>(d_hdr.pos_count), static_cast<uint64_t>(d_hdr.pos_count), pos_cells) ||
            !safeMulU64(pos_cells, sizeof(int16_t), pos_bytes) ||
            !inBounds(d_hdr.pos_matrix_offset, pos_bytes, dict_size)) {
            return false;
        }

        try {
            trie_.map(d_ptr + d_hdr.marisa_offset, d_hdr.marisa_size);
        } catch (...) {
            resetPointers();
            return false;
        }

        const uint64_t trie_sz = static_cast<uint64_t>(trie_.size());
        if (trie_sz == (std::numeric_limits<uint64_t>::max)()) {
            resetPointers();
            return false;
        }
        uint64_t token_offsets_bytes = 0;
        if (!safeMulU64(trie_sz + 1ULL, sizeof(uint32_t), token_offsets_bytes) ||
            !inBounds(offsets_off, token_offsets_bytes, dict_size)) {
            resetPointers();
            return false;
        }

        if (!isPtrAligned(d_ptr + offsets_off, alignof(uint32_t)) ||
            !isPtrAligned(d_ptr + d_hdr.pos_matrix_offset, alignof(int16_t))) {
            resetPointers();
            return false;
        }

        // P-2: token_offsets_[] の単調非減少性・token_count 範囲、および全トークンの string_offset 範囲を検証
        const auto* tok_offsets = reinterpret_cast<const uint32_t*>(d_ptr + offsets_off);
        uint32_t prev_off = 0;
        for (uint64_t i = 0; i <= trie_sz; ++i) {
            const uint32_t cur = tok_offsets[i];
            if (cur > d_hdr.token_count || (i > 0u && cur < prev_off)) {
                resetPointers();
                return false;
            }
            prev_off = cur;
        }
        const auto* toks = reinterpret_cast<const WordToken*>(d_ptr + d_hdr.token_table_offset);
        for (uint32_t i = 0; i < d_hdr.token_count; ++i) {
            if (toks[i].string_offset >= d_hdr.string_pool_size) {
                resetPointers();
                return false;
            }
        }

        dict_hdr_storage_ = d_hdr;
        dict_hdr_         = &dict_hdr_storage_;
        token_offsets_    = tok_offsets;
        tokens_           = toks;
        str_pool_         = d_ptr + d_hdr.string_pool_offset;
        pos_matrix_       = reinterpret_cast<const int16_t*>(d_ptr + d_hdr.pos_matrix_offset);
        pos_dim_          = d_hdr.pos_count;
        return true;
    }

    bool initLmFromMemory(const void* lm_data, size_t lm_size) {
        if (!lm_data || lm_size < sizeof(KenLM4Header) + sizeof(QuantCodebook)) return false;

        auto inBounds = [](uint64_t off, uint64_t len, size_t total) noexcept -> bool {
            return off <= static_cast<uint64_t>(total) && len <= static_cast<uint64_t>(total) - off;
        };
        auto safeMulU64 = [](uint64_t a, uint64_t b, uint64_t& out) noexcept -> bool {
            if (a != 0u && b > (std::numeric_limits<uint64_t>::max)() / a) return false;
            out = a * b;
            return true;
        };
        auto isPtrAligned = [](const void* p, size_t align) noexcept -> bool {
            return (reinterpret_cast<uintptr_t>(p) & (align - 1u)) == 0u;
        };

        // 2. kenlm.binary のゼロコピーマッピング＋境界・コードブック有限値・テーブル昇順検証（P-4 / AUD-09）
        const char* l_ptr = static_cast<const char*>(lm_data);
        KenLM4Header l_hdr{};
        std::memcpy(&l_hdr, l_ptr, sizeof(l_hdr));
        if (std::memcmp(l_hdr.magic, "MYKENLM4", 8) != 0 ||
            l_hdr.version != kKenLmFormatVersion ||
            l_hdr.max_order > kKenLmMaxOrder) {
            return false;
        }
        for (uint32_t i = l_hdr.max_order; i < 4u; ++i) {
            if (l_hdr.counts[i] > 0u) return false;
        }

        constexpr uint64_t kTablesMinOffset = sizeof(KenLM4Header) + sizeof(QuantCodebook);
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (l_hdr.counts[i] > 0u && l_hdr.offsets[i] < kTablesMinOffset) {
                return false;
            }
        }

        uint64_t u_bytes = 0, b_bytes = 0, t_bytes = 0, f_bytes = 0;
        if (!safeMulU64(l_hdr.counts[0], sizeof(UnigramEntry), u_bytes) ||
            !safeMulU64(l_hdr.counts[1], sizeof(BigramEntry), b_bytes) ||
            !safeMulU64(l_hdr.counts[2], sizeof(TrigramEntry), t_bytes) ||
            !safeMulU64(l_hdr.counts[3], sizeof(FourgramEntry), f_bytes) ||
            !inBounds(l_hdr.offsets[0], u_bytes, lm_size) ||
            !inBounds(l_hdr.offsets[1], b_bytes, lm_size) ||
            !inBounds(l_hdr.offsets[2], t_bytes, lm_size) ||
            !inBounds(l_hdr.offsets[3], f_bytes, lm_size)) {
            return false;
        }

        const char* cb_raw = l_ptr + sizeof(KenLM4Header);
        if (!isPtrAligned(cb_raw, alignof(float))) {
            return false;
        }
        const auto* cb_floats = reinterpret_cast<const float*>(cb_raw);
        constexpr size_t kCodebookFloatCount = 7u * 256u;
        for (size_t i = 0; i < kCodebookFloatCount; ++i) {
            if (!std::isfinite(cb_floats[i])) {
                return false;
            }
        }

        const auto* u_table = reinterpret_cast<const UnigramEntry*>(l_ptr + l_hdr.offsets[0]);
        const auto* b_table = reinterpret_cast<const BigramEntry*>(l_ptr + l_hdr.offsets[1]);
        const auto* t_table = reinterpret_cast<const TrigramEntry*>(l_ptr + l_hdr.offsets[2]);
        const auto* f_table = reinterpret_cast<const FourgramEntry*>(l_ptr + l_hdr.offsets[3]);

        // AUD-09: std::lower_bound の前提となる各 N-gram テーブルの昇順性を検証
        for (uint32_t i = 1u; i < l_hdr.counts[0]; ++i) {
            if (u_table[i].w1 < u_table[i - 1u].w1) return false;
        }
        for (uint32_t i = 1u; i < l_hdr.counts[1]; ++i) {
            if (b_table[i].key < b_table[i - 1u].key) return false;
        }
        for (uint32_t i = 1u; i < l_hdr.counts[2]; ++i) {
            if (t_table[i].key_hi < t_table[i - 1u].key_hi ||
                (t_table[i].key_hi == t_table[i - 1u].key_hi && t_table[i].w3 < t_table[i - 1u].w3)) {
                return false;
            }
        }
        for (uint32_t i = 1u; i < l_hdr.counts[3]; ++i) {
            if (f_table[i].key_hi < f_table[i - 1u].key_hi ||
                (f_table[i].key_hi == f_table[i - 1u].key_hi && f_table[i].key_lo < f_table[i - 1u].key_lo)) {
                return false;
            }
        }

        lm_hdr_storage_ = l_hdr;
        lm_hdr_         = &lm_hdr_storage_;
        codebook_prob_  = cb_floats;
        u_table_        = u_table;
        b_table_        = b_table;
        t_table_        = t_table;
        f_table_        = f_table;

        bos_hash_ = hashWord("<s>");
        return true;
    }

#ifdef MOKZ_USE_KENLM_TRIE
    static bool isMyKenLm4File(const std::filesystem::path& path) noexcept {
        MappedFile probe;
        if (!probe.open(path, false)) return false;
        if (probe.size() < 8u || !probe.data()) return false;
        return std::memcmp(probe.data(), "MYKENLM4", 8) == 0;
    }

    bool tryInitKenLmTrie(const char* kenlm_path) noexcept {
        if (!kenlm_path || !*kenlm_path) return false;
        try {
            lm::ngram::ModelType model_type = lm::ngram::PROBING;
            if (!lm::ngram::RecognizeBinary(kenlm_path, model_type)) return false;
            if (model_type != lm::ngram::QUANT_TRIE) return false;
            lm::ngram::Config cfg;
            cfg.messages      = nullptr;
            cfg.show_progress = false;
            cfg.load_method   = kenlm_populate_ ? util::POPULATE_OR_READ : util::LAZY;
            kenlm_trie_       = std::make_unique<lm::ngram::QuantTrieModel>(kenlm_path, cfg);
            bos_hash_         = static_cast<uint32_t>(kenlm_trie_->GetVocabulary().BeginSentence());
            return true;
        } catch (...) {
            kenlm_trie_.reset();
            return false;
        }
    }

    inline HybridLMScore scoreFromKenLmReturn(
        const lm::FullScoreReturn& ret, uint32_t word_id, uint8_t depth
    ) const noexcept {
        const auto& cfg = kDefaultNodeScoringConfig;
        const float lp = std::isfinite(ret.prob) ? ret.prob : cfg.lm_unk_log_prob;
        const uint8_t matched_order =
            (word_id == 0u) ? uint8_t{0}
                            : static_cast<uint8_t>(std::min<unsigned char>(ret.ngram_length, 4u));
        if (kenlm_score_mode_ == KenLmScoreMode::PureLogProb) {
            return {lp, matched_order, saturateFloatToInt32(kenlm_pure_weight_ * lp)};
        }
        switch (matched_order) {
            case 4:
                return {lp, 4, saturateAddInt32(saturateFloatToInt32(cfg.lm_4gram_weight * lp), cfg.lm_4gram_bonus)};
            case 3:
                return {lp, 3, saturateAddInt32(saturateFloatToInt32(cfg.lm_3gram_weight * lp), cfg.lm_3gram_bonus)};
            case 2: {
                const int32_t bo_pen = (depth >= 2) ? cfg.lm_2gram_backoff_penalty : 0;
                return {lp, 2, saturateAddInt32(saturateFloatToInt32(cfg.lm_2gram_weight * lp), bo_pen)};
            }
            case 1: {
                const int32_t bo_pen = (depth >= 2) ? cfg.lm_1gram_backoff_deep_penalty
                                                    : cfg.lm_1gram_backoff_shallow_penalty;
                return {lp, 1, saturateAddInt32(saturateFloatToInt32(cfg.lm_1gram_weight * lp), bo_pen)};
            }
            default: {
                const int32_t unk_pen = (depth >= 2) ? cfg.lm_unk_deep_penalty : cfg.lm_unk_shallow_penalty;
                return {lp, 0, saturateAddInt32(saturateFloatToInt32(cfg.lm_1gram_weight * lp), unk_pen)};
            }
        }
    }

    inline HybridLMScore evaluateKenLmTrieId(
        const lm::ngram::State& in_state, uint32_t word_id, uint8_t depth, lm::ngram::State& out_state
    ) const noexcept {
        const lm::FullScoreReturn ret = kenlm_trie_->FullScore(
            in_state, static_cast<lm::WordIndex>(word_id), out_state);
        return scoreFromKenLmReturn(ret, word_id, depth);
    }
#endif

    inline bool hasUnigramTable() const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        if (kenlm_trie_ != nullptr) return true;
#endif
        return lm_hdr_ != nullptr && lm_hdr_->counts[0] > 0u;
    }

public:

    // en_dict.bin のゼロコピー mmap 読み込み（存在しない／不正時は英語注入のみ無効化し安全フォールバック）
    bool initEnDict(const std::filesystem::path& en_dict_path) {
        resetEnDict();
        if (en_dict_path.empty()) return false;
        if (!en_dict_file_.open(en_dict_path, true)) return false;
        if (!initEnDictFromMemory(en_dict_file_.data(), en_dict_file_.size())) {
            resetEnDict();
            return false;
        }
        return true;
    }

    bool initEnDict(const char* en_dict_path_utf8) {
        resetEnDict();
        if (!en_dict_path_utf8 || !*en_dict_path_utf8) return false;
        if (!en_dict_file_.openUtf8(en_dict_path_utf8, true)) return false;
        if (!initEnDictFromMemory(en_dict_file_.data(), en_dict_file_.size())) {
            resetEnDict();
            return false;
        }
        return true;
    }

    bool initEnDictFromMemory(const void* data, size_t size) {
        resetEnDictPointers();
        if (!data || size < sizeof(EnDictHeader)) return false;

        const char* ptr = static_cast<const char*>(data);
        EnDictHeader hdr{};
        std::memcpy(&hdr, ptr, sizeof(hdr));
        if (std::memcmp(hdr.magic, "MOKZENDC", 8) != 0) return false;
        if (hdr.version != kEnDictFormatVersion) return false;
        if (hdr.entry_stride != sizeof(EnDictEntry)) return false;

        auto inBounds = [](uint64_t off, uint64_t len, size_t total) noexcept -> bool {
            return off <= static_cast<uint64_t>(total) && len <= static_cast<uint64_t>(total) - off;
        };
        if (!inBounds(hdr.marisa_offset, hdr.marisa_size, size)) return false;
        const uint64_t entry_bytes = static_cast<uint64_t>(hdr.entry_count) * sizeof(EnDictEntry);
        if (!inBounds(hdr.entry_table_offset, entry_bytes, size)) {
            return false;
        }
        if (!inBounds(hdr.string_pool_offset, hdr.string_pool_size, size)) return false;
        // P-3: en_str_pool_ 末尾 NUL 終端を必須検証
        if (hdr.string_pool_size > 0u &&
            ptr[hdr.string_pool_offset + hdr.string_pool_size - 1u] != '\0') {
            return false;
        }

        try {
            en_trie_.map(ptr + hdr.marisa_offset, hdr.marisa_size);
        } catch (...) {
            resetEnDictPointers();
            return false;
        }
        if (en_trie_.size() != hdr.entry_count) {
            resetEnDictPointers();
            return false;
        }

        const auto* entries = reinterpret_cast<const EnDictEntry*>(ptr + hdr.entry_table_offset);
        for (uint32_t i = 0; i < hdr.entry_count; ++i) {
            const uint32_t coff = entries[i].canonical_offset;
            if (coff != kEnDictCanonicalSameAsKey && coff >= hdr.string_pool_size) {
                resetEnDictPointers();
                return false;
            }
        }

        en_hdr_storage_  = hdr;
        en_hdr_          = &en_hdr_storage_;
        en_entries_      = entries;
        en_str_pool_     = ptr + hdr.string_pool_offset;
        en_str_pool_sz_  = hdr.string_pool_size;
        en_dict_bytes_   = size;
        return true;
    }

    bool hasEnDict() const noexcept { return en_hdr_ != nullptr; }
    uint32_t enDictEntryCount() const noexcept { return en_hdr_ ? en_hdr_->entry_count : 0u; }
    size_t enDictByteSize() const noexcept { return en_dict_bytes_; }

    // bio_tagger.bin のゼロコピー mmap 読み込み（未存在／失敗時は OOV 救済のみ無効化し安全フォールバック）
    bool initBioTagger(const std::filesystem::path& path) { return bio_tagger_.init(path); }
    bool initBioTagger(const char* path_utf8) { return bio_tagger_.init(path_utf8); }
    bool initBioTaggerFromMemory(const void* data, size_t size) noexcept {
        return bio_tagger_.initFromMemory(data, size);
    }
    bool hasBioTagger() const noexcept { return bio_tagger_.isInitialized(); }
    const BioTagger& bioTagger() const noexcept { return bio_tagger_; }

    // Stage 5 UX 意図判定・Issue #22 戻り目検出向けの軽量・ゼロヒープ en_dict 参照 API
    struct EnLookupResult {
        bool             found     = false;
        uint8_t          tier      = 0;
        uint8_t          flags     = 0;
        int16_t          base_cost = 0;
        size_t           match_len = 0;
        std::string_view canonical{}; // string_pool 内ポインタ（空なら小文字キー同一）
    };

    struct EnJpBoundaryResult {
        bool             found            = false;
        size_t           split_raw_offset = 0;
        uint32_t         en_entry_id      = UINT32_MAX;
        std::string_view en_canonical{};
        size_t           kana_len         = 0;
    };

    // 完全一致検索（ワークスペース再利用ゼロヒープ版・Issue #22 名詞限定フィルタ適用）
    EnLookupResult lookupEnDictExact(Stage1Workspace& ws, std::string_view raw_ascii) const noexcept {
        return lookupEnDictExactWithAgent(ws.en_agent, raw_ascii);
    }

    // 完全一致検索（ワークスペース不要の簡易版・Issue #22 名詞限定フィルタ適用）
    EnLookupResult lookupEnDictExact(std::string_view raw_ascii) const noexcept {
        marisa::Agent ag;
        return lookupEnDictExactWithAgent(ag, raw_ascii);
    }

    // 最長プレフィックス検索（ワークスペース再利用ゼロヒープ版・Issue #22 名詞限定フィルタ適用）
    EnLookupResult lookupEnDictLongestPrefix(
        Stage1Workspace& ws, std::string_view raw_ascii, bool tier1_only = false
    ) const noexcept {
        return lookupEnDictLongestPrefixWithAgent(ws.en_agent, raw_ascii, tier1_only);
    }

    // 最長プレフィックス検索（Tier 1 限定オプション付き・Issue #22 名詞限定フィルタ適用）
    EnLookupResult lookupEnDictLongestPrefix(std::string_view raw_ascii, bool tier1_only = false) const noexcept {
        marisa::Agent ag;
        return lookupEnDictLongestPrefixWithAgent(ag, raw_ascii, tier1_only);
    }

    // MARISA-trie 前方一致確認（有効な英語名詞の継続候補が存在するか・ゼロヒープ）
    bool hasAllowedEnDictPrefix(Stage1Workspace& ws, std::string_view raw_ascii) const noexcept {
        return hasAllowedEnDictPrefixWithAgent(ws.en_agent, raw_ascii);
    }

    bool hasAllowedEnDictPrefix(std::string_view raw_ascii) const noexcept {
        marisa::Agent ag;
        return hasAllowedEnDictPrefixWithAgent(ag, raw_ascii);
    }

    // 日本語 MARISA-trie の先頭一致確認（ゼロヒープ・ハードコード助詞リスト不使用）
    bool hasJapaneseDictPrefix(Stage1Workspace& ws, std::string_view kana) const noexcept {
        return hasJapaneseDictPrefixWithAgent(ws.part_agent, kana);
    }

    bool hasJapaneseDictPrefix(std::string_view kana) const noexcept {
        marisa::Agent ag;
        return hasJapaneseDictPrefixWithAgent(ag, kana);
    }

    // Issue #22: MARISA-trie 前方一致途切れ + 最長英語名詞バックトラックによるゼロヒープ戻り目検出
    // - ハードコード助詞リストは一切使用しない
    // - 全スパンが英語名詞（node/code/gemini/cache/alpha/window/cargo 等）なら分割しない
    // - 残余側も英語名詞（buildtool 等）なら英語のまま維持する
    // - 残余側が厳格ローマ字変換可能かつ日本語辞書に成立する場合のみ戻り目として返す
    EnJpBoundaryResult detectEnglishToJapaneseBoundary(
        Stage1Workspace& ws,
        std::string_view raw_ascii,
        char* out_kana_buf,
        size_t out_kana_cap,
        bool live_typing_mode = false
    ) const noexcept {
        EnJpBoundaryResult out{};
        if (!en_hdr_ || !isInitialized() || out_kana_buf == nullptr || out_kana_cap == 0u) {
            return out;
        }
        const auto& cfg = kDefaultNodeScoringConfig;
        const size_t n = raw_ascii.size();
        if (n < 4u || n > 64u) return out;

        char lower_buf[64];
        bool has_any_upper = false;
        for (size_t i = 0; i < n; ++i) {
            const unsigned char c = static_cast<unsigned char>(raw_ascii[i]);
            if (c < 0x21u || c > 0x7Eu) return out;
            if (c >= 'A' && c <= 'Z') {
                has_any_upper = true;
                lower_buf[i] = static_cast<char>(c - 'A' + 'a');
            } else {
                lower_buf[i] = static_cast<char>(c);
            }
        }
        const std::string_view lower_all(lower_buf, n);

        // 1. 全体が有効な英語名詞と完全一致する場合は絶対に分割しない
        if (lookupEnDictExactWithAgent(ws.en_agent, raw_ascii).found) {
            return out;
        }
        // ライブ入力中で全体がまだ英語名詞の前方一致途中なら途切れまで待機する
        if (live_typing_mode && hasAllowedEnDictPrefixWithAgent(ws.en_agent, raw_ascii)) {
            return out;
        }

        // 2. 左から en_dict の完全一致英語名詞候補をすべて収集（ゼロヒープ固定配列）
        struct ExactCandidate {
            uint32_t kid;
            uint8_t  split_len;
            uint8_t  tier;
            int16_t  base_cost;
        };
        ExactCandidate cands[16];
        size_t cand_cnt = 0;

        try {
            ws.en_agent.set_query(lower_buf, std::min<size_t>(n, 32u));
            while (en_trie_.common_prefix_search(ws.en_agent)) {
                const size_t mlen = ws.en_agent.key().length();
                if (mlen == 0u || mlen >= n) continue;
                const uint32_t kid = static_cast<uint32_t>(ws.en_agent.key().id());
                if (kid >= en_hdr_->entry_count) continue;
                const EnDictEntry& ent = en_entries_[kid];
                bool pref_has_upper = false;
                for (size_t i = 0; i < mlen; ++i) {
                    if (raw_ascii[i] >= 'A' && raw_ascii[i] <= 'Z') {
                        pref_has_upper = true;
                        break;
                    }
                }
                const std::string_view key_sv(lower_buf, mlen);
                if (!isAllowedEnglishNounCandidate(key_sv, ent.flags, pref_has_upper)) {
                    continue;
                }
                const size_t min_len = pref_has_upper
                                           ? cfg.splitter_min_english_len
                                           : cfg.splitter_min_lowercase_english_len;
                if (mlen < min_len) continue;
                if (cand_cnt < 16u) {
                    cands[cand_cnt++] = {kid, static_cast<uint8_t>(mlen), ent.tier, ent.base_cost};
                }
                // 固有名詞＋バージョン数字（例: Windows11nosettei）も同一名詞終端として記録
                size_t digit_end = mlen;
                while (digit_end < n && raw_ascii[digit_end] >= '0' && raw_ascii[digit_end] <= '9') {
                    ++digit_end;
                }
                if (digit_end > mlen && digit_end < n && cand_cnt < 16u) {
                    cands[cand_cnt++] = {kid, static_cast<uint8_t>(digit_end), ent.tier, ent.base_cost};
                }
            }
        } catch (...) {
            return out;
        }

        if (cand_cnt == 0u) return out;

        // 3. 左から MARISA-trie 前方一致が途切れる位置 break_len を確定（途切れなければ分割しない）
        size_t break_len = n + 1u;
        const size_t scan_start = cands[0].split_len;
        for (size_t len = scan_start; len <= n; ++len) {
            if (!hasAllowedEnDictPrefixWithAgent(ws.en_agent, raw_ascii.substr(0, len))) {
                break_len = len;
                break;
            }
        }
        if (break_len > n) {
            // まだ Trie 前方一致が継続中（例: buildin -> building）
            return out;
        }

        // 4. 途切れ位置直前の最長完全一致英語名詞からバックトラックしつつ最良の日本語戻り目を検証
        int32_t best_score = kInfCost;
        char best_kana[192];
        size_t best_kana_len = 0;

        for (size_t ci = cand_cnt; ci > 0u; --ci) {
            const ExactCandidate& c = cands[ci - 1u];
            const size_t k = c.split_len;
            if (k >= n) continue;

            const std::string_view tail_raw = raw_ascii.substr(k);
            // 残余は純粋な小文字 ASCII ローマ字列であること
            bool tail_all_lower = !tail_raw.empty();
            for (char ch : tail_raw) {
                if (!(ch >= 'a' && ch <= 'z')) {
                    tail_all_lower = false;
                    break;
                }
            }
            if (!tail_all_lower) continue;

            // 残余側が英語名詞として成立する場合（例: buildtool）は日本語化せず英語として維持
            if (lookupEnDictExactWithAgent(ws.en_agent, tail_raw).found) {
                return EnJpBoundaryResult{};
            }
            // 残余先頭自体が 4 文字以上の強い英語名詞（Tier 1）で始まる複合語も英語維持
            const EnLookupResult tail_pref =
                lookupEnDictLongestPrefixWithAgent(ws.en_agent, tail_raw, /*tier1_only=*/true);
            if (tail_pref.found && tail_pref.match_len == tail_raw.size()) {
                return EnJpBoundaryResult{};
            }

            // 厳格ローマ字→かな変換（ライブ入力時は末尾単体 'n' を未確定扱いにして誤分割を防止）
            char kana_tmp[192];
            size_t kana_len = 0;
            const bool allow_trailing_n = !live_typing_mode || (tail_raw.size() >= 3u);
            if (!convertRomajiStrictToKanaFixed(tail_raw, kana_tmp, sizeof(kana_tmp), kana_len, allow_trailing_n)) {
                continue;
            }
            const std::string_view kana_sv(kana_tmp, kana_len);
            const int kana_chars = detail::countUtf8CharsStrict(kana_sv);
            if (kana_chars <= 0) continue;

            // 日本語 MARISA-trie で残余先頭が実在する日本語語彙として成立するか検証（ハードコード助詞不使用）
            int32_t best_head_cost = kInfCost;
            bool head_is_particle_or_sahen = false;
            try {
                ws.part_agent.set_query(kana_sv.data(), kana_sv.size());
                while (trie_.common_prefix_search(ws.part_agent)) {
                    const size_t mb = ws.part_agent.key().length();
                    const int mchars = detail::countUtf8CharsStrict(kana_sv.substr(0, mb));
                    const size_t jkid = ws.part_agent.key().id();
                    const uint32_t ts = token_offsets_[jkid];
                    const uint32_t te = token_offsets_[jkid + 1];
                    const uint32_t lim = std::min<uint32_t>(te - ts, 8u);
                    for (uint32_t ti = 0; ti < lim; ++ti) {
                        const WordToken& tok = tokens_[ts + ti];
                        const std::string_view surf(str_pool_ + tok.string_offset);
                        if (hasUnrequestedEmbeddedSymbol(surf, kana_sv.substr(0, mb), tok.left_pos_id)) {
                            continue;
                        }
                        const int32_t pen = computeJapaneseNodePenalty(
                            surf, kana_sv.substr(0, mb), mchars, tok.left_pos_id, tok.cost, cfg);
                        const bool allowed_func = isAllowedAfterEnglishPos(tok.left_pos_id);
                        const int32_t extra = allowed_func ? 0 : cfg.english_after_non_particle_penalty;
                        const int32_t sc = getPosCost(kEnNounPosId, tok.left_pos_id) +
                                           static_cast<int32_t>(tok.cost) + pen + extra -
                                           mchars * cfg.splitter_head_match_char_bonus;
                        if (sc < best_head_cost) {
                            best_head_cost = sc;
                            head_is_particle_or_sahen = allowed_func;
                        }
                    }
                }
            } catch (...) {
                continue;
            }
            if (best_head_cost >= kInfCost) {
                continue;
            }

            // ライブ入力時の 1 かな確定は「2 文字以上のローマ字（wo/no/ni 等）かつ英語後続機能品詞」に限定
            if (live_typing_mode && kana_chars == 1) {
                if (tail_raw.size() < 2u || !head_is_particle_or_sahen) {
                    continue;
                }
            }

            // 英語名詞本体のコスト＋最長英語優遇（途中分割を抑制しつつ build+する vs builds+うる を構造評価）
            const int32_t total_score = static_cast<int32_t>(c.base_cost) + best_head_cost -
                                        static_cast<int32_t>(k) * cfg.splitter_en_length_bonus_per_char;
            if (total_score < best_score) {
                best_score = total_score;
                out.found = true;
                out.split_raw_offset = k;
                out.en_entry_id = c.kid;
                const EnDictEntry& ent = en_entries_[c.kid];
                out.en_canonical = (ent.canonical_offset != kEnDictCanonicalSameAsKey &&
                                    ent.canonical_offset < en_str_pool_sz_)
                                       ? std::string_view(en_str_pool_ + ent.canonical_offset)
                                       : std::string_view{};
                best_kana_len = std::min(kana_len, sizeof(best_kana));
                std::memcpy(best_kana, kana_tmp, best_kana_len);
            }
        }

        if (!out.found || best_kana_len == 0u || best_kana_len > out_kana_cap) {
            return EnJpBoundaryResult{};
        }
        std::memcpy(out_kana_buf, best_kana, best_kana_len);
        out.kana_len = best_kana_len;
        (void)lower_all;
        (void)has_any_upper;
        return out;
    }

    bool isInitialized() const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        return dict_hdr_ != nullptr && (lm_hdr_ != nullptr || kenlm_trie_ != nullptr);
#else
        return dict_hdr_ != nullptr && lm_hdr_ != nullptr;
#endif
    }

    inline int32_t getPosCost(uint16_t rid, uint16_t lid) const noexcept {
        if (rid >= pos_dim_ || lid >= pos_dim_) return kDefaultNodeScoringConfig.pos_oob_fallback_cost;
        return pos_matrix_[static_cast<size_t>(rid) * pos_dim_ + lid];
    }

    // ハイブリッド 4-gram 評価（ヒット次数判定 ＋ バックオフ階層ペナルティ算出）
    inline HybridLMScore evaluateHybrid4Gram(
        uint32_t w1, uint32_t w2, uint32_t w3, uint32_t w4, uint8_t depth
    ) const noexcept {
#ifdef MOKZ_USE_KENLM_TRIE
        if (kenlm_trie_ != nullptr) {
            const lm::WordIndex ctx_rev[3] = {
                static_cast<lm::WordIndex>(w3),
                static_cast<lm::WordIndex>(w2),
                static_cast<lm::WordIndex>(w1),
            };
            const size_t max_ctx = (kenlm_trie_->Order() > 1u)
                                       ? static_cast<size_t>(kenlm_trie_->Order() - 1u)
                                       : 0u;
            const size_t ctx_len = std::min<size_t>(depth, max_ctx);
            lm::ngram::State out_state;
            const lm::FullScoreReturn ret = kenlm_trie_->FullScoreForgotState(
                ctx_rev, ctx_rev + ctx_len, static_cast<lm::WordIndex>(w4), out_state);
            return scoreFromKenLmReturn(ret, w4, depth);
        }
#endif
        const auto& cfg = kDefaultNodeScoringConfig;
        // 1. 4-gram 検索 (文頭から3語以上進んでいる場合のみ)
        if (depth >= 3) {
            const uint64_t hi = (static_cast<uint64_t>(w1) << 32) | w2;
            const uint64_t lo = (static_cast<uint64_t>(w3) << 32) | w4;
            const auto* end4 = f_table_ + lm_hdr_->counts[3];
            const auto it4 = std::lower_bound(f_table_, end4, std::pair<uint64_t, uint64_t>{hi, lo},
                [](const FourgramEntry& e, const std::pair<uint64_t, uint64_t>& k) {
                    return (e.key_hi != k.first) ? (e.key_hi < k.first) : (e.key_lo < k.second);
                });
            if (it4 != end4 && it4->key_hi == hi && it4->key_lo == lo) {
                const float lp = codebook_prob_[3u * 256u + it4->prob_q8];
                const int32_t adj = saturateAddInt32(saturateFloatToInt32(cfg.lm_4gram_weight * lp), cfg.lm_4gram_bonus);
                return {lp, 4, adj};
            }
        }

        // 2. 3-gram 検索 (文頭から2語以上進んでいる場合のみ)
        if (depth >= 2) {
            const uint64_t hi = (static_cast<uint64_t>(w2) << 32) | w3;
            const auto* end3 = t_table_ + lm_hdr_->counts[2];
            const auto it3 = std::lower_bound(t_table_, end3, std::pair<uint64_t, uint32_t>{hi, w4},
                [](const TrigramEntry& e, const std::pair<uint64_t, uint32_t>& k) {
                    return (e.key_hi != k.first) ? (e.key_hi < k.first) : (e.w3 < k.second);
                });
            if (it3 != end3 && it3->key_hi == hi && it3->w3 == w4) {
                const float lp = codebook_prob_[2u * 256u + it3->prob_q8];
                const int32_t adj = saturateAddInt32(saturateFloatToInt32(cfg.lm_3gram_weight * lp), cfg.lm_3gram_bonus);
                return {lp, 3, adj};
            }
        }

        // 3. 2-gram 検索
        {
            const uint64_t key2 = (static_cast<uint64_t>(w3) << 32) | w4;
            const auto* end2 = b_table_ + lm_hdr_->counts[1];
            const auto it2 = std::lower_bound(b_table_, end2, key2,
                [](const BigramEntry& e, uint64_t k) { return e.key < k; });
            if (it2 != end2 && it2->key == key2) {
                const float lp = codebook_prob_[1u * 256u + it2->prob_q8];
                const int32_t bo_pen = (depth >= 2) ? cfg.lm_2gram_backoff_penalty : 0;
                const int32_t adj = saturateAddInt32(saturateFloatToInt32(cfg.lm_2gram_weight * lp), bo_pen);
                return {lp, 2, adj};
            }
        }

        // 4. 1-gram 検索 (文脈断絶バックオフペナルティ加算)
        {
            const auto* end1 = u_table_ + lm_hdr_->counts[0];
            const auto it1 = std::lower_bound(u_table_, end1, w4,
                [](const UnigramEntry& e, uint32_t k) { return e.w1 < k; });
            if (it1 != end1 && it1->w1 == w4) {
                const float lp = codebook_prob_[0u * 256u + it1->prob_q8];
                const int32_t bo_pen = (depth >= 2) ? cfg.lm_1gram_backoff_deep_penalty
                                                    : cfg.lm_1gram_backoff_shallow_penalty;
                const int32_t adj = saturateAddInt32(saturateFloatToInt32(cfg.lm_1gram_weight * lp), bo_pen);
                return {lp, 1, adj};
            }
        }

        // 5. UNK (コーパス未観測遷移)
        // Issue #38: Unigram テーブルを有する実 LM では 1-gram と同一スケールで lm_unk_log_prob を換算し、
        // UNK (+400) が 1-gram ヒット (+1500..+1650) より安くなるコスト逆転を解消する。
        const int32_t unk_pen = (depth >= 2) ? cfg.lm_unk_deep_penalty : cfg.lm_unk_shallow_penalty;
        const int32_t unk_lm_term =
            (lm_hdr_->counts[0] > 0u) ? saturateFloatToInt32(cfg.lm_1gram_weight * cfg.lm_unk_log_prob) : 0;
        return {cfg.lm_unk_log_prob, 0, saturateAddInt32(unk_lm_term, unk_pen)};
    }

    // Top-N 変換候補を返す（完全 const・スレッド安全・巨大スタック不使用）
    void decodeTopN(
        Stage1Workspace& ws,
        std::string_view yomi,
        size_t top_n,
        std::vector<std::string>& out_candidates,
        std::vector<int32_t>* out_costs = nullptr,
        const std::vector<int>* forced_boundaries = nullptr,
        std::vector<std::vector<WordSegment>>* out_segments = nullptr,
        const EnAlignmentView* align = nullptr,
        bool suppress_english = false,
        const UserDictView* user_dict = nullptr
    ) const {
        const auto& cfg = kDefaultNodeScoringConfig;
        if (out_segments) out_segments->clear();
        if (out_costs) out_costs->clear();
        out_candidates.clear();
        ws.cand_feature_count = 0;
        std::memset(ws.cand_node_penalties, 0, sizeof(ws.cand_node_penalties));
        if (yomi.empty() || !isInitialized()) return;

        // 1. UTF-8文字境界の抽出（M-3 統一厳格 UTF-8 ステッパ）
        size_t char_offsets[kMaxChars + 1];
        int n_chars = 0;
        for (size_t i = 0; i < yomi.size() && n_chars < static_cast<int>(kMaxChars);) {
            char_offsets[n_chars++] = i;
            const size_t step = detail::stepUtf8Strict(yomi, i).bytes;
            if (step == 0u) break;
            i += step;
        }
        char_offsets[n_chars] = yomi.size();
        if (n_chars == 0) return;

        const bool has_valid_align = (!suppress_english && align != nullptr && align->isValid() &&
                                      align->meta_count == static_cast<size_t>(n_chars));
        const bool use_en_dict     = (en_hdr_ != nullptr && has_valid_align);
        const bool can_use_bio     = (bio_tagger_.isInitialized() && has_valid_align);
        const EnAlignmentView* active_align = (use_en_dict || can_use_bio) ? align : nullptr;
        int        en_pos0_max_end = 0;

        // 2. Arena と各文字位置の仮説リングバッファ初期化（ヒープ確保済み ws を利用）
        ws.arena_size = 0;
        uint16_t active_start[kMaxChars + 1] = {0};
        uint16_t active_count[kMaxChars + 1] = {0};
        uint16_t bucket_sz[kMaxChars + 1]    = {0};

        // BOS ノード配置
        ws.arena[ws.arena_size++] = BeamNode{
            UINT32_MAX, -1, 0, {bos_hash_, bos_hash_, bos_hash_}, 0, 0, 0, 0, 0, 0, 0
        };
#ifdef MOKZ_USE_KENLM_TRIE
        if (kenlm_trie_ != nullptr) {
            ws.lm_states[0] = kenlm_trie_->BeginSentenceState();
        }
#endif
        active_start[0] = 0;
        active_count[0] = 1;

        marisa::Agent& agent    = ws.ja_agent;
        marisa::Agent& en_agent = ws.en_agent;

        auto push_to_bucket = [&](int end_char, const BeamNode& cand_node) noexcept {
            uint16_t& sz = bucket_sz[end_char];
            if (sz < kBucketCap) {
                ws.buckets[end_char][sz++] = cand_node;
            } else {
                uint16_t worst_i = 0;
                for (uint16_t k = 1; k < kBucketCap; ++k) {
                    if (ws.buckets[end_char][k].cum_cost > ws.buckets[end_char][worst_i].cum_cost) {
                        worst_i = k;
                    }
                }
                if (cand_node.cum_cost < ws.buckets[end_char][worst_i].cum_cost) {
                    ws.buckets[end_char][worst_i] = cand_node;
                }
            }
        };

        // 3. Time-Synchronous Beam Search ループ
        for (int pos = 0; pos < n_chars; ++pos) {
            if (pos > 0 && bucket_sz[pos] > 0) {
                finalizePositionBeam(ws, ws.buckets[pos], bucket_sz[pos], pos,
                                     active_start[pos], active_count[pos],
                                     active_align, user_dict);
            }

            const uint16_t b_start = active_start[pos];
            const uint16_t b_cnt   = active_count[pos];
            if (b_cnt == 0) continue;

            const char* prefix_ptr = yomi.data() + char_offsets[pos];
            const size_t prefix_len = yomi.size() - char_offsets[pos];

            // --- [A. 任意桁数字の動的注入 (POS: 2044)] ---
            int dig_end = pos;
            while (dig_end < n_chars) {
                const std::string_view ch_view(
                    yomi.data() + char_offsets[dig_end],
                    char_offsets[dig_end + 1] - char_offsets[dig_end]);
                if (!isDigitChar(ch_view)) break;
                ++dig_end;
            }
            if (dig_end > pos) {
                const int end_char = dig_end;
                bool cross = false;
                if (forced_boundaries) {
                    for (int fb : *forced_boundaries) {
                        if (pos < fb && end_char > fb) { cross = true; break; }
                    }
                }
                if (!cross) {
                    int32_t best_c = kInfCost;
                    int32_t best_p = -1;
                    for (uint16_t bi = 0; bi < b_cnt; ++bi) {
                        const int32_t p_idx = static_cast<int32_t>(b_start + bi);
                        if ((ws.arena[p_idx].flags & kBeamFlagEnglish) != 0u) continue;
                        const int32_t c = ws.arena[p_idx].cum_cost +
                                          getPosCost(ws.arena[p_idx].right_pos_id, 2044) +
                                          computeTypedDigitNodeCost(end_char - pos, cfg);
                        if (c < best_c) { best_c = c; best_p = p_idx; }
                    }
                    if (best_p >= 0) {
                        push_to_bucket(end_char, BeamNode{
                            UINT32_MAX, best_p, best_c, {0, 0, 0},
                            2044, static_cast<uint8_t>(pos), static_cast<uint8_t>(end_char),
                            static_cast<uint8_t>(ws.arena[best_p].depth < 254 ? ws.arena[best_p].depth + 1 : 254),
                            0, 0, 0
                        });
                    }
                }
            }

            // --- [B. 英語辞書 (en_dict.bin) 並列ノード注入（名詞限定・最長英語優先・Trie 戻り目検出）] ---
            if (use_en_dict && align->isValidBoundary(static_cast<size_t>(pos))) {
                const size_t raw_start = align->meta[pos].raw_start;
                if (raw_start < align->raw_size) {
                    char lower_buf[32];
                    const size_t copy_len = std::min<size_t>(align->raw_size - raw_start, sizeof(lower_buf));
                    for (size_t k = 0; k < copy_len; ++k) {
                        const unsigned char ch = static_cast<unsigned char>(align->raw_ascii[raw_start + k]);
                        lower_buf[k] = (ch >= 'A' && ch <= 'Z')
                                           ? static_cast<char>(ch - 'A' + 'a')
                                           : static_cast<char>(ch);
                    }

                    auto isRawAlphaNum = [](char ch) noexcept {
                        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                               (ch >= '0' && ch <= '9');
                    };
                    const bool enclosedDotBoundary =
                        (raw_start >= 2 && align->raw_ascii[raw_start - 1] == '.' &&
                         isRawAlphaNum(align->raw_ascii[raw_start - 2]) &&
                         isRawAlphaNum(align->raw_ascii[raw_start]));
                    const bool explicit_en_boundary =
                        (align->raw_ascii[raw_start] >= 'A' && align->raw_ascii[raw_start] <= 'Z') ||
                        enclosedDotBoundary ||
                        (raw_start > 0 && (align->raw_ascii[raw_start - 1] == '-' ||
                                           align->raw_ascii[raw_start - 1] == '_' ||
                                           align->raw_ascii[raw_start - 1] == '/' ||
                                           align->raw_ascii[raw_start - 1] == '+'));

                    // 1) 同一開始位置の全英語名詞一致をゼロヒープ固定配列へ収集し、最長一致スパンを特定
                    struct EnHit {
                        uint32_t kid;
                        uint16_t raw_len;
                        int16_t  end_char; // < 0 なら境界融合（クリーン境界未達）
                        bool     has_upper;
                    };
                    EnHit en_hits[16];
                    size_t en_hit_cnt = 0;
                    size_t max_clean_en_raw_len = 0;

                    en_agent.set_query(lower_buf, copy_len);
                    while (en_trie_.common_prefix_search(en_agent)) {
                        const size_t en_raw_len = en_agent.key().length();
                        const uint32_t en_kid = static_cast<uint32_t>(en_agent.key().id());
                        if (en_kid >= en_hdr_->entry_count) continue;
                        const EnDictEntry& en_ent = en_entries_[en_kid];
                        const size_t target_raw_end = raw_start + en_raw_len;

                        bool hit_has_upper = false;
                        for (size_t ri = raw_start; ri < target_raw_end && ri < align->raw_size; ++ri) {
                            if (align->raw_ascii[ri] >= 'A' && align->raw_ascii[ri] <= 'Z') {
                                hit_has_upper = true;
                                break;
                            }
                        }
                        // Issue #22: 英語候補の名詞限定フィルタ（前置詞・冠詞・代名詞・一般動詞等を除外）
                        if (!isAllowedEnglishNounCandidate(
                                std::string_view(lower_buf, en_raw_len), en_ent.flags, hit_has_upper)) {
                            continue;
                        }

                        int end_char = pos + 1;
                        while (end_char < n_chars &&
                               static_cast<size_t>(align->meta[end_char - 1].raw_end) < target_raw_end) {
                            ++end_char;
                        }
                        while (end_char < n_chars &&
                               !align->isValidBoundary(static_cast<size_t>(end_char)) &&
                               static_cast<size_t>(align->meta[end_char - 1].raw_end) == target_raw_end) {
                            ++end_char;
                        }
                        const bool is_clean =
                            (end_char <= n_chars &&
                             align->isValidBoundary(static_cast<size_t>(end_char)) &&
                             static_cast<size_t>(align->meta[end_char - 1].raw_end) == target_raw_end);

                        if (is_clean && en_raw_len > max_clean_en_raw_len) {
                            max_clean_en_raw_len = en_raw_len;
                        }
                        if (en_hit_cnt < 16u) {
                            en_hits[en_hit_cnt++] = {
                                en_kid,
                                static_cast<uint16_t>(en_raw_len),
                                is_clean ? static_cast<int16_t>(end_char) : static_cast<int16_t>(-1),
                                hit_has_upper
                            };
                        }
                    }

                    // 2) 収集済み英語名詞候補を展開（最長英語優先・融合境界の一般ローマ字復元・戻り目付与）
                    for (size_t hi = 0; hi < en_hit_cnt; ++hi) {
                        const EnHit& hit = en_hits[hi];
                        const uint32_t en_kid = hit.kid;
                        const size_t en_raw_len = hit.raw_len;
                        const size_t target_raw_end = raw_start + en_raw_len;
                        const EnDictEntry& en_ent = en_entries_[en_kid];

                        // (a) 英語語末子音が後続日本語と1かな単位へ融合したケースの構造救済
                        //     例: pythonno (n+n -> ん, o -> お), rustha (t+h+a -> てゃ)
                        //     ※ ハードコード助詞リストは使わず厳格ローマ字変換＋日本語 MARISA-trie で検証する
                        if (hit.end_char < 0) {
                            int split_c = pos;
                            while (split_c < n_chars &&
                                   static_cast<size_t>(align->meta[split_c].raw_end) <= target_raw_end) {
                                ++split_c;
                            }
                            if (split_c < n_chars &&
                                static_cast<size_t>(align->meta[split_c].raw_start) < target_raw_end &&
                                target_raw_end < static_cast<size_t>(align->meta[split_c].raw_end)) {
                                // 子音起点の融合のみ対象（builds|u のように CV 音節の母音だけを切り離す誤分割を防ぐ）
                                const char first_tail =
                                    static_cast<char>(align->raw_ascii[target_raw_end] >= 'A' &&
                                                              align->raw_ascii[target_raw_end] <= 'Z'
                                                          ? align->raw_ascii[target_raw_end] - 'A' + 'a'
                                                          : align->raw_ascii[target_raw_end]);
                                const bool starts_with_consonant =
                                    (first_tail >= 'a' && first_tail <= 'z') &&
                                    !(first_tail == 'a' || first_tail == 'i' || first_tail == 'u' ||
                                      first_tail == 'e' || first_tail == 'o');
                                if (starts_with_consonant) {
                                    for (int bridge_end = split_c + 1;
                                         bridge_end <= n_chars && bridge_end <= split_c + 3;
                                         ++bridge_end) {
                                        if (!align->isValidBoundary(static_cast<size_t>(bridge_end))) continue;
                                        const size_t bridge_raw_end = align->meta[bridge_end - 1].raw_end;
                                        if (bridge_raw_end <= target_raw_end + 1u ||
                                            bridge_raw_end - target_raw_end > 6u ||
                                            bridge_raw_end > align->raw_size) {
                                            continue;
                                        }
                                        char fused_raw_lo[8];
                                        const size_t flen = bridge_raw_end - target_raw_end;
                                        for (size_t fi = 0; fi < flen; ++fi) {
                                            const unsigned char fc =
                                                static_cast<unsigned char>(align->raw_ascii[target_raw_end + fi]);
                                            fused_raw_lo[fi] = (fc >= 'A' && fc <= 'Z')
                                                                   ? static_cast<char>(fc - 'A' + 'a')
                                                                   : static_cast<char>(fc);
                                        }
                                        char part_kana_buf[24];
                                        size_t part_kana_len = 0;
                                        if (!convertRomajiStrictToKanaFixed(
                                                std::string_view(fused_raw_lo, flen),
                                                part_kana_buf, sizeof(part_kana_buf), part_kana_len,
                                                /*allow_trailing_n=*/true)) {
                                            continue;
                                        }
                                        const std::string_view part_kana(part_kana_buf, part_kana_len);

                                        if (forced_boundaries) {
                                            bool cross = false;
                                            for (int fb : *forced_boundaries) {
                                                if (pos < fb && bridge_end > fb) { cross = true; break; }
                                            }
                                            if (cross) break;
                                        }

                                        // 復元かなを日本語 Trie で完全一致検索
                                        marisa::Agent& part_agent = ws.part_agent;
                                        part_agent.set_query(part_kana.data(), part_kana.size());
                                        if (!trie_.lookup(part_agent)) continue;

                                        const size_t part_kid = part_agent.key().id();
                                        const uint32_t pt_start = token_offsets_[part_kid];
                                        const uint32_t pt_end   = token_offsets_[part_kid + 1];

                                        const int en_mid_end = (bridge_end > pos + 1) ? (bridge_end - 1) : bridge_end;
                                        const bool fused_has_broken = align->hasRomajiBrokenInRange(
                                            static_cast<size_t>(pos), static_cast<size_t>(bridge_end));
                                        const bool fused_is_strong =
                                            (en_ent.tier == kEnDictTier1Safe || fused_has_broken || hit.has_upper);
                                        const int32_t fused_en_eff_cost =
                                            static_cast<int32_t>(en_ent.base_cost) +
                                            computeEnglishDictNodeAdjustment(
                                                en_ent.tier, /*is_full_span=*/false,
                                                fused_has_broken, hit.has_upper, cfg);

                                        int32_t best_c = kInfCost;
                                        int32_t best_p = -1;
                                        for (uint16_t bi = 0; bi < b_cnt; ++bi) {
                                            const int32_t p_idx = static_cast<int32_t>(b_start + bi);
                                            const BeamNode& prev = ws.arena[p_idx];
                                            const bool prev_is_en = (prev.flags & kBeamFlagEnglish) != 0u;
                                            const bool allow_chain =
                                                prev_is_en && (explicit_en_boundary ||
                                                               (fused_is_strong && (prev.flags & kBeamFlagEnStrong) != 0u));
                                            if (prev_is_en && !allow_chain) continue;
                                            const int32_t chain_pen =
                                                (prev_is_en && !explicit_en_boundary) ? cfg.english_compound_chain_penalty : 0;
                                            const int32_t c = prev.cum_cost +
                                                              getPosCost(prev.right_pos_id, kEnNounPosId) +
                                                              fused_en_eff_cost + chain_pen;
                                            if (c < best_c) { best_c = c; best_p = p_idx; }
                                        }
                                        if (best_p < 0 || ws.arena_size >= kMaxArenaNodes) break;

                                        const BeamNode& parent = ws.arena[best_p];
                                        const uint8_t en_depth = static_cast<uint8_t>(
                                            parent.depth < 254 ? parent.depth + 1 : 254);

                                        uint8_t fused_flags = kBeamFlagEnglish;
                                        if (fused_is_strong) {
                                            fused_flags = static_cast<uint8_t>(
                                                fused_flags | kBeamFlagEnStrong | kBeamFlagEnReturnBoundary);
                                        }
                                        BeamNode en_node{
                                            en_kid, best_p, best_c, {0, 0, 0},
                                            kEnNounPosId, static_cast<uint8_t>(pos),
                                            static_cast<uint8_t>(en_mid_end),
                                            en_depth, fused_flags,
                                            static_cast<uint8_t>(std::min<size_t>(en_raw_len, 255u)), 0
                                        };
                                        char surf_scratch[32];
                                        const std::string_view en_sv = resolveEnglishSurface(
                                            en_node, align, surf_scratch, sizeof(surf_scratch));
                                        const int32_t en_arena_idx = static_cast<int32_t>(ws.arena_size++);
#ifdef MOKZ_USE_KENLM_TRIE
                                        uint32_t w4 = 0u;
                                        HybridLMScore lm{};
                                        if (kenlm_trie_ != nullptr) {
                                            w4 = en_sv.empty()
                                                     ? static_cast<uint32_t>(kenlm_trie_->GetVocabulary().NotFound())
                                                     : static_cast<uint32_t>(kenlm_trie_->GetVocabulary().Index(
                                                           StringPiece(en_sv.data(), en_sv.size())));
                                            lm = evaluateKenLmTrieId(
                                                ws.lm_states[best_p], w4, en_depth, ws.lm_states[en_arena_idx]);
                                        } else {
                                            w4 = en_sv.empty() ? 1u : hashWord(en_sv);
                                            lm = evaluateHybrid4Gram(
                                                parent.w_hash[0], parent.w_hash[1], parent.w_hash[2], w4, en_depth);
                                        }
                                        en_node.w_hash[0] = parent.w_hash[1];
                                        en_node.w_hash[1] = parent.w_hash[2];
                                        en_node.w_hash[2] = w4;
                                        en_node.cum_cost = saturateAddInt32(en_node.cum_cost, lm.cost_adjustment);
                                        ws.arena[en_arena_idx] = en_node;
#else
                                        const uint32_t w4 = en_sv.empty() ? 1u : hashWord(en_sv);
                                        en_node.w_hash[0] = parent.w_hash[1];
                                        en_node.w_hash[1] = parent.w_hash[2];
                                        en_node.w_hash[2] = w4;
                                        const HybridLMScore lm = evaluateHybrid4Gram(
                                            parent.w_hash[0], parent.w_hash[1], parent.w_hash[2], w4, en_depth);
                                        en_node.cum_cost = saturateAddInt32(en_node.cum_cost, lm.cost_adjustment);
                                        ws.arena[en_arena_idx] = en_node;
#endif

                                        const uint8_t part_depth = static_cast<uint8_t>(
                                            en_depth < 254 ? en_depth + 1 : 254);
                                        uint32_t pushed = 0;
                                        const int part_chars = detail::countUtf8CharsStrict(part_kana);
                                        for (uint32_t ti = pt_start; ti < pt_end && pushed < 4; ++ti) {
                                            const WordToken& ptok = tokens_[ti];
                                            const bool is_func_pos = isAllowedAfterEnglishPos(ptok.left_pos_id);
                                            if (!is_func_pos && !fused_is_strong) continue;
                                            const std::string_view psurf(str_pool_ + ptok.string_offset);
                                            if (hasUnrequestedEmbeddedSymbol(psurf, part_kana, ptok.left_pos_id)) {
                                                continue;
                                            }
                                            const int32_t ppen = computeJapaneseNodePenalty(
                                                psurf, part_kana, part_chars, ptok.left_pos_id, ptok.cost, cfg);
                                            const int32_t non_part_pen =
                                                is_func_pos ? 0 : cfg.english_after_non_particle_penalty;
                                            const int32_t pc = en_node.cum_cost +
                                                               getPosCost(kEnNounPosId, ptok.left_pos_id) +
                                                               static_cast<int32_t>(ptok.cost) + ppen + non_part_pen;
                                            push_to_bucket(bridge_end, BeamNode{
                                                ti, en_arena_idx, pc, {0, 0, 0},
                                                ptok.right_pos_id, static_cast<uint8_t>(en_mid_end),
                                                static_cast<uint8_t>(bridge_end),
                                                part_depth, 0, 0, 0
                                            });
                                            ++pushed;
                                        }
                                        if (pushed > 0 && pos == 0 && bridge_end > en_pos0_max_end) {
                                            en_pos0_max_end = bridge_end;
                                        }
                                        break;
                                    }
                                }
                            }
                            continue;
                        }

                        // (b) クリーン境界に一致した英語名詞ノード
                        const int end_char = static_cast<int>(hit.end_char);
                        if (forced_boundaries) {
                            bool cross = false;
                            for (int fb : *forced_boundaries) {
                                if (pos < fb && end_char > fb) { cross = true; break; }
                            }
                            if (cross) continue;
                        }

                        const bool is_full_span      = (pos == 0 && end_char == n_chars);
                        const bool has_broken        = align->hasRomajiBrokenInRange(
                            static_cast<size_t>(pos), static_cast<size_t>(end_char));
                        const bool is_strict_subspan = (en_raw_len < max_clean_en_raw_len);
                        const bool is_strong_en =
                            (en_ent.tier == kEnDictTier1Safe || has_broken || hit.has_upper);

                        // Issue #22: Trie 途切れバックトラック戻り目判定
                        // - 最長クリーン一致英語名詞であり、後続に日本語があり、
                        //   後続側が英語名詞ではなく日本語辞書に成立する場合にのみ戻り目フラグを付与する
                        bool is_return_boundary = false;
                        if (!is_strict_subspan && is_strong_en && end_char < n_chars &&
                            target_raw_end < align->raw_size) {
                            const std::string_view rem_raw(
                                align->raw_ascii + target_raw_end, align->raw_size - target_raw_end);
                            const bool rem_is_en_noun =
                                lookupEnDictExactWithAgent(en_agent, rem_raw).found;
                            const bool next_is_broken =
                                (align->meta[end_char].flags & EnAlignmentView::kFlagRomajiBroken) != 0u;
                            if (!rem_is_en_noun && !next_is_broken) {
                                const std::string_view rem_yomi = yomi.substr(char_offsets[end_char]);
                                if (hasJapaneseDictPrefixWithAgent(ws.part_agent, rem_yomi)) {
                                    is_return_boundary = true;
                                }
                            }
                        }

                        const int32_t en_eff_cost =
                            static_cast<int32_t>(en_ent.base_cost) +
                            computeEnglishDictNodeAdjustment(
                                en_ent.tier, is_full_span, has_broken, hit.has_upper, cfg, is_strict_subspan);

                        int32_t best_c = kInfCost;
                        int32_t best_p = -1;
                        for (uint16_t bi = 0; bi < b_cnt; ++bi) {
                            const int32_t p_idx = static_cast<int32_t>(b_start + bi);
                            const BeamNode& prev = ws.arena[p_idx];
                            const bool prev_is_en = (prev.flags & kBeamFlagEnglish) != 0u;
                            const bool allow_en_chain =
                                prev_is_en && (explicit_en_boundary ||
                                               (is_strong_en && (prev.flags & kBeamFlagEnStrong) != 0u));
                            if (prev_is_en && !allow_en_chain) {
                                continue;
                            }
                            const int32_t chain_pen =
                                (prev_is_en && !explicit_en_boundary) ? cfg.english_compound_chain_penalty : 0;
                            const int32_t c = prev.cum_cost +
                                              getPosCost(prev.right_pos_id, kEnNounPosId) +
                                              en_eff_cost + chain_pen;
                            if (c < best_c) {
                                best_c = c;
                                best_p = p_idx;
                            }
                        }

                        if (best_p >= 0) {
                            uint8_t node_flags = kBeamFlagEnglish;
                            if (is_strong_en) node_flags = static_cast<uint8_t>(node_flags | kBeamFlagEnStrong);
                            if (is_return_boundary) node_flags = static_cast<uint8_t>(node_flags | kBeamFlagEnReturnBoundary);
                            if (is_strict_subspan) node_flags = static_cast<uint8_t>(node_flags | kBeamFlagEnSubspanSplit);

                            const uint8_t next_depth = static_cast<uint8_t>(
                                ws.arena[best_p].depth < 254 ? ws.arena[best_p].depth + 1 : 254);
                            push_to_bucket(end_char, BeamNode{
                                en_kid, best_p, best_c, {0, 0, 0},
                                kEnNounPosId, static_cast<uint8_t>(pos), static_cast<uint8_t>(end_char),
                                next_depth, node_flags,
                                static_cast<uint8_t>(std::min<size_t>(en_raw_len, 255u)), 0
                            });
                            if (pos == 0 && end_char > en_pos0_max_end) {
                                en_pos0_max_end = end_char;
                            }
                        }
                    }
                }
            }

            // --- [B2. OOV 限定 BIO Tagger 並列エッジ注入（名詞限定フィルタ＋en_dict 未カバー時のみ発動）] ---
            if (pos == 0 && can_use_bio && align->raw_size >= 4 && align->raw_size <= kBioTaggerMaxLen) {
                int first_oov_char = -1;
                for (int ci = 0; ci < n_chars; ++ci) {
                    const auto& m = align->meta[ci];
                    bool has_ident_sym = false;
                    for (size_t ri = m.raw_start; ri < m.raw_end && ri < align->raw_size; ++ri) {
                        if (align->raw_ascii[ri] == '_') { has_ident_sym = true; break; }
                    }
                    if ((m.flags & EnAlignmentView::kFlagRomajiBroken) != 0u || has_ident_sym) {
                        first_oov_char = ci;
                        break;
                    }
                }
                // 純日本語 (first_oov_char < 0) および en_dict カバー済み語 (en_pos0_max_end > first_oov_char) は
                // 推論関数自体を一切呼ばない（0回厳守）
                if (first_oov_char >= 0 && en_pos0_max_end <= first_oov_char) {
                    ++ws.bio_invoke_count;
                    const BioPrediction pred = bio_tagger_.predictBoundary(
                        ws.bio_ws, std::string_view(align->raw_ascii, align->raw_size),
                        cfg.bio_tagger_min_confidence);
                    if (pred.valid && pred.split_raw_offset >= 2 && pred.split_raw_offset < align->raw_size) {
                        const size_t k_raw = pred.split_raw_offset;
                        // Issue #22: BIO Tagger の予測英語スパンにも名詞限定フィルタを適用
                        char oov_lo[kBioTaggerMaxLen];
                        const size_t oov_len = std::min<size_t>(k_raw, sizeof(oov_lo));
                        bool oov_has_upper = false;
                        for (size_t ri = 0; ri < oov_len; ++ri) {
                            const unsigned char ch = static_cast<unsigned char>(align->raw_ascii[ri]);
                            if (ch >= 'A' && ch <= 'Z') {
                                oov_has_upper = true;
                                oov_lo[ri] = static_cast<char>(ch - 'A' + 'a');
                            } else {
                                oov_lo[ri] = static_cast<char>(ch);
                            }
                        }
                        const bool oov_allowed =
                            isAllowedEnglishNounCandidate(std::string_view(oov_lo, oov_len), 0u, oov_has_upper) ||
                            (oov_has_upper && oov_len >= 2u);
                        const std::string_view bio_rem_raw(
                            align->raw_ascii + k_raw, align->raw_size - k_raw);
                        const bool bio_rem_is_en =
                            use_en_dict && lookupEnDictExactWithAgent(en_agent, bio_rem_raw).found;

                        if (oov_allowed && !bio_rem_is_en) {
                            int end_char = 1;
                            while (end_char < n_chars &&
                                   static_cast<size_t>(align->meta[end_char - 1].raw_end) < k_raw) {
                                ++end_char;
                            }
                            while (end_char < n_chars &&
                                   !align->isValidBoundary(static_cast<size_t>(end_char)) &&
                                   static_cast<size_t>(align->meta[end_char - 1].raw_end) == k_raw) {
                                ++end_char;
                            }
                            if (end_char > 0 && end_char < n_chars &&
                                align->isValidBoundary(static_cast<size_t>(end_char)) &&
                                static_cast<size_t>(align->meta[end_char - 1].raw_end) == k_raw &&
                                !align->hasRomajiBrokenInRange(static_cast<size_t>(end_char), static_cast<size_t>(n_chars))) {
                                bool cross = false;
                                if (forced_boundaries) {
                                    for (int fb : *forced_boundaries) {
                                        if (0 < fb && end_char > fb) { cross = true; break; }
                                    }
                                }
                                if (!cross) {
                                    const bool bio_ret = hasJapaneseDictPrefixWithAgent(
                                        ws.part_agent, yomi.substr(char_offsets[end_char]));
                                    uint8_t bio_flags = static_cast<uint8_t>(
                                        kBeamFlagEnglish | kBeamFlagBioOov | kBeamFlagEnStrong);
                                    if (bio_ret) {
                                        bio_flags = static_cast<uint8_t>(bio_flags | kBeamFlagEnReturnBoundary);
                                    }
                                    const int32_t bio_cost =
                                        getPosCost(0, kEnNounPosId) + computeBioOovNodeCost(cfg);
                                    push_to_bucket(end_char, BeamNode{
                                        UINT32_MAX, 0, bio_cost, {0, 0, 0},
                                        kEnNounPosId, 0, static_cast<uint8_t>(end_char),
                                        1, bio_flags,
                                        static_cast<uint8_t>(std::min<size_t>(k_raw, 255u)), 0
                                    });
                                }
                            }
                        }
                    }
                }
            }

            // --- [C. 日本語 MARISA-Trie 探索（英語ノード注入有無にかかわらず常に全展開）] ---
            agent.set_query(prefix_ptr, prefix_len);
            bool matched_any = (dig_end > pos);
            while (trie_.common_prefix_search(agent)) {
                const size_t match_bytes = agent.key().length();
                int end_char = pos + 1;
                while (end_char <= n_chars && char_offsets[end_char] < char_offsets[pos] + match_bytes) {
                    ++end_char;
                }
                if (end_char > n_chars || char_offsets[end_char] != char_offsets[pos] + match_bytes) continue;
                if (forced_boundaries) {
                    bool cross = false;
                    for (int fb : *forced_boundaries) {
                        if (pos < fb && end_char > fb) { cross = true; break; }
                    }
                    if (cross) continue;
                }
                const size_t kid = agent.key().id();
                const uint32_t t_start = token_offsets_[kid];
                const uint32_t t_total = token_offsets_[kid + 1] - t_start;
                const std::string_view yomi_slice(prefix_ptr, match_bytes);
                const int char_len = end_char - pos;

                uint32_t accepted = 0;
                for (uint32_t ti = 0; ti < t_total && accepted < static_cast<uint32_t>(kMaxTokensPerSlice); ++ti) {
                    const uint32_t tok_idx = t_start + ti;
                    const WordToken& tok = tokens_[tok_idx];
                    const std::string_view surf(str_pool_ + tok.string_offset);
                    if (hasUnrequestedEmbeddedSymbol(surf, yomi_slice, tok.left_pos_id)) {
                        continue;
                    }
                    matched_any = true;
                    const bool is_alias_surname = isSecondarySurnameAlias(t_start, tok_idx, surf, tok.left_pos_id);
                    const int32_t alias_pen = is_alias_surname
                                                  ? computeSurnameNodePenalty(tok.left_pos_id, tok.cost, cfg, true)
                                                  : 0;
                    const int32_t tok_eff_cost =
                        static_cast<int32_t>(tok.cost) +
                        computeJapaneseNodePenalty(
                            surf, yomi_slice, char_len, tok.left_pos_id, tok.cost, cfg) +
                        alias_pen;
                    const bool allowed_after_en = isAllowedAfterEnglishPos(tok.left_pos_id);
                    const bool is_person_follower = isMozcPersonNameFollower(surf, tok.left_pos_id, cfg);
                    const bool is_counter_tok = isMozcCounterPos(tok.left_pos_id, cfg);
                    const int32_t counter_single_kanji_pen =
                        is_counter_tok ? computeSingleKanjiNodePenalty(surf, char_len, cfg) : 0;
                    const bool is_func_tok =
                        isProtectedHiraganaFunctionToken(surf, tok.left_pos_id, tok.cost, cfg);
                    const size_t max_parents = std::min<size_t>(
                        kMaxParentsPerToken,
                        std::max<size_t>(1u, is_func_tok ? cfg.func_token_max_parents
                                                         : cfg.normal_token_max_parents));

                    int32_t best_c[kMaxParentsPerToken];
                    int32_t best_p[kMaxParentsPerToken];
                    for (size_t pk = 0; pk < kMaxParentsPerToken; ++pk) {
                        best_c[pk] = kInfCost;
                        best_p[pk] = -1;
                    }
                    int32_t best_en_c = kInfCost, best_ja_c = kInfCost;
                    int32_t best_en_p = -1,       best_ja_p = -1;

                    for (uint16_t bi = 0; bi < b_cnt; ++bi) {
                        const int32_t p_idx = static_cast<int32_t>(b_start + bi);
                        const BeamNode& prev = ws.arena[p_idx];
                        const bool prev_is_en = (prev.flags & kBeamFlagEnglish) != 0u;
                        const bool prev_is_ret = (prev.flags & kBeamFlagEnReturnBoundary) != 0u;
                        if (prev_is_en && !allowed_after_en && !prev_is_ret) {
                            continue;
                        }
                        const int32_t pos_trans =
                            (prev_is_en && !allowed_after_en)
                                ? std::min(getPosCost(prev.right_pos_id, tok.left_pos_id),
                                           getPosCost(0, tok.left_pos_id))
                                : getPosCost(prev.right_pos_id, tok.left_pos_id);
                        const int32_t en_ret_pen =
                            (prev_is_en && !allowed_after_en) ? cfg.english_after_non_particle_penalty : 0;
                        const int32_t person_ctx_bonus =
                            (!prev_is_en && is_person_follower &&
                             isMozcPersonSurnamePos(prev.right_pos_id, cfg))
                                ? -cfg.surname_person_context_recovery
                                : 0;
                        const int32_t counter_ctx_bonus =
                            (!prev_is_en && counter_single_kanji_pen > 0 &&
                             isMozcNumeralPos(prev.right_pos_id, cfg))
                                ? -counter_single_kanji_pen
                                : 0;
                        const int32_t ctx_adj = saturateAddInt32(
                            saturateAddInt32(en_ret_pen, person_ctx_bonus), counter_ctx_bonus);
                        const int32_t c = saturateAddInt32(
                            prev.cum_cost,
                            saturateAddInt32(saturateAddInt32(pos_trans, tok_eff_cost), ctx_adj));
                        if (prev_is_en) {
                            if (c < best_en_c) { best_en_c = c; best_en_p = p_idx; }
                        } else {
                            if (c < best_ja_c) { best_ja_c = c; best_ja_p = p_idx; }
                        }
                        if (c < best_c[max_parents - 1u]) {
                            size_t ins = max_parents - 1u;
                            while (ins > 0u && c < best_c[ins - 1u]) {
                                best_c[ins] = best_c[ins - 1u];
                                best_p[ins] = best_p[ins - 1u];
                                --ins;
                            }
                            best_c[ins] = c;
                            best_p[ins] = p_idx;
                        }
                    }

                    auto push_ja_candidate = [&](int32_t p_idx, int32_t base_cost) {
                        if (p_idx < 0) return;
                        const uint8_t next_depth = static_cast<uint8_t>(
                            ws.arena[p_idx].depth < 254 ? ws.arena[p_idx].depth + 1 : 254);
                        push_to_bucket(end_char, BeamNode{
                            tok_idx, p_idx, base_cost, {0, 0, 0},
                            tok.right_pos_id, static_cast<uint8_t>(pos), static_cast<uint8_t>(end_char),
                            next_depth, 0, 0, 0
                        });
                    };

                    int32_t pushed_p[kMaxParentsPerToken];
                    size_t  pushed_cnt = 0;
                    if (best_p[0] >= 0) {
                        push_ja_candidate(best_p[0], best_c[0]);
                        pushed_p[pushed_cnt++] = best_p[0];
                    }
                    const bool allow_multi_parent =
                        is_func_tok
                            ? (accepted < cfg.func_token_parent_accepted_limit)
                            : (is_counter_tok
                                   ? (accepted < cfg.counter_token_parent_accepted_limit)
                                   : (accepted < cfg.normal_token_parent_accepted_limit));
                    if (allow_multi_parent && best_p[0] >= 0) {
                        for (size_t pk = 1u; pk < max_parents; ++pk) {
                            if (best_p[pk] < 0) continue;
                            const bool deep_lm_ctx =
                                is_func_tok && ws.arena[best_p[pk]].depth >= 2u && hasUnigramTable();
                            const int32_t pk_margin =
                                deep_lm_ctx ? cfg.func_token_deep_parent_margin : cfg.second_parent_margin;
                            if (best_c[pk] < saturateAddInt32(best_c[0], pk_margin)) {
                                push_ja_candidate(best_p[pk], best_c[pk]);
                                pushed_p[pushed_cnt++] = best_p[pk];
                            }
                        }
                    }
                    auto already_pushed = [&](int32_t p_idx) noexcept -> bool {
                        for (size_t pk = 0u; pk < pushed_cnt; ++pk) {
                            if (pushed_p[pk] == p_idx) return true;
                        }
                        return false;
                    };
                    // 英語親・日本語親の双方から助詞等へ伸びる並列競合パス（sudoで vs す度で）を対称に保存
                    if (accepted < cfg.normal_token_parent_accepted_limit && best_p[0] >= 0) {
                        const int32_t sym_cutoff = saturateAddInt32(best_c[0], kMarginCutoff);
                        if (best_en_p >= 0 && !already_pushed(best_en_p) && best_en_c < sym_cutoff) {
                            push_ja_candidate(best_en_p, best_en_c);
                        }
                        if (best_ja_p >= 0 && !already_pushed(best_ja_p) && best_ja_c < sym_cutoff) {
                            push_ja_candidate(best_ja_p, best_ja_c);
                        }
                    }
                    ++accepted;
                }
            }

            // --- [C2. 手動 TSV ユーザー辞書 (user_dict.tsv) ノード注入] ---
            if (user_dict != nullptr && user_dict->isValid()) {
                uint32_t ud_idx[kMaxUserDictMatchesPerPos];
                size_t   ud_bytes[kMaxUserDictMatchesPerPos];
                const size_t ud_cnt = user_dict->match_prefixes(
                    user_dict->ctx, std::string_view(prefix_ptr, prefix_len),
                    ud_idx, ud_bytes, kMaxUserDictMatchesPerPos);
                for (size_t ui = 0u; ui < ud_cnt; ++ui) {
                    const size_t match_bytes = ud_bytes[ui];
                    int end_char = pos + 1;
                    while (end_char <= n_chars && char_offsets[end_char] < char_offsets[pos] + match_bytes) {
                        ++end_char;
                    }
                    if (end_char > n_chars || char_offsets[end_char] != char_offsets[pos] + match_bytes) {
                        continue;
                    }
                    if (forced_boundaries) {
                        bool cross = false;
                        for (int fb : *forced_boundaries) {
                            if (pos < fb && end_char > fb) { cross = true; break; }
                        }
                        if (cross) continue;
                    }
                    const UserDictNode un = user_dict->get_node(user_dict->ctx, ud_idx[ui]);
                    if (un.surface.empty()) continue;
                    matched_any = true;

                    int32_t best_c = kInfCost;
                    int32_t best_p = -1;
                    for (uint16_t bi = 0; bi < b_cnt; ++bi) {
                        const int32_t p_idx = static_cast<int32_t>(b_start + bi);
                        const BeamNode& prev = ws.arena[p_idx];
                        const bool prev_is_en  = (prev.flags & kBeamFlagEnglish) != 0u;
                        const bool prev_is_ret = (prev.flags & kBeamFlagEnReturnBoundary) != 0u;
                        if (prev_is_en && !prev_is_ret) continue;
                        const int32_t pos_trans = prev_is_en
                                                      ? std::min(getPosCost(prev.right_pos_id, un.left_pos_id),
                                                                 getPosCost(0, un.left_pos_id))
                                                      : getPosCost(prev.right_pos_id, un.left_pos_id);
                        const int32_t en_ret_pen =
                            prev_is_en ? cfg.english_after_non_particle_penalty : 0;
                        const int32_t c = saturateAddInt32(
                            prev.cum_cost,
                            saturateAddInt32(saturateAddInt32(pos_trans, static_cast<int32_t>(un.cost)),
                                             en_ret_pen));
                        if (c < best_c) {
                            best_c = c;
                            best_p = p_idx;
                        }
                    }
                    if (best_p >= 0) {
                        const uint8_t next_depth = static_cast<uint8_t>(
                            ws.arena[best_p].depth < 254 ? ws.arena[best_p].depth + 1 : 254);
                        push_to_bucket(end_char, BeamNode{
                            ud_idx[ui], best_p, best_c, {0, 0, 0},
                            un.right_pos_id, static_cast<uint8_t>(pos), static_cast<uint8_t>(end_char),
                            next_depth, kBeamFlagUserDict, 0, 0
                        });
                    }
                }
            }

            // OOV フォールバック (未知文字でも探索が途切れない保証)
            if (!matched_any && bucket_sz[pos + 1] == 0) {
                int32_t p_idx = -1;
                for (uint16_t bi = 0; bi < b_cnt; ++bi) {
                    const int32_t cand_p = static_cast<int32_t>(b_start + bi);
                    if ((ws.arena[cand_p].flags & kBeamFlagEnglish) == 0u) {
                        p_idx = cand_p;
                        break;
                    }
                }
                if (p_idx < 0 && b_cnt > 0) {
                    const std::string_view ch_sv(
                        yomi.data() + char_offsets[pos],
                        char_offsets[pos + 1] - char_offsets[pos]);
                    if (ch_sv == "。" || ch_sv == "、" || ch_sv == "." || ch_sv == ",") {
                        p_idx = static_cast<int32_t>(b_start);
                    }
                }
                if (p_idx >= 0) {
                    const uint8_t next_depth = static_cast<uint8_t>(
                        ws.arena[p_idx].depth < 254 ? ws.arena[p_idx].depth + 1 : 254);
                    bucket_sz[pos + 1] = 1;
                    ws.buckets[pos + 1][0] = BeamNode{
                        UINT32_MAX, p_idx, ws.arena[p_idx].cum_cost + cfg.oov_fallback_cost, {0, 0, 0},
                        0, static_cast<uint8_t>(pos), static_cast<uint8_t>(pos + 1),
                        next_depth, 0, 0, 0
                    };
                }
            }
        }

        // 最終文字位置 (n_chars) のビーム確定
        if (bucket_sz[n_chars] > 0) {
            finalizePositionBeam(ws, ws.buckets[n_chars], bucket_sz[n_chars], n_chars,
                                 active_start[n_chars], active_count[n_chars],
                                 active_align, user_dict);
        }

        // 4. EOS 連接評価 ＆ Top-N 文字列パス復元 (重複表記排除つき)
        const uint16_t f_start = active_start[n_chars];
        const uint16_t f_cnt   = active_count[n_chars];
        if (f_cnt == 0) return;

        struct ScoredPath {
            int32_t total_cost;
            int32_t node_idx;
        };
        ScoredPath finals[kBeamWidth];
        for (uint16_t i = 0; i < f_cnt; ++i) {
            const int32_t idx = static_cast<int32_t>(f_start + i);
            const int32_t eos_cost = getPosCost(ws.arena[idx].right_pos_id, 0);
            finals[i] = {saturateAddInt32(ws.arena[idx].cum_cost, eos_cost), idx};
        }
        std::sort(finals, finals + f_cnt, [](const ScoredPath& a, const ScoredPath& b) {
            return a.total_cost < b.total_cost;
        });

        const bool input_has_broken =
            (has_valid_align && align->hasRomajiBrokenInRange(0, static_cast<size_t>(n_chars)));

        std::unordered_set<std::string> seen_candidates;
        seen_candidates.reserve(top_n * 2);
        int32_t node_chain[kMaxChars];
        char en_scratch[32];
        for (uint16_t i = 0; i < f_cnt && out_candidates.size() < top_n; ++i) {
            int p_len = 0;
            int32_t cur = finals[i].node_idx;
            while (cur > 0 && p_len < static_cast<int>(kMaxChars)) {
                node_chain[p_len++] = cur;
                cur = ws.arena[cur].prev_node_idx;
            }
            std::string candidate;
            candidate.reserve(yomi.size() * 2);
            for (int k = p_len - 1; k >= 0; --k) {
                const BeamNode& n = ws.arena[node_chain[k]];
                if ((n.flags & kBeamFlagEnglish) != 0u) {
                    const std::string_view en_sv =
                        resolveEnglishSurface(n, align, en_scratch, sizeof(en_scratch));
                    candidate.append(en_sv);
                } else if ((n.flags & kBeamFlagUserDict) != 0u && user_dict != nullptr && user_dict->isValid()) {
                    candidate.append(user_dict->get_node(user_dict->ctx, n.token_idx).surface);
                } else if (n.token_idx == UINT32_MAX) {
                    candidate.append(yomi.substr(
                        char_offsets[n.start_char],
                        char_offsets[n.end_char] - char_offsets[n.start_char]));
                } else {
                    candidate.append(str_pool_ + tokens_[n.token_idx].string_offset);
                }
            }
            if (seen_candidates.insert(candidate).second) {
                const size_t cand_idx = out_candidates.size();
                if (cand_idx < kMaxRankCandidates) {
                    Stage1CandidateFeatures& feat = ws.cand_features[cand_idx];
                    feat.clear();

                    float word_cost_sum = 0.0f;
                    float word_cost_max = -1e9f;
                    float pos_cost_sum  = 0.0f;
                    float pos_cost_max  = -1e9f;
                    float lm_cost_sum   = 0.0f;
                    float lm_lp_sum     = 0.0f;
                    float lm_lp_min     = 0.0f;
                    int   oov_cnt       = 0;
                    int   short_pen_cnt = 0;
                    int   lm_cnt[5]     = {0, 0, 0, 0, 0};
                    int   min_lm_ord    = 4;
                    int   en_cnt        = 0;
                    int   en_t1_cnt     = 0;
                    int   en_t2_cnt     = 0;
                    int   bio_cnt       = 0;
                    int   en_char_cnt       = 0;
                    int32_t cand_node_pen               = 0;
                    int32_t prev_kana_arabic_pen        = 0;
                    bool    covers_broken               = false;
                    bool    single_tok_is_alias_surname = false;
                    uint16_t prev_rid                   = 0;

                    for (int k = p_len - 1; k >= 0; --k) {
                        const BeamNode& bn   = ws.arena[node_chain[k]];
                        const BeamNode& prev = ws.arena[bn.prev_node_idx >= 0 ? bn.prev_node_idx : 0];
                        const int char_len   = static_cast<int>(bn.end_char) - static_cast<int>(bn.start_char);
                        const bool is_en     = (bn.flags & kBeamFlagEnglish) != 0u;
                        const bool is_bio    = (bn.flags & kBeamFlagBioOov) != 0u;

                        float wcost   = 0.0f;
                        uint16_t lid  = 0;
                        if (is_en) {
                            prev_kana_arabic_pen = 0;
                            ++en_cnt;
                            en_char_cnt += char_len;
                            lid = kEnNounPosId;
                            if (is_bio) {
                                ++bio_cnt;
                                wcost = static_cast<float>(computeBioOovNodeCost(cfg));
                                cand_node_pen += cfg.bio_oov_node_penalty;
                            } else if (en_hdr_ != nullptr && bn.token_idx < en_hdr_->entry_count) {
                                const EnDictEntry& e = en_entries_[bn.token_idx];
                                const bool is_full = (bn.start_char == 0 && bn.end_char == static_cast<uint8_t>(n_chars));
                                const bool has_brk = has_valid_align &&
                                    align->hasRomajiBrokenInRange(static_cast<size_t>(bn.start_char),
                                                                  static_cast<size_t>(bn.end_char));
                                const bool has_up = has_valid_align &&
                                    align->hasUppercaseInRange(static_cast<size_t>(bn.start_char),
                                                               static_cast<size_t>(bn.end_char));
                                const bool is_subspan = (bn.flags & kBeamFlagEnSubspanSplit) != 0u;
                                const int32_t en_adj = computeEnglishDictNodeAdjustment(
                                    e.tier, is_full, has_brk, has_up, cfg, is_subspan);
                                wcost = static_cast<float>(static_cast<int32_t>(e.base_cost) + en_adj);
                                // RerankerV2 は S1F_EN_TIER2_COUNT / 左文脈特徴量を自前で評価するため、
                                // V2 補正用 cand_node_pen には英語基本ペナルティ＋途中分割ペナルティのみを積む
                                if (en_adj > 0) {
                                    cand_node_pen += std::min(en_adj, cfg.english_dict_base_penalty);
                                }
                                if (is_subspan) {
                                    cand_node_pen += cfg.english_subspan_split_penalty;
                                }
                                if (e.tier == kEnDictTier1Safe) ++en_t1_cnt;
                                else if (e.tier == kEnDictTier2Ambiguous) ++en_t2_cnt;
                            } else {
                                wcost = static_cast<float>(computeBioOovNodeCost(cfg));
                                cand_node_pen += cfg.bio_oov_node_penalty;
                            }
                            if (has_valid_align &&
                                align->hasRomajiBrokenInRange(static_cast<size_t>(bn.start_char),
                                                              static_cast<size_t>(bn.end_char))) {
                                covers_broken = true;
                            }
                        } else if ((bn.flags & kBeamFlagUserDict) != 0u && user_dict != nullptr && user_dict->isValid()) {
                            prev_kana_arabic_pen = 0;
                            const UserDictNode un = user_dict->get_node(user_dict->ctx, bn.token_idx);
                            lid   = un.left_pos_id;
                            wcost = static_cast<float>(un.cost);
                        } else if (bn.token_idx == UINT32_MAX) {
                            prev_kana_arabic_pen = 0;
                            lid = bn.right_pos_id;
                            if (bn.right_pos_id == 2044) {
                                wcost = static_cast<float>(computeTypedDigitNodeCost(char_len, cfg));
                            } else {
                                ++oov_cnt;
                                wcost = static_cast<float>(cfg.oov_fallback_cost);
                            }
                        } else {
                            const WordToken& tok = tokens_[bn.token_idx];
                            lid = tok.left_pos_id;
                            const std::string_view surf(str_pool_ + tok.string_offset);
                            const std::string_view node_yomi = yomi.substr(
                                char_offsets[bn.start_char],
                                char_offsets[bn.end_char] - char_offsets[bn.start_char]);
                            const bool is_alias_surname = isSecondarySurnameAliasForYomi(
                                ws.part_agent, node_yomi, bn.token_idx, surf, tok.left_pos_id);
                            if (p_len == 1) {
                                single_tok_is_alias_surname = is_alias_surname;
                            }
                            int32_t node_pen = computeJapaneseNodePenalty(
                                surf, node_yomi, char_len, tok.left_pos_id, tok.cost, cfg);
                            if (is_alias_surname) {
                                node_pen += computeSurnameNodePenalty(tok.left_pos_id, tok.cost, cfg, true);
                            }
                            const int32_t counter_recovery =
                                computeCounterSingleKanjiRecovery(prev_rid, surf, char_len, lid, cfg);
                            if (counter_recovery > 0) {
                                node_pen = std::max<int32_t>(0, node_pen - counter_recovery);
                            }
                            wcost = static_cast<float>(static_cast<int32_t>(tok.cost) + node_pen);
                            if (node_pen > 0) {
                                ++short_pen_cnt;
                            }
                            // Issue #38: Stage 1 特徴量へ既に反映済みの通常短単語・回復済み助数詞ペナルティは
                            // RerankerV2 向け cand_node_penalties へ二重計上しない
                            const int32_t v2_guard_pen = computeRerankerV2JapaneseGuardPenalty(
                                prev_rid, surf, node_yomi, char_len, lid, tok.cost, cfg, is_alias_surname);
                            if (v2_guard_pen > 0) {
                                cand_node_pen += v2_guard_pen;
                            }
                            if (isMozcPersonSurnamePos(prev_rid, cfg) && isMozcPersonNameFollower(surf, lid, cfg)) {
                                cand_node_pen = std::max<int32_t>(0, cand_node_pen - cfg.surname_person_context_recovery);
                            }
                            // v2.3.1: 助数詞直前のかな由来アラビア数字（例: 2個）への gpen=4200 を免除
                            if (prev_kana_arabic_pen > 0 && isMozcCounterPos(lid, cfg)) {
                                cand_node_pen = std::max<int32_t>(0, cand_node_pen - prev_kana_arabic_pen);
                            }
                            prev_kana_arabic_pen =
                                (isPureArabicDigits(surf) && !isPureArabicDigits(node_yomi) && v2_guard_pen > 0)
                                    ? v2_guard_pen
                                    : 0;
                        }

                        const float pcost = static_cast<float>(getPosCost(prev_rid, lid));
                        word_cost_sum += wcost;
                        if (wcost > word_cost_max) word_cost_max = wcost;
                        pos_cost_sum += pcost;
                        if (pcost > pos_cost_max) pos_cost_max = pcost;
                        prev_rid = bn.right_pos_id;

                        const int32_t prev_arena_idx = bn.prev_node_idx >= 0 ? bn.prev_node_idx : 0;
#ifdef MOKZ_USE_KENLM_TRIE
                        HybridLMScore lm{};
                        if (kenlm_trie_ != nullptr) {
                            lm::ngram::State tmp_state;
                            lm = evaluateKenLmTrieId(ws.lm_states[prev_arena_idx], bn.w_hash[2], bn.depth, tmp_state);
                        } else {
                            lm = evaluateHybrid4Gram(
                                prev.w_hash[0], prev.w_hash[1], prev.w_hash[2], bn.w_hash[2], bn.depth);
                        }
#else
                        (void)prev_arena_idx;
                        const HybridLMScore lm = evaluateHybrid4Gram(
                            prev.w_hash[0], prev.w_hash[1], prev.w_hash[2], bn.w_hash[2], bn.depth);
#endif
                        const int ord = (lm.matched_order <= 4) ? static_cast<int>(lm.matched_order) : 4;
                        ++lm_cnt[ord];
                        if (ord < min_lm_ord) min_lm_ord = ord;
                        lm_cost_sum += static_cast<float>(lm.cost_adjustment);
                        lm_lp_sum   += lm.log_prob;
                        if (k == p_len - 1 || lm.log_prob < lm_lp_min) lm_lp_min = lm.log_prob;
                    }

                    const float eos_pcost = static_cast<float>(getPosCost(prev_rid, 0));
                    pos_cost_sum += eos_pcost;
                    if (eos_pcost > pos_cost_max) pos_cost_max = eos_pcost;

                    const float segs_f = static_cast<float>(p_len > 0 ? p_len : 1);
                    const float pos_edges_f = static_cast<float>(p_len + 1);

                    // 表面文字列の文字種分布・文字種遷移数
                    int surf_chars = 0, kanji_c = 0, hira_c = 0, kata_c = 0, ascii_c = 0, sw_cnt = 0;
                    uint8_t prev_sc = 0;
                    for (size_t sp = 0; sp < candidate.size();) {
                        const uint32_t cp = detail::decodeUtf8Strict(candidate, sp);
                        const uint8_t sc  = classifyUnicodeScript(cp);
                        ++surf_chars;
                        if (sc == 1) ++ascii_c;
                        else if (sc == 2) ++kanji_c;
                        else if (sc == 3) ++hira_c;
                        else if (sc == 4) ++kata_c;
                        if (prev_sc != 0 && sc != prev_sc) ++sw_cnt;
                        prev_sc = sc;
                    }
                    const float surf_f = static_cast<float>(surf_chars > 0 ? surf_chars : 1);

                    const bool full_en = (p_len == 1 && (ws.arena[node_chain[0]].flags & kBeamFlagEnglish) != 0u &&
                                          ws.arena[node_chain[0]].start_char == 0 &&
                                          ws.arena[node_chain[0]].end_char == static_cast<uint8_t>(n_chars));

                    feat.v[S1F_STAGE1_TOTAL_COST]       = static_cast<float>(finals[i].total_cost);
                    feat.v[S1F_STAGE1_RANK]             = static_cast<float>(cand_idx);
                    feat.v[S1F_WORD_COST_SUM]           = word_cost_sum;
                    feat.v[S1F_WORD_COST_MAX]           = (p_len > 0) ? word_cost_max : 0.0f;
                    feat.v[S1F_WORD_COST_MEAN]          = word_cost_sum / segs_f;
                    feat.v[S1F_POS_COST_SUM]            = pos_cost_sum;
                    feat.v[S1F_POS_COST_MAX]            = pos_cost_max;
                    feat.v[S1F_POS_COST_MEAN]           = pos_cost_sum / pos_edges_f;
                    feat.v[S1F_EOS_POS_COST]            = eos_pcost;
                    feat.v[S1F_LM_COST_SUM]             = lm_cost_sum;
                    feat.v[S1F_LM_LOGPROB_MEAN]         = lm_lp_sum / segs_f;
                    feat.v[S1F_LM_LOGPROB_MIN]          = (p_len > 0) ? lm_lp_min : 0.0f;
                    feat.v[S1F_NUM_SEGMENTS]            = static_cast<float>(p_len);
                    feat.v[S1F_NUM_CHARS]               = static_cast<float>(surf_chars);
                    feat.v[S1F_YOMI_CHARS]              = static_cast<float>(n_chars);
                    feat.v[S1F_AVG_SEG_LEN]             = static_cast<float>(n_chars) / segs_f;
                    feat.v[S1F_OOV_COUNT]               = static_cast<float>(oov_cnt);
                    feat.v[S1F_SHORT_PENALTY_COUNT]     = static_cast<float>(short_pen_cnt);
                    feat.v[S1F_LM_4G_COUNT]             = static_cast<float>(lm_cnt[4]);
                    feat.v[S1F_LM_3G_COUNT]             = static_cast<float>(lm_cnt[3]);
                    feat.v[S1F_LM_2G_COUNT]             = static_cast<float>(lm_cnt[2]);
                    feat.v[S1F_LM_1G_COUNT]             = static_cast<float>(lm_cnt[1]);
                    feat.v[S1F_LM_UNK_COUNT]            = static_cast<float>(lm_cnt[0]);
                    feat.v[S1F_LM_4G_RATE]              = static_cast<float>(lm_cnt[4]) / segs_f;
                    feat.v[S1F_LM_3G_RATE]              = static_cast<float>(lm_cnt[3]) / segs_f;
                    feat.v[S1F_LM_2G_RATE]              = static_cast<float>(lm_cnt[2]) / segs_f;
                    feat.v[S1F_LM_1G_RATE]              = static_cast<float>(lm_cnt[1]) / segs_f;
                    feat.v[S1F_LM_UNK_RATE]             = static_cast<float>(lm_cnt[0]) / segs_f;
                    feat.v[S1F_MIN_LM_ORDER]            = static_cast<float>(p_len > 0 ? min_lm_ord : 0);
                    feat.v[S1F_EN_NODE_COUNT]           = static_cast<float>(en_cnt);
                    feat.v[S1F_EN_TIER1_COUNT]          = static_cast<float>(en_t1_cnt);
                    feat.v[S1F_EN_TIER2_COUNT]          = static_cast<float>(en_t2_cnt);
                    feat.v[S1F_BIO_OOV_COUNT]           = static_cast<float>(bio_cnt);
                    feat.v[S1F_SCRIPT_SWITCH_COUNT]     = static_cast<float>(sw_cnt);
                    feat.v[S1F_COVERS_ROMAJI_BROKEN]    = covers_broken ? 1.0f : 0.0f;
                    feat.v[S1F_INPUT_HAS_ROMAJI_BROKEN] = input_has_broken ? 1.0f : 0.0f;
                    feat.v[S1F_FULL_SPAN_EN_EXACT]      = full_en ? 1.0f : 0.0f;
                    feat.v[S1F_EN_CHAR_RATIO]           = static_cast<float>(en_char_cnt) / static_cast<float>(n_chars);
                    feat.v[S1F_KANJI_RATIO]             = static_cast<float>(kanji_c) / surf_f;
                    feat.v[S1F_HIRA_RATIO]              = static_cast<float>(hira_c) / surf_f;
                    feat.v[S1F_KATA_RATIO]              = static_cast<float>(kata_c) / surf_f;
                    feat.v[S1F_ASCII_RATIO]             = static_cast<float>(ascii_c) / surf_f;
                    // v2.4.0 / v2.5.0: 単独フルスパン名字（POS 1923 および重複別 POS 1924/1920 の
                    // is_alias_surname、例: たなか->田中）への後段二重減算を免除
                    // （Stage 1 特徴量 S1F_STAGE1_TOTAL_COST には surname_base_penalty が既に反映済み）
                    if (p_len == 1) {
                        const BeamNode& bn0 = ws.arena[node_chain[0]];
                        if ((bn0.flags & (kBeamFlagEnglish | kBeamFlagUserDict)) == 0u &&
                            bn0.token_idx != UINT32_MAX &&
                            (isMozcPersonSurnamePos(tokens_[bn0.token_idx].left_pos_id, cfg) ||
                             single_tok_is_alias_surname) &&
                            cand_node_pen >= cfg.surname_base_penalty) {
                            cand_node_pen -= cfg.surname_base_penalty;
                        }
                    }
                    ws.cand_node_penalties[cand_idx]    = cand_node_pen;
                    ws.cand_feature_count = cand_idx + 1;
                }

                out_candidates.push_back(std::move(candidate));
                if (out_costs) out_costs->push_back(finals[i].total_cost);
                if (out_segments) {
                    std::vector<WordSegment> segs;
                    segs.reserve(static_cast<size_t>(p_len));
                    for (int k = p_len - 1; k >= 0; --k) {
                        const BeamNode& bn = ws.arena[node_chain[k]];
                        WordSegment seg;
                        seg.start_char  = bn.start_char;
                        seg.char_length = bn.end_char - bn.start_char;
                        seg.flags       = bn.flags;
                        seg.yomi = std::string(yomi.substr(
                            char_offsets[bn.start_char],
                            char_offsets[bn.end_char] - char_offsets[bn.start_char]));
                        if ((bn.flags & kBeamFlagEnglish) != 0u) {
                            const std::string_view en_sv =
                                resolveEnglishSurface(bn, align, en_scratch, sizeof(en_scratch));
                            seg.surface      = std::string(en_sv);
                            seg.left_pos_id  = kEnNounPosId;
                            seg.right_pos_id = kEnNounPosId;
                            seg.cost         = ((bn.flags & kBeamFlagBioOov) == 0u &&
                                                en_hdr_ != nullptr && bn.token_idx < en_hdr_->entry_count)
                                                   ? (static_cast<int32_t>(en_entries_[bn.token_idx].base_cost) +
                                                      cfg.english_dict_base_penalty)
                                                   : computeBioOovNodeCost(cfg);
                        } else if ((bn.flags & kBeamFlagUserDict) != 0u && user_dict != nullptr && user_dict->isValid()) {
                            const UserDictNode un = user_dict->get_node(user_dict->ctx, bn.token_idx);
                            seg.surface      = std::string(un.surface);
                            seg.left_pos_id  = un.left_pos_id;
                            seg.right_pos_id = un.right_pos_id;
                            seg.cost         = un.cost;
                        } else if (bn.token_idx == UINT32_MAX) {
                            seg.surface      = seg.yomi;
                            seg.left_pos_id  = bn.right_pos_id;
                            seg.right_pos_id = bn.right_pos_id;
                            seg.cost         = (bn.right_pos_id == 2044)
                                                   ? computeTypedDigitNodeCost(seg.char_length, cfg)
                                                   : cfg.oov_fallback_cost;
                        } else {
                            const WordToken& tok = tokens_[bn.token_idx];
                            seg.surface      = std::string(str_pool_ + tok.string_offset);
                            seg.left_pos_id  = tok.left_pos_id;
                            seg.right_pos_id = tok.right_pos_id;
                            seg.cost         = tok.cost;
                        }
                        segs.push_back(std::move(seg));
                    }
                    out_segments->push_back(std::move(segs));
                }
            }
        }

        // グループ内コスト相対特徴量（cost_diff_from_best / cost_zscore）を確定
        if (ws.cand_feature_count > 0) {
            float best_cost = ws.cand_features[0].v[S1F_STAGE1_TOTAL_COST];
            float sum_cost  = 0.0f;
            for (size_t ci = 0; ci < ws.cand_feature_count; ++ci) {
                const float c = ws.cand_features[ci].v[S1F_STAGE1_TOTAL_COST];
                if (c < best_cost) best_cost = c;
                sum_cost += c;
            }
            const float mean_cost = sum_cost / static_cast<float>(ws.cand_feature_count);
            float var_sum = 0.0f;
            for (size_t ci = 0; ci < ws.cand_feature_count; ++ci) {
                const float d = ws.cand_features[ci].v[S1F_STAGE1_TOTAL_COST] - mean_cost;
                var_sum += d * d;
            }
            const float std_cost = std::sqrt(var_sum / static_cast<float>(ws.cand_feature_count));
            for (size_t ci = 0; ci < ws.cand_feature_count; ++ci) {
                const float c = ws.cand_features[ci].v[S1F_STAGE1_TOTAL_COST];
                ws.cand_features[ci].v[S1F_COST_DIFF_FROM_BEST] = c - best_cost;
                ws.cand_features[ci].v[S1F_COST_ZSCORE]         = (c - mean_cost) / (std_cost + 1.0f);
            }
        }
    }

    // 後方互換オーバーロード（ヒープ上に一時ワークスペースを確保して実行）
    void decodeTopN(
        std::string_view yomi,
        size_t top_n,
        std::vector<std::string>& out_candidates,
        std::vector<int32_t>* out_costs = nullptr,
        const std::vector<int>* forced_boundaries = nullptr,
        std::vector<std::vector<WordSegment>>* out_segments = nullptr,
        const EnAlignmentView* align = nullptr
    ) const {
        auto ws = std::make_unique<Stage1Workspace>();
        decodeTopN(*ws, yomi, top_n, out_candidates, out_costs, forced_boundaries, out_segments, align);
    }

    inline void decodeTopNSegments(
        Stage1Workspace& ws,
        std::string_view yomi,
        size_t top_n,
        std::vector<std::vector<WordSegment>>& out_segments_list,
        const std::vector<int>* forced_boundaries = nullptr
    ) const {
        std::vector<std::string> dummy_cands;
        decodeTopN(ws, yomi, top_n, dummy_cands, nullptr, forced_boundaries, &out_segments_list);
    }

    inline void decodeTopN(
        Stage1Workspace& ws,
        std::string_view yomi,
        size_t top_n,
        std::vector<std::string>& out_candidates,
        std::vector<int32_t>& out_costs
    ) const {
        decodeTopN(ws, yomi, top_n, out_candidates, &out_costs);
    }

    // Issue #20 / #21: ゼロヒープ・固定長ワークスペースで MARISA-Trie 完全一致の上位表記を返す
    size_t exactLookupTokensFixed(
        Stage1Workspace& ws,
        std::string_view yomi,
        std::string_view* out_surfaces,
        size_t max_out,
        NodePenaltyOptions penalty_opts = kNormalNodePenaltyOptions
    ) const noexcept {
        if (yomi.empty() || !isInitialized() || out_surfaces == nullptr || max_out == 0) {
            return 0;
        }
        try {
            marisa::Agent& agent = ws.ja_agent;
            agent.set_query(yomi.data(), yomi.size());
            if (!trie_.lookup(agent)) return 0;

            const size_t kid = agent.key().id();
            const uint32_t t_start = token_offsets_[kid];
            const uint32_t t_end   = token_offsets_[kid + 1];
            if (t_end <= t_start) return 0;

            const int yomi_chars = detail::countUtf8CharsStrict(yomi);
            const auto& cfg = kDefaultNodeScoringConfig;
            size_t ref_cnt = 0;
            for (uint32_t ti = t_start; ti < t_end && ref_cnt < Stage1Workspace::kMaxExactRefs; ++ti) {
                const WordToken& tok = tokens_[ti];
                const char* surf = str_pool_ + tok.string_offset;
                if (!surf || !*surf) continue;
                const std::string_view sv(surf);
                if (hasUnrequestedEmbeddedSymbol(sv, yomi, tok.left_pos_id)) continue;
                const int32_t alias_pen =
                    (penalty_opts.penalize_surname && isSecondarySurnameAlias(t_start, ti, sv, tok.left_pos_id))
                        ? computeSurnameNodePenalty(tok.left_pos_id, tok.cost, cfg, true)
                        : 0;
                const int32_t eff_cost = static_cast<int32_t>(tok.cost) +
                                         computeJapaneseNodePenalty(
                                             sv, yomi, yomi_chars, tok.left_pos_id, tok.cost, cfg, penalty_opts) +
                                         alias_pen;
                ws.exact_tok_buf[ref_cnt++] = {ti, eff_cost};
            }
            if (ref_cnt == 0) return 0;

            // 統一ペナルティ反映後の実効コスト昇順（安定化のため同コストは tok_idx 昇順）
            std::sort(ws.exact_tok_buf, ws.exact_tok_buf + ref_cnt,
                      [](const Stage1Workspace::ExactTokRef& a, const Stage1Workspace::ExactTokRef& b) noexcept {
                          if (a.eff_cost != b.eff_cost) return a.eff_cost < b.eff_cost;
                          return a.tok_idx < b.tok_idx;
                      });

            size_t out_cnt = 0;
            for (size_t i = 0; i < ref_cnt && out_cnt < max_out; ++i) {
                const WordToken& tok = tokens_[ws.exact_tok_buf[i].tok_idx];
                const std::string_view sv(str_pool_ + tok.string_offset);
                if (sv.empty()) continue;
                bool dup = false;
                for (size_t j = 0; j < out_cnt; ++j) {
                    if (out_surfaces[j] == sv) { dup = true; break; }
                }
                if (!dup) {
                    out_surfaces[out_cnt++] = sv;
                }
            }
            return out_cnt;
        } catch (...) {
            return 0;
        }
    }

    // Issue #20: 英語ノード注入を抑止し、MARISA-Trie + KenLM のみでゼロヒープ日本語 Top-N 候補を生成する。
    // 戻り値の string_view は ws.fallback_text_buf 内部を指す（次回同ワークスペース使用まで有効）。
    size_t decodeTopNJapaneseFixed(
        Stage1Workspace& ws,
        std::string_view yomi,
        size_t max_out,
        std::string_view* out_views
    ) const noexcept {
        if (yomi.empty() || !isInitialized() || out_views == nullptr || max_out == 0) {
            return 0;
        }
        try {
            int n_chars = 0;
            for (size_t i = 0; i < yomi.size() && n_chars < static_cast<int>(kMaxChars);) {
                ws.fallback_char_offsets[n_chars++] = i;
                const size_t step = detail::stepUtf8Strict(yomi, i).bytes;
                if (step == 0u) break;
                i += step;
            }
            ws.fallback_char_offsets[n_chars] = yomi.size();
            if (n_chars == 0) return 0;

            ws.arena_size = 0;
            std::memset(ws.fallback_active_start, 0, static_cast<size_t>(n_chars + 1) * sizeof(uint16_t));
            std::memset(ws.fallback_active_count, 0, static_cast<size_t>(n_chars + 1) * sizeof(uint16_t));
            std::memset(ws.fallback_bucket_sz, 0, static_cast<size_t>(n_chars + 1) * sizeof(uint16_t));

            ws.arena[ws.arena_size++] = BeamNode{
                UINT32_MAX, -1, 0, {bos_hash_, bos_hash_, bos_hash_}, 0, 0, 0, 0, 0, 0, 0
            };
#ifdef MOKZ_USE_KENLM_TRIE
            if (kenlm_trie_ != nullptr) {
                ws.lm_states[0] = kenlm_trie_->BeginSentenceState();
            }
#endif
            ws.fallback_active_start[0] = 0;
            ws.fallback_active_count[0] = 1;

            marisa::Agent& agent = ws.ja_agent;

            auto push_to_bucket = [&](int end_char, const BeamNode& cand_node) noexcept {
                uint16_t& sz = ws.fallback_bucket_sz[end_char];
                if (sz < kBucketCap) {
                    ws.buckets[end_char][sz++] = cand_node;
                } else {
                    uint16_t worst_i = 0;
                    for (uint16_t k = 1; k < kBucketCap; ++k) {
                        if (ws.buckets[end_char][k].cum_cost > ws.buckets[end_char][worst_i].cum_cost) {
                            worst_i = k;
                        }
                    }
                    if (cand_node.cum_cost < ws.buckets[end_char][worst_i].cum_cost) {
                        ws.buckets[end_char][worst_i] = cand_node;
                    }
                }
            };

            for (int pos = 0; pos < n_chars; ++pos) {
                if (pos > 0 && ws.fallback_bucket_sz[pos] > 0) {
                    finalizePositionBeam(ws, ws.buckets[pos], ws.fallback_bucket_sz[pos], pos,
                                         ws.fallback_active_start[pos], ws.fallback_active_count[pos],
                                         nullptr);
                }

                const uint16_t b_start = ws.fallback_active_start[pos];
                const uint16_t b_cnt   = ws.fallback_active_count[pos];
                if (b_cnt == 0) continue;

                const char* prefix_ptr  = yomi.data() + ws.fallback_char_offsets[pos];
                const size_t prefix_len = yomi.size() - ws.fallback_char_offsets[pos];

                agent.set_query(prefix_ptr, prefix_len);
                bool matched_any = false;
                while (trie_.common_prefix_search(agent)) {
                    const size_t match_bytes = agent.key().length();
                    int end_char = pos + 1;
                    while (end_char <= n_chars &&
                           ws.fallback_char_offsets[end_char] < ws.fallback_char_offsets[pos] + match_bytes) {
                        ++end_char;
                    }
                    if (end_char > n_chars ||
                        ws.fallback_char_offsets[end_char] != ws.fallback_char_offsets[pos] + match_bytes) {
                        continue;
                    }
                    const size_t kid       = agent.key().id();
                    const uint32_t t_start = token_offsets_[kid];
                    const uint32_t t_total = token_offsets_[kid + 1] - t_start;
                    const std::string_view yomi_slice(prefix_ptr, match_bytes);
                    const auto& cfg = kDefaultNodeScoringConfig;
                    const int char_len = end_char - pos;

                    uint32_t accepted = 0;
                    for (uint32_t ti = 0; ti < t_total && accepted < static_cast<uint32_t>(kMaxTokensPerSlice); ++ti) {
                        const uint32_t tok_idx = t_start + ti;
                        const WordToken& tok   = tokens_[tok_idx];
                        const std::string_view surf(str_pool_ + tok.string_offset);
                        if (hasUnrequestedEmbeddedSymbol(surf, yomi_slice, tok.left_pos_id)) {
                            continue;
                        }
                        matched_any = true;
                        const int32_t alias_pen =
                            isSecondarySurnameAlias(t_start, tok_idx, surf, tok.left_pos_id)
                                ? computeSurnameNodePenalty(tok.left_pos_id, tok.cost, cfg, true)
                                : 0;
                        const int32_t tok_eff_cost =
                            static_cast<int32_t>(tok.cost) +
                            computeJapaneseNodePenalty(
                                surf, yomi_slice, char_len, tok.left_pos_id, tok.cost, cfg) +
                            alias_pen;
                        const bool is_person_follower = isMozcPersonNameFollower(surf, tok.left_pos_id, cfg);
                        const bool is_counter_tok = isMozcCounterPos(tok.left_pos_id, cfg);
                        const int32_t counter_single_kanji_pen =
                            is_counter_tok ? computeSingleKanjiNodePenalty(surf, char_len, cfg) : 0;
                        const bool is_func_tok =
                            isProtectedHiraganaFunctionToken(surf, tok.left_pos_id, tok.cost, cfg);
                        const size_t max_parents = std::min<size_t>(
                            kMaxParentsPerToken,
                            std::max<size_t>(1u, is_func_tok ? cfg.func_token_max_parents
                                                             : cfg.normal_token_max_parents));

                        int32_t best_c[kMaxParentsPerToken];
                        int32_t best_p[kMaxParentsPerToken];
                        for (size_t pk = 0; pk < kMaxParentsPerToken; ++pk) {
                            best_c[pk] = kInfCost;
                            best_p[pk] = -1;
                        }
                        for (uint16_t bi = 0; bi < b_cnt; ++bi) {
                            const int32_t p_idx  = static_cast<int32_t>(b_start + bi);
                            const BeamNode& prev = ws.arena[p_idx];
                            const int32_t person_ctx_bonus =
                                (is_person_follower && isMozcPersonSurnamePos(prev.right_pos_id, cfg))
                                    ? -cfg.surname_person_context_recovery
                                    : 0;
                            const int32_t counter_ctx_bonus =
                                (counter_single_kanji_pen > 0 && isMozcNumeralPos(prev.right_pos_id, cfg))
                                    ? -counter_single_kanji_pen
                                    : 0;
                            const int32_t c = saturateAddInt32(
                                prev.cum_cost,
                                saturateAddInt32(
                                    saturateAddInt32(getPosCost(prev.right_pos_id, tok.left_pos_id), tok_eff_cost),
                                    saturateAddInt32(person_ctx_bonus, counter_ctx_bonus)));
                            if (c < best_c[max_parents - 1u]) {
                                size_t ins = max_parents - 1u;
                                while (ins > 0u && c < best_c[ins - 1u]) {
                                    best_c[ins] = best_c[ins - 1u];
                                    best_p[ins] = best_p[ins - 1u];
                                    --ins;
                                }
                                best_c[ins] = c;
                                best_p[ins] = p_idx;
                            }
                        }

                        if (best_p[0] >= 0) {
                            const uint8_t d0 = static_cast<uint8_t>(
                                ws.arena[best_p[0]].depth < 254 ? ws.arena[best_p[0]].depth + 1 : 254);
                            push_to_bucket(end_char, BeamNode{
                                tok_idx, best_p[0], best_c[0], {0, 0, 0},
                                tok.right_pos_id, static_cast<uint8_t>(pos), static_cast<uint8_t>(end_char),
                                d0, 0, 0, 0
                            });
                            const bool allow_multi_parent =
                                is_func_tok
                                    ? (accepted < cfg.func_token_parent_accepted_limit)
                                    : (is_counter_tok
                                           ? (accepted < cfg.counter_token_parent_accepted_limit)
                                           : (accepted < cfg.normal_token_parent_accepted_limit));
                            if (allow_multi_parent) {
                                for (size_t pk = 1u; pk < max_parents; ++pk) {
                                    if (best_p[pk] < 0) continue;
                                    const bool deep_lm_ctx =
                                        is_func_tok && ws.arena[best_p[pk]].depth >= 2u && hasUnigramTable();
                                    const int32_t pk_margin =
                                        deep_lm_ctx ? cfg.func_token_deep_parent_margin : cfg.second_parent_margin;
                                    if (best_c[pk] < saturateAddInt32(best_c[0], pk_margin)) {
                                        const uint8_t dk = static_cast<uint8_t>(
                                            ws.arena[best_p[pk]].depth < 254 ? ws.arena[best_p[pk]].depth + 1 : 254);
                                        push_to_bucket(end_char, BeamNode{
                                            tok_idx, best_p[pk], best_c[pk], {0, 0, 0},
                                            tok.right_pos_id, static_cast<uint8_t>(pos), static_cast<uint8_t>(end_char),
                                            dk, 0, 0, 0
                                        });
                                    }
                                }
                            }
                        }
                        ++accepted;
                    }
                }

                if (!matched_any && ws.fallback_bucket_sz[pos + 1] == 0) {
                    const int32_t p_idx = static_cast<int32_t>(b_start);
                    const uint8_t d = static_cast<uint8_t>(
                        ws.arena[p_idx].depth < 254 ? ws.arena[p_idx].depth + 1 : 254);
                    ws.fallback_bucket_sz[pos + 1] = 1;
                    ws.buckets[pos + 1][0] = BeamNode{
                        UINT32_MAX, p_idx, ws.arena[p_idx].cum_cost + kDefaultNodeScoringConfig.oov_fallback_cost, {0, 0, 0},
                        0, static_cast<uint8_t>(pos), static_cast<uint8_t>(pos + 1),
                        d, 0, 0, 0
                    };
                }
            }

            if (ws.fallback_bucket_sz[n_chars] > 0) {
                finalizePositionBeam(ws, ws.buckets[n_chars], ws.fallback_bucket_sz[n_chars], n_chars,
                                     ws.fallback_active_start[n_chars], ws.fallback_active_count[n_chars],
                                     nullptr);
            }

            const uint16_t f_start = ws.fallback_active_start[n_chars];
            const uint16_t f_cnt   = ws.fallback_active_count[n_chars];
            if (f_cnt == 0) return 0;

            struct ScoredPath {
                int32_t total_cost;
                int32_t node_idx;
            };
            ScoredPath finals[kBeamWidth];
            for (uint16_t i = 0; i < f_cnt; ++i) {
                const int32_t idx = static_cast<int32_t>(f_start + i);
                finals[i] = {ws.arena[idx].cum_cost + getPosCost(ws.arena[idx].right_pos_id, 0), idx};
            }
            std::sort(finals, finals + f_cnt, [](const ScoredPath& a, const ScoredPath& b) noexcept {
                return a.total_cost < b.total_cost;
            });

            size_t out_cnt  = 0;
            size_t text_pos = 0;
            for (uint16_t i = 0; i < f_cnt && out_cnt < max_out; ++i) {
                int p_len = 0;
                int32_t cur = finals[i].node_idx;
                while (cur > 0 && p_len < static_cast<int>(kMaxChars)) {
                    ws.fallback_node_chain[p_len++] = cur;
                    cur = ws.arena[cur].prev_node_idx;
                }
                const size_t cand_start = text_pos;
                bool overflow = false;
                for (int k = p_len - 1; k >= 0; --k) {
                    const BeamNode& n = ws.arena[ws.fallback_node_chain[k]];
                    std::string_view piece;
                    if (n.token_idx == UINT32_MAX) {
                        piece = yomi.substr(
                            ws.fallback_char_offsets[n.start_char],
                            ws.fallback_char_offsets[n.end_char] - ws.fallback_char_offsets[n.start_char]);
                    } else {
                        piece = std::string_view(str_pool_ + tokens_[n.token_idx].string_offset);
                    }
                    if (text_pos + piece.size() > Stage1Workspace::kFallbackTextCap) {
                        overflow = true;
                        break;
                    }
                    std::memcpy(ws.fallback_text_buf + text_pos, piece.data(), piece.size());
                    text_pos += piece.size();
                }
                if (overflow || text_pos == cand_start) {
                    text_pos = cand_start;
                    continue;
                }
                const std::string_view cand_sv(ws.fallback_text_buf + cand_start, text_pos - cand_start);
                bool dup = false;
                for (size_t j = 0; j < out_cnt; ++j) {
                    if (out_views[j] == cand_sv) { dup = true; break; }
                }
                if (dup) {
                    text_pos = cand_start;
                    continue;
                }
                out_views[out_cnt++] = cand_sv;
            }
            return out_cnt;
        } catch (...) {
            return 0;
        }
    }

    // MARISA-Trie 完全一致の全該当エントリを実効コスト昇順・重複排除して返す。
    // 通常変換では統一ノードペナルティを適用し、明示的「単漢字...」展開では penalty_opts で除外する。
    void exactLookupTokens(
        std::string_view yomi,
        size_t max_tokens,
        std::vector<ExactTokenEntry>& out_entries,
        NodePenaltyOptions penalty_opts = kNormalNodePenaltyOptions
    ) const {
        out_entries.clear();
        if (yomi.empty() || !isInitialized() || max_tokens == 0) return;

        marisa::Agent agent;
        agent.set_query(yomi.data(), yomi.size());
        if (!trie_.lookup(agent)) return;

        const size_t kid = agent.key().id();
        const uint32_t t_start = token_offsets_[kid];
        const uint32_t t_end   = token_offsets_[kid + 1];
        if (t_end <= t_start) return;

        const int yomi_chars = detail::countUtf8CharsStrict(yomi);
        const auto& cfg = kDefaultNodeScoringConfig;

        struct ScoredExactEntry {
            ExactTokenEntry entry;
            int32_t         eff_cost;
        };
        std::vector<ScoredExactEntry> raw;
        raw.reserve(t_end - t_start);
        for (uint32_t ti = t_start; ti < t_end; ++ti) {
            const WordToken& tok = tokens_[ti];
            const char* surf = str_pool_ + tok.string_offset;
            if (!surf || !*surf) continue;
            const std::string_view sv(surf);
            if (hasUnrequestedEmbeddedSymbol(sv, yomi, tok.left_pos_id)) continue;
            const int32_t alias_pen =
                (penalty_opts.penalize_surname && isSecondarySurnameAlias(t_start, ti, sv, tok.left_pos_id))
                    ? computeSurnameNodePenalty(tok.left_pos_id, tok.cost, cfg, true)
                    : 0;
            const int32_t eff_cost = static_cast<int32_t>(tok.cost) +
                                     computeJapaneseNodePenalty(
                                         sv, yomi, yomi_chars, tok.left_pos_id, tok.cost, cfg, penalty_opts) +
                                     alias_pen;
            raw.push_back(ScoredExactEntry{
                ExactTokenEntry{
                    std::string(sv),
                    tok.cost,
                    tok.left_pos_id,
                    tok.right_pos_id
                },
                eff_cost
            });
        }

        std::stable_sort(raw.begin(), raw.end(), [](const ScoredExactEntry& a, const ScoredExactEntry& b) {
            return a.eff_cost < b.eff_cost;
        });

        std::unordered_set<std::string> seen;
        seen.reserve(std::min(max_tokens, raw.size()) * 2);
        for (auto& item : raw) {
            if (seen.insert(item.entry.surface).second) {
                out_entries.push_back(std::move(item.entry));
                if (out_entries.size() >= max_tokens) break;
            }
        }
    }

    // 複数プレフィックスに対する MARISA-Trie 前方一致予測検索（未確定子音からのリアルタイム予測用）
    void predictiveSearch(
        const std::vector<std::string>& prefixes,
        size_t max_results,
        std::vector<PredictiveEntry>& out_entries
    ) const {
        out_entries.clear();
        if (prefixes.empty() || !isInitialized() || max_results == 0) return;

        std::vector<PredictiveEntry> collected;
        collected.reserve(max_results * 4);

        const auto& cfg = kDefaultNodeScoringConfig;
        const size_t budget_per_prefix = std::max<size_t>(400, 3000 / prefixes.size());
        std::vector<ExactTokenEntry> exact_buf;
        marisa::Agent agent;

        for (const std::string& prefix : prefixes) {
            if (prefix.empty()) continue;

            // 1. プレフィックス完全一致を優先収集（統一ノードペナルティ適用済み）
            const int prefix_chars = detail::countUtf8CharsStrict(prefix);
            exactLookupTokens(prefix, 8, exact_buf, kNormalNodePenaltyOptions);
            for (const auto& e : exact_buf) {
                const int32_t pen = computeJapaneseNodePenalty(
                    e.surface, prefix, prefix_chars, e.left_pos_id, e.cost, cfg, kNormalNodePenaltyOptions);
                collected.push_back(PredictiveEntry{prefix, e.surface, static_cast<int32_t>(e.cost) + pen});
            }

            // 2. 前方一致探索
            agent.set_query(prefix.data(), prefix.size());
            size_t scanned_keys = 0;
            while (scanned_keys < budget_per_prefix && trie_.predictive_search(agent)) {
                ++scanned_keys;
                const std::string_view key_sv(agent.key().ptr(), agent.key().length());
                if (key_sv.size() > prefix.size() + 18) continue;

                const size_t kid = agent.key().id();
                const uint32_t t_start = token_offsets_[kid];
                const uint32_t t_end   = token_offsets_[kid + 1];
                const int32_t len_pen  = static_cast<int32_t>(key_sv.size() - prefix.size()) *
                                         cfg.predictive_len_penalty_per_byte;
                const int key_chars = detail::countUtf8CharsStrict(key_sv);
                uint32_t accepted = 0;
                for (uint32_t ti = 0; ti < (t_end - t_start) && accepted < 3u; ++ti) {
                    const uint32_t tok_idx = t_start + ti;
                    const WordToken& tok = tokens_[tok_idx];
                    const std::string_view surf(str_pool_ + tok.string_offset);
                    if (surf.empty() || hasUnrequestedEmbeddedSymbol(surf, key_sv, tok.left_pos_id)) continue;
                    const int32_t alias_pen =
                        isSecondarySurnameAlias(t_start, tok_idx, surf, tok.left_pos_id)
                            ? computeSurnameNodePenalty(tok.left_pos_id, tok.cost, cfg, true)
                            : 0;
                    const int32_t node_pen = computeJapaneseNodePenalty(
                        surf, key_sv, key_chars, tok.left_pos_id, tok.cost, cfg, kNormalNodePenaltyOptions) +
                        alias_pen;
                    const int32_t score = static_cast<int32_t>(tok.cost) + len_pen + node_pen;
                    collected.push_back(PredictiveEntry{std::string(key_sv), std::string(surf), score});
                    ++accepted;
                }
            }
        }

        std::stable_sort(collected.begin(), collected.end(),
                         [](const PredictiveEntry& a, const PredictiveEntry& b) {
                             return a.score < b.score;
                         });

        std::unordered_set<std::string> seen;
        seen.reserve(max_results * 2);
        for (auto& item : collected) {
            if (seen.insert(item.surface).second) {
                out_entries.push_back(std::move(item));
                if (out_entries.size() >= max_results) break;
            }
        }
    }

private:
    // Issue #27: 同一読みスライス内で主エントリ（最小コスト）が名字 (POS 1923) である同一表記の
    // 地域・一般固有名詞重複エントリ (POS 1924 / 1920) をゼロヒープ判定する。
    // 「東京」「大阪」「吹田」のように地域 (1924..1928) が主エントリである地名は対象外。
    inline bool isSecondarySurnameAlias(
        uint32_t t_start,
        uint32_t tok_idx,
        std::string_view surf,
        uint16_t left_pos_id
    ) const noexcept {
        const auto& cfg = kDefaultNodeScoringConfig;
        if (left_pos_id != cfg.mozc_pos_region_general &&
            left_pos_id != cfg.mozc_pos_proper_noun_general) {
            return false;
        }
        for (uint32_t prev = t_start; prev < tok_idx; ++prev) {
            const WordToken& ptok = tokens_[prev];
            if (std::string_view(str_pool_ + ptok.string_offset) == surf) {
                return isMozcPersonSurnamePos(ptok.left_pos_id, cfg);
            }
        }
        return false;
    }

    inline bool isSecondarySurnameAliasForYomi(
        marisa::Agent& ag,
        std::string_view yomi,
        uint32_t tok_idx,
        std::string_view surf,
        uint16_t left_pos_id
    ) const noexcept {
        const auto& cfg = kDefaultNodeScoringConfig;
        if (left_pos_id != cfg.mozc_pos_region_general &&
            left_pos_id != cfg.mozc_pos_proper_noun_general) {
            return false;
        }
        try {
            ag.set_query(yomi.data(), yomi.size());
            if (!trie_.lookup(ag)) return false;
            const size_t kid = ag.key().id();
            const uint32_t t_start = token_offsets_[kid];
            const uint32_t t_end   = token_offsets_[kid + 1];
            if (tok_idx < t_start || tok_idx >= t_end) return false;
            return isSecondarySurnameAlias(t_start, tok_idx, surf, left_pos_id);
        } catch (...) {
            return false;
        }
    }

    EnLookupResult lookupEnDictExactWithAgent(marisa::Agent& ag, std::string_view raw_ascii) const noexcept {
        EnLookupResult res{};
        if (!en_hdr_ || raw_ascii.empty() || raw_ascii.size() > 32u) return res;
        char lower_buf[32];
        bool has_upper = false;
        for (size_t i = 0; i < raw_ascii.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(raw_ascii[i]);
            if (c >= 'A' && c <= 'Z') {
                has_upper = true;
                lower_buf[i] = static_cast<char>(c - 'A' + 'a');
            } else {
                lower_buf[i] = static_cast<char>(c);
            }
        }
        try {
            ag.set_query(lower_buf, raw_ascii.size());
            if (!en_trie_.lookup(ag)) return res;
            const uint32_t kid = static_cast<uint32_t>(ag.key().id());
            if (kid >= en_hdr_->entry_count) return res;
            const EnDictEntry& ent = en_entries_[kid];
            if (!isAllowedEnglishNounCandidate(
                    std::string_view(lower_buf, raw_ascii.size()), ent.flags, has_upper)) {
                return res;
            }
            res.found     = true;
            res.tier      = ent.tier;
            res.flags     = ent.flags;
            res.base_cost = ent.base_cost;
            res.match_len = raw_ascii.size();
            if (ent.canonical_offset != kEnDictCanonicalSameAsKey && ent.canonical_offset < en_str_pool_sz_) {
                res.canonical = std::string_view(en_str_pool_ + ent.canonical_offset);
            }
        } catch (...) {
            return EnLookupResult{};
        }
        return res;
    }

    EnLookupResult lookupEnDictLongestPrefixWithAgent(
        marisa::Agent& ag, std::string_view raw_ascii, bool tier1_only
    ) const noexcept {
        EnLookupResult best{};
        if (!en_hdr_ || raw_ascii.empty()) return best;
        char lower_buf[32];
        const size_t copy_len = std::min<size_t>(raw_ascii.size(), sizeof(lower_buf));
        for (size_t i = 0; i < copy_len; ++i) {
            const unsigned char c = static_cast<unsigned char>(raw_ascii[i]);
            lower_buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
        }
        try {
            ag.set_query(lower_buf, copy_len);
            while (en_trie_.common_prefix_search(ag)) {
                const size_t mlen = ag.key().length();
                const uint32_t kid = static_cast<uint32_t>(ag.key().id());
                if (kid >= en_hdr_->entry_count) continue;
                const EnDictEntry& ent = en_entries_[kid];
                if (tier1_only && ent.tier != kEnDictTier1Safe) continue;
                bool has_upper = false;
                for (size_t i = 0; i < mlen; ++i) {
                    if (raw_ascii[i] >= 'A' && raw_ascii[i] <= 'Z') { has_upper = true; break; }
                }
                if (!isAllowedEnglishNounCandidate(std::string_view(lower_buf, mlen), ent.flags, has_upper)) {
                    continue;
                }
                if (mlen >= best.match_len) {
                    best.found     = true;
                    best.tier      = ent.tier;
                    best.flags     = ent.flags;
                    best.base_cost = ent.base_cost;
                    best.match_len = mlen;
                    best.canonical = (ent.canonical_offset != kEnDictCanonicalSameAsKey &&
                                      ent.canonical_offset < en_str_pool_sz_)
                                         ? std::string_view(en_str_pool_ + ent.canonical_offset)
                                         : std::string_view{};
                }
            }
        } catch (...) {
            return EnLookupResult{};
        }
        return best;
    }

    bool hasAllowedEnDictPrefixWithAgent(marisa::Agent& ag, std::string_view raw_ascii) const noexcept {
        if (!en_hdr_ || raw_ascii.empty() || raw_ascii.size() > 32u) return false;
        char lower_buf[32];
        bool has_upper = false;
        for (size_t i = 0; i < raw_ascii.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(raw_ascii[i]);
            if (c >= 'A' && c <= 'Z') {
                has_upper = true;
                lower_buf[i] = static_cast<char>(c - 'A' + 'a');
            } else {
                lower_buf[i] = static_cast<char>(c);
            }
        }
        try {
            const size_t probe_lim = kDefaultNodeScoringConfig.trie_prefix_probe_limit;
            ag.set_query(lower_buf, raw_ascii.size());
            size_t probed = 0;
            while (probed < probe_lim && en_trie_.predictive_search(ag)) {
                ++probed;
                const uint32_t kid = static_cast<uint32_t>(ag.key().id());
                if (kid >= en_hdr_->entry_count) continue;
                const EnDictEntry& ent = en_entries_[kid];
                const std::string_view key_sv(ag.key().ptr(), ag.key().length());
                if (isAllowedEnglishNounCandidate(key_sv, ent.flags, has_upper)) {
                    return true;
                }
            }
        } catch (...) {
            return false;
        }
        return false;
    }

    bool hasJapaneseDictPrefixWithAgent(marisa::Agent& ag, std::string_view kana) const noexcept {
        if (!isInitialized() || kana.empty()) return false;
        try {
            ag.set_query(kana.data(), kana.size());
            return trie_.common_prefix_search(ag);
        } catch (...) {
            return false;
        }
    }

    inline std::string_view resolveEnglishSurface(
        const BeamNode& node,
        const EnAlignmentView* align,
        char* scratch,
        size_t scratch_cap
    ) const noexcept {
        // BIO Tagger OOV 注入ノード: 生 ASCII 原表記をそのままゼロコピー返却（大文字・_ 保持）
        if ((node.flags & kBeamFlagBioOov) != 0u) {
            if (align == nullptr || !align->isValid() ||
                node.start_char >= align->meta_count || node.end_char == 0 ||
                node.end_char > align->meta_count) {
                return {};
            }
            const size_t rs = align->meta[node.start_char].raw_start;
            const size_t re = (node.en_raw_len > 0)
                                  ? std::min<size_t>(rs + node.en_raw_len, align->raw_size)
                                  : static_cast<size_t>(align->meta[node.end_char - 1].raw_end);
            if (rs > re || re > align->raw_size) return {};
            return std::string_view(align->raw_ascii + rs, re - rs);
        }
        if (en_hdr_ == nullptr || node.token_idx >= en_hdr_->entry_count) {
            return {};
        }
        const EnDictEntry& ent = en_entries_[node.token_idx];
        if (ent.canonical_offset != kEnDictCanonicalSameAsKey &&
            ent.canonical_offset < en_str_pool_sz_) {
            return std::string_view(en_str_pool_ + ent.canonical_offset);
        }
        if (align == nullptr || !align->isValid() ||
            node.start_char >= align->meta_count || node.end_char == 0 ||
            node.end_char > align->meta_count) {
            return {};
        }
        const size_t rs = align->meta[node.start_char].raw_start;
        const size_t re = (node.en_raw_len > 0)
                              ? std::min<size_t>(rs + node.en_raw_len, align->raw_size)
                              : static_cast<size_t>(align->meta[node.end_char - 1].raw_end);
        if (rs > re || re > align->raw_size) return {};
        const size_t len = std::min<size_t>(re - rs, scratch_cap);
        for (size_t i = 0; i < len; ++i) {
            const unsigned char ch = static_cast<unsigned char>(align->raw_ascii[rs + i]);
            scratch[i] = (ch >= 'A' && ch <= 'Z')
                             ? static_cast<char>(ch - 'A' + 'a')
                             : static_cast<char>(ch);
        }
        return std::string_view(scratch, len);
    }

    inline void finalizePositionBeam(
        Stage1Workspace& ws,
        BeamNode* buf,
        uint16_t sz,
        int /*pos*/,
        uint16_t& out_start,
        uint16_t& out_cnt,
        const EnAlignmentView* align = nullptr,
        const UserDictView* user_dict = nullptr
    ) const noexcept {
        const uint16_t pre_k = std::min<uint16_t>(sz, static_cast<uint16_t>(kPrePruneWidth));
        if (sz > pre_k) {
            std::nth_element(buf, buf + pre_k, buf + sz,
                [](const BeamNode& a, const BeamNode& b) { return a.cum_cost < b.cum_cost; });
        }

        int32_t best_step_cost = kInfCost;
        int32_t best_ja_cost   = kInfCost;
        for (uint16_t i = 0; i < pre_k; ++i) {
            BeamNode& node = buf[i];
            const BeamNode& prev = ws.arena[node.prev_node_idx];
            const bool is_en = (node.flags & kBeamFlagEnglish) != 0u;
            const bool is_ud = (node.flags & kBeamFlagUserDict) != 0u;

            uint32_t w4 = 1;
            std::string_view word_sv{};
            if (is_en) {
                char surf_scratch[32];
                word_sv = resolveEnglishSurface(node, align, surf_scratch, sizeof(surf_scratch));
#ifdef MOKZ_USE_KENLM_TRIE
                if (kenlm_trie_ != nullptr) {
                    w4 = word_sv.empty()
                             ? static_cast<uint32_t>(kenlm_trie_->GetVocabulary().NotFound())
                             : static_cast<uint32_t>(kenlm_trie_->GetVocabulary().Index(
                                   StringPiece(word_sv.data(), word_sv.size())));
                } else
#endif
                if (!word_sv.empty()) {
                    w4 = hashWord(word_sv);
                }
            } else if (is_ud && user_dict != nullptr && user_dict->isValid()) {
                word_sv = user_dict->get_node(user_dict->ctx, node.token_idx).surface;
#ifdef MOKZ_USE_KENLM_TRIE
                if (kenlm_trie_ != nullptr) {
                    w4 = word_sv.empty()
                             ? static_cast<uint32_t>(kenlm_trie_->GetVocabulary().NotFound())
                             : static_cast<uint32_t>(kenlm_trie_->GetVocabulary().Index(
                                   StringPiece(word_sv.data(), word_sv.size())));
                } else
#endif
                if (!word_sv.empty()) {
                    w4 = hashWord(word_sv);
                }
            } else if (node.token_idx != UINT32_MAX) {
                word_sv = std::string_view(str_pool_ + tokens_[node.token_idx].string_offset);
#ifdef MOKZ_USE_KENLM_TRIE
                if (kenlm_trie_ != nullptr) {
                    w4 = word_sv.empty()
                             ? static_cast<uint32_t>(kenlm_trie_->GetVocabulary().NotFound())
                             : static_cast<uint32_t>(kenlm_trie_->GetVocabulary().Index(
                                   StringPiece(word_sv.data(), word_sv.size())));
                } else
#endif
                {
                    w4 = hashWord(word_sv);
                }
            }
#ifdef MOKZ_USE_KENLM_TRIE
            else if (kenlm_trie_ != nullptr) {
                w4 = static_cast<uint32_t>(kenlm_trie_->GetVocabulary().NotFound());
            }
#endif

            node.w_hash[0] = prev.w_hash[1];
            node.w_hash[1] = prev.w_hash[2];
            node.w_hash[2] = w4;

#ifdef MOKZ_USE_KENLM_TRIE
            const HybridLMScore lm = (kenlm_trie_ != nullptr)
                                         ? evaluateKenLmTrieId(ws.lm_states[node.prev_node_idx], w4, node.depth, ws.step_lm_states[i])
                                         : evaluateHybrid4Gram(prev.w_hash[0], prev.w_hash[1], prev.w_hash[2], w4, node.depth);
#else
            const HybridLMScore lm = evaluateHybrid4Gram(
                prev.w_hash[0], prev.w_hash[1], prev.w_hash[2], w4, node.depth);
#endif
            node.cum_cost = saturateAddInt32(node.cum_cost, lm.cost_adjustment);

            if (!is_en && !is_ud && node.token_idx != UINT32_MAX && lm.matched_order == 0) {
                const auto& cfg = kDefaultNodeScoringConfig;
                const int char_len = static_cast<int>(node.end_char) - static_cast<int>(node.start_char);
                if (char_len >= 1 && char_len <= 4) {
                    const WordToken& tok = tokens_[node.token_idx];
                    const std::string_view surf(str_pool_ + tok.string_offset);
                    if (!isProtectedHiraganaFunctionToken(surf, tok.left_pos_id, tok.cost, cfg) &&
                        (isPureKatakana(surf) || tok.cost >= cfg.unk_high_cost_threshold)) {
                        node.cum_cost = saturateAddInt32(node.cum_cost, cfg.unk_short_token_penalty);
                    }
                }
            }

            if (node.cum_cost < best_step_cost) {
                best_step_cost = node.cum_cost;
            }
            if (!is_en && node.cum_cost < best_ja_cost) {
                best_ja_cost = node.cum_cost;
            }
        }

        uint16_t order[kPrePruneWidth];
        for (uint16_t i = 0; i < pre_k; ++i) order[i] = i;
        std::sort(order, order + pre_k, [&](uint16_t a, uint16_t b) {
            return buf[a].cum_cost < buf[b].cum_cost;
        });

        out_start = static_cast<uint16_t>(ws.arena_size);
        out_cnt   = 0;
        uint16_t ja_kept = 0;
        const bool best_is_en = (pre_k > 0 && (buf[order[0]].flags & kBeamFlagEnglish) != 0u);
        for (uint16_t i = 0; i < pre_k && out_cnt < kBeamWidth; ++i) {
            const uint16_t orig_i = order[i];
            const bool is_en = (buf[orig_i].flags & kBeamFlagEnglish) != 0u;
            const bool within_global =
                (i == 0 || (static_cast<int64_t>(buf[orig_i].cum_cost) - static_cast<int64_t>(best_step_cost)) <= kMarginCutoff);
            // 英語ノードが最良の場合でも日本語パスを kMarginCutoff で全滅させない（並列競合保証）
            const bool preserve_ja =
                best_is_en && !is_en && ja_kept < 4 &&
                best_ja_cost < kInfCost &&
                (static_cast<int64_t>(buf[orig_i].cum_cost) - static_cast<int64_t>(best_ja_cost)) <= kMarginCutoff;
            if (!within_global && !preserve_ja) {
                if (!best_is_en) break;
                continue;
            }
            if (ws.arena_size < kMaxArenaNodes) {
#ifdef MOKZ_USE_KENLM_TRIE
                if (kenlm_trie_ != nullptr) {
                    ws.lm_states[ws.arena_size] = ws.step_lm_states[orig_i];
                }
#endif
                ws.arena[ws.arena_size++] = buf[orig_i];
                ++out_cnt;
                if (!is_en) ++ja_kept;
            }
        }
    }

    void resetEnDictPointers() noexcept {
        en_trie_.clear();
        en_hdr_         = nullptr;
        en_entries_     = nullptr;
        en_str_pool_    = nullptr;
        en_str_pool_sz_ = 0;
        en_dict_bytes_  = 0;
    }

    void resetEnDict() noexcept {
        resetEnDictPointers();
        en_dict_file_.close();
    }

    void resetPointers() noexcept {
        trie_.clear();
        dict_hdr_      = nullptr;
        token_offsets_ = nullptr;
        tokens_        = nullptr;
        str_pool_      = nullptr;
        pos_matrix_    = nullptr;
        pos_dim_       = 0;
        lm_hdr_        = nullptr;
        codebook_prob_ = nullptr;
        u_table_       = nullptr;
        b_table_       = nullptr;
        t_table_       = nullptr;
        f_table_       = nullptr;
        bos_hash_      = 0;
#ifdef MOKZ_USE_KENLM_TRIE
        kenlm_trie_.reset();
#endif
    }

    void resetState() noexcept {
        resetPointers();
        resetEnDict();
        bio_tagger_.reset();
        dict_file_.close();
        lm_file_.close();
    }

    MappedFile dict_file_;
    MappedFile lm_file_;
    MappedFile en_dict_file_;
    BioTagger  bio_tagger_;

    DictHeader            dict_hdr_storage_{};
    const DictHeader*     dict_hdr_      = nullptr;
    marisa::Trie          trie_;
    const uint32_t*       token_offsets_ = nullptr;
    const WordToken*      tokens_        = nullptr;
    const char*           str_pool_      = nullptr;
    const int16_t*        pos_matrix_    = nullptr;
    uint32_t              pos_dim_       = 0;

    EnDictHeader          en_hdr_storage_{};
    const EnDictHeader*   en_hdr_         = nullptr;
    marisa::Trie          en_trie_;
    const EnDictEntry*    en_entries_     = nullptr;
    const char*           en_str_pool_    = nullptr;
    uint32_t              en_str_pool_sz_ = 0;
    size_t                en_dict_bytes_  = 0;

    KenLM4Header          lm_hdr_storage_{};
    const KenLM4Header*   lm_hdr_        = nullptr;
    const float*          codebook_prob_ = nullptr;
    const UnigramEntry*   u_table_       = nullptr;
    const BigramEntry*    b_table_       = nullptr;
    const TrigramEntry*   t_table_       = nullptr;
    const FourgramEntry*  f_table_       = nullptr;
    uint32_t              bos_hash_      = 0;
    bool                  kenlm_populate_    = true;
    KenLmScoreMode        kenlm_score_mode_  = KenLmScoreMode::PureLogProb;
    float                 kenlm_pure_weight_ = kDefaultNodeScoringConfig.kenlm_pure_logprob_weight;
#ifdef MOKZ_USE_KENLM_TRIE
    std::unique_ptr<lm::ngram::QuantTrieModel> kenlm_trie_;
#endif
};

} // namespace hp_ime
