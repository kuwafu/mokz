#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mokz {

enum class KeymapProfile : std::uint8_t {
    Mozc  = 0,
    MsIme = 1,
};

struct MokzConfig {
    // UI 公開項目（3 項目固定）
    KeymapProfile profile  = KeymapProfile::Mozc;
    bool          userDict = true;
    bool          learning = true;

    // 上級者向け非公開項目（UI には表示しない）
    bool commitOnSegmentMove = false;
    bool userDictRescore     = true;
    bool learningRescore     = true;

    friend bool operator==(const MokzConfig&, const MokzConfig&) = default;
};

struct ConfigPatch {
    std::optional<KeymapProfile> profile;
    std::optional<bool>          userDict;
    std::optional<bool>          learning;
    std::optional<bool>          commitOnSegmentMove;
    std::optional<bool>          userDictRescore;
    std::optional<bool>          learningRescore;

    bool empty() const noexcept {
        return !profile.has_value() &&
               !userDict.has_value() &&
               !learning.has_value() &&
               !commitOnSegmentMove.has_value() &&
               !userDictRescore.has_value() &&
               !learningRescore.has_value();
    }
};

struct ConfigLoadResult {
    MokzConfig               config;
    std::filesystem::path    path;
    bool                     fileExists = false;
    bool                     readFailed = false;
    std::vector<std::string> warnings;
};

// 文字列表現変換（正本フォーマット: mozc / msime, true / false）
std::string_view toString(KeymapProfile profile) noexcept;
std::string_view toBoolString(bool value) noexcept;

std::optional<KeymapProfile> parseProfileValue(std::string_view raw) noexcept;
std::optional<bool>          parseIniBoolValue(std::string_view raw) noexcept;
std::optional<bool>          parseCliToggleValue(std::string_view raw) noexcept;

// 正本 config.ini パス解決（C++20 標準ライブラリ + 最小 OS API のみ）
// Windows: %LOCALAPPDATA%\Mokz\config.ini
// Linux:   ${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini
// ※ 環境変数 MOKZ_CONFIG_PATH が非空で設定されている場合は最優先（テスト・診断用）。
std::filesystem::path resolveDefaultConfigPath();

// 既定の user_dict.tsv パス解決（フロントエンド・CLI 共通）
// Windows: resolveDefaultConfigPath() の親ディレクトリ直下（MOKZ_CONFIG_PATH 指定時は同ディレクトリへ統一）
// Linux:   platform::defaultUserDataDir() / "user_dict.tsv"（MOKZ_USER_DATA_DIR / XDG_DATA_HOME / 既存パス互換）
std::filesystem::path resolveDefaultUserDictPath();

// 既定テンプレート生成（docs/IME_SPEC_NEXT.md §1.2 準拠）
std::string formatDefaultConfigFile(const MokzConfig& config = MokzConfig{});

// メモリ上のテキスト（UTF-8, BOM 任意）をパースする。異常値・構文エラーは該当キーのみ既定値へ
// フォールバックし、outWarnings に 1 行警告を追加する。
ConfigLoadResult parseConfigText(std::string_view text,
                                 const std::filesystem::path& sourcePath = {});

// ファイルから読み込む。欠損時は既定値を返し（自動作成・上書きしない）、異常時は警告のみ記録する。
ConfigLoadResult loadConfigFile(const std::filesystem::path& path);

enum class AtomicWriteParentPolicy : std::uint8_t {
    EnsurePrivateDirectory = 0, // 内部設定・ユーザーデータ領域向け（親ディレクトリ作成＋ACL/権限硬化）
    PreserveExistingParent = 1, // ユーザー指定の任意出力先向け（既存親ディレクトリの ACL/権限を一切変更しない）
};

// 内容を親ディレクトリ作成＋一時ファイル出力＋アトミックリネームで保存する。
// EnsurePrivateDirectory: 内部データディレクトリ向け（Windows では保護 DACL を適用）。
// PreserveExistingParent: ユーザー指定のエクスポート先向け（既存親ディレクトリの DACL/権限を変更しない）。
bool writeTextFileAtomically(
    const std::filesystem::path& targetPath,
    std::string_view content,
    std::string* outError = nullptr,
    AtomicWriteParentPolicy parentPolicy = AtomicWriteParentPolicy::EnsurePrivateDirectory) noexcept;

// 既定テンプレート形式で全項目を書き出す（--reset 等）。
bool writeConfigFileAtomically(const std::filesystem::path& targetPath,
                               const MokzConfig& config,
                               std::string* outError = nullptr) noexcept;

// 既存ファイルの未指定キー（commit_on_segment_move 等）およびコメントを保持しつつ、
// patch で指定されたキーのみをアトミックに更新する。ファイル未存在時は既定テンプレートを生成する。
bool updateConfigFileAtomically(const std::filesystem::path& targetPath,
                                const ConfigPatch& patch,
                                std::string* outError = nullptr) noexcept;

} // namespace mokz
