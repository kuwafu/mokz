#include "test_framework.hpp"

#include "mokz/config/mokz_config.hpp"
#include "mokz/engine_runtime.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/session/mokz_session.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;

fs::path makeTempDir(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() /
                         ("mokz_phase1_" + std::string(tag) + "_" + std::to_string(stamp));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::string readFileBytes(const fs::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)),
                       std::istreambuf_iterator<char>());
}

void writeFileBytes(const fs::path& path, std::string_view data) {
    std::error_code ec;
    if (path.has_parent_path()) {
        fs::create_directories(path.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
}

#if defined(MOKZ_CLI_EXE_PATH)
struct ProcessResult {
    int         exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
};

#if defined(_WIN32)
std::wstring utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring quoteWinArg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring q = L"\"";
    for (wchar_t ch : arg) {
        if (ch == L'"') q += L"\\\"";
        else q += ch;
    }
    q += L"\"";
    return q;
}

std::string drainPipe(HANDLE hRead) {
    std::string out;
    char buf[512];
    DWORD read = 0;
    while (::ReadFile(hRead, buf, sizeof(buf), &read, nullptr) && read > 0) {
        out.append(buf, read);
    }
    return out;
}

ProcessResult runCli(const fs::path& configPath, const std::vector<std::string>& args) {
    ProcessResult res;
    const wchar_t* prevEnvRaw = ::_wgetenv(L"MOKZ_CONFIG_PATH");
    const bool hadPrevEnv = (prevEnvRaw != nullptr);
    const std::wstring prevEnv = hadPrevEnv ? std::wstring(prevEnvRaw) : std::wstring();
    ::_wputenv_s(L"MOKZ_CONFIG_PATH", configPath.c_str());

    SECURITY_ATTRIBUTES sa{};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE inRead = nullptr, inWrite = nullptr;
    HANDLE outRead = nullptr, outWrite = nullptr;
    HANDLE errRead = nullptr, errWrite = nullptr;
    ::CreatePipe(&inRead, &inWrite, &sa, 0);
    ::CreatePipe(&outRead, &outWrite, &sa, 0);
    ::CreatePipe(&errRead, &errWrite, &sa, 0);
    ::SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);
    ::CloseHandle(inWrite); // すぐ EOF になる非 TTY パイプ

    const std::wstring exePath = utf8ToWide(MOKZ_CLI_EXE_PATH);
    std::wstring cmdLine = quoteWinArg(exePath);
    for (const auto& a : args) {
        cmdLine += L" ";
        cmdLine += quoteWinArg(utf8ToWide(a));
    }

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES;
    si.hStdInput   = inRead;
    si.hStdOutput  = outWrite;
    si.hStdError   = errWrite;

    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessW(
        exePath.c_str(), cmdLine.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);

    ::CloseHandle(inRead);
    ::CloseHandle(outWrite);
    ::CloseHandle(errWrite);

    if (ok) {
        res.stdoutText = drainPipe(outRead);
        res.stderrText = drainPipe(errRead);
        ::WaitForSingleObject(pi.hProcess, 10000);
        DWORD code = 1;
        if (::GetExitCodeProcess(pi.hProcess, &code)) {
            res.exitCode = static_cast<int>(code);
        }
        ::CloseHandle(pi.hProcess);
        ::CloseHandle(pi.hThread);
    }

    ::CloseHandle(outRead);
    ::CloseHandle(errRead);

    if (hadPrevEnv) {
        ::_wputenv_s(L"MOKZ_CONFIG_PATH", prevEnv.c_str());
    } else {
        ::_wputenv_s(L"MOKZ_CONFIG_PATH", L"");
    }
    return res;
}
#else
std::string drainFd(int fd) {
    std::string out;
    char buf[512];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

ProcessResult runCli(const fs::path& configPath, const std::vector<std::string>& args) {
    ProcessResult res;
    int inPipe[2]  = {-1, -1};
    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (::pipe(inPipe) != 0 || ::pipe(outPipe) != 0 || ::pipe(errPipe) != 0) {
        return res;
    }

    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(inPipe[0], STDIN_FILENO);
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(errPipe[1], STDERR_FILENO);
        ::close(inPipe[0]);  ::close(inPipe[1]);
        ::close(outPipe[0]); ::close(outPipe[1]);
        ::close(errPipe[0]); ::close(errPipe[1]);
        ::setenv("MOKZ_CONFIG_PATH", configPath.c_str(), 1);

        std::vector<char*> argv;
        std::string exe(MOKZ_CLI_EXE_PATH);
        argv.push_back(exe.data());
        for (const auto& a : args) {
            argv.push_back(const_cast<char*>(a.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(exe.c_str(), argv.data());
        _exit(127);
    }

    ::close(inPipe[0]);
    ::close(inPipe[1]); // EOF の非 TTY パイプ
    ::close(outPipe[1]);
    ::close(errPipe[1]);

    res.stdoutText = drainFd(outPipe[0]);
    res.stderrText = drainFd(errPipe[0]);
    ::close(outPipe[0]);
    ::close(errPipe[0]);

    int status = 0;
    if (pid > 0 && ::waitpid(pid, &status, 0) > 0 && WIFEXITED(status)) {
        res.exitCode = WEXITSTATUS(status);
    }
    return res;
}
#endif
#endif // MOKZ_CLI_EXE_PATH

} // namespace

MOKZ_TEST(ConfigParseDefaultsBomCommentsCaseAndFallback) {
    // 1. UTF-8 BOM + CRLF + コメント (# / ;) + 大文字小文字混在 + トリム
    const std::string text =
        "\xEF\xBB\xBF"
        "# header comment\r\n"
        "; semicolon comment\r\n"
        "  PROFILE = MsImE   # inline comment\r\n"
        "User_Dict = FALSE ; inline semicolon\r\n"
        "learning = TrUe\r\n"
        "Commit_On_Segment_Move = TRUE\r\n";

    const auto parsed = mokz::parseConfigText(text, "memory/config.ini");
    EXPECT_TRUE(parsed.fileExists);
    EXPECT_TRUE(parsed.warnings.empty());
    EXPECT_EQ(parsed.config.profile, mokz::KeymapProfile::MsIme);
    EXPECT_FALSE(parsed.config.userDict);
    EXPECT_TRUE(parsed.config.learning);
    EXPECT_TRUE(parsed.config.commitOnSegmentMove);

    // 2. 異常値・未知キー・'=' 欠損 -> 該当キーのみ既定値フォールバック＋警告 1 行ずつ
    const std::string badText =
        "profile = bogus\n"
        "user_dict = maybe\n"
        "learning = on\n" // config.ini スキーマは true | false
        "commit_on_segment_move = 1\n"
        "unknown_key = xyz\n"
        "broken_line_without_equals\n";

    const auto bad = mokz::parseConfigText(badText, "bad/config.ini");
    EXPECT_EQ(bad.config.profile, mokz::KeymapProfile::Mozc);
    EXPECT_TRUE(bad.config.userDict);
    EXPECT_TRUE(bad.config.learning);
    EXPECT_FALSE(bad.config.commitOnSegmentMove);
    EXPECT_EQ(bad.warnings.size(), std::size_t{6});
}

MOKZ_TEST(ConfigMissingFileDoesNotCreateAndAtomicUpdatePreservesKeys) {
    const fs::path tmpDir = makeTempDir("config_io");
    const fs::path cfgPath = tmpDir / "nested" / "config.ini";

    // 1. 欠損時は自動作成せず既定値を返す
    const auto missing = mokz::loadConfigFile(cfgPath);
    EXPECT_FALSE(missing.fileExists);
    EXPECT_TRUE(missing.warnings.empty());
    EXPECT_EQ(missing.config, mokz::MokzConfig{});
    EXPECT_FALSE(fs::exists(cfgPath));

    // 2. 既存ファイルを読み込んで異常値があっても自動上書きしない
    const std::string invalidRaw =
        "profile = invalid_val\n"
        "commit_on_segment_move = true\n";
    writeFileBytes(cfgPath, invalidRaw);
    const auto loadedInvalid = mokz::loadConfigFile(cfgPath);
    EXPECT_TRUE(loadedInvalid.fileExists);
    EXPECT_EQ(loadedInvalid.config.profile, mokz::KeymapProfile::Mozc);
    EXPECT_TRUE(loadedInvalid.config.commitOnSegmentMove);
    EXPECT_EQ(loadedInvalid.warnings.size(), std::size_t{1});
    EXPECT_EQ(readFileBytes(cfgPath), invalidRaw);

    // 3. 部分更新で未指定キー（commit_on_segment_move やインラインコメント・未知キー）を保持する
    const std::string richRaw =
        "# top comment\n"
        "profile = mozc # keep comment\n"
        "user_dict = true\n"
        "learning = true\n"
        "commit_on_segment_move = true\n"
        "custom_extra = preserved\n";
    writeFileBytes(cfgPath, richRaw);

    mokz::ConfigPatch patch;
    patch.profile  = mokz::KeymapProfile::MsIme;
    patch.learning = false;
    std::string err;
    EXPECT_TRUE(mokz::updateConfigFileAtomically(cfgPath, patch, &err));

    const std::string updatedRaw = readFileBytes(cfgPath);
    EXPECT_TRUE(updatedRaw.find("# top comment") != std::string::npos);
    EXPECT_TRUE(updatedRaw.find("# keep comment") != std::string::npos);
    EXPECT_TRUE(updatedRaw.find("custom_extra = preserved") != std::string::npos);

    const auto reloaded = mokz::loadConfigFile(cfgPath);
    EXPECT_EQ(reloaded.config.profile, mokz::KeymapProfile::MsIme);
    EXPECT_TRUE(reloaded.config.userDict);
    EXPECT_FALSE(reloaded.config.learning);
    EXPECT_TRUE(reloaded.config.commitOnSegmentMove);

    // 4. --reset 相当の全書き出しで既定値へ戻る
    EXPECT_TRUE(mokz::writeConfigFileAtomically(cfgPath, mokz::MokzConfig{}, &err));
    const auto afterReset = mokz::loadConfigFile(cfgPath);
    EXPECT_EQ(afterReset.config, mokz::MokzConfig{});
    EXPECT_TRUE(afterReset.warnings.empty());

    std::error_code ec;
    fs::remove_all(tmpDir, ec);
}

MOKZ_TEST(StoragePathsKeepLegacyLinuxUserDataAndSeparateConfigIni) {
    const fs::path cfgPath = mokz::platform::defaultConfigPath();
    EXPECT_EQ(cfgPath.filename(), fs::path("config.ini"));
    EXPECT_EQ(cfgPath.parent_path(), mokz::platform::defaultConfigDir());

#if !defined(_WIN32)
    // Linux の既定ユーザーデータディレクトリは既存互換 ($HOME/.local/share/fcitx5/mokz) を維持
    const fs::path userDir = mokz::platform::defaultUserDataDir();
    if (!userDir.empty()) {
        const std::string s = userDir.string();
        EXPECT_TRUE(s.ends_with(".local/share/fcitx5/mokz"));
    }
    if (!cfgPath.empty()) {
        EXPECT_EQ(cfgPath.parent_path().filename(), fs::path("mokz"));
    }

    // #60 (AUD-15): MOKZ_USER_DATA_DIR / XDG_DATA_HOME 共通解決と既存パス保護
    const char* prevHomeRaw = std::getenv("HOME");
    const char* prevXdgRaw  = std::getenv("XDG_DATA_HOME");
    const char* prevUserRaw = std::getenv("MOKZ_USER_DATA_DIR");
    const bool hadHome = (prevHomeRaw != nullptr);
    const bool hadXdg  = (prevXdgRaw != nullptr);
    const bool hadUser = (prevUserRaw != nullptr);
    const std::string prevHome = hadHome ? prevHomeRaw : "";
    const std::string prevXdg  = hadXdg ? prevXdgRaw : "";
    const std::string prevUser = hadUser ? prevUserRaw : "";

    auto restoreEnv = [&]() {
        if (hadHome) ::setenv("HOME", prevHome.c_str(), 1); else ::unsetenv("HOME");
        if (hadXdg)  ::setenv("XDG_DATA_HOME", prevXdg.c_str(), 1); else ::unsetenv("XDG_DATA_HOME");
        if (hadUser) ::setenv("MOKZ_USER_DATA_DIR", prevUser.c_str(), 1); else ::unsetenv("MOKZ_USER_DATA_DIR");
    };

    const fs::path tmpRoot   = makeTempDir("user_data_paths");
    const fs::path fakeHome  = tmpRoot / "home";
    const fs::path fakeXdg   = tmpRoot / "xdg_data";
    const fs::path fakeOverride = tmpRoot / "override_dir";
    const fs::path legacyDir = fakeHome / ".local" / "share" / "fcitx5" / "mokz";
    const fs::path xdgDir    = fakeXdg / "fcitx5" / "mokz";

    std::error_code ec;
    fs::create_directories(fakeHome, ec);
    fs::create_directories(fakeXdg, ec);

    // 1. 新規環境（legacy 未作成）では XDG_DATA_HOME を参照する
    ::unsetenv("MOKZ_USER_DATA_DIR");
    ::setenv("HOME", fakeHome.c_str(), 1);
    ::setenv("XDG_DATA_HOME", fakeXdg.c_str(), 1);
    EXPECT_EQ(mokz::platform::defaultUserDataDir(), xdgDir);
    EXPECT_EQ(mokz::resolveDefaultUserDictPath(), xdgDir / "user_dict.tsv");

    // 2. 既存ユーザーの ~/.local/share/fcitx5/mokz があり XDG 側未作成なら既存パスを維持
    fs::create_directories(legacyDir, ec);
    EXPECT_EQ(mokz::platform::defaultUserDataDir(), legacyDir);
    EXPECT_EQ(mokz::resolveDefaultUserDictPath(), legacyDir / "user_dict.tsv");

    // 3. XDG 側ディレクトリも既に存在すれば XDG_DATA_HOME を採用
    fs::create_directories(xdgDir, ec);
    EXPECT_EQ(mokz::platform::defaultUserDataDir(), xdgDir);
    EXPECT_EQ(mokz::resolveDefaultUserDictPath(), xdgDir / "user_dict.tsv");

    // 4. MOKZ_USER_DATA_DIR は最優先
    ::setenv("MOKZ_USER_DATA_DIR", fakeOverride.c_str(), 1);
    EXPECT_EQ(mokz::platform::defaultUserDataDir(), fakeOverride);
    EXPECT_EQ(mokz::resolveDefaultUserDictPath(), fakeOverride / "user_dict.tsv");

    restoreEnv();
    fs::remove_all(tmpRoot, ec);
#else
    // #60 (AUD-15): Windows で MOKZ_CONFIG_PATH 設定時の resolveDefaultUserDictPath() 統一検証
    const wchar_t* prevCfgRaw = ::_wgetenv(L"MOKZ_CONFIG_PATH");
    const bool hadCfg = (prevCfgRaw != nullptr);
    const std::wstring prevCfg = hadCfg ? std::wstring(prevCfgRaw) : std::wstring();
    const fs::path tmpRoot = makeTempDir("win_user_dict_path");
    const fs::path customCfg = tmpRoot / L"config.ini";
    ::_wputenv_s(L"MOKZ_CONFIG_PATH", customCfg.c_str());
    EXPECT_EQ(mokz::resolveDefaultUserDictPath(), tmpRoot / L"user_dict.tsv");
    if (hadCfg) {
        ::_wputenv_s(L"MOKZ_CONFIG_PATH", prevCfg.c_str());
    } else {
        ::_wputenv_s(L"MOKZ_CONFIG_PATH", L"");
    }
    std::error_code ec;
    fs::remove_all(tmpRoot, ec);
#endif
}

MOKZ_TEST(LearningAndUserDictHooksBlockReadWriteNonDestructively) {
    const fs::path tmpDir  = makeTempDir("learning_hook");
    const fs::path dataDir = tmpDir / "user_data";
    const fs::path cfgPath = tmpDir / "config.ini";

    // 1. まず learning = true で既存学習ファイルを作成
    {
        mokz::EngineRuntime rt;
        rt.initHistoryOnly(dataDir);
        rt.history().recordCommit("てすと", "既存学習語");
        rt.saveHistory();
    }
    const fs::path binPath   = dataDir / "history.bin";
    const fs::path histPath  = dataDir / "user_history.dat";
    const fs::path decayPath = dataDir / "user_history.dat.decay";
    EXPECT_TRUE(fs::exists(binPath));
    EXPECT_FALSE(fs::exists(histPath));
    EXPECT_FALSE(fs::exists(decayPath));
    const std::string binBefore = readFileBytes(binPath);

    // 2. config.ini で learning = false / user_dict = false を指定して起動
    writeFileBytes(cfgPath,
                   "profile = mozc\n"
                   "user_dict = false\n"
                   "learning = false\n"
                   "commit_on_segment_move = false\n");

    {
        mokz::EngineRuntime rt;
        const auto warnings = rt.loadAndApplyConfigFile(cfgPath);
        EXPECT_TRUE(warnings.empty());
        EXPECT_FALSE(rt.learningEnabled());
        EXPECT_FALSE(rt.userDictEnabled());

        rt.initHistoryOnly(dataDir);

        // 既存学習が一切参照されない
        EXPECT_TRUE(rt.history().getExact("てすと").empty());
        EXPECT_TRUE(rt.history().getPrefix("て").empty());
        EXPECT_TRUE(rt.history().getHistorySnapshot().empty());
        EXPECT_FALSE(rt.history().lookupHistoryBin("てすと", "既存学習語").found);

        // MokzSession 経由の確定・直接 recordCommit・purgeWord・save すべてが遮断される
        mokz::MokzSession session(rt);
        for (char c : std::string("tesuto")) {
            (void)session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_None, c});
        }
        (void)session.handleKeyEvent(mokz::KeyEvent{mokz::KeyCode::Enter, mokz::KeyMod_None, 0});
        rt.history().recordCommit("しんき", "新規禁止語");
        rt.history().purgeWord("既存学習語");
        rt.saveHistory();

        EXPECT_TRUE(rt.history().getExact("しんき").empty());
    }

    // 3. 既存学習ファイル (history.bin) が削除・改変されず完全温存されている
    EXPECT_TRUE(fs::exists(binPath));
    EXPECT_FALSE(fs::exists(histPath));
    EXPECT_FALSE(fs::exists(decayPath));
    EXPECT_EQ(readFileBytes(binPath), binBefore);

    // 4. learning = true で再ロードすると既存学習語が復活し、新規禁止語は存在しない
    {
        mokz::EngineRuntime rt;
        rt.initHistoryOnly(dataDir);
        const auto exact = rt.history().getExact("てすと");
        EXPECT_FALSE(exact.empty());
        EXPECT_EQ(exact.front(), std::string("既存学習語"));
        EXPECT_TRUE(rt.history().getExact("しんき").empty());
        EXPECT_TRUE(rt.userDictEnabled());

        // 実行時に false -> true 切替しても既存ファイルから安全に復帰する
        rt.setLearningEnabled(false);
        EXPECT_TRUE(rt.history().getExact("てすと").empty());
        rt.setLearningEnabled(true);
        const auto restored = rt.history().getExact("てすと");
        EXPECT_FALSE(restored.empty());
        EXPECT_EQ(restored.front(), std::string("既存学習語"));
    }

    // 5. user_dict = false でも手動 TSV ファイルを削除しない（無効化フックのみ準備）
    const fs::path userTsvPath = dataDir / "user_dict.tsv";
    writeFileBytes(userTsvPath, "てすと\tユーザー辞書語\t名詞\n");
    {
        mokz::EngineRuntime rt;
        mokz::MokzConfig cfg;
        cfg.userDict = false;
        rt.applyConfig(cfg);
        EXPECT_FALSE(rt.userDictEnabled());
        EXPECT_TRUE(rt.learningEnabled());
    }
    EXPECT_TRUE(fs::exists(userTsvPath));

    std::error_code ec;
    fs::remove_all(tmpDir, ec);
}

#if defined(MOKZ_CLI_EXE_PATH)
MOKZ_TEST(MokzConfigCliFlagsNonTtyAndPreservation) {
    const fs::path tmpDir  = makeTempDir("cli");
    const fs::path cfgPath = tmpDir / "config.ini";

    // 1. 引数なし・非 TTY は対話待ちせず終了コード 2
    {
        const auto r = runCli(cfgPath, {"config"});
        EXPECT_EQ(r.exitCode, 2);
        EXPECT_FALSE(fs::exists(cfgPath));
    }

    // 2. 不正引数・値欠損は終了コード 2 かつファイル未変更
    {
        EXPECT_EQ(runCli(cfgPath, {"config", "--profile", "invalid"}).exitCode, 2);
        EXPECT_EQ(runCli(cfgPath, {"config", "--profile"}).exitCode, 2);
        EXPECT_EQ(runCli(cfgPath, {"config", "--user-dict", "true"}).exitCode, 2);
        EXPECT_EQ(runCli(cfgPath, {"config", "--user-dict-rescore", "true"}).exitCode, 2);
        EXPECT_EQ(runCli(cfgPath, {"config", "--learning", "maybe"}).exitCode, 2);
        EXPECT_EQ(runCli(cfgPath, {"config", "--learning-rescore", "maybe"}).exitCode, 2);
        EXPECT_EQ(runCli(cfgPath, {"config", "--unknown"}).exitCode, 2);
        EXPECT_EQ(runCli(cfgPath, {"config", "--reset", "--profile", "msime"}).exitCode, 2);
        EXPECT_FALSE(fs::exists(cfgPath));
    }

    // 3. 複数フラグ同時指定 + --show
    {
        const auto r = runCli(
            cfgPath, {"config", "--profile", "msime", "--user-dict", "off",
                      "--user-dict-rescore", "off", "--learning", "off",
                      "--learning-rescore", "off", "--show"});
        EXPECT_EQ(r.exitCode, 0);
        EXPECT_TRUE(r.stdoutText.find("profile = msime") != std::string::npos);
        EXPECT_TRUE(r.stdoutText.find("user_dict = false") != std::string::npos);
        EXPECT_TRUE(r.stdoutText.find("user_dict_rescore = false") != std::string::npos);
        EXPECT_TRUE(r.stdoutText.find("learning = false") != std::string::npos);
        EXPECT_TRUE(r.stdoutText.find("learning_rescore = false") != std::string::npos);
    }

    // 4. commit_on_segment_move = true を手書きした状態で --profile のみ更新しても保持される
    writeFileBytes(cfgPath,
                   "profile = msime\n"
                   "user_dict = true\n"
                   "learning = true\n"
                   "commit_on_segment_move = true\n");
    {
        const auto r = runCli(cfgPath, {"config", "--profile", "mozc"});
        EXPECT_EQ(r.exitCode, 0);
        const auto loaded = mokz::loadConfigFile(cfgPath);
        EXPECT_EQ(loaded.config.profile, mokz::KeymapProfile::Mozc);
        EXPECT_TRUE(loaded.config.userDict);
        EXPECT_TRUE(loaded.config.learning);
        EXPECT_TRUE(loaded.config.commitOnSegmentMove);
    }

    // 5. 異常値入りファイルの --show はフォールバック＋警告出力＋ファイル非破壊＋終了コード 0
    const std::string badRaw = "profile = broken\ncommit_on_segment_move = true\n";
    writeFileBytes(cfgPath, badRaw);
    {
        const auto r = runCli(cfgPath, {"config", "--show"});
        EXPECT_EQ(r.exitCode, 0);
        EXPECT_FALSE(r.stderrText.empty());
        EXPECT_TRUE(r.stdoutText.find("profile = mozc") != std::string::npos);
        EXPECT_TRUE(r.stdoutText.find("commit_on_segment_move = true") != std::string::npos);
        EXPECT_EQ(readFileBytes(cfgPath), badRaw);
    }

    // 6. --reset で既定値へ再生成
    {
        const auto r = runCli(cfgPath, {"config", "--reset", "--show"});
        EXPECT_EQ(r.exitCode, 0);
        EXPECT_TRUE(r.stderrText.empty());
        const auto loaded = mokz::loadConfigFile(cfgPath);
        EXPECT_EQ(loaded.config, mokz::MokzConfig{});
    }

    // 7. --version でビルド定義のバージョンを出力して終了コード 0
    {
        const auto r = runCli(cfgPath, {"--version"});
        EXPECT_EQ(r.exitCode, 0);
        EXPECT_TRUE(r.stdoutText.find("mokz ") == 0u);
        EXPECT_TRUE(r.stderrText.empty());
    }

    std::error_code ec;
    fs::remove_all(tmpDir, ec);
}
#endif

MOKZ_TEST_MAIN()
