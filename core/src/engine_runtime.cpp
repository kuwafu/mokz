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

void EngineRuntime::initHistoryOnly(const std::filesystem::path& userDataDir) {
    if (userDataDir.empty()) {
        history_.initFromDefaultDir();
    } else {
        history_.initFromDirectory(userDataDir);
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
