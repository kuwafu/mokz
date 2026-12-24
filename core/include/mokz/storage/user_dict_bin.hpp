#pragma once

#include "mokz/platform/mapped_file.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hp_ime {
struct UserDictView;
}

namespace mokz {

struct UserDictEntry;

struct alignas(64) UserDictBinHeader {
    char     magic[8];          // "MKZUDIC1"
    uint32_t version;           // 1
    uint32_t flags;             // 予約 (0)
    uint64_t generation;        // 単調増加世代番号
    uint32_t entry_count;       // エントリ総数
    uint32_t reading_count;     // ユニーク読み数
    uint64_t reading_table_off; // ReadingBucket[reading_count] (64B align)
    uint64_t entry_table_off;   // UserDictBinEntry[entry_count] (64B align)
    uint64_t string_pool_off;   // UTF-8 NUL 終端文字列プール (64B align)
    uint32_t string_pool_size;  // 文字列プールバイト長
    uint32_t payload_crc32c;    // reading_table_off 以降のペイロード CRC32C
};
static_assert(sizeof(UserDictBinHeader) == 64, "UserDictBinHeader must be 64 bytes");

struct ReadingBucket {
    uint32_t yomi_off;
    uint16_t yomi_len;
    uint16_t entry_count;
    uint32_t first_entry_idx;
    uint32_t reserved;
};
static_assert(sizeof(ReadingBucket) == 16, "ReadingBucket must be 16 bytes");

struct UserDictBinEntry {
    uint32_t surface_off;
    uint16_t surface_len;
    uint16_t left_pos_id;
    uint16_t right_pos_id;
    int16_t  stage1_cost;
    int16_t  score_boost_q8; // Q8 固定小数点の固有ブースト（既定 0）
    uint16_t flags;
};
static_assert(sizeof(UserDictBinEntry) == 16, "UserDictBinEntry must be 16 bytes");

// 差し替え式 RO mmap ユーザー辞書（user_dict.bin）。
// generation 単位の不変オブジェクトとして std::shared_ptr<const MappedUserDict> で共有し、
// 差し替え後は進行中の参照が抜けた時点で旧 inode を自動 munmap / CloseHandle する。
class MappedUserDict {
public:
    static constexpr char     kMagic[8]     = {'M', 'K', 'Z', 'U', 'D', 'I', 'C', '1'};
    static constexpr uint32_t kFormatVer    = 1u;
    static constexpr size_t   kMaxFileBytes = 16u * 1024u * 1024u; // 16 MiB ガード

    MappedUserDict() noexcept = default;

    // entries を読み UTF-8 昇順の user_dict.bin へコンパイルし、アトミック置換する。
    static bool compileToFileAtomically(const std::filesystem::path& dstPath,
                                        const std::vector<UserDictEntry>& entries,
                                        uint64_t generation,
                                        std::string* outError = nullptr) noexcept;

    // user_dict.bin の先頭ヘッダだけ軽く検証して generation を取得（ホットリロード検知用）。
    static bool probeGeneration(const std::filesystem::path& path,
                                uint64_t& outGeneration) noexcept;

    // 厳格検証（magic / version / 64B アライメント / 境界 / CRC32C）の上で RO mmap オープンする。
    static std::shared_ptr<const MappedUserDict> open(const std::filesystem::path& path) noexcept;

    bool isValid() const noexcept { return file_.isOpen() && header_ != nullptr; }
    uint64_t generation() const noexcept { return header_ ? header_->generation : 0u; }
    uint32_t entryCount() const noexcept { return header_ ? header_->entry_count : 0u; }
    uint32_t readingCount() const noexcept { return header_ ? header_->reading_count : 0u; }
    size_t maxYomiBytes() const noexcept { return maxYomiBytes_; }

    std::vector<std::string> getExact(std::string_view yomi) const;
    std::vector<std::string> getPrefix(std::string_view prefix, size_t maxResults = 50) const;

    // Stage 2 対数オッズ再算出用：完全一致候補の score_boost_q8 を取得（未ヒットは false）。
    bool findScoreBoostQ8(std::string_view yomi,
                          std::string_view surface,
                          int16_t& outBoostQ8) const noexcept;

    // Stage1Engine::decodeTopN 互換のゼロヒープ接頭辞探索ビュー
    hp_ime::UserDictView makeStage1View() const noexcept;

    // 内部ビュー・テスト向けヘルパー
    size_t matchPrefixes(std::string_view yomiTail,
                         uint32_t* outIdx,
                         size_t* outYomiBytes,
                         size_t maxOut) const noexcept;
    bool getEntryByIndex(uint32_t idx,
                         std::string_view& outSurface,
                         uint16_t& outLeftPosId,
                         uint16_t& outRightPosId,
                         int16_t& outCost,
                         int16_t& outBoostQ8) const noexcept;

private:
    std::string_view poolString(uint32_t off, uint16_t len) const noexcept;
    const ReadingBucket* findBucketExact(std::string_view yomi) const noexcept;

    platform::MappedFile     file_;
    const UserDictBinHeader* header_       = nullptr;
    const ReadingBucket*     readings_     = nullptr;
    const UserDictBinEntry*  entries_      = nullptr;
    const char*              stringPool_   = nullptr;
    uint32_t                 stringSize_   = 0u;
    size_t                   maxYomiBytes_ = 0u;
};

} // namespace mokz
