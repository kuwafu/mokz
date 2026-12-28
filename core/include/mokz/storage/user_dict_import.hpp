#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mokz {

// リポジトリ内で検証済みの Mozc id.def 品詞 ID 固定マップ（user_dict.cpp / user_dict_import.cpp 共有）
std::optional<uint16_t> mapUserDictPosCategoryToId(std::string_view category) noexcept;

struct ImportErrorSample {
    size_t      lineNo = 0;
    std::string reason; // UTF-8
};

struct ParsedUserDictEntry {
    std::string yomi;
    std::string surface;
    std::string pos; // 既存品詞セット内、またはフォールバック済み "名詞"
};

struct UserDictParseResult {
    bool                             ok = false;
    std::string                      errorReason;
    std::vector<ParsedUserDictEntry> entries;
    size_t                           invalidCount = 0;
    std::vector<ImportErrorSample>   invalidSamples;
};

struct UserDictImportResult {
    bool                           ok = false;
    std::string                    errorReason;    // ok == false のとき 1 行理由 (UTF-8)
    size_t                         addedCount = 0;
    size_t                         duplicateCount = 0;
    size_t                         invalidCount = 0;
    std::vector<ImportErrorSample> invalidSamples; // 先頭数件のみ
};

inline constexpr size_t kUserDictMaxFileBytes        = 2u * 1024u * 1024u;  // 2 MiB (読み込み / 保存共通上限)
inline constexpr size_t kUserDictMaxEntries          = 20000u;              // UserDict::kMaxEntries と共通上限
inline constexpr size_t kUserDictImportMaxFileBytes  = 10u * 1024u * 1024u; // 10 MiB (取り込み入力上限)
inline constexpr size_t kUserDictImportBinaryProbe   = 4096u;               // 先頭 4 KiB
inline constexpr size_t kUserDictImportMaxFieldChars = 128u;                // 読み / 表記 各 128 文字
inline constexpr size_t kUserDictImportMaxSamples    = 5u;                  // 警告表示サンプル上限

// 生バイト列を検証・パースして追加対象エントリを抽出する（拡張子非依存・I/O 非依存）
UserDictParseResult parseUserDictImportBytes(std::string_view rawBytes);

// ファイルを読み込み・検証し、既存 targetDictPath へ重複スキップしながらアトミックにマージする。
// addedCount >= 1 の場合のみ targetDictPath を書き換える（失敗・0 件追加時は非破壊）。
UserDictImportResult importUserDictFile(const std::filesystem::path& sourcePath,
                                        const std::filesystem::path& targetDictPath);

struct UserDictExportResult {
    bool        ok = false;
    std::string errorReason; // ok == false のとき 1 行理由 (UTF-8)
    size_t      entryCount = 0;
};

// sourceDictPath (user_dict.tsv) を読み込み、端末引き継ぎ用の UTF-8 TSV として destPath へ原子書込する。
UserDictExportResult exportUserDictFile(const std::filesystem::path& sourceDictPath,
                                        const std::filesystem::path& destPath);

} // namespace mokz
