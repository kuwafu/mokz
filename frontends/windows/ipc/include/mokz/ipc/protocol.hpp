#pragma once

// Mokz Named Pipe IPC プロトコル v5 — フレーム規約
//
// すべてのフレームは 24 byte 固定ヘッダ + 可変長ペイロードで構成される。
// 全フィールドは固定幅リトルエンディアンで、生構造体の memcpy は禁止（binary_io.hpp 参照）。
//
//   offset size field
//   ------ ---- ----------------------------------------------
//        0    4 magic            u32 = 0x5A4B4F4D ("MOKZ" as LE bytes 4D 4F 4B 5A)
//        4    2 protocol_version u16 = 5 (旧 v1/v2/v3/v4 との混在時は HeaderError::VersionMismatch で安全切断)
//        6    2 msg_type         u16 (MsgType)
//        8    4 flags            u32 (FrameFlags; 未定義ビットは必ず 0)
//       12    4 payload_size     u32 (<= kMaxPayloadSize = 256 KiB)
//       16    8 request_id       u64 (応答は要求の request_id をそのまま返す)
//
// ヘッダ検証に失敗したフレーム（magic / version / flags / 過大サイズ）はストリーム同期を
// 保証できないため、受信側は応答せずに直ちに接続を切断する。
// ヘッダが正しくペイロードのみ不正な場合は、ストリーム同期が保たれるため
// Status::MalformedRequest を返して接続を維持する。

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mokz::ipc {

inline constexpr std::uint32_t kMagic             = 0x5A4B4F4Du; // 'M' 'O' 'K' 'Z' (LE)
inline constexpr std::uint16_t kProtocolVersionV1 = 1;
inline constexpr std::uint16_t kProtocolVersionV2 = 2;
inline constexpr std::uint16_t kProtocolVersionV3 = 3;
inline constexpr std::uint16_t kProtocolVersionV4 = 4;
inline constexpr std::uint16_t kProtocolVersion   = 5;
inline constexpr std::size_t   kFrameHeaderSize   = 24;

// --- 境界値（受信側で必ず検証する） ---
inline constexpr std::uint32_t kMaxPayloadSize      = 256u * 1024u;
inline constexpr std::size_t   kMaxFrameSize        = kFrameHeaderSize + kMaxPayloadSize;
inline constexpr std::uint32_t kMaxTextBytes        = 64u * 1024u; // committed / preedit / candidate 1 件あたり
inline constexpr std::uint32_t kMaxClientNameBytes  = 256u;
inline constexpr std::uint32_t kMaxPreeditSegments  = 256u;
inline constexpr std::uint32_t kMaxCandidates       = 1024u;
inline constexpr std::uint32_t kMaxCandidatePageSize = 64u;
inline constexpr std::uint32_t kMaxCandidateGridCols = 16u;
inline constexpr std::uint32_t kMaxCandidateIndex    = kMaxCandidates - 1u;

enum class MsgType : std::uint16_t {
    Ping             = 0x0001,
    Pong             = 0x0002,
    CreateSession    = 0x0101,
    DestroySession   = 0x0102,
    TestKeyEvent     = 0x0201,
    KeyEvent         = 0x0202,
    SelectCandidate  = 0x0203,
    CommitAction     = 0x0204,
    SessionStateResp = 0x0301,
    ShutdownServer   = 0x0F01,
};

// 既知のメッセージ種別か
bool isKnownMsgType(std::uint16_t raw) noexcept;
// クライアント → サーバー方向の要求種別か
bool isRequestMsgType(MsgType t) noexcept;
// 要求種別に対応する応答種別（PING → PONG、それ以外 → SESSION_STATE_RESP）
MsgType expectedResponseType(MsgType request) noexcept;
std::string_view msgTypeName(MsgType t) noexcept;

enum FrameFlags : std::uint32_t {
    kFlagNone       = 0,
    kFlagResponse   = 1u << 0, // サーバー → クライアント応答
    kFlagsKnownMask = kFlagResponse,
};

// SESSION_STATE_RESP の status フィールド
enum class Status : std::uint32_t {
    Ok                   = 0,
    MalformedRequest     = 1, // ペイロード復号失敗・範囲外値
    UnknownSession       = 2, // 存在しない / 他接続所有 / TTL 回収済みセッション
    SessionLimitExceeded = 3, // 接続あたり・全体のセッション上限
    UnsupportedMessage   = 4, // 未知 / 方向違いのメッセージ種別
    ServerShuttingDown   = 5,
    InternalError        = 6, // サーバー内部例外（セッションは破棄済み）
    ResponseTooLarge     = 7, // スナップショットが上限を超過（候補切り詰め後も不可）
    PermissionDenied     = 8, // 権限不足（未特権クライアントからの ShutdownServer 等）
};

bool isKnownStatus(std::uint32_t raw) noexcept;
std::string_view statusName(Status s) noexcept;

struct FrameHeader {
    std::uint32_t magic        = kMagic;
    std::uint16_t version      = kProtocolVersion;
    std::uint16_t msgType      = 0;
    std::uint32_t flags        = kFlagNone;
    std::uint32_t payloadSize  = 0;
    std::uint64_t requestId    = 0;

    MsgType type() const noexcept { return static_cast<MsgType>(msgType); }
    bool isResponse() const noexcept { return (flags & kFlagResponse) != 0; }
};

enum class HeaderError : std::uint8_t {
    None = 0,
    Truncated,        // 24 byte 未満
    BadMagic,
    VersionMismatch,
    UnknownFlags,
    PayloadTooLarge,
};

std::string_view headerErrorName(HeaderError e) noexcept;

// 24 byte ヘッダを固定幅 LE で書き出す
void encodeFrameHeader(const FrameHeader& h, std::uint8_t out[kFrameHeaderSize]) noexcept;

// 24 byte ヘッダを復号し、magic / version / flags / payload_size 上限を検証する。
// msg_type の妥当性はストリーム同期を壊さないため、ここでは検証しない（ディスパッチャで UnsupportedMessage を返す）。
HeaderError decodeFrameHeader(const std::uint8_t* data, std::size_t size, FrameHeader& out) noexcept;

} // namespace mokz::ipc
