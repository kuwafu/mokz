#pragma once

#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/history_manager.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <reranker_engine.hpp>
#include <reranker_v2_engine.hpp>
#include <stage1_engine.hpp>

namespace mokz {

enum class RerankerBackend : uint8_t {
    GruV1     = 0,
    CnnGbdtV2 = 1,
};

// 共有 Read-Only 辞書・モデル（Stage1 + Reranker）と共有学習履歴（HistoryManager）のランタイムコンテナ。
// 初期化後は複数セッション・複数スレッドから安全に同時参照できる。
class EngineRuntime {
public:
    EngineRuntime() = default;
    ~EngineRuntime();

    EngineRuntime(const EngineRuntime&) = delete;
    EngineRuntime& operator=(const EngineRuntime&) = delete;

    // 辞書ディレクトリとユーザー履歴ディレクトリを明示指定して初期化
    bool init(const std::filesystem::path& dataDir,
              const std::filesystem::path& userDataDir = {});

    // 辞書・モデルのみ初期化（学習履歴のディスク永続化なし／テスト用）
    bool initEnginesOnly(const std::filesystem::path& dataDir);

    // 英語名詞辞書 (en_dict.bin) の追加ゼロコピー読み込み（未存在／失敗時は英語注入無効のまま安全継続）
    bool loadEnDict(const std::filesystem::path& enDictPath);

    // OOV 限定 BIO Tagger (bio_tagger.bin) の追加ゼロコピー読み込み（未存在／失敗時は安全フォールバック）
    bool loadBioTagger(const std::filesystem::path& bioTaggerPath);

    // Stage 6 識別的リランカー (reranker_v2.bin) の追加ゼロコピー読み込み（未存在／失敗時は GruV1 へ安全フォールバック）
    bool loadRerankerV2(const std::filesystem::path& rerankerV2Path);

    bool hasRerankerV2() const noexcept { return rerankerV2_.isInitialized(); }

    void setRerankerBackend(RerankerBackend backend) noexcept {
        preferredRerankerBackend_.store(static_cast<uint8_t>(backend), std::memory_order_release);
    }

    RerankerBackend requestedRerankerBackend() const noexcept {
        return static_cast<RerankerBackend>(preferredRerankerBackend_.load(std::memory_order_acquire));
    }

    RerankerBackend activeRerankerBackend() const noexcept {
        if (requestedRerankerBackend() == RerankerBackend::CnnGbdtV2 && rerankerV2_.isInitialized()) {
            return RerankerBackend::CnnGbdtV2;
        }
        return RerankerBackend::GruV1;
    }

    // 学習履歴のみ初期化（辞書なし単体テスト用）
    void initHistoryOnly(const std::filesystem::path& userDataDir);

    void saveHistory() const;

    bool enginesReady() const noexcept { return enginesReady_; }

    const hp_ime::Stage1Engine& stage1() const noexcept { return stage1_; }
    const hp_ime::RerankerEngine& reranker() const noexcept { return reranker_; }
    const hp_ime::RerankerV2Engine& rerankerV2() const noexcept { return rerankerV2_; }

    HistoryManager& history() noexcept { return history_; }
    const HistoryManager& history() const noexcept { return history_; }

private:
    hp_ime::Stage1Engine     stage1_;
    hp_ime::RerankerEngine   reranker_;
    hp_ime::RerankerV2Engine rerankerV2_;
    HistoryManager           history_;
    // Stage 6 厳格 A/B ゲート突破済みのため既定は CnnGbdtV2（reranker_v2.bin 未ロード時は自動で GruV1 へフォールバック）
    std::atomic<uint8_t>     preferredRerankerBackend_{static_cast<uint8_t>(RerankerBackend::CnnGbdtV2)};
    bool                     enginesReady_ = false;
};

} // namespace mokz
