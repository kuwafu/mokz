#include "mokz/config/mokz_config.hpp"
#include "mokz/storage/user_dict_import.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

constexpr int kExitOk       = 0;
constexpr int kExitIoError  = 1;
constexpr int kExitBadUsage = 2;

bool isInteractiveTty() noexcept {
#if defined(_WIN32)
    return ::_isatty(::_fileno(stdin)) != 0 && ::_isatty(::_fileno(stdout)) != 0;
#else
    return ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
#endif
}

std::string pathToUtf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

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

void printUsage(std::ostream& os) {
    os << "Usage:\n"
       << "  mokz --version                           Show version\n"
       << "  mokz config                              Interactive wizard (TTY only)\n"
       << "  mokz config --profile <mozc|msime>       Update keymap profile\n"
       << "  mokz config --user-dict <on|off>         Update manual TSV user dictionary setting\n"
       << "  mokz config --user-dict-rescore <on|off> Update user dictionary rescoring setting\n"
       << "  mokz config --learning <on|off>          Update learning/history setting\n"
       << "  mokz config --learning-rescore <on|off>  Update learning/history rescoring setting\n"
       << "  mokz config --show                       Show effective settings and config.ini path\n"
       << "  mokz config --reset                      Regenerate config.ini with default values\n"
       << "  mokz dict import <file...>               Import TSV user dictionary file(s)\n"
       << "  mokz dict export <path>                  Export user_dict.tsv as UTF-8 TSV\n";
}

void printWarnings(const mokz::ConfigLoadResult& loaded) {
    for (const auto& w : loaded.warnings) {
        std::cerr << "Warning: " << w << "\n";
    }
}

void printEffectiveConfig(const mokz::ConfigLoadResult& loaded) {
    std::cout << "config_path = " << pathToUtf8(loaded.path) << "\n"
              << "exists = " << (loaded.fileExists ? "true" : "false") << "\n"
              << "profile = " << mokz::toString(loaded.config.profile) << "\n"
              << "user_dict = " << mokz::toBoolString(loaded.config.userDict) << "\n"
              << "user_dict_rescore = " << mokz::toBoolString(loaded.config.userDictRescore) << "\n"
              << "learning = " << mokz::toBoolString(loaded.config.learning) << "\n"
              << "learning_rescore = " << mokz::toBoolString(loaded.config.learningRescore) << "\n"
              << "commit_on_segment_move = "
              << mokz::toBoolString(loaded.config.commitOnSegmentMove) << "\n";
}

std::optional<std::string> readLinePrompt(std::string_view prompt) {
    std::cout << prompt << std::flush;
    std::string line;
    if (!std::getline(std::cin, line)) {
        return std::nullopt;
    }
    return line;
}

int runInteractiveWizard(const std::filesystem::path& configPath) {
    const mokz::ConfigLoadResult current = mokz::loadConfigFile(configPath);
    printWarnings(current);

    std::cout << "Mokz Configuration Wizard\n"
              << "Config file: " << pathToUtf8(configPath) << "\n\n";

    // 1. profile
    mokz::KeymapProfile chosenProfile = current.config.profile;
    for (;;) {
        const auto lineOpt = readLinePrompt(
            "Keymap profile (1) Mozc互換  2) MS-IME互換 [default: " +
            std::string(current.config.profile == mokz::KeymapProfile::Mozc ? "1" : "2") +
            "]: ");
        if (!lineOpt.has_value()) {
            std::cerr << "Error: input closed before completing wizard.\n";
            return kExitBadUsage;
        }
        const std::string ans = toLowerAscii(trimAscii(*lineOpt));
        if (ans.empty()) {
            break;
        }
        if (ans == "1" || ans == "mozc") {
            chosenProfile = mokz::KeymapProfile::Mozc;
            break;
        }
        if (ans == "2" || ans == "msime") {
            chosenProfile = mokz::KeymapProfile::MsIme;
            break;
        }
        std::cout << "Please enter 1 (mozc) or 2 (msime).\n";
    }

    // 2. user_dict (+ user_dict_rescore: 親 OFF 時は既存値を非破壊で保持)
    bool chosenUserDict = current.config.userDict;
    for (;;) {
        const auto lineOpt = readLinePrompt(
            "Enable user_dict (on/off) [default: " +
            std::string(current.config.userDict ? "on" : "off") + "]: ");
        if (!lineOpt.has_value()) {
            std::cerr << "Error: input closed before completing wizard.\n";
            return kExitBadUsage;
        }
        const std::string ans = toLowerAscii(trimAscii(*lineOpt));
        if (ans.empty()) {
            break;
        }
        if (const auto parsed = mokz::parseCliToggleValue(ans); parsed.has_value()) {
            chosenUserDict = *parsed;
            break;
        }
        std::cout << "Please enter 'on' or 'off'.\n";
    }

    bool chosenUserDictRescore = current.config.userDictRescore;
    if (chosenUserDict) {
        for (;;) {
            const auto lineOpt = readLinePrompt(
                "Enable user_dict_rescore (on/off) [default: " +
                std::string(current.config.userDictRescore ? "on" : "off") + "]: ");
            if (!lineOpt.has_value()) {
                std::cerr << "Error: input closed before completing wizard.\n";
                return kExitBadUsage;
            }
            const std::string ans = toLowerAscii(trimAscii(*lineOpt));
            if (ans.empty()) {
                break;
            }
            if (const auto parsed = mokz::parseCliToggleValue(ans); parsed.has_value()) {
                chosenUserDictRescore = *parsed;
                break;
            }
            std::cout << "Please enter 'on' or 'off'.\n";
        }
    }

    // 3. learning (+ learning_rescore: 親 OFF 時は既存値を非破壊で保持)
    bool chosenLearning = current.config.learning;
    for (;;) {
        const auto lineOpt = readLinePrompt(
            "Enable learning (on/off) [default: " +
            std::string(current.config.learning ? "on" : "off") + "]: ");
        if (!lineOpt.has_value()) {
            std::cerr << "Error: input closed before completing wizard.\n";
            return kExitBadUsage;
        }
        const std::string ans = toLowerAscii(trimAscii(*lineOpt));
        if (ans.empty()) {
            break;
        }
        if (const auto parsed = mokz::parseCliToggleValue(ans); parsed.has_value()) {
            chosenLearning = *parsed;
            break;
        }
        std::cout << "Please enter 'on' or 'off'.\n";
    }

    bool chosenLearningRescore = current.config.learningRescore;
    if (chosenLearning) {
        for (;;) {
            const auto lineOpt = readLinePrompt(
                "Enable learning_rescore (on/off) [default: " +
                std::string(current.config.learningRescore ? "on" : "off") + "]: ");
            if (!lineOpt.has_value()) {
                std::cerr << "Error: input closed before completing wizard.\n";
                return kExitBadUsage;
            }
            const std::string ans = toLowerAscii(trimAscii(*lineOpt));
            if (ans.empty()) {
                break;
            }
            if (const auto parsed = mokz::parseCliToggleValue(ans); parsed.has_value()) {
                chosenLearningRescore = *parsed;
                break;
            }
            std::cout << "Please enter 'on' or 'off'.\n";
        }
    }

    // 4. Save confirmation
    std::cout << "\nSelected settings:\n"
              << "  profile           = " << mokz::toString(chosenProfile) << "\n"
              << "  user_dict         = " << (chosenUserDict ? "on" : "off") << "\n"
              << "  user_dict_rescore = " << (chosenUserDictRescore ? "on" : "off") << "\n"
              << "  learning          = " << (chosenLearning ? "on" : "off") << "\n"
              << "  learning_rescore  = " << (chosenLearningRescore ? "on" : "off") << "\n";

    bool shouldSave = true;
    for (;;) {
        const auto lineOpt = readLinePrompt("Save to config.ini? [Y/n]: ");
        if (!lineOpt.has_value()) {
            std::cerr << "Error: input closed before confirmation.\n";
            return kExitBadUsage;
        }
        const std::string ans = toLowerAscii(trimAscii(*lineOpt));
        if (ans.empty() || ans == "y" || ans == "yes") {
            shouldSave = true;
            break;
        }
        if (ans == "n" || ans == "no") {
            shouldSave = false;
            break;
        }
        std::cout << "Please enter 'y' or 'n'.\n";
    }

    if (!shouldSave) {
        std::cout << "Cancelled. No changes written.\n";
        return kExitOk;
    }

    mokz::ConfigPatch patch;
    patch.profile         = chosenProfile;
    patch.userDict        = chosenUserDict;
    patch.userDictRescore = chosenUserDictRescore;
    patch.learning        = chosenLearning;
    patch.learningRescore = chosenLearningRescore;

    std::string err;
    if (!mokz::updateConfigFileAtomically(configPath, patch, &err)) {
        std::cerr << "Error: failed to save config.ini: " << err << "\n";
        return kExitIoError;
    }
    std::cout << "Saved: " << pathToUtf8(configPath) << "\n";
    return kExitOk;
}

int runConfigCommand(int argc, char** argv) {
    const std::filesystem::path configPath = mokz::resolveDefaultConfigPath();
    if (configPath.empty()) {
        std::cerr << "Error: could not determine config.ini path.\n";
        return kExitIoError;
    }

    if (argc == 2) {
        if (!isInteractiveTty()) {
            std::cerr << "Error: interactive wizard requires a TTY. "
                      << "Use flags such as --profile, --user-dict, --learning, --show, or --reset.\n";
            return kExitBadUsage;
        }
        return runInteractiveWizard(configPath);
    }

    mokz::ConfigPatch patch;
    bool showFlag  = false;
    bool resetFlag = false;

    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            printUsage(std::cout);
            return kExitOk;
        }
        if (arg == "--show") {
            showFlag = true;
            continue;
        }
        if (arg == "--reset") {
            resetFlag = true;
            continue;
        }
        if (arg == "--profile") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --profile requires a value (mozc|msime).\n";
                return kExitBadUsage;
            }
            const auto parsed = mokz::parseProfileValue(argv[++i]);
            if (!parsed.has_value()) {
                std::cerr << "Error: invalid --profile value '" << argv[i]
                          << "' (expected mozc or msime).\n";
                return kExitBadUsage;
            }
            patch.profile = *parsed;
            continue;
        }
        if (arg == "--user-dict") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --user-dict requires a value (on|off).\n";
                return kExitBadUsage;
            }
            const auto parsed = mokz::parseCliToggleValue(argv[++i]);
            if (!parsed.has_value()) {
                std::cerr << "Error: invalid --user-dict value '" << argv[i]
                          << "' (expected on or off).\n";
                return kExitBadUsage;
            }
            patch.userDict = *parsed;
            continue;
        }
        if (arg == "--user-dict-rescore") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --user-dict-rescore requires a value (on|off).\n";
                return kExitBadUsage;
            }
            const auto parsed = mokz::parseCliToggleValue(argv[++i]);
            if (!parsed.has_value()) {
                std::cerr << "Error: invalid --user-dict-rescore value '" << argv[i]
                          << "' (expected on or off).\n";
                return kExitBadUsage;
            }
            patch.userDictRescore = *parsed;
            continue;
        }
        if (arg == "--learning") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --learning requires a value (on|off).\n";
                return kExitBadUsage;
            }
            const auto parsed = mokz::parseCliToggleValue(argv[++i]);
            if (!parsed.has_value()) {
                std::cerr << "Error: invalid --learning value '" << argv[i]
                          << "' (expected on or off).\n";
                return kExitBadUsage;
            }
            patch.learning = *parsed;
            continue;
        }
        if (arg == "--learning-rescore") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --learning-rescore requires a value (on|off).\n";
                return kExitBadUsage;
            }
            const auto parsed = mokz::parseCliToggleValue(argv[++i]);
            if (!parsed.has_value()) {
                std::cerr << "Error: invalid --learning-rescore value '" << argv[i]
                          << "' (expected on or off).\n";
                return kExitBadUsage;
            }
            patch.learningRescore = *parsed;
            continue;
        }

        std::cerr << "Error: unknown option '" << arg << "'.\n";
        printUsage(std::cerr);
        return kExitBadUsage;
    }

    if (resetFlag && !patch.empty()) {
        std::cerr << "Error: --reset cannot be combined with update flags.\n";
        return kExitBadUsage;
    }

    std::string err;
    if (resetFlag) {
        if (!mokz::writeConfigFileAtomically(configPath, mokz::MokzConfig{}, &err)) {
            std::cerr << "Error: failed to reset config.ini: " << err << "\n";
            return kExitIoError;
        }
    } else if (!patch.empty()) {
        if (!mokz::updateConfigFileAtomically(configPath, patch, &err)) {
            std::cerr << "Error: failed to update config.ini: " << err << "\n";
            return kExitIoError;
        }
    }

    if (showFlag) {
        const mokz::ConfigLoadResult loaded = mokz::loadConfigFile(configPath);
        printWarnings(loaded);
        printEffectiveConfig(loaded);
    }

    return kExitOk;
}

std::filesystem::path resolveDefaultUserDictPath() {
#if defined(_WIN32)
    if (const wchar_t* overridePath = ::_wgetenv(L"MOKZ_USER_DICT_PATH");
        overridePath && *overridePath) {
        return std::filesystem::path(overridePath);
    }
    const std::filesystem::path cfgPath = mokz::resolveDefaultConfigPath();
    if (cfgPath.empty()) return {};
    return cfgPath.parent_path() / L"user_dict.tsv";
#else
    if (const char* overridePath = std::getenv("MOKZ_USER_DICT_PATH");
        overridePath && *overridePath) {
        return std::filesystem::path(overridePath);
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".local" / "share" / "fcitx5" / "mokz" / "user_dict.tsv";
    }
    return {};
#endif
}

int runDictCommand(int argc, char** argv) {
    if (argc < 3) {
        printUsage(std::cerr);
        return kExitBadUsage;
    }
    const std::string_view sub(argv[2]);
    if (sub == "--help" || sub == "-h") {
        printUsage(std::cout);
        return kExitOk;
    }
    if (sub == "export") {
        if (argc != 4) {
            printUsage(std::cerr);
            return kExitBadUsage;
        }
        const std::filesystem::path sourceDictPath = resolveDefaultUserDictPath();
        if (sourceDictPath.empty()) {
            std::cerr << "Error: could not determine user_dict.tsv path.\n";
            return kExitIoError;
        }
        const std::filesystem::path destPath(argv[3]);
        const mokz::UserDictExportResult res = mokz::exportUserDictFile(sourceDictPath, destPath);
        if (!res.ok) {
            std::cerr << "Error: " << res.errorReason << "\n";
            return kExitIoError;
        }
        std::cout << "エクスポート完了: " << res.entryCount << " 件 -> " << pathToUtf8(destPath) << "\n";
        return kExitOk;
    }
    if (sub != "import" || argc < 4) {
        printUsage(std::cerr);
        return kExitBadUsage;
    }

    const std::filesystem::path targetDictPath = resolveDefaultUserDictPath();
    if (targetDictPath.empty()) {
        std::cerr << "Error: could not determine user_dict.tsv path.\n";
        return kExitIoError;
    }

    const bool multiFile = (argc - 3 > 1);
    bool   anySucceeded  = false;
    size_t totalAdded    = 0u;
    size_t totalDup      = 0u;
    size_t totalInvalid  = 0u;
    std::vector<std::string> failedLines;
    std::vector<std::string> sampleLines;

    for (int i = 3; i < argc; ++i) {
        const std::filesystem::path srcPath(argv[i]);
        const mokz::UserDictImportResult res = mokz::importUserDictFile(srcPath, targetDictPath);
        const std::string name = pathToUtf8(srcPath.filename());
        if (!res.ok) {
            std::string line;
            if (multiFile && !name.empty()) {
                line = name + ": ";
            }
            line += res.errorReason;
            failedLines.push_back(std::move(line));
            continue;
        }
        anySucceeded = true;
        totalAdded   += res.addedCount;
        totalDup     += res.duplicateCount;
        totalInvalid += res.invalidCount;
        for (const auto& sample : res.invalidSamples) {
            if (sampleLines.size() >= mokz::kUserDictImportMaxSamples) break;
            std::string sLine = "  ";
            if (multiFile && !name.empty()) {
                sLine += name + " ";
            }
            sLine += "L" + std::to_string(sample.lineNo) + ": " + sample.reason;
            sampleLines.push_back(std::move(sLine));
        }
    }

    if (!anySucceeded) {
        for (const auto& line : failedLines) {
            std::cout << line << "\n";
        }
        std::cout << "既存の user_dict.tsv は変更されていません。\n";
        return kExitIoError;
    }

    std::cout << "追加 " << totalAdded
              << " 件 / 重複スキップ " << totalDup
              << " 件 / 読み込み不可 " << totalInvalid << " 件\n";
    if (totalInvalid > 0u && !sampleLines.empty()) {
        std::cout << "\n読み込み不可（先頭 " << sampleLines.size() << " 件）:\n";
        for (const auto& sLine : sampleLines) {
            std::cout << sLine << "\n";
        }
    }
    if (!failedLines.empty()) {
        std::cout << "\n取り込めなかったファイル:\n";
        for (const auto& fLine : failedLines) {
            std::cout << "  " << fLine << "\n";
        }
        return kExitIoError;
    }
    return kExitOk;
}

} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);
#endif

    if (argc < 2) {
        printUsage(std::cerr);
        return kExitBadUsage;
    }

    const std::string_view cmd(argv[1]);
    if (cmd == "--help" || cmd == "-h") {
        printUsage(std::cout);
        return kExitOk;
    }
    if (cmd == "--version" || cmd == "-V") {
#ifndef MOKZ_VERSION
#define MOKZ_VERSION "0.0.0"
#endif
        std::cout << "mokz " << MOKZ_VERSION << "\n";
        return kExitOk;
    }
    if (cmd == "config") {
        return runConfigCommand(argc, argv);
    }
    if (cmd == "dict") {
        return runDictCommand(argc, argv);
    }

    std::cerr << "Error: unknown command '" << cmd << "'.\n";
    printUsage(std::cerr);
    return kExitBadUsage;
}
