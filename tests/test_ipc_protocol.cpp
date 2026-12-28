#include "test_framework.hpp"

#include "mokz/ipc/binary_io.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/pipe_names.hpp"
#include "mokz/ipc/pipe_security.hpp"
#include "mokz/ipc/pipe_server.hpp"
#include "mokz/ipc/protocol.hpp"
#include "mokz/ipc/utf8.hpp"
#if defined(_WIN32)
#include "mokz/ipc/pipe_client.hpp"
#include <sddl.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using namespace mokz::ipc;

// ---------------------------------------------------------------------------
// 1. 24-byte 固定フレームヘッダ ABI 互換（固定幅 LE ゴールデンバイト列検証）
// ---------------------------------------------------------------------------
MOKZ_TEST(FrameHeaderFixedWidthLittleEndianGoldenBytes) {
    FrameHeader h;
    h.magic       = kMagic;           // 0x5A4B4F4D -> 'M','O','K','Z'
    h.version     = kProtocolVersion; // 5 -> 05 00
    h.msgType     = static_cast<std::uint16_t>(MsgType::KeyEvent); // 0x0202 -> 02 02
    h.flags       = kFlagResponse;    // 1 -> 01 00 00 00
    h.payloadSize = 0x00010203u;      // 03 02 01 00 (<= 256 KiB)
    h.requestId   = 0x0102030405060708ull;

    std::uint8_t raw[kFrameHeaderSize] = {};
    encodeFrameHeader(h, raw);

    const std::array<std::uint8_t, kFrameHeaderSize> expected = {
        0x4Du, 0x4Fu, 0x4Bu, 0x5Au, // magic "MOKZ"
        0x05u, 0x00u,               // version = 5
        0x02u, 0x02u,               // msg_type = 0x0202
        0x01u, 0x00u, 0x00u, 0x00u, // flags = kFlagResponse
        0x03u, 0x02u, 0x01u, 0x00u, // payload_size = 0x00010203
        0x08u, 0x07u, 0x06u, 0x05u, 0x04u, 0x03u, 0x02u, 0x01u, // request_id
    };
    EXPECT_TRUE(std::memcmp(raw, expected.data(), kFrameHeaderSize) == 0);

    FrameHeader decoded;
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, decoded), HeaderError::None);
    EXPECT_EQ(decoded.magic, kMagic);
    EXPECT_EQ(decoded.version, kProtocolVersion);
    EXPECT_EQ(decoded.msgType, static_cast<std::uint16_t>(MsgType::KeyEvent));
    EXPECT_EQ(decoded.flags, static_cast<std::uint32_t>(kFlagResponse));
    EXPECT_EQ(decoded.payloadSize, 0x00010203u);
    EXPECT_EQ(decoded.requestId, 0x0102030405060708ull);
    EXPECT_TRUE(decoded.isResponse());
}

// ---------------------------------------------------------------------------
// 2. ヘッダ異常・境界値検証
// ---------------------------------------------------------------------------
MOKZ_TEST(FrameHeaderValidationAndBoundaries) {
    FrameHeader valid;
    valid.msgType     = static_cast<std::uint16_t>(MsgType::Ping);
    valid.payloadSize = kMaxPayloadSize; // ちょうど 256 KiB は許可
    valid.requestId   = 42;

    std::uint8_t raw[kFrameHeaderSize] = {};
    encodeFrameHeader(valid, raw);

    FrameHeader out;
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, out), HeaderError::None);
    EXPECT_EQ(out.payloadSize, kMaxPayloadSize);

    // 24 byte 未満 / nullptr
    EXPECT_EQ(decodeFrameHeader(nullptr, kFrameHeaderSize, out), HeaderError::Truncated);
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize - 1, out), HeaderError::Truncated);

    // Bad magic
    std::uint8_t badMagic[kFrameHeaderSize];
    std::memcpy(badMagic, raw, kFrameHeaderSize);
    badMagic[0] ^= 0xFFu;
    EXPECT_EQ(decodeFrameHeader(badMagic, kFrameHeaderSize, out), HeaderError::BadMagic);

    // Version mismatch: 旧 v1 / v2 および未知の将来バージョンを安全拒否
    FrameHeader legacyVer = valid;
    legacyVer.version     = kProtocolVersionV1;
    encodeFrameHeader(legacyVer, raw);
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, out), HeaderError::VersionMismatch);

    FrameHeader legacyVer2 = valid;
    legacyVer2.version     = kProtocolVersionV2;
    encodeFrameHeader(legacyVer2, raw);
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, out), HeaderError::VersionMismatch);

    FrameHeader legacyVer3 = valid;
    legacyVer3.version     = kProtocolVersionV3;
    encodeFrameHeader(legacyVer3, raw);
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, out), HeaderError::VersionMismatch);

    FrameHeader legacyVer4 = valid;
    legacyVer4.version     = kProtocolVersionV4;
    encodeFrameHeader(legacyVer4, raw);
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, out), HeaderError::VersionMismatch);

    FrameHeader futureVer = valid;
    futureVer.version     = static_cast<std::uint16_t>(kProtocolVersion + 1u);
    encodeFrameHeader(futureVer, raw);
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, out), HeaderError::VersionMismatch);

    // Unknown flags
    FrameHeader badFlags = valid;
    badFlags.flags       = 0x80000000u;
    encodeFrameHeader(badFlags, raw);
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, out), HeaderError::UnknownFlags);

    // Payload size > 256 KiB (256 KiB + 1)
    FrameHeader tooBig = valid;
    tooBig.payloadSize = kMaxPayloadSize + 1u;
    encodeFrameHeader(tooBig, raw);
    EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, out), HeaderError::PayloadTooLarge);
}

// ---------------------------------------------------------------------------
// 3. 全メッセージ型のラウンドトリップ＋32/64bit 非依存バイト長検証
// ---------------------------------------------------------------------------
template <class T>
void assertRoundTrip(MsgType type, std::uint32_t flags, std::uint64_t reqId, const T& msg,
                     std::size_t expectedPayloadSize = static_cast<std::size_t>(-1)) {
    const auto frame = buildMessageFrame(type, flags, reqId, msg);
    EXPECT_FALSE(frame.empty());
    EXPECT_TRUE(frame.size() >= kFrameHeaderSize);

    FrameHeader hdr;
    EXPECT_EQ(decodeFrameHeader(frame.data(), frame.size(), hdr), HeaderError::None);
    EXPECT_EQ(hdr.type(), type);
    EXPECT_EQ(hdr.flags, flags);
    EXPECT_EQ(hdr.requestId, reqId);
    EXPECT_EQ(static_cast<std::size_t>(hdr.payloadSize), frame.size() - kFrameHeaderSize);
    if (expectedPayloadSize != static_cast<std::size_t>(-1)) {
        EXPECT_EQ(static_cast<std::size_t>(hdr.payloadSize), expectedPayloadSize);
    }

    T decoded{};
    EXPECT_TRUE(decodePayload(frame.data() + kFrameHeaderSize, hdr.payloadSize, decoded));
    EXPECT_EQ(decoded, msg);

    // 末尾に 1 バイト余剰ゴミを足すと必ず復号失敗すること
    std::vector<std::uint8_t> withTrailer(frame.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderSize), frame.end());
    withTrailer.push_back(0x00);
    T trash{};
    EXPECT_FALSE(decodePayload(withTrailer, trash));
}

MOKZ_TEST(AllMessageTypesRoundTripAndWireSizes) {
    // PING (8 bytes)
    assertRoundTrip(MsgType::Ping, kFlagNone, 1, PingRequest{0xFEDCBA9876543210ull}, 8);

    // PONG (8 + 4*4 = 24 bytes)
    assertRoundTrip(MsgType::Pong, kFlagResponse, 1,
                    PongResponse{0xFEDCBA9876543210ull, 4321,
                                 kServerFlagEnginesReady | kServerFlagHistoryPersistent, 12, 3},
                    24);

    // CREATE_SESSION (4 + 1 + 4 + strlen)
    CreateSessionRequest createReq{9876, ClientArch::X86, "notepad.exe"};
    assertRoundTrip(MsgType::CreateSession, kFlagNone, 2, createReq, 4 + 1 + 4 + 11);

    // DESTROY_SESSION (8 bytes)
    assertRoundTrip(MsgType::DestroySession, kFlagNone, 3, DestroySessionRequest{0xAABBCCDDEEFF0011ull}, 8);

    // TEST_KEY_EVENT & KEY_EVENT (8 + 2 + 1 + 1 = 12 bytes)
    KeyEventRequest keyReq{0x1122334455667788ull, KeyEvent{KeyCode::PrintableAscii, kModShift, 'A'}};
    assertRoundTrip(MsgType::TestKeyEvent, kFlagNone, 4, keyReq, 12);
    assertRoundTrip(MsgType::KeyEvent, kFlagNone, 5, keyReq, 12);

    KeyEventRequest specialReq{0x1122334455667788ull, KeyEvent{KeyCode::Right, kModShift, 0}};
    assertRoundTrip(MsgType::KeyEvent, kFlagNone, 6, specialReq, 12);

    // Issue #14: Tab+数字 同時押し修飾フラグ kModTab ラウンドトリップ
    KeyEventRequest tabDigitReq{0x1122334455667788ull, KeyEvent{KeyCode::PrintableAscii, kModTab, '3'}};
    assertRoundTrip(MsgType::TestKeyEvent, kFlagNone, 61, tabDigitReq, 12);
    assertRoundTrip(MsgType::KeyEvent, kFlagNone, 62, tabDigitReq, 12);

    // SELECT_CANDIDATE (8 + 4 = 12 bytes)
    assertRoundTrip(MsgType::SelectCandidate, kFlagNone, 7, SelectCandidateRequest{42, 3}, 12);

    // COMMIT_ACTION (8 + 1 = 9 bytes)
    assertRoundTrip(MsgType::CommitAction, kFlagNone, 8, CommitActionRequest{42, CommitActionKind::Commit}, 9);
    assertRoundTrip(MsgType::CommitAction, kFlagNone, 9, CommitActionRequest{42, CommitActionKind::Cancel}, 9);
    assertRoundTrip(MsgType::CommitAction, kFlagNone, 10, CommitActionRequest{42, CommitActionKind::QueryState}, 9);
    assertRoundTrip(MsgType::CommitAction, kFlagNone, 101, CommitActionRequest{42, CommitActionKind::SetImeOpen}, 9);
    assertRoundTrip(MsgType::CommitAction, kFlagNone, 102, CommitActionRequest{42, CommitActionKind::SetImeClose}, 9);

    // SHUTDOWN_SERVER (0 bytes)
    assertRoundTrip(MsgType::ShutdownServer, kFlagNone, 11, ShutdownServerRequest{}, 0);

    // SESSION_STATE_RESP (日本語 UTF-8・複数文節・候補リスト・カーソル/モード拡張完全スナップショット)
    SessionStateResponse resp;
    resp.status                     = Status::Ok;
    resp.sessionId                  = 0x777788889999AAAAull;
    resp.snapshot.consumed          = true;
    resp.snapshot.mode              = ImeMode::ConvertStage2;
    resp.snapshot.hasComposition    = true;
    resp.snapshot.committedText     = "確定済み文字列😀";
    resp.snapshot.preedit = {
        {"今日は", PreeditStyle::Highlight},
        {"いい天気です", PreeditStyle::Underline},
    };
    resp.snapshot.candidates.visible       = true;
    resp.snapshot.candidates.selectedIndex = 1;
    resp.snapshot.candidates.pageSize      = 9;
    resp.snapshot.candidates.items         = {"今日は", "きょうは", "キョウハ"};
    resp.snapshot.charPos                  = 3;
    resp.snapshot.preeditCursorByte        = 9;
    resp.snapshot.activeSegmentIndex       = 1;
    resp.snapshot.tempAsciiMode            = true;
    resp.snapshot.imeOpen                  = false;
    EXPECT_EQ(resp.snapshot.imeOpen, false);
    assertRoundTrip(MsgType::SessionStateResp, kFlagResponse, 12, resp);
}

// ---------------------------------------------------------------------------
// 3.5. A-2: IPC v2 singleKanjiExpanded / CandidateKind ラウンドトリップ＆v1 不一致拒否
// ---------------------------------------------------------------------------
MOKZ_TEST(ProtocolV2SingleKanjiExpandedAndCandidateKindsRoundTrip) {
    // 1. singleKanjiExpanded=true / false および CandidateKind 全種別の往復一致
    {
        SessionStateResponse resp;
        resp.status                       = Status::Ok;
        resp.sessionId                    = 0x123456789ABCDEF0ull;
        resp.snapshot.consumed            = true;
        resp.snapshot.mode                = ImeMode::ConvertStage2;
        resp.snapshot.hasComposition      = true;
        resp.snapshot.preedit             = {{"GitHub", PreeditStyle::Highlight}};
        resp.snapshot.candidates.visible  = true;
        resp.snapshot.candidates.pageSize = 9;
        resp.snapshot.candidates.items    = {"GitHub", "ぎてゅb", "日本語で再変換...", "単漢字..."};
        resp.snapshot.candidates.itemKinds = {
            CandidateKind::Normal,
            CandidateKind::Normal,
            CandidateKind::ReconvertJapanese,
            CandidateKind::ExpandSingleKanji,
        };
        resp.snapshot.singleKanjiExpanded = false;
        assertRoundTrip(MsgType::SessionStateResp, kFlagResponse, 201, resp);

        resp.snapshot.candidates.items     = {"亜", "阿", "唖", "娃"};
        resp.snapshot.candidates.itemKinds = {
            CandidateKind::Normal,
            CandidateKind::Normal,
            CandidateKind::Normal,
            CandidateKind::Normal,
        };
        resp.snapshot.singleKanjiExpanded = true;
        assertRoundTrip(MsgType::SessionStateResp, kFlagResponse, 202, resp);
    }

    // 2. 不正な CandidateKind 値および itemKinds/items 長さ不一致の拒否
    {
        SessionStateResponse mismatch;
        mismatch.status                       = Status::Ok;
        mismatch.sessionId                    = 1;
        mismatch.snapshot.candidates.visible  = true;
        mismatch.snapshot.candidates.items    = {"あ", "ア"};
        mismatch.snapshot.candidates.itemKinds = {CandidateKind::Normal}; // 長さ不一致
        EXPECT_TRUE(buildMessageFrame(MsgType::SessionStateResp, kFlagResponse, 203, mismatch).empty());

        SessionStateResponse invalidKind;
        invalidKind.status                        = Status::Ok;
        invalidKind.sessionId                     = 1;
        invalidKind.snapshot.candidates.visible   = true;
        invalidKind.snapshot.candidates.items     = {"あ"};
        invalidKind.snapshot.candidates.itemKinds = {static_cast<CandidateKind>(99)};
        EXPECT_TRUE(buildMessageFrame(MsgType::SessionStateResp, kFlagResponse, 204, invalidKind).empty());
    }

    // 3. 旧 v1 / v2 バイナリ混在時の安全性 + v3 SegmentEditing / Home / End ラウンドトリップ:
    //    - ヘッダ version=1 / version=2 は HeaderError::VersionMismatch で即拒否
    //    - v1 相当ペイロード（singleKanjiExpanded / itemKinds 欠落）は復号失敗しメモリ破壊しない
    {
        FrameHeader v1Hdr;
        v1Hdr.version     = kProtocolVersionV1;
        v1Hdr.msgType     = static_cast<std::uint16_t>(MsgType::CreateSession);
        v1Hdr.payloadSize = 16;
        v1Hdr.requestId   = 1;
        std::uint8_t raw[kFrameHeaderSize] = {};
        encodeFrameHeader(v1Hdr, raw);
        FrameHeader parsed;
        EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, parsed), HeaderError::VersionMismatch);

        FrameHeader v2Hdr = v1Hdr;
        v2Hdr.version     = kProtocolVersionV2;
        encodeFrameHeader(v2Hdr, raw);
        EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, parsed), HeaderError::VersionMismatch);

        // v3: ImeMode::SegmentEditing (3) と KeyCode::Home / End ラウンドトリップ
        SessionStateResponse segEditResp;
        segEditResp.status                  = Status::Ok;
        segEditResp.sessionId               = 7;
        segEditResp.snapshot.consumed       = true;
        segEditResp.snapshot.mode           = ImeMode::SegmentEditing;
        segEditResp.snapshot.hasComposition = true;
        segEditResp.snapshot.preedit.push_back({"東京", PreeditStyle::Highlight});
        segEditResp.snapshot.charPos           = 2;
        segEditResp.snapshot.preeditCursorByte = 6;
        assertRoundTrip(MsgType::SessionStateResp, kFlagResponse, 301, segEditResp);

        assertRoundTrip(MsgType::KeyEvent, kFlagNone, 302,
                        KeyEventRequest{7, KeyEvent{KeyCode::Home, kModNone, 0}}, 12);
        assertRoundTrip(MsgType::KeyEvent, kFlagNone, 303,
                        KeyEventRequest{7, KeyEvent{KeyCode::End, kModNone, 0}}, 12);
        assertRoundTrip(MsgType::KeyEvent, kFlagNone, 309,
                        KeyEventRequest{7, KeyEvent{KeyCode::Convert, kModNone, 0}}, 12);
        assertRoundTrip(MsgType::KeyEvent, kFlagNone, 310,
                        KeyEventRequest{7, KeyEvent{KeyCode::NonConvert, kModNone, 0}}, 12);
        EXPECT_FALSE(isValidKeyEvent(KeyEvent{static_cast<KeyCode>(static_cast<std::uint16_t>(KeyCode::NonConvert) + 1u), kModNone, 0}));

        // v4: gridCols / canUndoLastCommit / undoCommit ラウンドトリップ + 不正拒否
        SessionStateResponse undoResp;
        undoResp.status                       = Status::Ok;
        undoResp.sessionId                    = 11;
        undoResp.snapshot.consumed            = true;
        undoResp.snapshot.mode                = ImeMode::Inputting;
        undoResp.snapshot.hasComposition      = true;
        undoResp.snapshot.preedit.push_back({"とうきょう", PreeditStyle::Underline});
        undoResp.snapshot.charPos             = 5;
        undoResp.snapshot.preeditCursorByte   = 15;
        undoResp.snapshot.canUndoLastCommit   = false;
        undoResp.snapshot.undoCommit.active   = true;
        undoResp.snapshot.undoCommit.utf8Chars = 2;
        undoResp.snapshot.undoCommit.utf16Units = 2;
        undoResp.snapshot.undoCommit.expectedText = "東京";
        assertRoundTrip(MsgType::SessionStateResp, kFlagResponse, 305, undoResp);

        SessionStateResponse gridResp;
        gridResp.status                        = Status::Ok;
        gridResp.sessionId                     = 12;
        gridResp.snapshot.consumed             = true;
        gridResp.snapshot.mode                 = ImeMode::ConvertStage2;
        gridResp.snapshot.hasComposition       = true;
        gridResp.snapshot.candidates.visible   = true;
        gridResp.snapshot.candidates.pageSize  = 9;
        gridResp.snapshot.candidates.items     = {"a", "b"};
        gridResp.snapshot.candidates.gridCols  = 2;
        assertRoundTrip(MsgType::SessionStateResp, kFlagResponse, 306, gridResp);

        // 不正 undoCommit (active=true だが expectedText 空) は拒否されること
        SessionStateResponse badUndo = undoResp;
        badUndo.snapshot.undoCommit.expectedText.clear();
        EXPECT_TRUE(buildMessageFrame(MsgType::SessionStateResp, kFlagResponse, 307, badUndo).empty());

        // 不正 gridCols (items 空で gridCols != 0) は拒否されること
        SessionStateResponse badGrid;
        badGrid.status                       = Status::Ok;
        badGrid.sessionId                    = 12;
        badGrid.snapshot.candidates.gridCols = 1;
        EXPECT_TRUE(buildMessageFrame(MsgType::SessionStateResp, kFlagResponse, 308, badGrid).empty());

        // v3 / v4 ヘッダは VersionMismatch で拒否
        FrameHeader v3Hdr = v1Hdr;
        v3Hdr.version     = kProtocolVersionV3;
        encodeFrameHeader(v3Hdr, raw);
        EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, parsed), HeaderError::VersionMismatch);

        FrameHeader v4Hdr = v1Hdr;
        v4Hdr.version     = kProtocolVersionV4;
        encodeFrameHeader(v4Hdr, raw);
        EXPECT_EQ(decodeFrameHeader(raw, kFrameHeaderSize, parsed), HeaderError::VersionMismatch);

        // v4 相当ペイロード（pendingRomaji 文字列が余計に残っている形式）は v5 復号で拒否されること
        {
            BinaryWriter w4(256);
            w4.u32(static_cast<std::uint32_t>(Status::Ok));
            w4.u64(42);
            w4.boolean(true);  // consumed
            w4.u8(0);          // Inputting
            w4.boolean(false); // hasComposition
            w4.string("", kMaxTextBytes);
            w4.u32(0);         // n_segments
            w4.boolean(false); // candidates.visible
            w4.u32(0);         // selectedIndex
            w4.u32(9);         // pageSize
            w4.u32(0);         // n_items
            w4.u32(0);         // charPos
            w4.u32(0);         // preeditCursorByte
            w4.u32(0);         // activeSegmentIndex
            w4.boolean(false); // tempAsciiMode
            w4.string("k", kMaxTextBytes); // 廃止済み pendingRomaji (v4)
            w4.boolean(true);  // imeOpen
            w4.boolean(false); // singleKanjiExpanded
            w4.u32(0);         // n_kinds
            w4.u32(0);         // gridCols
            w4.boolean(false); // canUndoLastCommit
            w4.boolean(false); // undoCommit.active
            w4.u32(0);         // undoCommit.utf8Chars
            w4.u32(0);         // undoCommit.utf16Units
            w4.string("", kMaxTextBytes); // undoCommit.expectedText
            SessionStateResponse decodedV4;
            EXPECT_FALSE(decodePayload(w4.data(), decodedV4));
        }

        // 不正 ImeMode (SegmentEditing + 1 = 4) は拒否されること
        SessionStateResponse badMode = segEditResp;
        badMode.snapshot.mode        = static_cast<ImeMode>(static_cast<std::uint8_t>(ImeMode::SegmentEditing) + 1u);
        EXPECT_TRUE(buildMessageFrame(MsgType::SessionStateResp, kFlagResponse, 304, badMode).empty());

        // v1 形式の SessionStateResponse ペイロード（imeOpen までで終了）
        BinaryWriter w(256);
        w.u32(static_cast<std::uint32_t>(Status::Ok));
        w.u64(42);
        w.boolean(true);  // consumed
        w.u8(2);          // ConvertStage2
        w.boolean(true);  // hasComposition
        w.string("", kMaxTextBytes);
        w.u32(0);         // n_segments
        w.boolean(false); // candidates.visible
        w.u32(0);         // selectedIndex
        w.u32(9);         // pageSize
        w.u32(0);         // n_items
        w.u32(0);         // charPos
        w.u32(0);         // preeditCursorByte
        w.u32(0);         // activeSegmentIndex
        w.boolean(false); // tempAsciiMode
        w.string("", kMaxTextBytes);
        w.boolean(true);  // imeOpen (v1 終端)

        SessionStateResponse decoded;
        EXPECT_FALSE(decodePayload(w.data(), decoded));
    }
}

// ---------------------------------------------------------------------------
// 4. 破損・悪意ペイロード耐性（配列長 DoS・不正 UTF-8・境界超過・不正 enum）
// ---------------------------------------------------------------------------
MOKZ_TEST(CorruptedAndMaliciousPayloadsRejected) {
    // 1. UTF-8 検証（過剰長、サロゲート、U+10FFFF 超、NUL、途中切れ）
    EXPECT_TRUE(isValidUtf8(""));
    EXPECT_TRUE(isValidUtf8("Hello 日本語 😀"));
    EXPECT_FALSE(isValidUtf8(std::string_view("\x00", 1)));             // NUL
    EXPECT_FALSE(isValidUtf8(std::string_view("\xC0\xAF", 2)));         // overlong '/'
    EXPECT_FALSE(isValidUtf8(std::string_view("\xE0\x80\xAF", 3)));     // overlong 3-byte
    EXPECT_FALSE(isValidUtf8(std::string_view("\xED\xA0\x80", 3)));     // UTF-16 surrogate U+D800
    EXPECT_FALSE(isValidUtf8(std::string_view("\xF4\x90\x80\x80", 4))); // > U+10FFFF
    EXPECT_FALSE(isValidUtf8(std::string_view("\xE3\x81", 2)));         // truncated 'あ'
    EXPECT_FALSE(isValidUtf8(std::string_view("\x80", 1)));             // lone continuation

    // 2. session_id == 0 は要求側で拒否
    {
        BinaryWriter w(64);
        w.u64(0);
        DestroySessionRequest d;
        EXPECT_FALSE(decodePayload(w.data(), d));
    }

    // 3. KeyEvent の不整合（PrintableAscii で非印字 ascii、または非 PrintableAscii で ascii != 0）
    {
        KeyEvent bad1{KeyCode::PrintableAscii, kModNone, 0x01};
        KeyEvent bad2{KeyCode::Space, kModNone, ' '};
        KeyEvent bad3{static_cast<KeyCode>(999), kModNone, 0};
        KeyEvent bad4{KeyCode::Space, 0x80, 0};
        EXPECT_FALSE(isValidKeyEvent(bad1));
        EXPECT_FALSE(isValidKeyEvent(bad2));
        EXPECT_FALSE(isValidKeyEvent(bad3));
        EXPECT_FALSE(isValidKeyEvent(bad4));

        BinaryWriter w(64);
        w.u64(1);
        w.u16(static_cast<std::uint16_t>(KeyCode::Space));
        w.u8(0);
        w.u8('x'); // 非 PrintableAscii なのに ascii != 0
        KeyEventRequest kr;
        EXPECT_FALSE(decodePayload(w.data(), kr));
    }

    // 4. 配列長偽装 DoS（残り数バイトなのに preedit 配列長 = 0xFFFFFFFF や kMaxPreeditSegments+1）
    {
        BinaryWriter w(128);
        w.u32(0);     // status = Ok
        w.u64(1);     // session_id
        w.u8(1);      // consumed
        w.u8(0);      // mode
        w.u8(1);      // has_composition
        w.u32(0);     // committedText len = 0
        w.u32(0xFFFFFFFFu); // 巨大 n_segments
        SessionStateResponse r;
        EXPECT_FALSE(decodePayload(w.data(), r));
    }

    // 5. bool に 0/1 以外の値 (2)
    {
        BinaryWriter w(128);
        w.u32(0);
        w.u64(1);
        w.u8(2); // invalid bool
        w.u8(0);
        w.u8(0);
        w.u32(0);
        w.u32(0);
        w.u8(0);
        w.u32(0);
        w.u32(9);
        w.u32(0);
        SessionStateResponse r;
        EXPECT_FALSE(decodePayload(w.data(), r));
    }

    // 6. candidates.visible == true なのに items が空 / selectedIndex が範囲外
    {
        BinaryWriter w(128);
        w.u32(0);
        w.u64(1);
        w.u8(1);
        w.u8(0);
        w.u8(1);
        w.u32(0);
        w.u32(0);
        w.u8(1); // visible = true
        w.u32(0);
        w.u32(9);
        w.u32(0); // items empty!
        SessionStateResponse r;
        EXPECT_FALSE(decodePayload(w.data(), r));
    }

    // 7. CreateSessionRequest の不正 UTF-8 および clientName 256 byte 超過
    {
        BinaryWriter w(512);
        w.u32(100);
        w.u8(static_cast<std::uint8_t>(ClientArch::X64));
        w.u32(2);
        const std::uint8_t badUtf8[2] = {0xFFu, 0xFEu};
        w.bytes(badUtf8, 2);
        CreateSessionRequest cr;
        EXPECT_FALSE(decodePayload(w.data(), cr));

        CreateSessionRequest tooLong{100, ClientArch::X64, std::string(kMaxClientNameBytes + 1, 'a')};
        EXPECT_TRUE(buildMessageFrame(MsgType::CreateSession, kFlagNone, 1, tooLong).empty());
    }

    // 8. SelectCandidate の index 上限超過
    {
        BinaryWriter w(64);
        w.u64(1);
        w.u32(kMaxCandidateIndex + 1u);
        SelectCandidateRequest sr;
        EXPECT_FALSE(decodePayload(w.data(), sr));
    }

    // 9. 全切り詰め長でのファジング耐性（任意バイト途中切断でクラッシュしない）
    {
        SessionStateResponse resp;
        resp.status                  = Status::Ok;
        resp.sessionId               = 99;
        resp.snapshot.consumed       = true;
        resp.snapshot.mode           = ImeMode::ConvertStage1;
        resp.snapshot.hasComposition = true;
        resp.snapshot.preedit        = {{"にほんご", PreeditStyle::Highlight}};
        resp.snapshot.candidates     = {true, 0, 9, {"日本語", "にほんご"}, {}};
        const auto frame = buildMessageFrame(MsgType::SessionStateResp, kFlagResponse, 7, resp);
        EXPECT_TRUE(frame.size() > kFrameHeaderSize);

        const std::size_t payloadLen = frame.size() - kFrameHeaderSize;
        for (std::size_t cut = 0; cut < payloadLen; ++cut) {
            SessionStateResponse out;
            EXPECT_FALSE(decodePayload(frame.data() + kFrameHeaderSize, cut, out));
        }
    }
}

// ---------------------------------------------------------------------------
// 5. UTF-8 安全切り詰め & Snapshot クランプ検証
// ---------------------------------------------------------------------------
MOKZ_TEST(TruncateUtf8AndClampSnapshot) {
    // "あいう" = 9 bytes (3+3+3)
    EXPECT_EQ(truncateUtf8("あいう", 9), std::string("あいう"));
    EXPECT_EQ(truncateUtf8("あいう", 8), std::string("あい"));
    EXPECT_EQ(truncateUtf8("あいう", 6), std::string("あい"));
    EXPECT_EQ(truncateUtf8("あいう", 4), std::string("あ"));
    EXPECT_EQ(truncateUtf8("あいう", 2), std::string(""));
    EXPECT_EQ(truncateUtf8("あいう", 0), std::string(""));

    SessionSnapshot snap;
    snap.preedit.resize(kMaxPreeditSegments + 5, {"a", PreeditStyle::Underline});
    snap.activeSegmentIndex       = 9999;
    snap.candidates.visible       = true;
    snap.candidates.selectedIndex = 9999;
    snap.candidates.pageSize      = 0;
    snap.candidates.items.resize(kMaxCandidates + 10, "候補");

    clampSnapshotToLimits(snap);
    EXPECT_EQ(snap.preedit.size(), static_cast<std::size_t>(kMaxPreeditSegments));
    EXPECT_EQ(snap.activeSegmentIndex, static_cast<std::uint32_t>(kMaxPreeditSegments - 1));
    EXPECT_EQ(snap.candidates.items.size(), static_cast<std::size_t>(kMaxCandidates));
    EXPECT_EQ(snap.candidates.selectedIndex, kMaxCandidates - 1u);
    EXPECT_EQ(snap.candidates.pageSize, 1u);

    BinaryWriter w(kMaxPayloadSize);
    EXPECT_TRUE(encode(w, snap));
}

// ---------------------------------------------------------------------------
// 6. SHA-256 / SID 検証 / パイプ命名 / AppContainer SDDL (0x0012019B) 検証
// ---------------------------------------------------------------------------
MOKZ_TEST(PipeNamingAndAppContainerSddlGeneration) {
    // NIST SHA-256 標準テストベクタ
    EXPECT_EQ(sha256Hex(""),
              std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    EXPECT_EQ(sha256Hex("abc"),
              std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));

    // 正常 SID と SDDL インジェクション文字列の拒否
    const std::string sid = "S-1-5-21-3623811015-3361044348-30300820-1013";
    EXPECT_TRUE(isValidSidString(sid));
    EXPECT_FALSE(isValidSidString(""));
    EXPECT_FALSE(isValidSidString("S-1-5-21-1000)(A;;GA;;;WD)")); // SDDL インジェクション試行
    EXPECT_FALSE(isValidSidString("S-1-"));
    EXPECT_FALSE(isValidSidString("BAD-1-5"));

    const std::string sidHash = hashUserSid(sid);
    EXPECT_TRUE(isValidSidHash(sidHash));
    EXPECT_EQ(sidHash.size(), static_cast<std::size_t>(16));

    // docs/WINDOWS_PORT.md §1.4 の命名規約一致
    EXPECT_EQ(formatPipeName(1, sidHash),
              std::string(R"(\\.\pipe\mokz-ipc-v1-1-)") + sidHash);
    EXPECT_EQ(formatServerMutexName(sidHash),
              std::string(R"(Local\mokz-server-mutex-v1-)") + sidHash);
    EXPECT_EQ(formatServerReadyEventName(sidHash),
              std::string(R"(Local\mokz-server-ready-v1-)") + sidHash);

    // SDDL 完全一致検証（Explicit Owner + Protected DACL + 0x0012019B [FILE_CREATE_PIPE_INSTANCE 除外] + AC + LPAC + Medium IL SACL）
    EXPECT_EQ(kPipeAppContainerAccessMask & 0x0004u, 0u); // FILE_CREATE_PIPE_INSTANCE (0x0004) が含まれないこと
    EXPECT_EQ(kPipeAppContainerAccessMask, 0x0012019Bu);

    const std::string expectedSddl =
        "O:" + sid + "D:P(A;;GA;;;" + sid + ")(A;;0x0012019B;;;AC)(A;;0x0012019B;;;S-1-15-2-2)S:(ML;;NW;;;ME)";
    EXPECT_EQ(buildPipeSddl(sid), expectedSddl);
    EXPECT_EQ(buildPipeSddl("S-1-5-21-1000)(A;;GA;;;WD)"), std::string(""));

    EXPECT_EQ(buildOwnerOnlySddl(sid), "O:" + sid + "D:P(A;;GA;;;" + sid + ")S:(ML;;NW;;;ME)");
    EXPECT_EQ(buildReadyEventSddl(sid),
              "O:" + sid + "D:P(A;;GA;;;" + sid + ")(A;;0x00100000;;;AC)(A;;0x00100000;;;S-1-15-2-2)S:(ML;;NW;;;ME)");
}

// ---------------------------------------------------------------------------
// 7. I-6: 256 byte 境界での日本語・絵文字クライアント名安全切り詰め
// ---------------------------------------------------------------------------
MOKZ_TEST(I6ClientNameUtf8TruncationAt256ByteBoundary) {
    // 3 byte 日本語文字 "あ" x 90 = 270 bytes -> 256 byte 上限で 85 文字 (255 bytes) へ安全切り詰め
    std::string longJa;
    for (int i = 0; i < 90; ++i) longJa += "あ";
    EXPECT_EQ(longJa.size(), static_cast<std::size_t>(270));

    // 旧実装相当の単純 resize(256) は不正 UTF-8 になり、CreateSession フレーム化に失敗する
    std::string naiveCut = longJa;
    naiveCut.resize(kMaxClientNameBytes);
    EXPECT_FALSE(isValidUtf8(naiveCut));
    EXPECT_TRUE(buildMessageFrame(
                    MsgType::CreateSession, kFlagNone, 1,
                    CreateSessionRequest{1000, ClientArch::X64, naiveCut})
                    .empty());

    // 修正後: truncateUtf8 で 255 byte の有効 UTF-8 へ切り詰められ、CreateSession が正常に往復する
    const std::string safeJa = truncateUtf8(longJa, kMaxClientNameBytes);
    EXPECT_EQ(safeJa.size(), static_cast<std::size_t>(255));
    EXPECT_TRUE(isValidUtf8(safeJa));
    assertRoundTrip(MsgType::CreateSession, kFlagNone, 701,
                    CreateSessionRequest{1000, ClientArch::X64, safeJa});

    // ASCII 254 bytes + "漢"(3 bytes) = 257 bytes -> 254 bytes (文字境界保護)
    const std::string mixed3 = std::string(254, 'a') + "漢";
    const std::string cut3   = truncateUtf8(mixed3, kMaxClientNameBytes);
    EXPECT_EQ(cut3.size(), static_cast<std::size_t>(254));
    EXPECT_TRUE(isValidUtf8(cut3));

    // ASCII 253 bytes + "漢"(3 bytes) = 256 bytes ちょうど -> 全量保持
    const std::string exact256 = std::string(253, 'b') + "漢";
    const std::string cutExact = truncateUtf8(exact256, kMaxClientNameBytes);
    EXPECT_EQ(cutExact, exact256);
    EXPECT_EQ(cutExact.size(), static_cast<std::size_t>(kMaxClientNameBytes));

    // ASCII 254 bytes + 4 byte 絵文字 "😀" = 258 bytes -> 254 bytes
    const std::string mixed4 = std::string(254, 'x') + "😀";
    const std::string cut4   = truncateUtf8(mixed4, kMaxClientNameBytes);
    EXPECT_EQ(cut4.size(), static_cast<std::size_t>(254));
    EXPECT_TRUE(isValidUtf8(cut4));
    assertRoundTrip(MsgType::CreateSession, kFlagNone, 702,
                    CreateSessionRequest{1001, ClientArch::X86, cut4});
}

// ---------------------------------------------------------------------------
// 8. I-3: PID 別上限・AppContainer/Low IL クォータ・総数上限・権限判定ロジック
// ---------------------------------------------------------------------------
MOKZ_TEST(I3ConnectionAdmissionLimitsAndQuotas) {
    // 既定定数の妥当性（マジックナンバー非依存・コンパイル時検証）
    static_assert(kDefaultMaxConnections > 0);
    static_assert(kDefaultMaxConnectionsPerPid > 0 && kDefaultMaxConnectionsPerPid <= kDefaultMaxConnections);
    static_assert(kDefaultMaxUnprivilegedConnections > 0 && kDefaultMaxUnprivilegedConnections < kDefaultMaxConnections);
    static_assert(kDefaultSessionlessIdleTimeoutMs > 0);

    // VerifiedClientInfo の認可・未特権判定
    VerifiedClientInfo med{100, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidMedium};
    VerifiedClientInfo high{101, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidHigh};
    VerifiedClientInfo low{102, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidLow};
    VerifiedClientInfo ac{103, 1, "S-1-5-21-1-2-3-1001", true, kIntegrityRidLow};
    VerifiedClientInfo acMed{104, 1, "S-1-5-21-1-2-3-1001", true, kIntegrityRidMedium};
    EXPECT_TRUE(med.canShutdownServer());
    EXPECT_FALSE(med.isUnprivileged());
    EXPECT_TRUE(high.canShutdownServer());
    EXPECT_FALSE(high.isUnprivileged());
    EXPECT_FALSE(low.canShutdownServer());
    EXPECT_TRUE(low.isUnprivileged());
    EXPECT_FALSE(ac.canShutdownServer());
    EXPECT_TRUE(ac.isUnprivileged());
    EXPECT_FALSE(acMed.canShutdownServer());
    EXPECT_TRUE(acMed.isUnprivileged());

    // PermissionDenied ステータスが既知であり往復シリアライズできること
    EXPECT_TRUE(isKnownStatus(static_cast<std::uint32_t>(Status::PermissionDenied)));
    EXPECT_EQ(statusName(Status::PermissionDenied), std::string_view("PERMISSION_DENIED"));
    SessionStateResponse deniedResp;
    deniedResp.status = Status::PermissionDenied;
    assertRoundTrip(MsgType::SessionStateResp, kFlagResponse, 801, deniedResp);

    ConnectionAdmissionTracker tracker(ConnectionAdmissionLimits{
        4u, // maxConnections
        2u, // maxConnectionsPerPid
        2u, // maxUnprivilegedConnections
    });

    // PID 別上限: PID 10 は 2 本まで許可、3 本目で拒否
    EXPECT_EQ(tracker.tryAcquireOnAccept(1, 10), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.tryAcquireOnAccept(2, 10), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.tryAcquireOnAccept(3, 10), AdmissionResult::PerPidLimitExceeded);
    EXPECT_EQ(tracker.pidConnectionCount(10), 2u);
    EXPECT_EQ(tracker.totalConnections(), 2u);

    // 1 本を AppContainer、もう 1 本を Low IL として昇格 -> 未特権クォータ (2) に到達
    EXPECT_EQ(tracker.tryPromoteAuthenticated(1, ac), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.tryPromoteAuthenticated(2, low), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.unprivilegedConnections(), 2u);

    // 別 PID (20) の AppContainer 接続は accept は通るが未特権クォータで拒否
    EXPECT_EQ(tracker.tryAcquireOnAccept(4, 20), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.tryPromoteAuthenticated(4, ac), AdmissionResult::UnprivilegedQuotaExceeded);
    tracker.release(4);
    EXPECT_EQ(tracker.pidConnectionCount(20), 0u);
    EXPECT_EQ(tracker.unprivilegedConnections(), 2u);

    // 一方、Medium IL 接続（PID 30, 40）は未特権クォータ満杯時でも残り総数スロット (2) を確保できる
    EXPECT_EQ(tracker.tryAcquireOnAccept(5, 30), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.tryPromoteAuthenticated(5, med), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.tryAcquireOnAccept(6, 40), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.tryPromoteAuthenticated(6, high), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.totalConnections(), 4u);

    // 総数上限 (4) 超過で拒否
    EXPECT_EQ(tracker.tryAcquireOnAccept(7, 50), AdmissionResult::TotalLimitExceeded);

    // 解放すると PID 上限・未特権クォータ・総数スロットがすべて回復（release 冪等性も確認）
    tracker.release(1);
    tracker.release(1); // 冪等
    EXPECT_EQ(tracker.totalConnections(), 3u);
    EXPECT_EQ(tracker.pidConnectionCount(10), 1u);
    EXPECT_EQ(tracker.unprivilegedConnections(), 1u);

    EXPECT_EQ(tracker.tryAcquireOnAccept(8, 20), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.tryPromoteAuthenticated(8, ac), AdmissionResult::Allowed);
    EXPECT_EQ(tracker.unprivilegedConnections(), 2u);

    tracker.release(2);
    tracker.release(5);
    tracker.release(6);
    tracker.release(8);
    EXPECT_EQ(tracker.totalConnections(), 0u);
    EXPECT_EQ(tracker.unprivilegedConnections(), 0u);
    EXPECT_EQ(tracker.pidConnectionCount(10), 0u);
}

#if defined(_WIN32)
// ---------------------------------------------------------------------------
// 9. M-4: utf8ToWide / wideToUtf8 の正常往復・不正入力拒否・INT_MAX 超過ガード
// ---------------------------------------------------------------------------
MOKZ_TEST(M4Utf8WideConversionAndIntMaxGuard) {
    EXPECT_EQ(utf8ToWide(""), std::wstring());
    EXPECT_EQ(wideToUtf8(L""), std::string());

    const std::string  sampleUtf8 = "Mokz 日本語テスト 😀";
    const std::wstring sampleWide = utf8ToWide(sampleUtf8);
    EXPECT_FALSE(sampleWide.empty());
    EXPECT_EQ(wideToUtf8(sampleWide), sampleUtf8);

    // 不正 UTF-8 / 孤立サロゲート UTF-16 を拒否
    EXPECT_TRUE(utf8ToWide(std::string_view("\xFF\xFE", 2)).empty());
    const wchar_t loneSurrogate[2] = {static_cast<wchar_t>(0xD800), L'a'};
    EXPECT_TRUE(wideToUtf8(std::wstring_view(loneSurrogate, 2)).empty());

    // 64bit 環境で INT_MAX 超過長を渡しても負値オーバーフローせず空文字列を返すこと
    if constexpr (sizeof(std::size_t) > sizeof(int)) {
        static constexpr char    kDummyA[] = "x";
        static constexpr wchar_t kDummyW[] = L"x";
        const std::size_t overIntMax =
            static_cast<std::size_t>((std::numeric_limits<int>::max)()) + 1u;
        EXPECT_TRUE(utf8ToWide(std::string_view(kDummyA, overIntMax)).empty());
        EXPECT_TRUE(wideToUtf8(std::wstring_view(kDummyW, overIntMax)).empty());
    }
}

namespace {

class TestPingPipeHandler final : public IPipeRequestHandler {
public:
    std::atomic<bool> holdSession{false};

    void onConnectionClosed(std::uint64_t) override {}

    bool hasActiveSession(std::uint64_t) const override {
        return holdSession.load(std::memory_order_acquire);
    }

    std::vector<std::uint8_t> handleMessage(std::uint64_t,
                                            const FrameHeader& header,
                                            const std::vector<std::uint8_t>& payload,
                                            bool& outRequestShutdown) override {
        outRequestShutdown = false;
        if (header.type() != MsgType::Ping) {
            return {};
        }
        PingRequest req;
        if (!decodePayload(payload, req)) {
            return {};
        }
        PongResponse pong;
        pong.token     = req.token;
        pong.serverPid = static_cast<std::uint32_t>(::GetCurrentProcessId());
        return buildMessageFrame(MsgType::Pong, kFlagResponse, header.requestId, pong);
    }
};

} // namespace

// ---------------------------------------------------------------------------
// 10. I-1 / I-3 (Win32): パイプサーバー検証・偽 Low IL パイプ拒否・AppContainer 互換・
//     PID 上限およびセッション未保持アイドル切断の実パイプ検証
// ---------------------------------------------------------------------------
MOKZ_TEST(I1AndI3Win32PipeServerVerificationAndDosControls) {
    ProcessIdentity id;
    std::uint32_t   idErr = 0;
    EXPECT_TRUE(queryCurrentProcessIdentity(id, &idErr));
    EXPECT_TRUE(isValidSidString(id.userSidString));

    const std::wstring uniqueTag =
        std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(::GetTickCount64());

    // (A) ラベル無し (NULL SD) および Low IL ラベル (S:(ML;;NW;;;LW)) の偽パイプは
    //     verifyConnectedPipeServer / PipeClient の双方で必ず拒否されること
    auto verifyFakePipeRejected = [&](const std::wstring& suffix, SECURITY_ATTRIBUTES* sa) {
        const std::wstring fakePipeName = L"\\\\.\\pipe\\mokz-test-fake-" + suffix + L"-" + uniqueTag;

        // 1) 直接ハンドル検証: verifyConnectedPipeServer は拒否する
        {
            HANDLE hFakeSrv = ::CreateNamedPipeW(
                fakePipeName.c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1, 4096, 4096, 100, sa);
            EXPECT_TRUE(hFakeSrv != INVALID_HANDLE_VALUE);

            HANDLE hRawCli = ::CreateFileW(
                fakePipeName.c_str(),
                kPipeAppContainerAccessMask,
                0, nullptr, OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                nullptr);
            EXPECT_TRUE(hRawCli != INVALID_HANDLE_VALUE);

            VerifiedServerInfo sInfo;
            std::uint32_t      vErr = 0;
            EXPECT_FALSE(verifyConnectedPipeServer(hRawCli, id, &sInfo, &vErr));
            EXPECT_EQ(vErr, static_cast<std::uint32_t>(ERROR_ACCESS_DENIED));
            ::CloseHandle(hRawCli);
            ::DisconnectNamedPipe(hFakeSrv);
            ::CloseHandle(hFakeSrv);
        }

        // 2) PipeClient 経由でも AccessDenied で即切断されること
        {
            const std::wstring fakePipeName2 = fakePipeName + L"-cli";
            HANDLE hFakeSrv = ::CreateNamedPipeW(
                fakePipeName2.c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1, 4096, 4096, 100, sa);
            EXPECT_TRUE(hFakeSrv != INVALID_HANDLE_VALUE);

            PipeClientConfig cliCfg;
            cliCfg.enableAutoStart  = false;
            cliCfg.pipeNameOverride = fakePipeName2;
            PipeClient    cli(cliCfg);
            std::uint32_t connWinErr = 0;
            EXPECT_EQ(cli.connect(&connWinErr), RpcError::AccessDenied);
            EXPECT_FALSE(cli.isConnected());

            ::DisconnectNamedPipe(hFakeSrv);
            ::CloseHandle(hFakeSrv);
        }
    };

    verifyFakePipeRejected(L"nullsd", nullptr);

    PipeSecurityAttributes lowSa;
    const std::string lowSddl =
        "O:" + id.userSidString +
        "D:P(A;;GA;;;" + id.userSidString +
        ")(A;;0x0012019B;;;AC)(A;;0x0012019B;;;S-1-15-2-2)S:(ML;;NW;;;LW)";
    EXPECT_TRUE(lowSa.initFromSddl(lowSddl));
    verifyFakePipeRejected(L"lowil", lowSa.get());

    // (B) Low IL / AppContainer 環境で実行中の場合:
    //     1) Medium IL ラベル付き正規パイプ SDDL の偽装作成が ERROR_PRIVILEGE_NOT_HELD で拒否されること
    //     2) 一方、AppContainer トークンに対するカーネル AccessCheck で正規 Pipe/ReadyEvent SDDL の
    //        0x0012019B / SYNCHRONIZE が許可され、FILE_CREATE_PIPE_INSTANCE が拒否されること
    if (id.isAppContainer || id.integrityRid < SECURITY_MANDATORY_MEDIUM_RID) {
        PipeSecurityAttributes medSa;
        EXPECT_TRUE(medSa.initForPipe(id));
        const std::wstring forgeName = L"\\\\.\\pipe\\mokz-test-forge-" + uniqueTag;
        HANDLE hForge = ::CreateNamedPipeW(
            forgeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 4096, 4096, 100, medSa.get());
        EXPECT_TRUE(hForge == INVALID_HANDLE_VALUE);
        EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_PRIVILEGE_NOT_HELD));

        if (id.isAppContainer) {
            HANDLE procTok = nullptr;
            EXPECT_TRUE(::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &procTok) != FALSE);
            HANDLE impTok = nullptr;
            EXPECT_TRUE(::DuplicateToken(procTok, SecurityImpersonation, &impTok) != FALSE);
            ::CloseHandle(procTok);

            // AccessCheck 用に GA を FILE_ALL_ACCESS (0x001F01FF) へ展開した同一構造の SDDL で検証
            const std::string pipeCheckSddl =
                "O:" + id.userSidString + "G:" + id.userSidString +
                "D:P(A;;0x001F01FF;;;" + id.userSidString +
                ")(A;;0x0012019B;;;AC)(A;;0x0012019B;;;S-1-15-2-2)S:(ML;;NW;;;ME)";
            PSECURITY_DESCRIPTOR sd = nullptr;
            const std::wstring   sddlW = utf8ToWide(pipeCheckSddl);
            EXPECT_TRUE(::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                            sddlW.c_str(), SDDL_REVISION_1, &sd, nullptr) != FALSE);

            GENERIC_MAPPING fileGm{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
            PRIVILEGE_SET   ps{};
            DWORD           psLen   = sizeof(ps);
            DWORD           granted = 0;
            BOOL            allowed = FALSE;
            EXPECT_TRUE(::AccessCheck(sd, impTok, kPipeAppContainerAccessMask, &fileGm,
                                      &ps, &psLen, &granted, &allowed) != FALSE);
            EXPECT_TRUE(allowed != FALSE);
            EXPECT_EQ(granted, static_cast<DWORD>(kPipeAppContainerAccessMask));

            psLen   = sizeof(ps);
            granted = 0;
            allowed = FALSE;
            EXPECT_TRUE(::AccessCheck(sd, impTok, FILE_CREATE_PIPE_INSTANCE, &fileGm,
                                      &ps, &psLen, &granted, &allowed) != FALSE);
            EXPECT_FALSE(allowed != FALSE);

            ::LocalFree(sd);
            ::CloseHandle(impTok);
        }
        return;
    }

    // (C) Medium+ IL 環境（本番デスクトップおよび GitHub Actions CI）:
    //     正規 PipeServer に対するクライアント検証成功、PID 別接続上限、セッション未保持アイドル切断を実パイプで検証
    const std::wstring realPipeName = L"\\\\.\\pipe\\mokz-test-real-" + uniqueTag;
    PipeServerConfig srvCfg;
    srvCfg.pipeNameOverride         = realPipeName;
    srvCfg.maxConnections           = 8;
    srvCfg.maxConnectionsPerPid     = 2;
    srvCfg.sessionlessIdleTimeoutMs = 250;
    srvCfg.frameTimeoutMs           = 1000;

    TestPingPipeHandler handler;
    PipeServer          server(srvCfg);
    std::uint32_t       startErr = 0;
    EXPECT_TRUE(server.start(handler, &startErr));

    PipeClientConfig cliCfg;
    cliCfg.enableAutoStart    = false;
    cliCfg.cbFailureThreshold = 100;
    cliCfg.pipeNameOverride   = realPipeName;
    cliCfg.rpcTimeoutMs       = 1000;

    // 1. セッション保持中は sessionlessIdleTimeoutMs (250ms) を超えても切断されない
    handler.holdSession.store(true, std::memory_order_release);
    {
        PipeClient c1(cliCfg);
        PipeClient c2(cliCfg);
        const auto p1 = c1.ping(111);
        const auto p2 = c2.ping(222);
        EXPECT_TRUE(p1.ok());
        EXPECT_EQ(p1.value.token, 111u);
        EXPECT_TRUE(p2.ok());
        EXPECT_EQ(p2.value.token, 222u);
        EXPECT_EQ(server.activeConnections(), 2u);

        // 2. PID 別上限 (2) を超える 3 本目は拒否（接続後に即切断される）
        PipeClient c3(cliCfg);
        const auto p3 = c3.ping(333);
        EXPECT_FALSE(p3.ok());

        // 3. セッション保持中は 400ms アイドル後も生存している
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        const auto p1After = c1.ping(112);
        EXPECT_TRUE(p1After.ok());
        EXPECT_EQ(p1After.value.token, 112u);
    }

    // 切断完了待機
    for (int i = 0; i < 40 && server.activeConnections() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_EQ(server.activeConnections(), 0u);

    // 4. セッション未保持接続は sessionlessIdleTimeoutMs (250ms) 経過でサーバー側からアイドル切断される
    handler.holdSession.store(false, std::memory_order_release);
    {
        PipeClient idleCli(cliCfg);
        const auto p = idleCli.ping(444);
        EXPECT_TRUE(p.ok());
        EXPECT_EQ(p.value.token, 444u);
        EXPECT_EQ(server.activeConnections(), 1u);

        for (int i = 0; i < 50 && server.activeConnections() > 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        EXPECT_EQ(server.activeConnections(), 0u);
    }

    server.stop();
}
#endif // defined(_WIN32)

MOKZ_TEST_MAIN()
