#pragma once

#include "mokz/storage/user_dict_bin.hpp"
#include "mokz/storage/user_dict_import.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hp_ime {
struct UserDictView;
}

namespace mokz {

struct UserDictEntry {
    std::string yomi;
    std::string surface;
    uint16_t    leftPosId  = 1851u; // Mozc id.def: 名詞,一般
    uint16_t    rightPosId = 1851u;
    int16_t     cost       = 1500;
};

struct UserDictSnapshot {
    std::vector<UserDictEntry>                                   entries;
    std::unordered_map<std::string_view, std::pair<size_t, size_t>> exactRange;
    size_t                                                       maxYomiBytes = 0;

    bool empty() const noexcept { return entries.empty(); }
    size_t size() const noexcept { return entries.size(); }

    std::vector<std::string> getExact(std::string_view yomi) const;
    std::vector<std::string> getPrefix(std::string_view prefix, size_t maxResults = 50) const;

    // Stage1Engine::decodeTopN へ渡すゼロヒープ参照ビュー（本スナップショットの生存期間中有効）
    hp_ime::UserDictView makeStage1View() const noexcept;
};

// 手動 TSV ユーザー辞書（user_dict.tsv）ローダー。
// 形式: UTF-8（BOM 任意）、タブ区切り「読み\t表記\t品詞」。# コメント行と空行は無視。
// user_dict = false 時はファイルを破壊せずメモリから除外・読込スキップする。
class UserDict {
public:
    static constexpr size_t   kMaxFileBytes = kUserDictMaxFileBytes; // 2 MiB (共通上限)
    static constexpr size_t   kMaxEntries   = 20000u;
    static constexpr size_t   kMaxWarnings  = 64u;
    static constexpr uint16_t kDefaultPosId = 1851u; // 名詞,一般
    static constexpr int16_t  kDefaultCost  = 1500;

    UserDict() = default;

    // 主要カテゴリ名 -> リポジトリ内で検証済みの Mozc id.def 品詞 ID 固定マップ
    static std::optional<uint16_t> mapPosCategoryToId(std::string_view category) noexcept;

    void setEnabled(bool enabled);
    void setEnabledNoLoad(bool enabled);
    bool isEnabled() const noexcept;

    void setPath(const std::filesystem::path& path);
    void setPathNoLoad(const std::filesystem::path& path);
    const std::filesystem::path& configuredPath() const noexcept;

    // TSV を読み込んで不変スナップショットを差し替える。1 行警告メッセージ列を返す。
    // 読込失敗時は直前の有効スナップショットを維持し、lastLoadSucceeded() が false を返す。
    std::vector<std::string> loadFromFile(const std::filesystem::path& path);
    bool lastLoadSucceeded() const noexcept;
    void clear();

    std::shared_ptr<const UserDictSnapshot> snapshot() const noexcept;
    std::shared_ptr<const MappedUserDict> mappedSnapshot() const noexcept;
    uint64_t mappedGeneration() const noexcept;
    std::filesystem::path mappedBinPath() const;
    std::vector<std::string> getExact(std::string_view yomi) const;
    std::vector<std::string> getPrefix(std::string_view prefix, size_t maxResults = 50) const;
    size_t size() const noexcept;

private:
    struct RetiredBin {
        std::filesystem::path             path;
        std::weak_ptr<const MappedUserDict> ref;
    };

    std::vector<std::string> loadFromFileLocked(const std::filesystem::path& path);

    mutable std::mutex                      mutex_;
    bool                                    enabled_ = true;
    bool                                    lastLoadSucceeded_ = true;
    std::filesystem::path                   configuredPath_;
    std::shared_ptr<const UserDictSnapshot> activeSnapshot_;
    std::shared_ptr<const MappedUserDict>   mappedDict_;
    std::filesystem::path                   currentBinPath_;
    std::vector<RetiredBin>                 retiredBins_;
    uint64_t                                nextGeneration_ = 1u;
};

} // namespace mokz
