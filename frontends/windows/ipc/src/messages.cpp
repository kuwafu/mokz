#include "mokz/ipc/messages.hpp"

#include <algorithm>

namespace mokz::ipc {

namespace {

constexpr std::size_t kMinSegmentBytes   = 1 + 4; // style + string length
constexpr std::size_t kMinCandidateBytes = 4;     // string length

bool decodeSessionId(BinaryReader& r, std::uint64_t& out) {
    // session_id == 0 は「未割り当て」の予約値（サーバーは 0 を発行しない）
    return r.u64(out) && out != 0;
}

} // namespace

ClientArch currentClientArch() noexcept {
#if defined(_M_ARM64) || defined(__aarch64__)
    return ClientArch::Arm64;
#elif defined(_M_X64) || defined(__x86_64__)
    return ClientArch::X64;
#elif defined(_M_IX86) || defined(__i386__)
    return ClientArch::X86;
#else
    return ClientArch::Unknown;
#endif
}

bool isValidKeyEvent(const KeyEvent& ev) noexcept {
    const auto code = static_cast<std::uint16_t>(ev.code);
    if (code > kMaxKeyCodeValue) return false;
    if ((ev.modifiers & ~static_cast<std::uint8_t>(kModKnownMask)) != 0) return false;
    if (ev.code == KeyCode::PrintableAscii) {
        return ev.ascii >= 0x20 && ev.ascii <= 0x7E;
    }
    return ev.ascii == 0;
}

// ---------------------------------------------------------------------------
// encode
// ---------------------------------------------------------------------------

bool encode(BinaryWriter& w, const KeyEvent& v) {
    if (!isValidKeyEvent(v)) {
        w.fail();
        return false;
    }
    w.u16(static_cast<std::uint16_t>(v.code));
    w.u8(v.modifiers);
    w.u8(v.ascii);
    return w.ok();
}

bool encode(BinaryWriter& w, const SessionSnapshot& v) {
    const auto& c = v.candidates;
    const bool indexOk = c.items.empty() ? (c.selectedIndex == 0)
                                         : (c.selectedIndex < c.items.size());
    const bool kindsOk = c.itemKinds.empty() || (c.itemKinds.size() == c.items.size());
    const bool gridOk  = c.gridCols <= kMaxCandidateGridCols &&
                         (!c.items.empty() || c.gridCols == 0);
    const bool undoOk  = !v.undoCommit.active ||
                         (v.undoCommit.utf8Chars > 0 && v.undoCommit.utf16Units > 0 &&
                          !v.undoCommit.expectedText.empty());
    if (v.preedit.size() > kMaxPreeditSegments || c.items.size() > kMaxCandidates ||
        static_cast<std::uint8_t>(v.mode) > kMaxImeModeValue ||
        c.pageSize == 0 || c.pageSize > kMaxCandidatePageSize ||
        (c.visible && c.items.empty()) || !indexOk || !kindsOk || !gridOk || !undoOk) {
        w.fail();
        return false;
    }

    w.boolean(v.consumed);
    w.u8(static_cast<std::uint8_t>(v.mode));
    w.boolean(v.hasComposition);
    w.string(v.committedText, kMaxTextBytes);

    w.u32(static_cast<std::uint32_t>(v.preedit.size()));
    for (const auto& seg : v.preedit) {
        if (static_cast<std::uint8_t>(seg.style) > static_cast<std::uint8_t>(PreeditStyle::Highlight)) {
            w.fail();
            return false;
        }
        w.u8(static_cast<std::uint8_t>(seg.style));
        w.string(seg.text, kMaxTextBytes);
    }

    w.boolean(c.visible);
    w.u32(c.selectedIndex);
    w.u32(c.pageSize);
    w.u32(static_cast<std::uint32_t>(c.items.size()));
    for (const auto& item : c.items) {
        w.string(item, kMaxTextBytes);
    }

    w.u32(v.charPos);
    w.u32(v.preeditCursorByte);
    w.u32(v.activeSegmentIndex);
    w.boolean(v.tempAsciiMode);
    w.string(v.pendingRomaji, kMaxTextBytes);
    w.boolean(v.imeOpen);
    w.boolean(v.singleKanjiExpanded);
    w.u32(static_cast<std::uint32_t>(c.itemKinds.size()));
    for (const CandidateKind kind : c.itemKinds) {
        const auto rawKind = static_cast<std::uint8_t>(kind);
        if (rawKind > kMaxCandidateKindValue) {
            w.fail();
            return false;
        }
        w.u8(rawKind);
    }
    w.u32(c.gridCols);
    w.boolean(v.canUndoLastCommit);
    w.boolean(v.undoCommit.active);
    w.u32(v.undoCommit.utf8Chars);
    w.u32(v.undoCommit.utf16Units);
    w.string(v.undoCommit.expectedText, kMaxTextBytes);
    return w.ok();
}

bool encode(BinaryWriter& w, const PingRequest& v) {
    w.u64(v.token);
    return w.ok();
}

bool encode(BinaryWriter& w, const PongResponse& v) {
    if ((v.serverFlags & ~static_cast<std::uint32_t>(kServerFlagsKnownMask)) != 0) {
        w.fail();
        return false;
    }
    w.u64(v.token);
    w.u32(v.serverPid);
    w.u32(v.serverFlags);
    w.u32(v.activeSessions);
    w.u32(v.activeConnections);
    return w.ok();
}

bool encode(BinaryWriter& w, const CreateSessionRequest& v) {
    if (static_cast<std::uint8_t>(v.clientArch) > kMaxClientArchValue) {
        w.fail();
        return false;
    }
    w.u32(v.clientPid);
    w.u8(static_cast<std::uint8_t>(v.clientArch));
    w.string(v.clientName, kMaxClientNameBytes);
    return w.ok();
}

bool encode(BinaryWriter& w, const DestroySessionRequest& v) {
    w.u64(v.sessionId);
    return w.ok();
}

bool encode(BinaryWriter& w, const KeyEventRequest& v) {
    w.u64(v.sessionId);
    return encode(w, v.key);
}

bool encode(BinaryWriter& w, const SelectCandidateRequest& v) {
    w.u64(v.sessionId);
    w.u32(v.index);
    return w.ok();
}

bool encode(BinaryWriter& w, const CommitActionRequest& v) {
    const auto a = static_cast<std::uint8_t>(v.action);
    if (a < static_cast<std::uint8_t>(CommitActionKind::Commit) ||
        a > static_cast<std::uint8_t>(CommitActionKind::SetImeClose)) {
        w.fail();
        return false;
    }
    w.u64(v.sessionId);
    w.u8(a);
    return w.ok();
}

bool encode(BinaryWriter& w, const ShutdownServerRequest&) {
    return w.ok();
}

bool encode(BinaryWriter& w, const SessionStateResponse& v) {
    if (!isKnownStatus(static_cast<std::uint32_t>(v.status))) {
        w.fail();
        return false;
    }
    w.u32(static_cast<std::uint32_t>(v.status));
    w.u64(v.sessionId);
    return encode(w, v.snapshot);
}

// ---------------------------------------------------------------------------
// decode
// ---------------------------------------------------------------------------

bool decode(BinaryReader& r, KeyEvent& out) {
    out = KeyEvent{};
    std::uint16_t code = 0;
    std::uint8_t  mods = 0;
    std::uint8_t  ascii = 0;
    if (!r.u16(code) || !r.u8(mods) || !r.u8(ascii)) return false;

    KeyEvent ev;
    ev.code      = static_cast<KeyCode>(code);
    ev.modifiers = mods;
    ev.ascii     = ascii;
    if (!isValidKeyEvent(ev)) {
        r.fail();
        return false;
    }
    out = ev;
    return true;
}

bool decode(BinaryReader& r, SessionSnapshot& out) {
    out = SessionSnapshot{};
    SessionSnapshot s;

    std::uint8_t mode = 0;
    if (!r.boolean(s.consumed) || !r.u8(mode) || !r.boolean(s.hasComposition)) return false;
    if (mode > kMaxImeModeValue) {
        r.fail();
        return false;
    }
    s.mode = static_cast<ImeMode>(mode);
    if (!r.string(s.committedText, kMaxTextBytes)) return false;

    std::uint32_t nSeg = 0;
    if (!r.arrayCount(nSeg, kMaxPreeditSegments, kMinSegmentBytes)) return false;
    s.preedit.reserve(nSeg);
    for (std::uint32_t i = 0; i < nSeg; ++i) {
        std::uint8_t   style = 0;
        PreeditSegment seg;
        if (!r.u8(style)) return false;
        if (style > static_cast<std::uint8_t>(PreeditStyle::Highlight)) {
            r.fail();
            return false;
        }
        seg.style = static_cast<PreeditStyle>(style);
        if (!r.string(seg.text, kMaxTextBytes)) return false;
        s.preedit.push_back(std::move(seg));
    }

    auto& c = s.candidates;
    if (!r.boolean(c.visible) || !r.u32(c.selectedIndex) || !r.u32(c.pageSize)) return false;
    if (c.pageSize == 0 || c.pageSize > kMaxCandidatePageSize) {
        r.fail();
        return false;
    }

    std::uint32_t nItems = 0;
    if (!r.arrayCount(nItems, kMaxCandidates, kMinCandidateBytes)) return false;
    c.items.reserve(nItems);
    for (std::uint32_t i = 0; i < nItems; ++i) {
        std::string item;
        if (!r.string(item, kMaxTextBytes)) return false;
        c.items.push_back(std::move(item));
    }

    const bool indexOk = c.items.empty() ? (c.selectedIndex == 0) : (c.selectedIndex < c.items.size());
    if (!indexOk || (c.visible && c.items.empty())) {
        r.fail();
        return false;
    }

    if (!r.u32(s.charPos) || !r.u32(s.preeditCursorByte) || !r.u32(s.activeSegmentIndex) ||
        !r.boolean(s.tempAsciiMode) || !r.string(s.pendingRomaji, kMaxTextBytes) ||
        !r.boolean(s.imeOpen) || !r.boolean(s.singleKanjiExpanded)) {
        return false;
    }

    std::uint32_t nKinds = 0;
    if (!r.arrayCount(nKinds, kMaxCandidates, 1u)) return false;
    if (nKinds != 0u && nKinds != c.items.size()) {
        r.fail();
        return false;
    }
    c.itemKinds.reserve(nKinds);
    for (std::uint32_t i = 0; i < nKinds; ++i) {
        std::uint8_t rawKind = 0;
        if (!r.u8(rawKind)) return false;
        if (rawKind > kMaxCandidateKindValue) {
            r.fail();
            return false;
        }
        c.itemKinds.push_back(static_cast<CandidateKind>(rawKind));
    }

    if (!r.u32(c.gridCols) ||
        c.gridCols > kMaxCandidateGridCols ||
        (c.items.empty() && c.gridCols != 0)) {
        r.fail();
        return false;
    }
    if (!r.boolean(s.canUndoLastCommit) ||
        !r.boolean(s.undoCommit.active) ||
        !r.u32(s.undoCommit.utf8Chars) ||
        !r.u32(s.undoCommit.utf16Units) ||
        !r.string(s.undoCommit.expectedText, kMaxTextBytes)) {
        return false;
    }
    if (s.undoCommit.active &&
        (s.undoCommit.utf8Chars == 0 || s.undoCommit.utf16Units == 0 ||
         s.undoCommit.expectedText.empty())) {
        r.fail();
        return false;
    }

    out = std::move(s);
    return true;
}

bool decode(BinaryReader& r, PingRequest& out) {
    out = PingRequest{};
    return r.u64(out.token);
}

bool decode(BinaryReader& r, PongResponse& out) {
    out = PongResponse{};
    PongResponse p;
    if (!r.u64(p.token) || !r.u32(p.serverPid) || !r.u32(p.serverFlags) ||
        !r.u32(p.activeSessions) || !r.u32(p.activeConnections)) {
        return false;
    }
    // 未定義フラグは将来拡張のため無視せず拒否する（v1 は厳格一致）
    if ((p.serverFlags & ~static_cast<std::uint32_t>(kServerFlagsKnownMask)) != 0) {
        r.fail();
        return false;
    }
    out = p;
    return true;
}

bool decode(BinaryReader& r, CreateSessionRequest& out) {
    out = CreateSessionRequest{};
    CreateSessionRequest c;
    std::uint8_t arch = 0;
    if (!r.u32(c.clientPid) || !r.u8(arch)) return false;
    if (arch > kMaxClientArchValue) {
        r.fail();
        return false;
    }
    c.clientArch = static_cast<ClientArch>(arch);
    if (!r.string(c.clientName, kMaxClientNameBytes)) return false;
    out = std::move(c);
    return true;
}

bool decode(BinaryReader& r, DestroySessionRequest& out) {
    out = DestroySessionRequest{};
    if (!decodeSessionId(r, out.sessionId)) {
        r.fail();
        out = DestroySessionRequest{};
        return false;
    }
    return true;
}

bool decode(BinaryReader& r, KeyEventRequest& out) {
    out = KeyEventRequest{};
    KeyEventRequest k;
    if (!decodeSessionId(r, k.sessionId)) {
        r.fail();
        return false;
    }
    if (!decode(r, k.key)) return false;
    out = k;
    return true;
}

bool decode(BinaryReader& r, SelectCandidateRequest& out) {
    out = SelectCandidateRequest{};
    SelectCandidateRequest s;
    if (!decodeSessionId(r, s.sessionId)) {
        r.fail();
        return false;
    }
    if (!r.u32(s.index)) return false;
    if (s.index > kMaxCandidateIndex) {
        r.fail();
        return false;
    }
    out = s;
    return true;
}

bool decode(BinaryReader& r, CommitActionRequest& out) {
    out = CommitActionRequest{};
    CommitActionRequest c;
    std::uint8_t action = 0;
    if (!decodeSessionId(r, c.sessionId)) {
        r.fail();
        return false;
    }
    if (!r.u8(action)) return false;
    if (action < static_cast<std::uint8_t>(CommitActionKind::Commit) ||
        action > static_cast<std::uint8_t>(CommitActionKind::SetImeClose)) {
        r.fail();
        return false;
    }
    c.action = static_cast<CommitActionKind>(action);
    out = c;
    return true;
}

bool decode(BinaryReader& r, ShutdownServerRequest& out) {
    out = ShutdownServerRequest{};
    return r.ok();
}

bool decode(BinaryReader& r, SessionStateResponse& out) {
    out = SessionStateResponse{};
    SessionStateResponse s;
    std::uint32_t status = 0;
    if (!r.u32(status)) return false;
    if (!isKnownStatus(status)) {
        r.fail();
        return false;
    }
    s.status = static_cast<Status>(status);
    if (!r.u64(s.sessionId)) return false;
    if (!decode(r, s.snapshot)) return false;
    out = std::move(s);
    return true;
}

// ---------------------------------------------------------------------------
// framing / helpers
// ---------------------------------------------------------------------------

std::vector<std::uint8_t> buildFrame(MsgType type, std::uint32_t flags, std::uint64_t requestId,
                                     const std::vector<std::uint8_t>& payload) {
    if (payload.size() > kMaxPayloadSize) return {};
    if ((flags & ~static_cast<std::uint32_t>(kFlagsKnownMask)) != 0) return {};

    FrameHeader h;
    h.msgType     = static_cast<std::uint16_t>(type);
    h.flags       = flags;
    h.payloadSize = static_cast<std::uint32_t>(payload.size());
    h.requestId   = requestId;

    std::vector<std::uint8_t> frame(kFrameHeaderSize + payload.size());
    encodeFrameHeader(h, frame.data());
    std::copy(payload.begin(), payload.end(), frame.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderSize));
    return frame;
}

std::string truncateUtf8(std::string_view s, std::size_t maxBytes) {
    if (!isValidUtf8(s)) return {};
    if (s.size() <= maxBytes) return std::string(s);
    std::size_t cut = maxBytes;
    // 継続バイト (10xxxxxx) の途中で切らないよう、先頭バイト位置まで戻す
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(s.substr(0, cut));
}

void clampSnapshotToLimits(SessionSnapshot& snap) {
    snap.committedText = truncateUtf8(snap.committedText, kMaxTextBytes);

    if (snap.preedit.size() > kMaxPreeditSegments) {
        // 末尾セグメントを結合して件数上限へ収める（表示テキストを欠落させない）
        std::string tail;
        for (std::size_t i = kMaxPreeditSegments - 1; i < snap.preedit.size(); ++i) {
            tail += snap.preedit[i].text;
        }
        snap.preedit.resize(kMaxPreeditSegments);
        snap.preedit.back().text = std::move(tail);
    }
    for (auto& seg : snap.preedit) {
        seg.text = truncateUtf8(seg.text, kMaxTextBytes);
        if (static_cast<std::uint8_t>(seg.style) > static_cast<std::uint8_t>(PreeditStyle::Highlight)) {
            seg.style = PreeditStyle::Underline;
        }
    }

    auto& c = snap.candidates;
    if (c.items.size() > kMaxCandidates) c.items.resize(kMaxCandidates);
    for (auto& item : c.items) item = truncateUtf8(item, kMaxTextBytes);
    if (!c.itemKinds.empty()) {
        if (c.itemKinds.size() != c.items.size()) {
            c.itemKinds.resize(c.items.size(), CandidateKind::Normal);
        }
        for (auto& kind : c.itemKinds) {
            if (static_cast<std::uint8_t>(kind) > kMaxCandidateKindValue) {
                kind = CandidateKind::Normal;
            }
        }
    }
    if (c.items.empty()) {
        c.visible       = false;
        c.selectedIndex = 0;
        c.gridCols      = 0;
        c.itemKinds.clear();
    } else {
        if (c.selectedIndex >= c.items.size()) {
            c.selectedIndex = static_cast<std::uint32_t>(c.items.size() - 1);
        }
        if (c.gridCols > kMaxCandidateGridCols) {
            c.gridCols = kMaxCandidateGridCols;
        }
    }
    if (c.pageSize == 0) c.pageSize = 1;
    if (c.pageSize > kMaxCandidatePageSize) c.pageSize = kMaxCandidatePageSize;
    if (static_cast<std::uint8_t>(snap.mode) > kMaxImeModeValue) {
        snap.mode = ImeMode::Inputting;
    }
    if (snap.preedit.empty()) {
        snap.activeSegmentIndex = 0;
    } else if (snap.activeSegmentIndex >= snap.preedit.size()) {
        snap.activeSegmentIndex = static_cast<std::uint32_t>(snap.preedit.size() - 1);
    }
    snap.pendingRomaji = truncateUtf8(snap.pendingRomaji, kMaxTextBytes);
    snap.undoCommit.expectedText = truncateUtf8(snap.undoCommit.expectedText, kMaxTextBytes);
    if (!snap.undoCommit.active ||
        snap.undoCommit.utf8Chars == 0 ||
        snap.undoCommit.utf16Units == 0 ||
        snap.undoCommit.expectedText.empty()) {
        snap.undoCommit = UndoCommitRequest{};
    }
}

} // namespace mokz::ipc
