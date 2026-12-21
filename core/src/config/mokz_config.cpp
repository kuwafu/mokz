#include "mokz/config/mokz_config.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mokz {

namespace {

constexpr std::size_t kMaxConfigFileBytes = 1024u * 1024u; // 1 MiB ガード

std::atomic<std::uint64_t> gTempCounter{0};

std::string_view trimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string toLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        const unsigned char uc = static_cast<unsigned char>(c);
        out.push_back(static_cast<char>(uc >= 'A' && uc <= 'Z' ? (uc - 'A' + 'a') : uc));
    }
    return out;
}

std::string_view stripUtf8Bom(std::string_view sv) noexcept {
    if (sv.size() >= 3u &&
        static_cast<unsigned char>(sv[0]) == 0xEFu &&
        static_cast<unsigned char>(sv[1]) == 0xBBu &&
        static_cast<unsigned char>(sv[2]) == 0xBFu) {
        sv.remove_prefix(3u);
    }
    return sv;
}

std::size_t findCommentStart(std::string_view line) noexcept {
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '#' || line[i] == ';') {
            return i;
        }
    }
    return std::string_view::npos;
}

std::string_view stripComment(std::string_view line) noexcept {
    const std::size_t pos = findCommentStart(line);
    if (pos == std::string_view::npos) {
        return line;
    }
    return line.substr(0, pos);
}

std::vector<std::string> splitLines(std::string_view text, bool& outHasCrlf) {
    std::vector<std::string> lines;
    outHasCrlf = false;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? text.substr(pos)
                                    : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            outHasCrlf = true;
            line.remove_suffix(1);
        }
        lines.emplace_back(line);
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return lines;
}

void setError(std::string* outError, std::string message) noexcept {
    if (!outError) return;
    try {
        *outError = std::move(message);
    } catch (...) {}
}

std::filesystem::path makeTempSiblingPath(const std::filesystem::path& targetPath) {
    const std::uint64_t seq = gTempCounter.fetch_add(1u, std::memory_order_relaxed);
#if defined(_WIN32)
    const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
    std::wstring suffix = L".tmp." + std::to_wstring(pid) + L"." + std::to_wstring(seq);
    std::filesystem::path tmp = targetPath;
    tmp += suffix;
    return tmp;
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
    std::string suffix = ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
    std::filesystem::path tmp = targetPath;
    tmp += suffix;
    return tmp;
#endif
}

#if !defined(_WIN32)
bool writeAllFd(int fd, const char* data, std::size_t size) noexcept {
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = ::write(fd, data + written, size - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        written += static_cast<std::size_t>(n);
    }
    return true;
}

void fsyncDirNoexcept(const std::filesystem::path& dir) noexcept {
    const std::filesystem::path target = dir.empty() ? std::filesystem::path(".") : dir;
    const int dirFd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        while (::fsync(dirFd) != 0 && errno == EINTR) {}
        ::close(dirFd);
    }
}
#endif

std::string formatKeyLine(std::string_view key, std::string_view value) {
    std::string line;
    line.reserve(key.size() + 3u + value.size());
    line.append(key);
    line.append(" = ");
    line.append(value);
    return line;
}

// 既存行のインラインコメント・末尾空白を極力保ちつつ値だけ置換する
std::string replaceValuePreservingComment(std::string_view origLine,
                                          std::string_view newValue) {
    const std::size_t commentPos = findCommentStart(origLine);
    const std::string_view body =
        (commentPos == std::string_view::npos) ? origLine : origLine.substr(0, commentPos);
    const std::string_view comment =
        (commentPos == std::string_view::npos) ? std::string_view{} : origLine.substr(commentPos);

    const std::size_t eqPos = body.find('=');
    if (eqPos == std::string_view::npos) {
        return std::string(origLine);
    }

    const std::string_view left = body.substr(0, eqPos + 1u);
    const std::string_view afterEq = body.substr(eqPos + 1u);

    std::size_t trailingStart = afterEq.size();
    while (trailingStart > 0 &&
           std::isspace(static_cast<unsigned char>(afterEq[trailingStart - 1u]))) {
        --trailingStart;
    }
    const std::string_view trailingWs = afterEq.substr(trailingStart);

    std::string out;
    out.reserve(left.size() + 1u + newValue.size() + trailingWs.size() + comment.size());
    out.append(left);
    out.push_back(' ');
    out.append(newValue);
    out.append(trailingWs);
    out.append(comment);
    return out;
}

} // namespace

std::string_view toString(KeymapProfile profile) noexcept {
    switch (profile) {
    case KeymapProfile::Mozc:  return "mozc";
    case KeymapProfile::MsIme: return "msime";
    }
    return "mozc";
}

std::string_view toBoolString(bool value) noexcept {
    return value ? "true" : "false";
}

std::optional<KeymapProfile> parseProfileValue(std::string_view raw) noexcept {
    const std::string norm = toLowerAscii(trimAscii(raw));
    if (norm == "mozc")  return KeymapProfile::Mozc;
    if (norm == "msime") return KeymapProfile::MsIme;
    return std::nullopt;
}

std::optional<bool> parseIniBoolValue(std::string_view raw) noexcept {
    const std::string norm = toLowerAscii(trimAscii(raw));
    if (norm == "true")  return true;
    if (norm == "false") return false;
    return std::nullopt;
}

std::optional<bool> parseCliToggleValue(std::string_view raw) noexcept {
    const std::string norm = toLowerAscii(trimAscii(raw));
    if (norm == "on")  return true;
    if (norm == "off") return false;
    return std::nullopt;
}

std::filesystem::path resolveDefaultConfigPath() {
#if defined(_WIN32)
    if (const wchar_t* overridePath = ::_wgetenv(L"MOKZ_CONFIG_PATH");
        overridePath && *overridePath) {
        return std::filesystem::path(overridePath);
    }
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localAppData)) &&
        localAppData != nullptr) {
        std::filesystem::path result(localAppData);
        ::CoTaskMemFree(localAppData);
        return result / L"Mokz" / L"config.ini";
    }
    if (const wchar_t* envLocal = ::_wgetenv(L"LOCALAPPDATA"); envLocal && *envLocal) {
        return std::filesystem::path(envLocal) / L"Mokz" / L"config.ini";
    }
    return {};
#else
    if (const char* overridePath = std::getenv("MOKZ_CONFIG_PATH");
        overridePath && *overridePath) {
        return std::filesystem::path(overridePath);
    }
    if (const char* xdgConfig = std::getenv("XDG_CONFIG_HOME"); xdgConfig && *xdgConfig) {
        const std::filesystem::path base(xdgConfig);
        if (base.is_absolute()) {
            return base / "mokz" / "config.ini";
        }
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config" / "mokz" / "config.ini";
    }
    return {};
#endif
}

std::string formatDefaultConfigFile(const MokzConfig& config) {
    std::string out;
    out.reserve(320);
    out += "# UI 公開項目（3項目固定）\n";
    out += "profile = ";
    out += toString(config.profile);
    out += "\n";
    out += "user_dict = ";
    out += toBoolString(config.userDict);
    out += "\n";
    out += "learning = ";
    out += toBoolString(config.learning);
    out += "\n\n";
    out += "# 上級者向け非公開項目（UI には表示しない）\n";
    out += "# パターンB: → で先頭文節を Δ 部分確定して進む\n";
    out += "commit_on_segment_move = ";
    out += toBoolString(config.commitOnSegmentMove);
    out += "\n";
    return out;
}

ConfigLoadResult parseConfigText(std::string_view text,
                                 const std::filesystem::path& sourcePath) {
    ConfigLoadResult result;
    result.path       = sourcePath;
    result.fileExists = true;

    const std::string_view cleanText = stripUtf8Bom(text);
    bool hasCrlf = false;
    const auto lines = splitLines(cleanText, hasCrlf);
    (void)hasCrlf;

    const MokzConfig defaults{};
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::size_t lineNo = i + 1u;
        const std::string_view body = trimAscii(stripComment(lines[i]));
        if (body.empty()) continue;

        const std::size_t eqPos = body.find('=');
        if (eqPos == std::string_view::npos) {
            result.warnings.push_back(
                "config.ini line " + std::to_string(lineNo) + ": missing '=' (ignored)");
            continue;
        }

        const std::string key = toLowerAscii(trimAscii(body.substr(0, eqPos)));
        const std::string val = toLowerAscii(trimAscii(body.substr(eqPos + 1u)));

        if (key == "profile") {
            const auto parsed = parseProfileValue(val);
            if (parsed.has_value()) {
                result.config.profile = *parsed;
            } else {
                result.config.profile = defaults.profile;
                result.warnings.push_back(
                    "config.ini line " + std::to_string(lineNo) +
                    ": invalid profile '" + val + "', falling back to '" +
                    std::string(toString(defaults.profile)) + "'");
            }
        } else if (key == "user_dict") {
            const auto parsed = parseIniBoolValue(val);
            if (parsed.has_value()) {
                result.config.userDict = *parsed;
            } else {
                result.config.userDict = defaults.userDict;
                result.warnings.push_back(
                    "config.ini line " + std::to_string(lineNo) +
                    ": invalid user_dict '" + val + "', falling back to '" +
                    std::string(toBoolString(defaults.userDict)) + "'");
            }
        } else if (key == "learning") {
            const auto parsed = parseIniBoolValue(val);
            if (parsed.has_value()) {
                result.config.learning = *parsed;
            } else {
                result.config.learning = defaults.learning;
                result.warnings.push_back(
                    "config.ini line " + std::to_string(lineNo) +
                    ": invalid learning '" + val + "', falling back to '" +
                    std::string(toBoolString(defaults.learning)) + "'");
            }
        } else if (key == "commit_on_segment_move") {
            const auto parsed = parseIniBoolValue(val);
            if (parsed.has_value()) {
                result.config.commitOnSegmentMove = *parsed;
            } else {
                result.config.commitOnSegmentMove = defaults.commitOnSegmentMove;
                result.warnings.push_back(
                    "config.ini line " + std::to_string(lineNo) +
                    ": invalid commit_on_segment_move '" + val + "', falling back to '" +
                    std::string(toBoolString(defaults.commitOnSegmentMove)) + "'");
            }
        } else if (key.empty()) {
            result.warnings.push_back(
                "config.ini line " + std::to_string(lineNo) + ": empty key name (ignored)");
        } else {
            result.warnings.push_back(
                "config.ini line " + std::to_string(lineNo) + ": unknown key '" + key + "' (ignored)");
        }
    }

    return result;
}

ConfigLoadResult loadConfigFile(const std::filesystem::path& path) {
    ConfigLoadResult result;
    result.path = path;

    if (path.empty()) {
        return result;
    }

    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        result.warnings.push_back("config.ini: failed to stat config file, using defaults");
        return result;
    }
    if (!exists) {
        return result;
    }

    result.fileExists = true;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        result.warnings.push_back("config.ini: target path is not a regular file, using defaults");
        return result;
    }

    const auto fileSize = std::filesystem::file_size(path, ec);
    if (ec || fileSize > kMaxConfigFileBytes) {
        result.warnings.push_back("config.ini: file size exceeds limit or unreadable, using defaults");
        return result;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        result.warnings.push_back("config.ini: failed to open for reading, using defaults");
        return result;
    }

    std::string content;
    content.resize(static_cast<std::size_t>(fileSize));
    if (fileSize > 0 && !ifs.read(content.data(), static_cast<std::streamsize>(fileSize))) {
        result.warnings.push_back("config.ini: failed to read content, using defaults");
        return result;
    }

    return parseConfigText(content, path);
}

bool writeTextFileAtomically(const std::filesystem::path& targetPath,
                             std::string_view content,
                             std::string* outError) noexcept {
    if (targetPath.empty()) {
        setError(outError, "config path is empty");
        return false;
    }

    try {
        std::error_code ec;
        if (targetPath.has_parent_path() && !targetPath.parent_path().empty()) {
            std::filesystem::create_directories(targetPath.parent_path(), ec);
            if (ec) {
                setError(outError, "failed to create config directory: " + ec.message());
                return false;
            }
        }

        const std::filesystem::path tmpPath = makeTempSiblingPath(targetPath);

#if defined(_WIN32)
        {
            std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                setError(outError, "failed to open temporary config file for write");
                return false;
            }
            if (!content.empty()) {
                ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
            }
            ofs.flush();
            if (!ofs.good()) {
                ofs.close();
                std::filesystem::remove(tmpPath, ec);
                setError(outError, "failed to flush temporary config file");
                return false;
            }
        }
        if (::MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
            const DWORD err = ::GetLastError();
            std::filesystem::remove(tmpPath, ec);
            setError(outError, "atomic rename failed (win32 error " + std::to_string(err) + ")");
            return false;
        }
        return true;
#else
        const int fd = ::open(tmpPath.c_str(),
                              O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                              0600);
        if (fd < 0) {
            setError(outError, "failed to open temporary config file for write");
            return false;
        }
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            ::unlink(tmpPath.c_str());
            setError(outError, "temporary config file is not a regular file");
            return false;
        }
        const bool wroteOk = content.empty() || writeAllFd(fd, content.data(), content.size());
        int syncRes = 0;
        if (wroteOk) {
            do {
                syncRes = ::fsync(fd);
            } while (syncRes != 0 && errno == EINTR);
        }
        const int closeRes = ::close(fd);
        if (!wroteOk || syncRes != 0 || closeRes != 0) {
            ::unlink(tmpPath.c_str());
            setError(outError, "failed to write/sync temporary config file");
            return false;
        }
        if (::rename(tmpPath.c_str(), targetPath.c_str()) != 0) {
            const int err = errno;
            ::unlink(tmpPath.c_str());
            setError(outError, "atomic rename failed (errno " + std::to_string(err) + ")");
            return false;
        }
        fsyncDirNoexcept(targetPath.parent_path());
        return true;
#endif
    } catch (const std::exception& e) {
        setError(outError, e.what());
        return false;
    } catch (...) {
        setError(outError, "unknown error while writing config file");
        return false;
    }
}

bool writeConfigFileAtomically(const std::filesystem::path& targetPath,
                               const MokzConfig& config,
                               std::string* outError) noexcept {
    try {
        const std::string text = formatDefaultConfigFile(config);
        return writeTextFileAtomically(targetPath, text, outError);
    } catch (const std::exception& e) {
        setError(outError, e.what());
        return false;
    } catch (...) {
        setError(outError, "unknown error while formatting config file");
        return false;
    }
}

bool updateConfigFileAtomically(const std::filesystem::path& targetPath,
                                const ConfigPatch& patch,
                                std::string* outError) noexcept {
    if (targetPath.empty()) {
        setError(outError, "config path is empty");
        return false;
    }

    try {
        std::error_code ec;
        const bool exists = std::filesystem::exists(targetPath, ec);
        if (ec) {
            setError(outError, "failed to stat existing config file: " + ec.message());
            return false;
        }

        if (!exists) {
            MokzConfig cfg;
            if (patch.profile.has_value())             cfg.profile             = *patch.profile;
            if (patch.userDict.has_value())            cfg.userDict            = *patch.userDict;
            if (patch.learning.has_value())            cfg.learning            = *patch.learning;
            if (patch.commitOnSegmentMove.has_value()) cfg.commitOnSegmentMove = *patch.commitOnSegmentMove;
            return writeConfigFileAtomically(targetPath, cfg, outError);
        }

        if (!std::filesystem::is_regular_file(targetPath, ec) || ec) {
            setError(outError, "config path is not a regular file");
            return false;
        }

        const auto fileSize = std::filesystem::file_size(targetPath, ec);
        if (ec || fileSize > kMaxConfigFileBytes) {
            setError(outError, "existing config file size exceeds limit or is unreadable");
            return false;
        }

        std::ifstream ifs(targetPath, std::ios::binary);
        if (!ifs) {
            setError(outError, "failed to open existing config file for reading");
            return false;
        }
        std::string raw;
        raw.resize(static_cast<std::size_t>(fileSize));
        if (fileSize > 0 && !ifs.read(raw.data(), static_cast<std::streamsize>(fileSize))) {
            setError(outError, "failed to read existing config file");
            return false;
        }
        ifs.close();

        const bool hadBom = (raw.size() >= 3u &&
                             static_cast<unsigned char>(raw[0]) == 0xEFu &&
                             static_cast<unsigned char>(raw[1]) == 0xBBu &&
                             static_cast<unsigned char>(raw[2]) == 0xBFu);
        const std::string_view cleanText = stripUtf8Bom(raw);
        bool hasCrlf = false;
        std::vector<std::string> lines = splitLines(cleanText, hasCrlf);

        bool updatedProfile = false;
        bool updatedUserDict = false;
        bool updatedLearning = false;
        bool updatedCommitOnMove = false;

        for (std::string& line : lines) {
            const std::string_view body = trimAscii(stripComment(line));
            if (body.empty()) continue;
            const std::size_t eqPos = body.find('=');
            if (eqPos == std::string_view::npos) continue;

            const std::string key = toLowerAscii(trimAscii(body.substr(0, eqPos)));
            if (key == "profile" && patch.profile.has_value()) {
                line = replaceValuePreservingComment(line, toString(*patch.profile));
                updatedProfile = true;
            } else if (key == "user_dict" && patch.userDict.has_value()) {
                line = replaceValuePreservingComment(line, toBoolString(*patch.userDict));
                updatedUserDict = true;
            } else if (key == "learning" && patch.learning.has_value()) {
                line = replaceValuePreservingComment(line, toBoolString(*patch.learning));
                updatedLearning = true;
            } else if (key == "commit_on_segment_move" && patch.commitOnSegmentMove.has_value()) {
                line = replaceValuePreservingComment(line, toBoolString(*patch.commitOnSegmentMove));
                updatedCommitOnMove = true;
            }
        }

        if (patch.profile.has_value() && !updatedProfile) {
            lines.push_back(formatKeyLine("profile", toString(*patch.profile)));
        }
        if (patch.userDict.has_value() && !updatedUserDict) {
            lines.push_back(formatKeyLine("user_dict", toBoolString(*patch.userDict)));
        }
        if (patch.learning.has_value() && !updatedLearning) {
            lines.push_back(formatKeyLine("learning", toBoolString(*patch.learning)));
        }
        if (patch.commitOnSegmentMove.has_value() && !updatedCommitOnMove) {
            lines.push_back(formatKeyLine("commit_on_segment_move", toBoolString(*patch.commitOnSegmentMove)));
        }

        const std::string_view eol = hasCrlf ? "\r\n" : "\n";
        std::string output;
        output.reserve(raw.size() + 128u);
        if (hadBom) {
            output.append("\xEF\xBB\xBF", 3u);
        }
        for (const std::string& line : lines) {
            output.append(line);
            output.append(eol);
        }

        return writeTextFileAtomically(targetPath, output, outError);
    } catch (const std::exception& e) {
        setError(outError, e.what());
        return false;
    } catch (...) {
        setError(outError, "unknown error while updating config file");
        return false;
    }
}

} // namespace mokz
