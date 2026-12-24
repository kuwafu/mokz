#include "mokz/engine_runtime.hpp"

namespace mokz {

EngineRuntime::~EngineRuntime() {
    saveHistory();
}

bool EngineRuntime::initEnginesOnly(const std::filesystem::path& dataDir) {
    enginesReady_ = false;
    if (dataDir.empty()) return false;

    const std::filesystem::path dictPath       = dataDir / "dict.bin";
    const std::filesystem::path kenlmPath      = dataDir / "kenlm.binary";
    const std::filesystem::path rerankerPath   = dataDir / "reranker.bin";
    const std::filesystem::path enDictPath     = dataDir / "en_dict.bin";
    const std::filesystem::path bioTaggerPath  = dataDir / "bio_tagger.bin";
    const std::filesystem::path rerankerV2Path = dataDir / "reranker_v2.bin";

    if (!stage1_.init(dictPath, kenlmPath)) {
        return false;
    }
    if (!reranker_.init(rerankerPath)) {
        return false;
    }
    // en_dict.bin / bio_tagger.bin / reranker_v2.bin は任意（未存在／互換外でも純 v1 エンジンへ安全フォールバック）
    std::error_code ec;
    if (std::filesystem::is_regular_file(enDictPath, ec)) {
        (void)stage1_.initEnDict(enDictPath);
    }
    if (std::filesystem::is_regular_file(bioTaggerPath, ec)) {
        (void)stage1_.initBioTagger(bioTaggerPath);
    }
    if (std::filesystem::is_regular_file(rerankerV2Path, ec)) {
        (void)rerankerV2_.init(rerankerV2Path);
    }
    enginesReady_ = true;
    return true;
}

bool EngineRuntime::loadEnDict(const std::filesystem::path& enDictPath) {
    if (!enginesReady_ || enDictPath.empty()) return false;
    return stage1_.initEnDict(enDictPath);
}

bool EngineRuntime::loadBioTagger(const std::filesystem::path& bioTaggerPath) {
    if (!enginesReady_ || bioTaggerPath.empty()) return false;
    return stage1_.initBioTagger(bioTaggerPath);
}

bool EngineRuntime::loadRerankerV2(const std::filesystem::path& rerankerV2Path) {
    if (!enginesReady_ || rerankerV2Path.empty()) return false;
    return rerankerV2_.init(rerankerV2Path);
}

EngineRuntime::FileStamp EngineRuntime::probeFileStamp(const std::filesystem::path& path) noexcept {
    FileStamp st;
    if (path.empty()) return st;
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec) {
        // 未存在時は ENOENT 相当で exists=false を返す（存在せず→新規作成を検知するため）
        if (!std::filesystem::exists(path, ec) && !ec) {
            st.valid  = true;
            st.exists = false;
        }
        return st;
    }
    if (status.type() == std::filesystem::file_type::not_found) {
        st.valid  = true;
        st.exists = false;
        return st;
    }
    st.valid  = true;
    st.exists = true;
    if (!std::filesystem::is_regular_file(status)) {
        st.mtime = {};
        st.size  = 0;
        return st;
    }
    st.mtime = std::filesystem::last_write_time(path, ec);
    if (ec) {
        st.valid = false;
        return st;
    }
    st.size = std::filesystem::file_size(path, ec);
    if (ec) {
        st.valid = false;
        return st;
    }
    return st;
}

std::filesystem::path EngineRuntime::resolveUserDictPathLocked() const {
    if (!configuredUserDictPath_.empty()) {
        return configuredUserDictPath_;
    }
    if (!configuredUserDataDir_.empty()) {
        return configuredUserDataDir_ / "user_dict.tsv";
    }
    const auto defDir = platform::defaultUserDataDir();
    if (!defDir.empty()) {
        return defDir / "user_dict.tsv";
    }
    return {};
}

void EngineRuntime::applyConfig(const MokzConfig& config) {
    std::lock_guard<std::mutex> lock(configMutex_);
    config_ = config;
    profileAtomic_.store(static_cast<uint8_t>(config_.profile), std::memory_order_release);
    userDictEnabled_.store(config_.userDict, std::memory_order_release);
    userDictRescoreEnabled_.store(config_.userDictRescore, std::memory_order_release);
    learningRescoreEnabled_.store(config_.learningRescore, std::memory_order_release);
    userDict_.setEnabled(config_.userDict);
    history_.setLearningEnabled(config_.learning);
}

MokzConfig EngineRuntime::config() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    return config_;
}

std::string EngineRuntime::formatConfigSummary() const {
    const MokzConfig cfg = config();
    std::string out;
    out.reserve(64);
    out += "profile=";
    out += toString(cfg.profile);
    out += " user_dict=";
    out += toBoolString(cfg.userDict);
    out += " learning=";
    out += toBoolString(cfg.learning);
    return out;
}

std::string EngineRuntime::formatDetailedConfigSummary() const {
    const MokzConfig cfg = config();
    std::string out;
    out.reserve(128);
    out += "profile=";
    out += toString(cfg.profile);
    out += " user_dict=";
    out += toBoolString(cfg.userDict);
    out += " user_dict_rescore=";
    out += toBoolString(cfg.userDictRescore);
    out += " learning=";
    out += toBoolString(cfg.learning);
    out += " learning_rescore=";
    out += toBoolString(cfg.learningRescore);
    return out;
}

std::vector<std::string> EngineRuntime::loadAndApplyConfigFile(
    const std::filesystem::path& configPath) {
    std::lock_guard<std::mutex> lock(configMutex_);
    const std::filesystem::path target =
        configPath.empty() ? resolveDefaultConfigPath() : configPath;
    configuredConfigPath_ = target;
    configWatching_       = true;

    ConfigLoadResult loaded = loadConfigFile(target);
    if (loaded.readFailed) {
        // 読込失敗時は stamp を進めず既定値を維持して次回再試行する
        lastConfigStamp_ = {};
        return std::move(loaded.warnings);
    }
    lastConfigStamp_ = probeFileStamp(target);
    config_ = loaded.config;
    profileAtomic_.store(static_cast<uint8_t>(config_.profile), std::memory_order_release);
    userDictEnabled_.store(config_.userDict, std::memory_order_release);
    userDictRescoreEnabled_.store(config_.userDictRescore, std::memory_order_release);
    learningRescoreEnabled_.store(config_.learningRescore, std::memory_order_release);
    userDict_.setEnabledNoLoad(config_.userDict);
    if (!config_.userDict) {
        lastUserDictStamp_ = {};
    }
    history_.setLearningEnabled(config_.learning);
    return std::move(loaded.warnings);
}

EngineRuntime::ConfigReloadResult EngineRuntime::reloadConfigAndUserDictIfChanged() {
    ConfigReloadResult res;
    std::lock_guard<std::mutex> lock(configMutex_);
    res.activeProfile = config_.profile;
    if (!configWatching_) {
        return res;
    }

    const std::filesystem::path cfgTarget =
        configuredConfigPath_.empty() ? resolveDefaultConfigPath() : configuredConfigPath_;
    const FileStamp cfgStamp = probeFileStamp(cfgTarget);
    const bool prevUserDict  = config_.userDict;

    if (cfgStamp.valid && cfgStamp != lastConfigStamp_) {
        ConfigLoadResult loaded = loadConfigFile(cfgTarget);
        res.warnings.insert(res.warnings.end(),
                            std::make_move_iterator(loaded.warnings.begin()),
                            std::make_move_iterator(loaded.warnings.end()));
        if (!loaded.readFailed) {
            lastConfigStamp_ = cfgStamp;
            config_          = loaded.config;
            profileAtomic_.store(static_cast<uint8_t>(config_.profile), std::memory_order_release);
            userDictEnabled_.store(config_.userDict, std::memory_order_release);
            userDictRescoreEnabled_.store(config_.userDictRescore, std::memory_order_release);
            learningRescoreEnabled_.store(config_.learningRescore, std::memory_order_release);
            history_.setLearningEnabled(config_.learning);

            if (!config_.userDict) {
                userDict_.setEnabledNoLoad(false);
                lastUserDictStamp_ = {};
                if (prevUserDict) {
                    res.userDictChanged = true;
                }
            } else if (!prevUserDict) {
                userDict_.setEnabledNoLoad(true);
                const std::filesystem::path udTarget = resolveUserDictPathLocked();
                if (!udTarget.empty()) {
                    const FileStamp udStamp = probeFileStamp(udTarget);
                    auto udWarnings = userDict_.loadFromFile(udTarget);
                    if (userDict_.lastLoadSucceeded()) {
                        lastUserDictStamp_ = udStamp;
                    } else {
                        lastUserDictStamp_ = {};
                    }
                    res.warnings.insert(res.warnings.end(),
                                        std::make_move_iterator(udWarnings.begin()),
                                        std::make_move_iterator(udWarnings.end()));
                }
                res.userDictChanged = true;
            }
            res.configChanged = true;
        }
    }

    if (config_.userDict && !res.userDictChanged) {
        const std::filesystem::path udTarget = resolveUserDictPathLocked();
        if (!udTarget.empty()) {
            const FileStamp udStamp = probeFileStamp(udTarget);
            if (udStamp.valid && udStamp != lastUserDictStamp_) {
                auto udWarnings = userDict_.loadFromFile(udTarget);
                if (userDict_.lastLoadSucceeded()) {
                    lastUserDictStamp_ = udStamp;
                    res.userDictChanged = true;
                }
                res.warnings.insert(res.warnings.end(),
                                    std::make_move_iterator(udWarnings.begin()),
                                    std::make_move_iterator(udWarnings.end()));
            }
        }
    }

    res.activeProfile = config_.profile;
    return res;
}

void EngineRuntime::setLearningEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(configMutex_);
    config_.learning = enabled;
    history_.setLearningEnabled(enabled);
}

void EngineRuntime::setUserDictEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(configMutex_);
    config_.userDict = enabled;
    userDictEnabled_.store(enabled, std::memory_order_release);
    userDict_.setEnabled(enabled);
    if (!enabled) {
        lastUserDictStamp_ = {};
    } else {
        const std::filesystem::path udTarget = resolveUserDictPathLocked();
        if (!udTarget.empty()) {
            lastUserDictStamp_ = probeFileStamp(udTarget);
        }
    }
}

void EngineRuntime::setUserDictRescoreEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(configMutex_);
    config_.userDictRescore = enabled;
    userDictRescoreEnabled_.store(enabled, std::memory_order_release);
}

void EngineRuntime::setLearningRescoreEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(configMutex_);
    config_.learningRescore = enabled;
    learningRescoreEnabled_.store(enabled, std::memory_order_release);
}

std::vector<std::string> EngineRuntime::loadUserDictFile(
    const std::filesystem::path& userDictPath) {
    std::lock_guard<std::mutex> lock(configMutex_);
    const std::filesystem::path target =
        userDictPath.empty() ? resolveUserDictPathLocked() : userDictPath;
    configuredUserDictPath_ = target;
    if (!config_.userDict) {
        userDict_.setPathNoLoad(target);
        lastUserDictStamp_ = {};
        return {};
    }
    auto warnings = userDict_.loadFromFile(target);
    if (userDict_.lastLoadSucceeded()) {
        lastUserDictStamp_ = probeFileStamp(target);
    } else {
        lastUserDictStamp_ = {};
    }
    return warnings;
}

void EngineRuntime::initHistoryOnly(const std::filesystem::path& userDataDir) {
    std::lock_guard<std::mutex> lock(configMutex_);
    configuredUserDataDir_ = userDataDir;
    if (userDataDir.empty()) {
        history_.initFromDefaultDir();
        // テスト独立性のため userDataDir 未指定時はホスト既定の user_dict.tsv を暗黙読込しない
        configuredUserDictPath_.clear();
        lastUserDictStamp_ = {};
        userDict_.clear();
    } else {
        history_.initFromDirectory(userDataDir);
        const std::filesystem::path udPath = userDataDir / "user_dict.tsv";
        configuredUserDictPath_ = udPath;
        if (configWatching_) {
            // フロント起動時は明示的な loadUserDictFile() で 1 回だけ読み込む（警告捕捉・二重読込防止）
            userDict_.setPathNoLoad(udPath);
            lastUserDictStamp_ = {};
        } else {
            userDict_.setPath(udPath);
            lastUserDictStamp_ = probeFileStamp(udPath);
        }
    }
}

bool EngineRuntime::init(const std::filesystem::path& dataDir,
                         const std::filesystem::path& userDataDir) {
    initHistoryOnly(userDataDir);
    return initEnginesOnly(dataDir);
}

void EngineRuntime::saveHistory() const {
    history_.save();
}

} // namespace mokz
