#pragma once

// Named Pipe / 同期オブジェクト命名および SDDL 生成（OS 非依存純粋 C++20）。
// Linux 上の単体テストからもそのまま検証できるよう、Win32 API 呼び出しと分離している。

#include <cstdint>
#include <string>
#include <string_view>

namespace mokz::ipc {

// AppContainer / LPAC へ付与する Named Pipe 権限マスク:
//   FILE_READ_DATA (0x0001) | FILE_WRITE_DATA (0x0002)
// | FILE_READ_EA (0x0008) | FILE_WRITE_EA (0x0010)
// | FILE_READ_ATTRIBUTES (0x0080) | FILE_WRITE_ATTRIBUTES (0x0100)
// | READ_CONTROL (0x00020000) | SYNCHRONIZE (0x00100000)
// = 0x0012019B
// ※ FILE_CREATE_PIPE_INSTANCE (0x0004) を明示的に除外している。
inline constexpr std::uint32_t kPipeAppContainerAccessMask = 0x0012019Bu;

// SDDL 文字列内の文字定数（設計仕様 docs/WINDOWS_PORT.md §1.4 準拠）
inline constexpr std::string_view kPipeAppContainerAccessMaskHex = "0x0012019B";
inline constexpr std::string_view kSidAllAppPackages             = "AC";           // S-1-15-2-1
inline constexpr std::string_view kSidAllRestrictedAppPackages   = "S-1-15-2-2";   // Win11 LPAC
inline constexpr std::string_view kLowIntegritySacl              = "S:(ML;;NW;;;LW)";
inline constexpr std::string_view kMediumIntegritySacl           = "S:(ML;;NW;;;ME)";

// 文字列形式 SID ("S-1-5-21-...") の構文を厳格検証する（SDDL インジェクション防止）
bool isValidSidString(std::string_view sid) noexcept;

// 純粋 C++20 SHA-256（小文字 64 hex 文字）
std::string sha256Hex(std::string_view input);

// User SID 文字列から 16 桁小文字 hex ハッシュ（SHA-256 先頭 64bit）を生成。不正 SID は空文字列。
std::string hashUserSid(std::string_view userSid);

// 16 桁小文字 hex かつ安全なオブジェクト名文字のみか
bool isValidSidHash(std::string_view sidHash) noexcept;

// Named Pipe 名: \\.\pipe\mokz-ipc-v1-<SessionId>-<UserSidHash>
std::string formatPipeName(std::uint32_t sessionId, std::string_view userSidHash);

// サーバー単一インスタンス Mutex 名: Local\mokz-server-mutex-v1-<UserSidHash>
std::string formatServerMutexName(std::string_view userSidHash);

// サーバー起動完了通知 Event 名: Local\mokz-server-ready-v1-<UserSidHash>
std::string formatServerReadyEventName(std::string_view userSidHash);

// Named Pipe 用 SDDL:
//   O:<ServerUserSID>D:P(A;;GA;;;<ServerUserSID>)(A;;0x0012019B;;;AC)(A;;0x0012019B;;;S-1-15-2-2)S:(ML;;NW;;;ME)
// - 明示的 Owner (O:<ServerUserSID>) により、昇格 (High IL) 起動時でも Owner SID が User SID と一致する。
// - Medium IL 必須ラベル (S:(ML;;NW;;;ME)) により Low IL / AppContainer による偽装作成をカーネルが拒否する
//   (ERROR_PRIVILEGE_NOT_HELD)。一方、DACL に AC / S-1-15-2-2 が明示されている正規 AppContainer / LPAC
//   クライアントからの 0x0012019B 接続は Windows MIC 規則により正常許可される。
// 不正な SID の場合は空文字列を返す。
std::string buildPipeSddl(std::string_view serverUserSid);

// サーバー単一インスタンス Mutex 用 SDDL（同一ユーザーのみフルアクセス + Medium IL 必須ラベル）:
//   O:<ServerUserSID>D:P(A;;GA;;;<ServerUserSID>)S:(ML;;NW;;;ME)
std::string buildOwnerOnlySddl(std::string_view serverUserSid);

// サーバー起動完了通知 Event 用 SDDL（同一ユーザー GA、AC/LPAC は SYNCHRONIZE のみ許可 + Medium IL 必須ラベル）:
//   O:<ServerUserSID>D:P(A;;GA;;;<ServerUserSID>)(A;;0x00100000;;;AC)(A;;0x00100000;;;S-1-15-2-2)S:(ML;;NW;;;ME)
std::string buildReadyEventSddl(std::string_view serverUserSid);

} // namespace mokz::ipc
