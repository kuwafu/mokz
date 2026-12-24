#pragma once

#include "mokz/config/mokz_config.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/history_manager.hpp"
#include "mokz/storage/user_dict.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>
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

    struct ConfigReloadResult {
        bool                     configChanged   = false;
        bool                     userDictChanged = false;
        KeymapProfile            activeProfile   = KeymapProfile::Mozc;
        std::vector<std::string> warnings;
    };

    // 設定（config.ini）を適用する。learning = false は HistoryManager 読込・書込を両方遮断し、
    // user_dict = false は手動 TSV ユーザー辞書を非破壊でメモリから除外・読込スキップする。
    void applyConfig(const MokzConfig& config);
    MokzConfig config() const;
    KeymapProfile activeProfile() const noexcept {
        return static_cast<KeymapProfile>(profileAtomic_.load(std::memory_order_acquire));
    }
    std::string formatConfigSummary() const;
    std::string formatDetailedConfigSummary() const;

    // config.ini（空指定時は resolveDefaultConfigPath()）を読み込んで適用し、監視対象パスと
    // ファイル署名（mtime / size）を記録して診断警告を返す。欠損時は自動作成しない。
    std::vector<std::string> loadAndApplyConfigFile(const std::filesystem::path& configPath = {});

    // 低頻度イベント（フォーカス獲得・セッション作成・保守タイマー等）から呼び出し、
    // config.ini / user_dict.tsv の mtime / size 変化時のみ再読込する。キー処理ホットパスから呼ばないこと。
    ConfigReloadResult reloadConfigAndUserDictIfChanged();

    void setLearningEnabled(bool enabled);
    bool learningEnabled() const noexcept { return history_.isLearningEnabled(); }

    void setUserDictEnabled(bool enabled);
    bool userDictEnabled() const noexcept {
        return userDictEnabled_.load(std::memory_order_acquire);
    }

    void setUserDictRescoreEnabled(bool enabled);
    bool userDictRescoreEnabled() const noexcept {
        return userDictRescoreEnabled_.load(std::memory_order_acquire);
    }

    void setLearningRescoreEnabled(bool enabled);
    bool learningRescoreEnabled() const noexcept {
        return learningRescoreEnabled_.load(std::memory_order_acquire);
    }

    // 親トグル false 時は子トグルが true でも再算出を遮断する実効値ヘルパー
    bool effectiveUserDictRescore() const noexcept {
        return userDictEnabled() && userDictRescoreEnabled();
    }
    bool effectiveLearningRescore() const noexcept {
        return learningEnabled() && learningRescoreEnabled();
    }

    // user_dict.tsv（空指定時は init 時データディレクトリ直下、未設定時は defaultUserDataDir() 直下）を読み込む。
    // テスト独立性のため init() / initHistoryOnly() はホスト既定の config.ini / user_dict.tsv を暗黙読込しない。
    std::vector<std::string> loadUserDictFile(const std::filesystem::path& userDictPath = {});

    UserDict& userDict() noexcept { return userDict_; }
    const UserDict& userDict() const noexcept { return userDict_; }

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
    struct FileStamp {
        bool                            valid  = false;
        bool                            exists = false;
        std::filesystem::file_time_type mtime{};
        std::uintmax_t                  size   = 0;

        bool operator==(const FileStamp&) const noexcept = default;
    };

    static FileStamp probeFileStamp(const std::filesystem::path& path) noexcept;
    std::filesystem::path resolveUserDictPathLocked() const;

    hp_ime::Stage1Engine     stage1_;
    hp_ime::RerankerEngine   reranker_;
    hp_ime::RerankerV2Engine rerankerV2_;
    HistoryManager           history_;
    UserDict                 userDict_;
    mutable std::mutex       configMutex_;
    std::filesystem::path    configuredUserDataDir_;
    std::filesystem::path    configuredConfigPath_;
    std::filesystem::path    configuredUserDictPath_;
    bool                     configWatching_ = false;
    FileStamp                lastConfigStamp_{};
    FileStamp                lastUserDictStamp_{};
    MokzConfig               config_;
    std::atomic<uint8_t>     profileAtomic_{static_cast<uint8_t>(KeymapProfile::Mozc)};
    std::atomic<bool>        userDictEnabled_{true};
    std::atomic<bool>        userDictRescoreEnabled_{true};
    std::atomic<bool>        learningRescoreEnabled_{true};
    // Stage 6 厳格 A/B ゲート突破済みのため既定は CnnGbdtV2（reranker_v2.bin 未ロード時は自動で GruV1 へフォールバック）
    std::atomic<uint8_t>     preferredRerankerBackend_{static_cast<uint8_t>(RerankerBackend::CnnGbdtV2)};
    bool                     enginesReady_ = false;
};

} // namespace mokz
