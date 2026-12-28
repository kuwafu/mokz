#include "test_framework.hpp"

#include "mokz/config/mokz_config.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/user_dict.hpp"
#include "mokz/storage/user_dict_import.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <iconv.h>
#include <sys/stat.h>
#endif

namespace {

std::filesystem::path makeTempDir(std::string_view tag) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("mokz_test_ud_import_" + std::string(tag));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

void writeBytes(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string readBytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)),
                       std::istreambuf_iterator<char>());
}

std::string encodeUtf8ToCp932(std::string_view utf8) {
#if defined(_WIN32)
    return {};
#else
    iconv_t cd = ::iconv_open("CP932", "UTF-8");
    if (cd == reinterpret_cast<iconv_t>(-1)) return {};
    char*  inPtr  = const_cast<char*>(utf8.data());
    size_t inLeft = utf8.size();
    std::string out(utf8.size() * 2u + 32u, '\0');
    char*  outPtr  = out.data();
    size_t outLeft = out.size();
    const size_t rc = ::iconv(cd, &inPtr, &inLeft, &outPtr, &outLeft);
    ::iconv_close(cd);
    if (rc == static_cast<size_t>(-1)) return {};
    out.resize(out.size() - outLeft);
    return out;
#endif
}

size_t countTempFiles(const std::filesystem::path& dir) {
    size_t count = 0u;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.find(".tmp") != std::string::npos) {
            ++count;
        }
    }
    return count;
}

#if defined(_WIN32)
bool queryWin32DirDacl(const std::filesystem::path& dir,
                       bool& outProtected,
                       std::wstring& outSddl) {
    outProtected = false;
    outSddl.clear();

    std::wstring pathBuf = dir.wstring();
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD err = ::GetNamedSecurityInfoW(
        pathBuf.data(),
        SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        &sd);
    if (err != ERROR_SUCCESS || sd == nullptr) {
        return false;
    }

    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    const BOOL ctrlOk = ::GetSecurityDescriptorControl(sd, &control, &revision);

    LPWSTR rawSddl = nullptr;
    const BOOL sddlOk = ::ConvertSecurityDescriptorToStringSecurityDescriptorW(
        sd,
        SDDL_REVISION_1,
        DACL_SECURITY_INFORMATION,
        &rawSddl,
        nullptr);

    if (ctrlOk && sddlOk && rawSddl != nullptr) {
        outProtected = ((control & SE_DACL_PROTECTED) != 0);
        outSddl.assign(rawSddl);
    }
    if (rawSddl != nullptr) {
        ::LocalFree(rawSddl);
    }
    ::LocalFree(sd);
    return ctrlOk && sddlOk && !outSddl.empty();
}
#else
bool getPosixMode(const std::filesystem::path& path, mode_t& outMode) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        return false;
    }
    outMode = st.st_mode & 07777;
    return true;
}
#endif

} // namespace

MOKZ_TEST(UserDictImportValidUtf8AndLineRules) {
    const auto dir = makeTempDir("utf8");
    const auto src = dir / "dict.unknown_ext"; // 拡張子は信用しない
    const auto dst = dir / "user_dict.tsv";

    std::string input = "\xEF\xBB\xBF";
    input += "# hash comment\r\n";
    input += "! bang comment\r";
    input += "   \n";
    input += "もくず\t藻屑\t名詞\r\n";
    input += "やまだ\t山田\t姓\r";
    input += "おもい\t省略品詞\n";          // 3 列目省略 -> 名詞
    input += "みち\t未知品詞\t副詞\n";      // 未知品詞 -> 名詞
    input += "よんれつ\t四列\t固有名詞\t備考コメント\n"; // 4 列目以降は無視
    input += "tabなし不正行\n";             // 無効 1
    input += "\t空読み\t名詞\n";            // 無効 2
    input += "あ\t\t名詞\n";                // 無効 3
    input += "せいぎょ\t表\x07記\t名詞\n";  // 無効 4 (制御文字)
    input += std::string(129, 'a') + "\t長すぎ読み\t名詞\n"; // 無効 5 (129 文字)
    input += std::string("ちょうど\t");
    for (int i = 0; i < 128; ++i) input += "あ"; // 128 文字ちょうど -> 有効
    input += "\t名詞\n";
    writeBytes(src, input);

    const auto res = mokz::importUserDictFile(src, dst);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.addedCount, size_t{6});
    EXPECT_EQ(res.duplicateCount, size_t{0});
    EXPECT_EQ(res.invalidCount, size_t{5});
    EXPECT_EQ(res.invalidSamples.size(), mokz::kUserDictImportMaxSamples);
    EXPECT_EQ(countTempFiles(dir), size_t{0});

    const std::string out = readBytes(dst);
    EXPECT_TRUE(out.find("もくず\t藻屑\t名詞\n") != std::string::npos);
    EXPECT_TRUE(out.find("やまだ\t山田\t姓\n") != std::string::npos);
    EXPECT_TRUE(out.find("おもい\t省略品詞\t名詞\n") != std::string::npos);
    EXPECT_TRUE(out.find("みち\t未知品詞\t名詞\n") != std::string::npos);
    EXPECT_TRUE(out.find("よんれつ\t四列\t固有名詞\n") != std::string::npos);
    EXPECT_TRUE(out.find("ちょうど\t") != std::string::npos);

    // 既存 UserDict::loadFromFile で全件クリーンに読み込めること
    mokz::UserDict ud;
    const auto warns = ud.loadFromFile(dst);
    EXPECT_TRUE(warns.empty());
    EXPECT_EQ(ud.size(), size_t{6});

    // 共通品詞マップが UserDict::mapPosCategoryToId と一致すること
    EXPECT_EQ(mokz::mapUserDictPosCategoryToId("名詞").value_or(0),
              mokz::UserDict::mapPosCategoryToId("名詞").value_or(0));
    EXPECT_FALSE(mokz::mapUserDictPosCategoryToId("副詞").has_value());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

MOKZ_TEST(UserDictImportCp932) {
#if !defined(_WIN32)
    const auto dir = makeTempDir("cp932");
    const auto src = dir / "msime_export.txt";
    const auto dst = dir / "user_dict.tsv";

    const std::string utf8 =
        "!Microsoft IME Dictionary Tool\r\n"
        "もくず\t藻屑\t名詞\r\n"
        "とうきょう\t東京\t地名\r\n"
        "のーと\tノート\t未知\r\n";
    const std::string cp932 = encodeUtf8ToCp932(utf8);
    EXPECT_FALSE(cp932.empty());
    writeBytes(src, cp932);

    const auto res = mokz::importUserDictFile(src, dst);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.addedCount, size_t{3});
    EXPECT_EQ(res.duplicateCount, size_t{0});
    EXPECT_EQ(res.invalidCount, size_t{0});

    const std::string out = readBytes(dst);
    EXPECT_TRUE(out.find("もくず\t藻屑\t名詞\n") != std::string::npos);
    EXPECT_TRUE(out.find("とうきょう\t東京\t地名\n") != std::string::npos);
    EXPECT_TRUE(out.find("のーと\tノート\t名詞\n") != std::string::npos);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
#endif
}

MOKZ_TEST(UserDictImportRejectsBinaryAndOversizeAndSymlink) {
    const auto dir = makeTempDir("reject");
    const auto dst = dir / "user_dict.tsv";
    const std::string orig = "# original\nきそん\t既存\t名詞\n";
    writeBytes(dst, orig);

    // 1. バイナリ偽装 (.tsv 拡張子でも先頭 4 KiB に \0 があれば拒否)
    {
        const auto binFile = dir / "fake.tsv";
        std::string bytes(5000, 'a');
        bytes[100] = '\0';
        writeBytes(binFile, bytes);
        const auto res = mokz::importUserDictFile(binFile, dst);
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.errorReason.empty());
        EXPECT_EQ(readBytes(dst), orig);
    }

    // 2. サイズ超過 (> 10 MiB)
    {
        const auto bigFile = dir / "big.tsv";
        {
            std::ofstream ofs(bigFile, std::ios::binary | std::ios::trunc);
            std::string chunk(65536, '#');
            chunk.back() = '\n';
            for (size_t i = 0; i < 161u; ++i) { // 10.06 MiB
                ofs.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            }
        }
        const auto res = mokz::importUserDictFile(bigFile, dst);
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.errorReason.empty());
        EXPECT_EQ(readBytes(dst), orig);
    }

#if !defined(_WIN32)
    // 3. シンボリックリンク拒否
    {
        const auto realFile = dir / "real.tsv";
        const auto linkFile = dir / "link.tsv";
        writeBytes(realFile, "てすと\t試験\t名詞\n");
        std::error_code ec;
        std::filesystem::create_symlink(realFile, linkFile, ec);
        if (!ec) {
            const auto res = mokz::importUserDictFile(linkFile, dst);
            EXPECT_FALSE(res.ok);
            EXPECT_EQ(readBytes(dst), orig);
        }
    }
#endif

    // 4. UTF-8 でも CP932 でもない不正バイト列拒否
    {
        const auto badEnc = dir / "bad_enc.tsv";
        writeBytes(badEnc, "\xFF\xFE\xFD\xFC\t\x80\x81\n");
        const auto res = mokz::importUserDictFile(badEnc, dst);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(readBytes(dst), orig);
    }

    EXPECT_EQ(countTempFiles(dir), size_t{0});
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

MOKZ_TEST(UserDictImportFormatGuardNonDestructive) {
    const auto dir = makeTempDir("guard");
    const auto dst = dir / "user_dict.tsv";
    const std::string orig = "きそん\t既存\t名詞\n";
    writeBytes(dst, orig);

    // 1. 有効行 0 件
    {
        const auto zero = dir / "zero.tsv";
        writeBytes(zero, "# comment only\n\nno_tab_here\n");
        const auto res = mokz::importUserDictFile(zero, dst);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(readBytes(dst), orig);
    }

    // 2. 対象 11 行中 10 行不正 (90.9% > 90%) -> リジェクト
    {
        const auto mostlyBad = dir / "mostly_bad.tsv";
        std::string s = "せいかく\t正確\t名詞\n";
        for (int i = 0; i < 10; ++i) s += "bad_line_no_tab_" + std::to_string(i) + "\n";
        writeBytes(mostlyBad, s);
        const auto res = mokz::importUserDictFile(mostlyBad, dst);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(readBytes(dst), orig);
    }

    // 3. 境界: 対象 10 行中 9 行不正 (ちょうど 90.0%) -> 許可
    {
        const auto edgeOk = dir / "edge_ok.tsv";
        std::string s = "ぎりぎり\t境界\t名詞\n";
        for (int i = 0; i < 9; ++i) s += "bad_line_" + std::to_string(i) + "\n";
        writeBytes(edgeOk, s);
        const auto res = mokz::importUserDictFile(edgeOk, dst);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.addedCount, size_t{1});
        EXPECT_EQ(res.invalidCount, size_t{9});
        EXPECT_TRUE(readBytes(dst).find("ぎりぎり\t境界\t名詞\n") != std::string::npos);
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

MOKZ_TEST(UserDictImportDuplicateSkipAndNoWriteWhenUnchanged) {
    const auto dir = makeTempDir("dup");
    const auto dst = dir / "user_dict.tsv";
    const auto src = dir / "import.tsv";

    // 末尾改行なし + BOM あり既存辞書
    const std::string orig = "\xEF\xBB\xBF" "あ\t亜\t名詞\nきそん\t既存\t名詞";
    writeBytes(dst, orig);
    const auto origMtime = std::filesystem::last_write_time(dst);

    // すべて既存と重複 -> addedCount == 0 なのでファイル内容・構造を触らない
    writeBytes(src, "あ\t亜\t固有名詞\nきそん\t既存\t名詞\n");
    const auto res0 = mokz::importUserDictFile(src, dst);
    EXPECT_TRUE(res0.ok);
    EXPECT_EQ(res0.addedCount, size_t{0});
    EXPECT_EQ(res0.duplicateCount, size_t{2});
    EXPECT_EQ(readBytes(dst), orig);
    EXPECT_TRUE(std::filesystem::last_write_time(dst) == origMtime);

    // 新規 + ファイル内重複 + 既存重複の混在
    writeBytes(src,
               "あ\t亜\t名詞\n"
               "しんき\t新規\t名詞\n"
               "しんき\t新規\t固有名詞\n"
               "べつ\t別表記\t名詞\n");
    const auto res1 = mokz::importUserDictFile(src, dst);
    EXPECT_TRUE(res1.ok);
    EXPECT_EQ(res1.addedCount, size_t{2});
    EXPECT_EQ(res1.duplicateCount, size_t{2});
    EXPECT_EQ(res1.invalidCount, size_t{0});

    const std::string merged = readBytes(dst);
    EXPECT_TRUE(merged.find("きそん\t既存\t名詞\nしんき\t新規\t名詞\nべつ\t別表記\t名詞\n") !=
                std::string::npos);
    EXPECT_EQ(countTempFiles(dir), size_t{0});

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

MOKZ_TEST(UserDictImportRejectsMergedOverMaxFileBytes) {
    const auto dir = makeTempDir("merged_cap");
    const auto dst = dir / "user_dict.tsv";
    const auto src = dir / "import.tsv";

    // 定数が UserDict::kMaxFileBytes と同一であることを保証
    EXPECT_EQ(mokz::kUserDictMaxFileBytes, mokz::UserDict::kMaxFileBytes);

    // 既存 user_dict.tsv を上限 (2 MiB) ちょうど付近まで埋める
    std::string orig;
    orig.reserve(mokz::UserDict::kMaxFileBytes);
    orig.append("きそん\t既存\t名詞\n");
    const std::string padLine = "# " + std::string(120, 'p') + "\n";
    while (orig.size() + padLine.size() < mokz::UserDict::kMaxFileBytes) {
        orig.append(padLine);
    }
    writeBytes(dst, orig);
    const auto origMtime = std::filesystem::last_write_time(dst);

    // 追記で 2 MiB を超える入力 -> 丸ごと拒否され、既存 user_dict.tsv は非破壊
    std::string tooBigAppend;
    for (int i = 0; i < 20; ++i) {
        tooBigAppend += "よみ" + std::to_string(i) + "\t表記" + std::to_string(i) + "\t名詞\n";
    }
    EXPECT_TRUE(orig.size() + tooBigAppend.size() > mokz::UserDict::kMaxFileBytes);
    writeBytes(src, tooBigAppend);

    const auto res = mokz::importUserDictFile(src, dst);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.addedCount, size_t{0});
    EXPECT_TRUE(res.errorReason.find("2 MiB") != std::string::npos);
    EXPECT_EQ(readBytes(dst), orig);
    EXPECT_TRUE(std::filesystem::last_write_time(dst) == origMtime);
    EXPECT_EQ(countTempFiles(dir), size_t{0});

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

MOKZ_TEST(UserDictImportConcurrentLockNoLostUpdate) {
    const auto dir = makeTempDir("concurrent");
    const auto dst = dir / "user_dict.tsv";
    constexpr size_t kThreads = 4u;
    constexpr size_t kWordsPerThread = 25u;

    std::vector<std::filesystem::path> sources;
    for (size_t t = 0u; t < kThreads; ++t) {
        const auto src = dir / ("src_" + std::to_string(t) + ".tsv");
        std::string content;
        for (size_t i = 0u; i < kWordsPerThread; ++i) {
            content += "よみ" + std::to_string(t) + "_" + std::to_string(i) + "\t表記" +
                       std::to_string(t) + "_" + std::to_string(i) + "\t名詞\n";
        }
        writeBytes(src, content);
        sources.push_back(src);
    }

    std::vector<mokz::UserDictImportResult> results(kThreads);
    std::vector<std::thread> threads;
    for (size_t t = 0u; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            results[t] = mokz::importUserDictFile(sources[t], dst);
        });
    }
    for (auto& th : threads) th.join();

    for (size_t t = 0u; t < kThreads; ++t) {
        EXPECT_TRUE(results[t].ok);
        EXPECT_EQ(results[t].addedCount, kWordsPerThread);
        EXPECT_EQ(results[t].duplicateCount, size_t{0});
    }

    mokz::UserDict ud;
    const auto warns = ud.loadFromFile(dst);
    EXPECT_TRUE(warns.empty());
    EXPECT_EQ(ud.size(), kThreads * kWordsPerThread);
    EXPECT_EQ(countTempFiles(dir), size_t{0});

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

MOKZ_TEST(UserDictExportAndRoundTrip) {
    const auto dir = makeTempDir("export");
    const auto srcDict = dir / "user_dict.tsv";
    const auto exported = dir / "backup.tsv";
    const auto imported = dir / "new_device_dict.tsv";

    // 存在しない元ファイル・出力先ディレクトリは拒否
    EXPECT_FALSE(mokz::exportUserDictFile(srcDict, exported).ok);
    writeBytes(srcDict, "\xEF\xBB\xBF" "# header\n\nもくず\t藻屑\t名詞\nあい\t愛\t名詞\n");
    EXPECT_FALSE(mokz::exportUserDictFile(srcDict, dir).ok);

    // BOM を除いた UTF-8 TSV として出力され、コメント保持・件数 2 件・別辞書へインポート可能
    const auto expRes = mokz::exportUserDictFile(srcDict, exported);
    EXPECT_TRUE(expRes.ok);
    EXPECT_EQ(expRes.entryCount, size_t{2});
    const std::string expBytes = readBytes(exported);
    EXPECT_EQ(expBytes, std::string("# header\n\nもくず\t藻屑\t名詞\nあい\t愛\t名詞\n"));

    const auto impRes = mokz::importUserDictFile(exported, imported);
    EXPECT_TRUE(impRes.ok);
    EXPECT_EQ(impRes.addedCount, size_t{2});
    EXPECT_EQ(impRes.duplicateCount, size_t{0});
    EXPECT_EQ(impRes.invalidCount, size_t{0});

    // 同一パス上書きではないことも確認・残骸なし
    EXPECT_EQ(countTempFiles(dir), size_t{0});

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

MOKZ_TEST(UserDictExportPreservesParentDirectoryAclAndPermissions) {
    const auto srcDir     = makeTempDir("export_acl_src");
    const auto exportDir  = makeTempDir("export_acl_dst");
    const auto privateDir = makeTempDir("export_acl_priv");
    const auto srcDict    = srcDir / "user_dict.tsv";
    const auto exported   = exportDir / "backup.tsv";
    const auto nestedOut  = exportDir / "nested" / "backup2.tsv";
    const auto imported   = privateDir / "user_dict.tsv";

    writeBytes(srcDict, "\xEF\xBB\xBF" "# header\nもくず\t藻屑\t名詞\nあい\t愛\t名詞\n");

#if defined(_WIN32)
    bool beforeProtected = false;
    std::wstring beforeSddl;
    EXPECT_TRUE(queryWin32DirDacl(exportDir, beforeProtected, beforeSddl));

    const auto expRes = mokz::exportUserDictFile(srcDict, exported);
    EXPECT_TRUE(expRes.ok);
    EXPECT_EQ(expRes.entryCount, size_t{2});
    EXPECT_EQ(readBytes(exported), std::string("# header\nもくず\t藻屑\t名詞\nあい\t愛\t名詞\n"));

    bool afterProtected = false;
    std::wstring afterSddl;
    EXPECT_TRUE(queryWin32DirDacl(exportDir, afterProtected, afterSddl));
    EXPECT_EQ(afterProtected, beforeProtected);
    EXPECT_TRUE(afterSddl == beforeSddl);

    // 未存在サブディレクトリへのエクスポートでも親 DACL 不変かつ保護 DACL 強制なし
    const auto nestedRes = mokz::exportUserDictFile(srcDict, nestedOut);
    EXPECT_TRUE(nestedRes.ok);
    EXPECT_EQ(nestedRes.entryCount, size_t{2});
    bool afterNestedParentProtected = false;
    std::wstring afterNestedParentSddl;
    EXPECT_TRUE(queryWin32DirDacl(exportDir, afterNestedParentProtected, afterNestedParentSddl));
    EXPECT_EQ(afterNestedParentProtected, beforeProtected);
    EXPECT_TRUE(afterNestedParentSddl == beforeSddl);
    bool nestedProtected = false;
    std::wstring nestedSddl;
    EXPECT_TRUE(queryWin32DirDacl(nestedOut.parent_path(), nestedProtected, nestedSddl));
    if (!beforeProtected) {
        EXPECT_FALSE(nestedProtected);
    }

    // 対照: 内部 user_dict.tsv へのインポートは従来どおり親ディレクトリを保護 DACL 硬化する
    const auto impRes = mokz::importUserDictFile(exported, imported);
    EXPECT_TRUE(impRes.ok);
    bool privProtected = false;
    std::wstring privSddl;
    EXPECT_TRUE(queryWin32DirDacl(privateDir, privProtected, privSddl));
    EXPECT_TRUE(privProtected);
#else
    EXPECT_EQ(::chmod(exportDir.c_str(), 0755), 0);
    EXPECT_EQ(::chmod(privateDir.c_str(), 0755), 0);

    mode_t beforeMode = 0;
    EXPECT_TRUE(getPosixMode(exportDir, beforeMode));
    EXPECT_EQ(beforeMode, mode_t{0755});

    // エクスポート時に親ディレクトリの権限（0755）を 0700 へ変更しない
    const auto expRes = mokz::exportUserDictFile(srcDict, exported);
    EXPECT_TRUE(expRes.ok);
    EXPECT_EQ(expRes.entryCount, size_t{2});
    EXPECT_EQ(readBytes(exported), std::string("# header\nもくず\t藻屑\t名詞\nあい\t愛\t名詞\n"));

    mode_t afterMode = 0;
    EXPECT_TRUE(getPosixMode(exportDir, afterMode));
    EXPECT_EQ(afterMode, mode_t{0755});

    // 未存在サブディレクトリへのエクスポートでも既存親ディレクトリ権限を維持する
    const auto nestedRes = mokz::exportUserDictFile(srcDict, nestedOut);
    EXPECT_TRUE(nestedRes.ok);
    EXPECT_EQ(nestedRes.entryCount, size_t{2});
    EXPECT_TRUE(getPosixMode(exportDir, afterMode));
    EXPECT_EQ(afterMode, mode_t{0755});

    // シンボリックリンク親ディレクトリ経由でも ensurePrivateDirectory (O_NOFOLLOW + fchmod 0700)
    // を通らずに書き出せ、実親ディレクトリ権限 0755 も維持されることを確認
    const auto linkParent = std::filesystem::temp_directory_path() / "mokz_test_ud_import_export_link";
    std::error_code linkEc;
    std::filesystem::remove(linkParent, linkEc);
    std::filesystem::create_directory_symlink(exportDir, linkParent, linkEc);
    if (!linkEc) {
        const auto viaLinkRes = mokz::exportUserDictFile(srcDict, linkParent / "via_link.tsv");
        EXPECT_TRUE(viaLinkRes.ok);
        EXPECT_EQ(viaLinkRes.entryCount, size_t{2});
        EXPECT_TRUE(getPosixMode(exportDir, afterMode));
        EXPECT_EQ(afterMode, mode_t{0755});
        std::filesystem::remove(linkParent, linkEc);
    }

    // 対照: 内部ディレクトリ硬化経路 (ensurePrivateDirectory / importUserDictFile) は 0700 へ硬化する
    const auto impRes = mokz::importUserDictFile(exported, imported);
    EXPECT_TRUE(impRes.ok);
    mode_t privMode = 0;
    EXPECT_TRUE(getPosixMode(privateDir, privMode));
    EXPECT_EQ(privMode, mode_t{0700});
#endif

    EXPECT_EQ(countTempFiles(exportDir), size_t{0});

    std::error_code ec;
    std::filesystem::remove_all(srcDir, ec);
    std::filesystem::remove_all(exportDir, ec);
    std::filesystem::remove_all(privateDir, ec);
}

MOKZ_TEST(UserDictImportEnforcesMaxEntriesLimitAndExportCountConsistency) {
    const auto dir = makeTempDir("aud11_limits");
    const auto dst = dir / "user_dict.tsv";
    const auto srcExact = dir / "exact_20000.tsv";
    const auto srcOver  = dir / "over_20001.tsv";
    const auto srcOne   = dir / "one_more.tsv";
    const auto srcDups  = dir / "dups_only.tsv";

    EXPECT_EQ(mokz::kUserDictMaxEntries, mokz::UserDict::kMaxEntries);

    // 1. 20001 件の新規取り込みは UserDict::kMaxEntries 超過として明示拒否・非破壊
    std::string body20000;
    body20000.reserve(mokz::kUserDictMaxEntries * 18u);
    for (size_t i = 0u; i < mokz::kUserDictMaxEntries; ++i) {
        body20000 += "y" + std::to_string(i) + "\ts" + std::to_string(i) + "\t名詞\n";
    }
    writeBytes(srcExact, body20000);
    writeBytes(srcOver, body20000 + "y_over\ts_over\t名詞\n");

    {
        const auto overRes = mokz::importUserDictFile(srcOver, dst);
        EXPECT_FALSE(overRes.ok);
        EXPECT_EQ(overRes.addedCount, size_t{0});
        EXPECT_TRUE(overRes.errorReason.find("20000") != std::string::npos);
        EXPECT_FALSE(std::filesystem::exists(dst));
    }

    // 2. ちょうど 20000 件なら取り込み成功し、UserDict::loadFromFile で全件無警告ロード可能
    {
        const auto exactRes = mokz::importUserDictFile(srcExact, dst);
        EXPECT_TRUE(exactRes.ok);
        EXPECT_EQ(exactRes.addedCount, mokz::kUserDictMaxEntries);
        EXPECT_EQ(exactRes.duplicateCount, size_t{0});

        mokz::UserDict ud;
        const auto warns = ud.loadFromFile(dst);
        EXPECT_TRUE(warns.empty());
        EXPECT_EQ(ud.size(), mokz::kUserDictMaxEntries);
    }

    // 3. 既存 20000 件に対する新規 1 件追加は拒否（既存ファイル非破壊）
    const std::string beforeExtra = readBytes(dst);
    writeBytes(srcOne, "y_extra\ts_extra\t名詞\n");
    {
        const auto oneRes = mokz::importUserDictFile(srcOne, dst);
        EXPECT_FALSE(oneRes.ok);
        EXPECT_EQ(oneRes.addedCount, size_t{0});
        EXPECT_TRUE(oneRes.errorReason.find("20000") != std::string::npos);
        EXPECT_EQ(readBytes(dst), beforeExtra);
    }

    // 4. 既存 20000 件に対する重複のみの取り込みは addedCount == 0 で成功・非破壊
    writeBytes(srcDups, "y0\ts0\t名詞\ny1\ts1\t名詞\n");
    {
        const auto dupRes = mokz::importUserDictFile(srcDups, dst);
        EXPECT_TRUE(dupRes.ok);
        EXPECT_EQ(dupRes.addedCount, size_t{0});
        EXPECT_EQ(dupRes.duplicateCount, size_t{2});
        EXPECT_EQ(readBytes(dst), beforeExtra);
    }

    // 5. exportUserDictFile は ! コメント行・# コメント行・空行・不正行・重複を除外した実データ件数を返す
    const auto mixedDict = dir / "mixed_user_dict.tsv";
    const auto exported  = dir / "mixed_export.tsv";
    const std::string mixedBody =
        "# hash comment\n"
        "!Microsoft IME Dictionary Tool\n"
        "  !indented_bang\tIgnored\t名詞\n"
        "\n"
        "   \t  \n"
        "no_tab_malformed_line\n"
        "four\tcol\t名詞\textra\n"
        "もくず\t藻屑\t名詞\n"
        "もくず\t藻屑\t固有名詞\n" // 重複 (yomi, surface)
        "あい\t愛\t名詞\n"
        "あい\t藍\t名詞\n";
    writeBytes(mixedDict, "\xEF\xBB\xBF" + mixedBody);

    const auto expRes = mokz::exportUserDictFile(mixedDict, exported);
    EXPECT_TRUE(expRes.ok);
    EXPECT_EQ(expRes.entryCount, size_t{3});
    EXPECT_EQ(readBytes(exported), mixedBody);

    EXPECT_EQ(countTempFiles(dir), size_t{0});
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

MOKZ_TEST_MAIN()
