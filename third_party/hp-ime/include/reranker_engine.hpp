#pragma once
#include "reranker_format.hpp"
#include "reranker_v2_engine.hpp"
#include "mapped_file.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace hp_ime {

// スレッド毎（または呼び出し毎）にヒープ上で再利用するスクラッチパッド。
// スタック上の巨大配列（p_cache: 96 KiB）および mutable なメンバ trie_arena_（約 418 KiB）を
// ここへ集約することで、スタックオーバーフロー防止と RerankerEngine の完全な const / スレッド安全化を実現する。
struct RerankerWorkspace {
    static constexpr size_t kEmbedDim     = 64;
    static constexpr size_t kHiddenDim    = 128;
    static constexpr size_t kMaxTrieNodes = 384; // Top-N 候補の共通接頭辞Trie上限

    struct alignas(64) TrieNode {
        float    h0[kHiddenDim];
        float    h1[kHiddenDim];
        float    cum_logprob;
        int16_t  parent_idx;
        uint16_t char_id;
        uint8_t  depth;
        uint8_t  pad[55];
    };

    alignas(64) TrieNode        trie_arena[kMaxTrieNodes];
    alignas(64) float           p_cache[kMaxTrieNodes][kEmbedDim];
    alignas(64) RerankerV2Workspace v2;
};

class RerankerEngine {
public:
    static constexpr size_t   kEmbedDim           = RerankerWorkspace::kEmbedDim;
    static constexpr size_t   kHiddenDim          = RerankerWorkspace::kHiddenDim;
    static constexpr size_t   kGateDim            = 384; // 3 * 128 (r, z, n gates)
    static constexpr size_t   kMaxTrieNodes       = RerankerWorkspace::kMaxTrieNodes;
    static constexpr uint32_t kFormatVersion      = 1u;
    static constexpr uint32_t kExpectedNumLayers  = 2u;
    static constexpr uint32_t kMinVocabSize       = 4u;
    static constexpr uint32_t kMaxVocabSize       = 65536u;
    static constexpr uint32_t kMaxCharMapCount    = 1048576u;

    using TrieNode = RerankerWorkspace::TrieNode;

    using GruStepFn = void (*)(
        const int8_t* w_ih, const float* s_ih, const float* b_ih,
        const int8_t* w_hh, const float* s_hh, const float* b_hh,
        const float* x_in, int in_dim, const float* h_prev, float* h_out
    );

    using ProjScoreFn = void (*)(
        const int8_t* w_proj, const float* s_proj, const float* b_proj,
        const float* h_in, float* p_out
    );

    RerankerEngine() = default;
    ~RerankerEngine() = default;

    RerankerEngine(const RerankerEngine&) = delete;
    RerankerEngine& operator=(const RerankerEngine&) = delete;

    bool init(const std::filesystem::path& model_path);
    bool init(const char* model_path_utf8);
    bool initFromMemory(const void* data, size_t size);

    bool isInitialized() const noexcept { return hdr_ != nullptr && gru_step_fn_ != nullptr; }
    const char* activeBackendName() const noexcept { return backend_name_; }

    // Top-N 候補を共通接頭辞 Trie で一括評価（完全 const・スレッド安全・巨大スタック不使用）
    void scoreCandidatesTrie(
        RerankerWorkspace& ws,
        const std::vector<std::string>& candidates,
        float* out_scores,
        size_t& out_evaluated_nodes
    ) const noexcept;

    // 後方互換オーバーロード（nothrow 確保で noexcept 内の bad_alloc terminate を防止）
    void scoreCandidatesTrie(
        const std::vector<std::string>& candidates,
        float* out_scores,
        size_t& out_evaluated_nodes
    ) const noexcept {
        std::unique_ptr<RerankerWorkspace> ws(new (std::nothrow) RerankerWorkspace());
        if (!ws) {
            out_evaluated_nodes = 0;
            if (out_scores) {
                for (size_t i = 0; i < candidates.size(); ++i) out_scores[i] = 0.0f;
            }
            return;
        }
        scoreCandidatesTrie(*ws, candidates, out_scores, out_evaluated_nodes);
    }

    // Stage 1 の累積コストと Stage 2 (GRU-LM) の対数尤度を統合して Top-N をリランク
    void rerankTopN(
        RerankerWorkspace& ws,
        std::vector<std::string>& candidates,
        const int32_t* stage1_costs = nullptr,
        float lm_weight = 140.0f
    ) const noexcept;

    void rerankTopN(
        std::vector<std::string>& candidates,
        const int32_t* stage1_costs = nullptr,
        float lm_weight = 140.0f
    ) const noexcept {
        std::unique_ptr<RerankerWorkspace> ws(new (std::nothrow) RerankerWorkspace());
        if (!ws) return;
        rerankTopN(*ws, candidates, stage1_costs, lm_weight);
    }

private:
    void scoreCandidatesSpan(
        RerankerWorkspace& ws,
        const std::string* candidates,
        size_t candidate_count,
        float* out_scores,
        size_t& out_evaluated_nodes
    ) const noexcept;
    uint16_t lookupCharId(uint32_t cp) const noexcept;
    float scoreNextToken(const float* p_vec, uint16_t target_id) const noexcept;
    void resetPointers() noexcept;

    MappedFile mapped_file_;

    RerankerHeader        hdr_storage_{};
    const RerankerHeader* hdr_      = nullptr;
    const CharMapEntry*   char_map_ = nullptr;

    // 64B-aligned pointers into mmap
    const int8_t* q_emb_   = nullptr;
    const float*  s_emb_   = nullptr;

    const int8_t* q_ih0_   = nullptr;
    const float*  s_ih0_   = nullptr;
    const float*  b_ih0_   = nullptr;
    const int8_t* q_hh0_   = nullptr;
    const float*  s_hh0_   = nullptr;
    const float*  b_hh0_   = nullptr;

    const int8_t* q_ih1_   = nullptr;
    const float*  s_ih1_   = nullptr;
    const float*  b_ih1_   = nullptr;
    const int8_t* q_hh1_   = nullptr;
    const float*  s_hh1_   = nullptr;
    const float*  b_hh1_   = nullptr;

    const int8_t* q_proj_  = nullptr;
    const float*  s_proj_  = nullptr;
    const float*  b_proj_  = nullptr;
    const float*  b_char_  = nullptr;

    // Runtime CPU Dispatched Kernels
    GruStepFn   gru_step_fn_   = nullptr;
    ProjScoreFn proj_score_fn_ = nullptr;
    const char* backend_name_  = "uninitialized";
};

} // namespace hp_ime
