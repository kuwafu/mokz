#include "mokz/storage/user_dict.hpp"
#include "mokz/input/kana_utils.hpp"
#include <stage1_engine.hpp>

#include <algorithm>
#include <fstream>
#include <unordered_set>

namespace mokz {

namespace {

std::string_view trimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool isWhitespaceOnlyAscii(std::string_view sv) noexcept {
    for (char c : sv) {
        if (c != ' ' && c != '\t' && c != '\r') return false;
    }
    return true;
}

struct PairHash {
    size_t operator()(const std::pair<std::string_view, std::string_view>& p) const noexcept {
        const size_t h1 = std::hash<std::string_view>{}(p.first);
        const size_t h2 = std::hash<std::string_view>{}(p.second);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

size_t userDictMatchPrefixes(const void* ctx,
                             std::string_view yomiTail,
                             uint32_t* outIdx,
                             size_t* outYomiBytes,
                             size_t maxOut) noexcept {
    if (ctx == nullptr || outIdx == nullptr || outYomiBytes == nullptr || maxOut == 0u ||
        yomiTail.empty()) {
        return 0u;
    }
    const auto* snap = static_cast<const UserDictSnapshot*>(ctx);
    if (snap->entries.empty() || snap->maxYomiBytes == 0u) return 0u;

    size_t count = 0u;
    const size_t limitBytes = std::min(yomiTail.size(), snap->maxYomiBytes);
    size_t pos = 0u;
    while (pos < limitBytes && count < maxOut) {
        const size_t step = KanaUtils::nextUtf8Step(yomiTail, pos);
        if (step == 0u) break;
        pos += step;
        if (pos > limitBytes) break;

        const std::string_view pref = yomiTail.substr(0u, pos);
        const auto it = snap->exactRange.find(pref);
        if (it == snap->exactRange.end()) continue;
        for (size_t idx = it->second.first; idx < it->second.second && count < maxOut; ++idx) {
            outIdx[count]       = static_cast<uint32_t>(idx);
            outYomiBytes[count] = pos;
            ++count;
        }
    }
    return count;
}

hp_ime::UserDictNode userDictGetNode(const void* ctx, uint32_t idx) noexcept {
    const auto* snap = static_cast<const UserDictSnapshot*>(ctx);
    if (snap == nullptr || static_cast<size_t>(idx) >= snap->entries.size()) {
        return {};
    }
    const UserDictEntry& e = snap->entries[static_cast<size_t>(idx)];
    return hp_ime::UserDictNode{e.surface, e.leftPosId, e.rightPosId, e.cost};
}

} // namespace

std::vector<std::string> UserDictSnapshot::getExact(std::string_view yomi) const {
    std::vector<std::string> out;
    const auto it = exactRange.find(yomi);
    if (it == exactRange.end()) return out;
    out.reserve(it->second.second - it->second.first);
    for (size_t i = it->second.first; i < it->second.second; ++i) {
        out.push_back(entries[i].surface);
    }
    return out;
}

std::vector<std::string> UserDictSnapshot::getPrefix(std::string_view prefix,
                                                     size_t maxResults) const {
    std::vector<std::string> out;
    if (prefix.empty() || maxResults == 0u || entries.empty()) return out;

    auto it = std::lower_bound(
        entries.begin(), entries.end(), prefix,
        [](const UserDictEntry& e, std::string_view p) {
            return e.yomi < p;
        });
    for (; it != entries.end() && out.size() < maxResults; ++it) {
        if (it->yomi.size() < prefix.size() ||
            it->yomi.compare(0u, prefix.size(), prefix) != 0) {
            break;
        }
        out.push_back(it->surface);
    }
    return out;
}

hp_ime::UserDictView UserDictSnapshot::makeStage1View() const noexcept {
    if (entries.empty()) return {};
    return hp_ime::UserDictView{this, &userDictMatchPrefixes, &userDictGetNode};
}

std::optional<uint16_t> UserDict::mapPosCategoryToId(std::string_view category) noexcept {
    const std::string_view c = trimAscii(category);
    if (c.empty()) return kDefaultPosId;

    // リポジトリ内（node_scoring_config.hpp / stage1_engine.hpp）で検証済みの Mozc id.def ID のみ固定マッピングする。
    // 未検証のカテゴリ（副詞・感動詞・組織 等）は推測 ID を使わず nullopt を返し、呼び出し側で 1851 へフォールバック＋警告する。
    if (c == "名詞" || c == "一般名詞" || c == "名詞,一般") return uint16_t{1851u};
    if (c == "サ変名詞" || c == "サ変" || c == "名詞,サ変接続") return uint16_t{1841u};
    if (c == "固有名詞" || c == "名詞,固有名詞,一般") return uint16_t{1920u};
    if (c == "人名" || c == "名詞,固有名詞,人名,一般") return uint16_t{1921u};
    if (c == "名" || c == "名詞,固有名詞,人名,名") return uint16_t{1922u};
    if (c == "姓" || c == "名詞,固有名詞,人名,姓") return uint16_t{1923u};
    if (c == "地名" || c == "地域" || c == "名詞,固有名詞,地域,一般") return uint16_t{1924u};
    if (c == "接尾人名" || c == "名詞,接尾,人名") return uint16_t{1999u};
    if (c == "数" || c == "数詞" || c == "名詞,数") return uint16_t{2044u};
    return std::nullopt;
}

void UserDict::setEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool prev = enabled_;
    enabled_ = enabled;
    if (!enabled_) {
        activeSnapshot_.reset();
    } else if (!prev && !configuredPath_.empty()) {
        (void)loadFromFileLocked(configuredPath_);
    }
}

void UserDict::setEnabledNoLoad(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = enabled;
    if (!enabled_) {
        activeSnapshot_.reset();
    }
}

bool UserDict::isEnabled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return enabled_;
}

void UserDict::setPath(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    configuredPath_ = path;
    activeSnapshot_.reset();
    if (enabled_ && !configuredPath_.empty()) {
        (void)loadFromFileLocked(configuredPath_);
    }
}

void UserDict::setPathNoLoad(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    configuredPath_ = path;
    activeSnapshot_.reset();
}

const std::filesystem::path& UserDict::configuredPath() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return configuredPath_;
}

std::vector<std::string> UserDict::loadFromFile(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    configuredPath_ = path;
    if (!enabled_) {
        activeSnapshot_.reset();
        return {};
    }
    return loadFromFileLocked(path);
}

void UserDict::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    activeSnapshot_.reset();
}

std::shared_ptr<const UserDictSnapshot> UserDict::snapshot() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return activeSnapshot_;
}

std::vector<std::string> UserDict::getExact(std::string_view yomi) const {
    const auto snap = snapshot();
    if (!snap) return {};
    return snap->getExact(yomi);
}

std::vector<std::string> UserDict::getPrefix(std::string_view prefix, size_t maxResults) const {
    const auto snap = snapshot();
    if (!snap) return {};
    return snap->getPrefix(prefix, maxResults);
}

size_t UserDict::size() const noexcept {
    const auto snap = snapshot();
    return snap ? snap->size() : 0u;
}

std::vector<std::string> UserDict::loadFromFileLocked(const std::filesystem::path& path) {
    std::vector<std::string> warnings;
    activeSnapshot_.reset();
    if (path.empty()) return warnings;

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return warnings;
    }
    if (std::filesystem::is_symlink(path, ec) || !std::filesystem::is_regular_file(path, ec) || ec) {
        warnings.push_back("user_dict.tsv: skipped non-regular file or symlink");
        return warnings;
    }

    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec) {
        warnings.push_back("user_dict.tsv: failed to inspect file size");
        return warnings;
    }
    if (fsize > kMaxFileBytes) {
        warnings.push_back("user_dict.tsv: file exceeds max size limit (2 MiB), skipped");
        return warnings;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        warnings.push_back("user_dict.tsv: failed to open file");
        return warnings;
    }

    std::string content(static_cast<size_t>(fsize), '\0');
    if (fsize > 0u) {
        ifs.read(content.data(), static_cast<std::streamsize>(fsize));
        if (!ifs) {
            warnings.push_back("user_dict.tsv: failed to read file contents");
            return warnings;
        }
    }

    std::string_view view(content);
    if (view.size() >= 3u &&
        static_cast<unsigned char>(view[0]) == 0xEFu &&
        static_cast<unsigned char>(view[1]) == 0xBBu &&
        static_cast<unsigned char>(view[2]) == 0xBFu) {
        view.remove_prefix(3u);
    }

    auto snap = std::make_shared<UserDictSnapshot>();
    std::unordered_set<std::pair<std::string_view, std::string_view>, PairHash> seenPairs;

    size_t lineStart = 0u;
    size_t lineNo    = 0u;
    while (lineStart <= view.size()) {
        if (lineStart == view.size()) break;
        ++lineNo;
        const size_t nl = view.find('\n', lineStart);
        std::string_view line = (nl == std::string_view::npos)
                                    ? view.substr(lineStart)
                                    : view.substr(lineStart, nl - lineStart);
        lineStart = (nl == std::string_view::npos) ? view.size() : (nl + 1u);

        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1u);
        }
        if (line.find('\0') != std::string_view::npos) {
            warnings.push_back("user_dict.tsv: line " + std::to_string(lineNo) +
                               " contains NUL byte, skipped");
            continue;
        }
        if (isWhitespaceOnlyAscii(line)) {
            continue;
        }
        {
            size_t firstNonSpace = 0u;
            while (firstNonSpace < line.size() &&
                   (line[firstNonSpace] == ' ' || line[firstNonSpace] == '\t')) {
                ++firstNonSpace;
            }
            if (firstNonSpace < line.size() && line[firstNonSpace] == '#') {
                continue;
            }
        }
        if (!KanaUtils::isValidUtf8(line)) {
            warnings.push_back("user_dict.tsv: line " + std::to_string(lineNo) +
                               " contains invalid UTF-8, skipped");
            continue;
        }

        const size_t tab1 = line.find('\t');
        if (tab1 == std::string_view::npos) {
            warnings.push_back("user_dict.tsv: line " + std::to_string(lineNo) +
                               " missing tab delimiter, skipped");
            continue;
        }
        const size_t tab2 = line.find('\t', tab1 + 1u);
        if (tab2 != std::string_view::npos && line.find('\t', tab2 + 1u) != std::string_view::npos) {
            warnings.push_back("user_dict.tsv: line " + std::to_string(lineNo) +
                               " has more than 3 columns, skipped");
            continue;
        }

        const std::string_view yomi = line.substr(0u, tab1);
        const std::string_view surface =
            (tab2 == std::string_view::npos)
                ? line.substr(tab1 + 1u)
                : line.substr(tab1 + 1u, tab2 - (tab1 + 1u));
        const std::string_view posCol =
            (tab2 == std::string_view::npos) ? std::string_view{} : trimAscii(line.substr(tab2 + 1u));

        if (yomi.empty() || isWhitespaceOnlyAscii(yomi) ||
            surface.empty() || isWhitespaceOnlyAscii(surface)) {
            warnings.push_back("user_dict.tsv: line " + std::to_string(lineNo) +
                               " has empty reading or surface, skipped");
            continue;
        }

        if (seenPairs.count({yomi, surface}) > 0u) {
            warnings.push_back("user_dict.tsv: line " + std::to_string(lineNo) +
                               " duplicate entry skipped");
            continue;
        }
        if (snap->entries.size() >= kMaxEntries) {
            warnings.push_back("user_dict.tsv: entry limit reached (20000), truncating");
            break;
        }

        uint16_t posId = kDefaultPosId;
        if (!posCol.empty()) {
            const auto mapped = mapPosCategoryToId(posCol);
            if (mapped.has_value()) {
                posId = *mapped;
            } else {
                warnings.push_back("user_dict.tsv: line " + std::to_string(lineNo) +
                                   " unknown POS category, fallback to 1851");
                posId = kDefaultPosId;
            }
        }

        seenPairs.emplace(yomi, surface);
        if (yomi.size() > snap->maxYomiBytes) {
            snap->maxYomiBytes = yomi.size();
        }
        snap->entries.push_back(UserDictEntry{
            std::string(yomi), std::string(surface), posId, posId, kDefaultCost
        });
    }

    std::stable_sort(
        snap->entries.begin(), snap->entries.end(),
        [](const UserDictEntry& a, const UserDictEntry& b) {
            return a.yomi < b.yomi;
        });

    snap->exactRange.reserve(snap->entries.size());
    for (size_t i = 0u; i < snap->entries.size();) {
        size_t j = i + 1u;
        while (j < snap->entries.size() && snap->entries[j].yomi == snap->entries[i].yomi) {
            ++j;
        }
        snap->exactRange.emplace(snap->entries[i].yomi, std::make_pair(i, j));
        i = j;
    }

    activeSnapshot_ = std::move(snap);
    return warnings;
}

} // namespace mokz
