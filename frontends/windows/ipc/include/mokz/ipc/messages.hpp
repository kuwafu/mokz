#pragma once

// Mokz Named Pipe IPC プロトコル v4 — メッセージ定義と（逆）シリアライズ
//
// mokz_core には依存しない（x86 TSF DLL から利用するため）。サーバー側で
// mokz::SessionOutput / mokz::KeyEvent との明示的な相互変換を行う。
//
// ペイロード仕様（すべて LE 固定幅、string = u32 バイト長 + UTF-8 本体）:
//
//   PING              : u64 token
//   PONG              : u64 token, u32 server_pid, u32 server_flags, u32 active_sessions, u32 active_connections
//   CREATE_SESSION    : u32 client_pid, u8 client_arch, string client_name(<=256B)
//   DESTROY_SESSION   : u64 session_id
//   TEST_KEY_EVENT    : u64 session_id, KeyEvent
//   KEY_EVENT         : u64 session_id, KeyEvent
//   SELECT_CANDIDATE  : u64 session_id, u32 index
//   COMMIT_ACTION     : u64 session_id, u8 action
//   SESSION_STATE_RESP: u32 status, u64 session_id, SessionSnapshot
//   SHUTDOWN_SERVER   : (空ペイロード)
//
//   KeyEvent          : u16 code, u8 modifiers, u8 ascii
//   SessionSnapshot   : u8 consumed, u8 mode, u8 has_composition, string committed_text,
//                       u32 n_segments, n * { u8 style, string text },
//                       u8 candidates_visible, u32 selected_index, u32 page_size,
//                       u32 n_items, n * string,
//                       u32 char_pos, u32 preedit_cursor_byte, u32 active_segment_index,
//                       u8 temp_ascii_mode, string pending_romaji, u8 ime_open,
//                       u8 single_kanji_expanded, u32 n_item_kinds (0 or n_items), n_item_kinds * u8 kind,
//                       u32 grid_cols, u8 can_undo_last_commit,
//                       u8 undo_active, u32 undo_utf8_chars, u32 undo_utf16_units, string undo_expected_text
//
// 応答は状態ズレ防止のため、常に SessionSnapshot の完全スナップショットを返す。

#include "mokz/ipc/binary_io.hpp"
#include "mokz/ipc/protocol.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace mokz::ipc {

// mokz::KeyCode と同値（サーバー側で static_assert 付きの明示変換を行う）
enum class KeyCode : std::uint16_t {
    Unknown        = 0,
    PrintableAscii = 1, // ascii に 0x20..0x7E を保持
    Space          = 2,
    Enter          = 3,
    Tab            = 4,
    Escape         = 5,
    BackSpace      = 6,
    Delete         = 7,
    Left           = 8,
    Right          = 9,
    Up             = 10,
    Down           = 11,
    PageUp         = 12,
    PageDown       = 13,
    F6             = 14,
    F7             = 15,
    F8             = 16,
    F9             = 17,
    F10            = 18,
    Home           = 19,
    End            = 20,
};
inline constexpr std::uint16_t kMaxKeyCodeValue = static_cast<std::uint16_t>(KeyCode::End);

enum KeyModifierBits : std::uint8_t {
    kModNone      = 0,
    kModShift     = 1u << 0,
    kModCtrl      = 1u << 1,
    kModAlt       = 1u << 2,
    kModTab       = 1u << 3, // Tab 同時押し（Issue #14: Tab+1..9 候補選択用）
    kModKnownMask = kModShift | kModCtrl | kModAlt | kModTab,
};

struct KeyEvent {
    KeyCode      code      = KeyCode::Unknown;
    std::uint8_t modifiers = kModNone;
    std::uint8_t ascii     = 0; // code == PrintableAscii の場合のみ非 0

    friend bool operator==(const KeyEvent&, const KeyEvent&) = default;
};

// code 範囲・未定義修飾ビット・ascii 整合性（PrintableAscii ⇔ 0x20..0x7E、それ以外は 0）を検証する
bool isValidKeyEvent(const KeyEvent& ev) noexcept;

enum class ImeMode : std::uint8_t {
    Inputting      = 0,
    ConvertStage1  = 1,
    ConvertStage2  = 2,
    SegmentEditing = 3,
};
inline constexpr std::uint8_t kMaxImeModeValue = static_cast<std::uint8_t>(ImeMode::SegmentEditing);

enum class PreeditStyle : std::uint8_t {
    Underline = 0,
    Highlight = 1,
};

struct PreeditSegment {
    std::string  text;
    PreeditStyle style = PreeditStyle::Underline;

    friend bool operator==(const PreeditSegment&, const PreeditSegment&) = default;
};

enum class CandidateKind : std::uint8_t {
    Normal            = 0,
    ExpandSingleKanji = 1,
    ReconvertJapanese = 2,
};
inline constexpr std::uint8_t kMaxCandidateKindValue = static_cast<std::uint8_t>(CandidateKind::ReconvertJapanese);

struct CandidateList {
    bool                       visible       = false;
    std::uint32_t              selectedIndex = 0;
    std::uint32_t              pageSize      = 9;
    std::vector<std::string>   items;
    std::vector<CandidateKind> itemKinds; // 空（全件 Normal）または items と同長
    std::uint32_t              gridCols      = 0; // core 算出の表示列数 (0=非表示, 1..kMaxCandidateGridCols)

    CandidateKind kindAt(std::size_t idx) const noexcept {
        return idx < itemKinds.size() ? itemKinds[idx] : CandidateKind::Normal;
    }

    friend bool operator==(const CandidateList&, const CandidateList&) = default;
};

struct UndoCommitRequest {
    bool          active     = false;
    std::uint32_t utf8Chars  = 0;
    std::uint32_t utf16Units = 0;
    std::string   expectedText;

    friend bool operator==(const UndoCommitRequest&, const UndoCommitRequest&) = default;
};

struct SessionSnapshot {
    bool                        consumed            = false;
    ImeMode                     mode                = ImeMode::Inputting;
    bool                        hasComposition      = false;
    std::string                 committedText;
    std::vector<PreeditSegment> preedit;
    CandidateList               candidates;
    std::uint32_t               charPos             = 0;
    std::uint32_t               preeditCursorByte   = 0;
    std::uint32_t               activeSegmentIndex  = 0;
    bool                        tempAsciiMode       = false;
    std::string                 pendingRomaji;
    bool                        imeOpen             = true;
    bool                        singleKanjiExpanded = false;
    bool                        canUndoLastCommit   = false;
    UndoCommitRequest           undoCommit;

    friend bool operator==(const SessionSnapshot&, const SessionSnapshot&) = default;
};

enum class ClientArch : std::uint8_t {
    Unknown = 0,
    X86     = 1,
    X64     = 2,
    Arm64   = 3,
};
inline constexpr std::uint8_t kMaxClientArchValue = static_cast<std::uint8_t>(ClientArch::Arm64);

// コンパイル対象アーキテクチャ
ClientArch currentClientArch() noexcept;

enum class CommitActionKind : std::uint8_t {
    Commit      = 1, // 未確定文字列をそのまま確定（フォーカス喪失・Deactivate 時）
    Cancel      = 2, // 未確定文字列を破棄
    QueryState  = 3, // 状態を変更せずスナップショットのみ取得
    SetImeOpen  = 4, // かなモード (imeOpen = true) へ切替（未確定コンポジション維持）
    SetImeClose = 5, // 半角英数モード (imeOpen = false) へ切替（未確定子音フラッシュ＋コンポジション維持）
};

enum ServerFlagBits : std::uint32_t {
    kServerFlagEnginesReady      = 1u << 0, // 辞書・モデルのロード成功（失敗時はかな入力のみの縮退動作）
    kServerFlagHistoryPersistent = 1u << 1, // 学習履歴をディスクへ永続化中
    kServerFlagsKnownMask        = kServerFlagEnginesReady | kServerFlagHistoryPersistent,
};

struct PingRequest {
    std::uint64_t token = 0;
    friend bool operator==(const PingRequest&, const PingRequest&) = default;
};

struct PongResponse {
    std::uint64_t token             = 0;
    std::uint32_t serverPid         = 0;
    std::uint32_t serverFlags       = 0;
    std::uint32_t activeSessions    = 0;
    std::uint32_t activeConnections = 0;
    friend bool operator==(const PongResponse&, const PongResponse&) = default;
};

struct CreateSessionRequest {
    std::uint32_t clientPid  = 0;
    ClientArch    clientArch = ClientArch::Unknown;
    std::string   clientName;
    friend bool operator==(const CreateSessionRequest&, const CreateSessionRequest&) = default;
};

struct DestroySessionRequest {
    std::uint64_t sessionId = 0;
    friend bool operator==(const DestroySessionRequest&, const DestroySessionRequest&) = default;
};

// TEST_KEY_EVENT / KEY_EVENT 共通
struct KeyEventRequest {
    std::uint64_t sessionId = 0;
    KeyEvent      key;
    friend bool operator==(const KeyEventRequest&, const KeyEventRequest&) = default;
};

struct SelectCandidateRequest {
    std::uint64_t sessionId = 0;
    std::uint32_t index     = 0;
    friend bool operator==(const SelectCandidateRequest&, const SelectCandidateRequest&) = default;
};

struct CommitActionRequest {
    std::uint64_t    sessionId = 0;
    CommitActionKind action    = CommitActionKind::QueryState;
    friend bool operator==(const CommitActionRequest&, const CommitActionRequest&) = default;
};

struct ShutdownServerRequest {
    friend bool operator==(const ShutdownServerRequest&, const ShutdownServerRequest&) = default;
};

struct SessionStateResponse {
    Status          status    = Status::Ok;
    std::uint64_t   sessionId = 0;
    SessionSnapshot snapshot;
    friend bool operator==(const SessionStateResponse&, const SessionStateResponse&) = default;
};

// --- シリアライズ（writer が上限超過・不正値で失敗した場合は false） ---
bool encode(BinaryWriter& w, const KeyEvent& v);
bool encode(BinaryWriter& w, const SessionSnapshot& v);
bool encode(BinaryWriter& w, const PingRequest& v);
bool encode(BinaryWriter& w, const PongResponse& v);
bool encode(BinaryWriter& w, const CreateSessionRequest& v);
bool encode(BinaryWriter& w, const DestroySessionRequest& v);
bool encode(BinaryWriter& w, const KeyEventRequest& v);
bool encode(BinaryWriter& w, const SelectCandidateRequest& v);
bool encode(BinaryWriter& w, const CommitActionRequest& v);
bool encode(BinaryWriter& w, const ShutdownServerRequest& v);
bool encode(BinaryWriter& w, const SessionStateResponse& v);

// --- デシリアライズ（範囲外値・境界超過で false。部分的に埋まった out は使用しないこと） ---
bool decode(BinaryReader& r, KeyEvent& out);
bool decode(BinaryReader& r, SessionSnapshot& out);
bool decode(BinaryReader& r, PingRequest& out);
bool decode(BinaryReader& r, PongResponse& out);
bool decode(BinaryReader& r, CreateSessionRequest& out);
bool decode(BinaryReader& r, DestroySessionRequest& out);
bool decode(BinaryReader& r, KeyEventRequest& out);
bool decode(BinaryReader& r, SelectCandidateRequest& out);
bool decode(BinaryReader& r, CommitActionRequest& out);
bool decode(BinaryReader& r, ShutdownServerRequest& out);
bool decode(BinaryReader& r, SessionStateResponse& out);

// ペイロード全体を 1 メッセージとして復号する。末尾に余剰バイトがある場合も不正とする。
template <class T>
bool decodePayload(const std::uint8_t* data, std::size_t size, T& out) {
    if (size > kMaxPayloadSize) return false;
    BinaryReader r(data, size);
    return decode(r, out) && r.atEnd();
}

template <class T>
bool decodePayload(const std::vector<std::uint8_t>& payload, T& out) {
    return decodePayload(payload.data(), payload.size(), out);
}

// ヘッダ + ペイロードを 1 フレームへ組み立てる。payload が上限を超える場合は空ベクタを返す。
std::vector<std::uint8_t> buildFrame(MsgType type, std::uint32_t flags, std::uint64_t requestId,
                                     const std::vector<std::uint8_t>& payload);

// メッセージをシリアライズしてフレーム化する。失敗時は空ベクタ。
template <class T>
std::vector<std::uint8_t> buildMessageFrame(MsgType type, std::uint32_t flags, std::uint64_t requestId,
                                            const T& msg) {
    BinaryWriter w(kMaxPayloadSize);
    if (!encode(w, msg) || !w.ok()) return {};
    return buildFrame(type, flags, requestId, w.data());
}

// UTF-8 文字境界を保ったまま maxBytes 以下へ切り詰める（不正 UTF-8 の場合は空文字列）
std::string truncateUtf8(std::string_view s, std::size_t maxBytes);

// スナップショットを受信側の境界値（件数・文字列長・index 整合性）へ収める。
// サーバーが mokz::SessionOutput から変換した直後に適用する。
void clampSnapshotToLimits(SessionSnapshot& snap);

} // namespace mokz::ipc
