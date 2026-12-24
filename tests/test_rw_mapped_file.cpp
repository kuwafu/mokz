#include "mokz/platform/rw_mapped_file.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int gFailures = 0;

#define EXPECT_TRUE(expr)                                                               \
    do {                                                                                \
        if (!(expr)) {                                                                  \
            std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": EXPECT_TRUE(" #expr \
                      << ") failed\n";                                                  \
            ++gFailures;                                                                \
        }                                                                               \
    } while (0)

#define EXPECT_FALSE(expr) EXPECT_TRUE(!(expr))

#define EXPECT_EQ(a, b)                                                                  \
    do {                                                                                 \
        const auto _a = (a);                                                             \
        const auto _b = (b);                                                             \
        if (!(_a == _b)) {                                                               \
            std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": EXPECT_EQ(" #a ", "  \
                      << #b ") failed\n";                                                \
            ++gFailures;                                                                 \
        }                                                                                \
    } while (0)

fs::path makeTempDir(const std::string& tag) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir = fs::temp_directory_path() / ("mokz_test_rwmmap_" + tag + "_" + std::to_string(now));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

struct TempDirGuard {
    fs::path dir;
    explicit TempDirGuard(const std::string& tag) : dir(makeTempDir(tag)) {}
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

void testCreatePersistAndFlush() {
    TempDirGuard tmp("persist");
    const fs::path target = tmp.dir / "history.bin";
    constexpr size_t kSize = 4096u;

    {
        mokz::platform::RwMappedFile mf;
        bool created = false;
        EXPECT_TRUE(mf.openOrCreateFixed(target, kSize, created));
        EXPECT_TRUE(created);
        EXPECT_TRUE(mf.isOpen());
        EXPECT_EQ(mf.size(), kSize);

        // 新規作成領域が 0 埋めされていること
        bool allZero = true;
        for (size_t i = 0; i < kSize; ++i) {
            if (mf.data()[i] != 0u) {
                allZero = false;
                break;
            }
        }
        EXPECT_TRUE(allZero);

        const uint64_t magic = 0x31545349485A4B4DULL;
        std::memcpy(mf.data(), &magic, sizeof(magic));
        mf.data()[kSize - 1u] = 0xA5u;
        EXPECT_TRUE(mf.flush(true));
    }

    // 再オープン時は既存ファイルとして開き、内容が保持されていること
    {
        mokz::platform::RwMappedFile mf;
        bool created = true;
        EXPECT_TRUE(mf.openOrCreateFixed(target, kSize, created));
        EXPECT_FALSE(created);
        EXPECT_EQ(mf.size(), kSize);

        uint64_t magic = 0u;
        std::memcpy(&magic, mf.data(), sizeof(magic));
        EXPECT_EQ(magic, 0x31545349485A4B4DULL);
        EXPECT_EQ(mf.data()[kSize - 1u], uint8_t{0xA5u});

        // 2 つの独立マッピングで共有可視性があること (MAP_SHARED / Win32 共有マッピング)
        mokz::platform::RwMappedFile mf2;
        bool created2 = true;
        EXPECT_TRUE(mf2.openOrCreateFixed(target, kSize, created2));
        EXPECT_FALSE(created2);
        mf.data()[128] = 0x5Au;
        EXPECT_EQ(mf2.data()[128], uint8_t{0x5Au});
    }

    // ムーブセマンティクス
    {
        mokz::platform::RwMappedFile mf1;
        bool created = true;
        EXPECT_TRUE(mf1.openOrCreateFixed(target, kSize, created));
        EXPECT_FALSE(created);

        mokz::platform::RwMappedFile mf2(std::move(mf1));
        EXPECT_FALSE(mf1.isOpen());
        EXPECT_TRUE(mf2.isOpen());
        EXPECT_EQ(mf2.size(), kSize);

        mokz::platform::RwMappedFile mf3;
        mf3 = std::move(mf2);
        EXPECT_FALSE(mf2.isOpen());
        EXPECT_TRUE(mf3.isOpen());
        EXPECT_EQ(mf3.data()[128], uint8_t{0x5Au});
    }
}

void testRejectInvalidArgsAndSizeMismatch() {
    TempDirGuard tmp("invalid");
    const fs::path target = tmp.dir / "mismatch.bin";

    mokz::platform::RwMappedFile mf;
    bool created = false;
    EXPECT_FALSE(mf.openOrCreateFixed({}, 4096u, created));
    EXPECT_FALSE(mf.openOrCreateFixed(target, 0u, created));
    EXPECT_FALSE(mf.flush(false));

    // 別サイズの既存ファイルは拒否されること
    {
        std::ofstream ofs(target, std::ios::binary);
        const std::vector<char> junk(123, 'x');
        ofs.write(junk.data(), static_cast<std::streamsize>(junk.size()));
    }
    EXPECT_FALSE(mf.openOrCreateFixed(target, 4096u, created));
    EXPECT_FALSE(mf.isOpen());

    // 既存ディレクトリも拒否されること
    EXPECT_FALSE(mf.openOrCreateFixed(tmp.dir, 4096u, created));

    // 0 バイトの既存ファイルは固定長拡張して初期化されること
    const fs::path emptyPath = tmp.dir / "empty.bin";
    {
        std::ofstream ofs(emptyPath, std::ios::binary);
    }
    EXPECT_TRUE(mf.openOrCreateFixed(emptyPath, 4096u, created));
    EXPECT_TRUE(created);
    EXPECT_EQ(mf.size(), size_t{4096u});
}

#if !defined(_WIN32)
void testRejectSymlinkPosix() {
    TempDirGuard tmp("symlink");
    const fs::path realFile = tmp.dir / "real.bin";
    const fs::path linkFile = tmp.dir / "link.bin";

    {
        std::ofstream ofs(realFile, std::ios::binary);
        const std::vector<char> buf(4096, 0);
        ofs.write(buf.data(), static_cast<std::streamsize>(buf.size()));
    }
    std::error_code ec;
    fs::create_symlink(realFile, linkFile, ec);
    EXPECT_FALSE(static_cast<bool>(ec));

    mokz::platform::RwMappedFile mf;
    bool created = false;
    EXPECT_FALSE(mf.openOrCreateFixed(linkFile, 4096u, created));
    EXPECT_FALSE(mf.isOpen());
}
#endif

} // namespace

int main() {
    testCreatePersistAndFlush();
    testRejectInvalidArgsAndSizeMismatch();
#if !defined(_WIN32)
    testRejectSymlinkPosix();
#endif
    if (gFailures != 0) {
        std::cerr << "FAILURES=" << gFailures << "\n";
        return 1;
    }
    std::cout << "[PASS] test_rw_mapped_file\n";
    return 0;
}
