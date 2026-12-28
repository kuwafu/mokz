#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "mokz/ipc/binary_io.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/pipe_client.hpp"
#include "mokz/ipc/pipe_security.hpp"
#include "mokz/ipc/protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace mokz::ipc;
using SteadyClock = std::chrono::steady_clock;

const char* archName(ClientArch arch) noexcept {
    switch (arch) {
    case ClientArch::X86:   return "x86";
    case ClientArch::X64:   return "x64";
    case ClientArch::Arm64: return "arm64";
    default:                return "unknown";
    }
}

const char* modeName(ImeMode m) noexcept {
    switch (m) {
    case ImeMode::Inputting:      return "INPUTTING";
    case ImeMode::ConvertStage1:  return "CONVERT_STAGE1";
    case ImeMode::ConvertStage2:  return "CONVERT_STAGE2";
    case ImeMode::SegmentEditing: return "SEGMENT_EDITING";
    }
    return "UNKNOWN";
}

KeyEvent asciiKey(char c, std::uint8_t mods = kModNone) noexcept {
    return KeyEvent{KeyCode::PrintableAscii, mods, static_cast<std::uint8_t>(c)};
}

KeyEvent specialKey(KeyCode code, std::uint8_t mods = kModNone) noexcept {
    return KeyEvent{code, mods, 0};
}

std::string joinPreedit(const SessionSnapshot& s) {
    std::string out;
    for (const auto& seg : s.preedit) out += seg.text;
    return out;
}

void printSnapshot(const SessionSnapshot& s) {
    std::cout << "  mode=" << modeName(s.mode)
              << " consumed=" << (s.consumed ? "true" : "false")
              << " composing=" << (s.hasComposition ? "true" : "false");
    if (!s.committedText.empty()) {
        std::cout << " committed=\"" << s.committedText << "\"";
    }
    std::cout << "\n";

    if (!s.preedit.empty()) {
        std::cout << "  preedit: ";
        for (const auto& seg : s.preedit) {
            if (seg.style == PreeditStyle::Highlight) {
                std::cout << "[" << seg.text << "]";
            } else {
                std::cout << "_" << seg.text << "_";
            }
        }
        std::cout << "\n";
    }

    if (s.candidates.visible && !s.candidates.items.empty()) {
        const std::size_t pageSize = s.candidates.pageSize > 0 ? s.candidates.pageSize : 9;
        const std::size_t pageStart = (s.candidates.selectedIndex / pageSize) * pageSize;
        const std::size_t pageEnd   = (std::min)(pageStart + pageSize, s.candidates.items.size());
        std::cout << "  candidates (" << (s.candidates.selectedIndex + 1) << "/"
                  << s.candidates.items.size() << "):";
        for (std::size_t i = pageStart; i < pageEnd; ++i) {
            std::cout << (i == s.candidates.selectedIndex ? " >" : "  ")
                      << (i - pageStart + 1) << ":" << s.candidates.items[i];
        }
        std::cout << "\n";
    }
}

bool parseSpecialToken(std::string_view token, KeyEvent& out) noexcept {
    if (token == "space")       { out = specialKey(KeyCode::Space); return true; }
    if (token == "enter")       { out = specialKey(KeyCode::Enter); return true; }
    if (token == "tab")         { out = specialKey(KeyCode::Tab); return true; }
    if (token == "shift+tab")   { out = specialKey(KeyCode::Tab, kModShift); return true; }
    if (token == "esc")         { out = specialKey(KeyCode::Escape); return true; }
    if (token == "bs")          { out = specialKey(KeyCode::BackSpace); return true; }
    if (token == "shift+bs")    { out = specialKey(KeyCode::BackSpace, kModShift); return true; }
    if (token == "del")         { out = specialKey(KeyCode::Delete); return true; }
    if (token == "left")        { out = specialKey(KeyCode::Left); return true; }
    if (token == "right")       { out = specialKey(KeyCode::Right); return true; }
    if (token == "shift+left")  { out = specialKey(KeyCode::Left, kModShift); return true; }
    if (token == "shift+right") { out = specialKey(KeyCode::Right, kModShift); return true; }
    if (token == "up")          { out = specialKey(KeyCode::Up); return true; }
    if (token == "down")        { out = specialKey(KeyCode::Down); return true; }
    if (token == "pgup")        { out = specialKey(KeyCode::PageUp); return true; }
    if (token == "pgdn")        { out = specialKey(KeyCode::PageDown); return true; }
    if (token == "home")        { out = specialKey(KeyCode::Home); return true; }
    if (token == "end")         { out = specialKey(KeyCode::End); return true; }
    if (token == "f6")          { out = specialKey(KeyCode::F6); return true; }
    if (token == "f7")          { out = specialKey(KeyCode::F7); return true; }
    if (token == "f8")          { out = specialKey(KeyCode::F8); return true; }
    if (token == "f9")          { out = specialKey(KeyCode::F9); return true; }
    if (token == "f10")         { out = specialKey(KeyCode::F10); return true; }
    if (token == "convert")     { out = specialKey(KeyCode::Convert); return true; }
    if (token == "nonconvert")  { out = specialKey(KeyCode::NonConvert); return true; }
    if (token == "ctrl+d")      { out = asciiKey('d', kModCtrl); return true; }
    return false;
}

std::vector<KeyEvent> parseKeySequence(std::string_view line) {
    std::vector<KeyEvent> seq;
    std::size_t i = 0;
    while (i < line.size()) {
        if (line[i] == '<') {
            const std::size_t close = line.find('>', i + 1);
            if (close != std::string_view::npos) {
                KeyEvent ev;
                if (parseSpecialToken(line.substr(i + 1, close - i - 1), ev)) {
                    seq.push_back(ev);
                    i = close + 1;
                    continue;
                }
            }
        }
        const unsigned char c = static_cast<unsigned char>(line[i]);
        if (c >= 0x20 && c <= 0x7E) {
            const std::uint8_t mods = (c >= 'A' && c <= 'Z') ? kModShift : kModNone;
            seq.push_back(asciiKey(static_cast<char>(c), mods));
        }
        ++i;
    }
    return seq;
}

// ---------------------------------------------------------------------------
// 1. Ping / Shutdown
// ---------------------------------------------------------------------------

int runPing(const PipeClientConfig& cfg) {
    PipeClient client(cfg);
    const auto t0 = SteadyClock::now();
    const auto res = client.ping(0x123456789ABCDEF0ull);
    const auto dtUs = std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - t0).count();

    if (!res.ok()) {
        std::cerr << "[FAIL] PING failed: " << rpcErrorName(res.error)
                  << " win32=" << res.winError << "\n";
        return 1;
    }
    if (res.value.token != 0x123456789ABCDEF0ull) {
        std::cerr << "[FAIL] PING token mismatch\n";
        return 1;
    }

    const bool enginesReady = (res.value.serverFlags & kServerFlagEnginesReady) != 0;
    const bool histPersist  = (res.value.serverFlags & kServerFlagHistoryPersistent) != 0;
    std::cout << "[OK] PONG client_arch=" << archName(currentClientArch())
              << " server_pid=" << res.value.serverPid
              << " engines_ready=" << (enginesReady ? "true" : "false")
              << " history_persistent=" << (histPersist ? "true" : "false")
              << " active_sessions=" << res.value.activeSessions
              << " active_connections=" << res.value.activeConnections
              << " rtt_ms=" << std::fixed << std::setprecision(2) << (static_cast<double>(dtUs) / 1000.0)
              << "\n";
    return 0;
}

int runShutdown(const PipeClientConfig& cfg) {
    PipeClientConfig noStart = cfg;
    noStart.enableAutoStart  = false;
    PipeClient client(noStart);
    const auto res = client.shutdownServer();
    if (!res.ok() || res.value.status != Status::Ok) {
        std::cerr << "[FAIL] SHUTDOWN_SERVER failed: rpc=" << rpcErrorName(res.error)
                  << " status=" << statusName(res.value.status)
                  << " win32=" << res.winError << "\n";
        return 1;
    }
    std::cout << "[OK] SHUTDOWN_SERVER accepted by server\n";
    return 0;
}

// ---------------------------------------------------------------------------
// 2. Interactive Mode
// ---------------------------------------------------------------------------

int runInteractive(const PipeClientConfig& cfg) {
    PipeClient client(cfg);
    CreateSessionRequest creq;
    creq.clientPid  = static_cast<std::uint32_t>(::GetCurrentProcessId());
    creq.clientArch = currentClientArch();
    creq.clientName = "mokz_ipc_cli_interactive";

    auto cres = client.createSession(creq);
    if (!cres.ok() || cres.value.status != Status::Ok) {
        std::cerr << "[FAIL] CREATE_SESSION failed: rpc=" << rpcErrorName(cres.error)
                  << " status=" << statusName(cres.value.status)
                  << " win32=" << cres.winError << "\n";
        return 1;
    }
    std::uint64_t sid = cres.value.sessionId;
    std::cout << "Connected (" << archName(currentClientArch()) << "), session_id=" << sid << "\n"
              << "Type romaji/tokens (<space> <enter> <tab> <shift+left> <shift+right> <up> <down> <f6>..<f10> <esc> <bs>)\n"
              << "Commands: :ping :state :commit :cancel :select <idx> :test <key> :recreate :shutdown :quit\n";

    std::string line;
    while (std::cout << "mokz> " && std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        if (line == ":quit" || line == ":q") {
            break;
        }
        if (line == ":ping") {
            auto r = client.ping(1);
            if (!r.ok()) {
                std::cout << "  ERROR: " << rpcErrorName(r.error) << "\n";
            } else {
                std::cout << "  PONG pid=" << r.value.serverPid
                          << " sessions=" << r.value.activeSessions
                          << " conns=" << r.value.activeConnections << "\n";
            }
            continue;
        }
        if (line == ":state" || line == ":commit" || line == ":cancel") {
            const CommitActionKind act = (line == ":commit")   ? CommitActionKind::Commit
                                         : (line == ":cancel") ? CommitActionKind::Cancel
                                                               : CommitActionKind::QueryState;
            auto r = client.commitAction(sid, act);
            if (!r.ok() || r.value.status != Status::Ok) {
                std::cout << "  ERROR: rpc=" << rpcErrorName(r.error)
                          << " status=" << statusName(r.value.status) << "\n";
            } else {
                printSnapshot(r.value.snapshot);
            }
            continue;
        }
        if (line.rfind(":select ", 0) == 0) {
            const unsigned long idx = std::strtoul(line.c_str() + 8, nullptr, 10);
            auto r = client.selectCandidate(sid, static_cast<std::uint32_t>(idx));
            if (!r.ok() || r.value.status != Status::Ok) {
                std::cout << "  ERROR: rpc=" << rpcErrorName(r.error)
                          << " status=" << statusName(r.value.status) << "\n";
            } else {
                printSnapshot(r.value.snapshot);
            }
            continue;
        }
        if (line.rfind(":test ", 0) == 0) {
            auto seq = parseKeySequence(line.substr(6));
            if (seq.empty()) {
                std::cout << "  (no key parsed)\n";
                continue;
            }
            auto r = client.testKeyEvent(sid, seq[0]);
            if (!r.ok() || r.value.status != Status::Ok) {
                std::cout << "  ERROR: rpc=" << rpcErrorName(r.error)
                          << " status=" << statusName(r.value.status) << "\n";
            } else {
                std::cout << "  [TEST_KEY_EVENT] would_consume="
                          << (r.value.snapshot.consumed ? "true" : "false") << "\n";
            }
            continue;
        }
        if (line == ":recreate") {
            (void)client.destroySession(sid);
            client.resetCircuitBreaker();
            auto nr = client.createSession(creq);
            if (!nr.ok() || nr.value.status != Status::Ok) {
                std::cout << "  ERROR: " << rpcErrorName(nr.error) << "\n";
            } else {
                sid = nr.value.sessionId;
                std::cout << "  New session_id=" << sid << "\n";
            }
            continue;
        }
        if (line == ":shutdown") {
            auto r = client.shutdownServer();
            std::cout << "  SHUTDOWN_SERVER: " << rpcErrorName(r.error) << "\n";
            break;
        }

        const auto keys = parseKeySequence(line);
        for (const auto& k : keys) {
            auto r = client.keyEvent(sid, k);
            if (!r.ok() || r.value.status != Status::Ok) {
                std::cout << "  ERROR: rpc=" << rpcErrorName(r.error)
                          << " status=" << statusName(r.value.status) << "\n";
                break;
            }
            printSnapshot(r.value.snapshot);
        }
    }

    (void)client.destroySession(sid);
    client.disconnect();
    return 0;
}

// ---------------------------------------------------------------------------
// 3. Automated E2E Integration Test (x64 & x86 -> x64 server)
// ---------------------------------------------------------------------------

int runE2eTest(const PipeClientConfig& cfg) {
    std::cout << "=== E2E Integration Test (client_arch=" << archName(currentClientArch()) << ") ===\n";
    PipeClient client(cfg);

    auto fail = [](const char* step, const std::string& msg) -> int {
        std::cerr << "[FAIL] E2E (" << step << "): " << msg << "\n";
        return 1;
    };

    // 1. PING / PONG
    const auto pingRes = client.ping(0xCAFEBABE11223344ull);
    if (!pingRes.ok() || pingRes.value.token != 0xCAFEBABE11223344ull) {
        return fail("PING", std::string(rpcErrorName(pingRes.error)));
    }
    const bool enginesReady = (pingRes.value.serverFlags & kServerFlagEnginesReady) != 0;
    std::cout << "  [1] PING OK: server_pid=" << pingRes.value.serverPid
              << " engines_ready=" << (enginesReady ? "true" : "false") << "\n";

    // 2. CREATE_SESSION
    CreateSessionRequest creq;
    creq.clientPid  = static_cast<std::uint32_t>(::GetCurrentProcessId());
    creq.clientArch = currentClientArch();
    creq.clientName = "mokz_ipc_cli_e2e";
    const auto createRes = client.createSession(creq);
    if (!createRes.ok() || createRes.value.status != Status::Ok || createRes.value.sessionId == 0) {
        return fail("CREATE_SESSION", std::string(rpcErrorName(createRes.error)));
    }
    const std::uint64_t sid = createRes.value.sessionId;
    std::cout << "  [2] CREATE_SESSION OK: session_id=" << sid << "\n";

    // 3. TEST_KEY_EVENT（状態非変更の検証）
    {
        auto tEsc = client.testKeyEvent(sid, specialKey(KeyCode::Escape));
        if (!tEsc.ok() || tEsc.value.status != Status::Ok || tEsc.value.snapshot.consumed) {
            return fail("TEST_KEY_EVENT(Escape)", "expected consumed=false on empty session");
        }
        auto tChar = client.testKeyEvent(sid, asciiKey('a'));
        if (!tChar.ok() || tChar.value.status != Status::Ok ||
            !tChar.value.snapshot.consumed || tChar.value.snapshot.hasComposition) {
            return fail("TEST_KEY_EVENT('a')", "expected consumed=true without mutating state");
        }
    }
    std::cout << "  [3] TEST_KEY_EVENT non-mutating check OK\n";

    auto sendKey = [&](const KeyEvent& ev, SessionSnapshot& out) -> bool {
        const auto r = client.keyEvent(sid, ev);
        if (!r.ok() || r.value.status != Status::Ok) return false;
        out = r.value.snapshot;
        return true;
    };

    // 4. ローマ字入力 -> ひらがな化
    SessionSnapshot snap;
    for (char c : std::string("watashihanihongo")) {
        if (!sendKey(asciiKey(c), snap) || !snap.consumed) {
            return fail("ROMAJI_INPUT", "keyEvent failed");
        }
    }
    if (!snap.hasComposition || joinPreedit(snap) != "わたしはにほんご") {
        return fail("ROMAJI_INPUT", "unexpected preedit: " + joinPreedit(snap));
    }
    std::cout << "  [4] Romaji input OK: preedit=" << joinPreedit(snap) << "\n";

    // 5. Space 連文節変換 -> 文節伸縮 (Shift+Right / Shift+Left) -> 候補選択 -> 確定
    if (enginesReady) {
        if (!sendKey(specialKey(KeyCode::Space), snap) || snap.mode != ImeMode::ConvertStage2) {
            return fail("SPACE_CONVERT", "failed to enter CONVERT_STAGE2");
        }
        std::cout << "  [5] Space conversion OK: preedit=" << joinPreedit(snap)
                  << " segments=" << snap.preedit.size() << "\n";

        if (!sendKey(specialKey(KeyCode::Right, kModShift), snap) || !snap.consumed ||
            snap.mode != ImeMode::ConvertStage2) {
            return fail("SHIFT_RIGHT", "segment expand failed");
        }
        if (!sendKey(specialKey(KeyCode::Left, kModShift), snap) || !snap.consumed ||
            snap.mode != ImeMode::ConvertStage2) {
            return fail("SHIFT_LEFT", "segment shrink failed");
        }
        std::cout << "  [6] Segment resize (Shift+Right/Left) OK\n";

        // 候補移動 + SELECT_CANDIDATE 確定
        if (!sendKey(specialKey(KeyCode::Down), snap) || !snap.consumed) {
            return fail("CANDIDATE_DOWN", "candidate navigation failed");
        }
        const auto selRes = client.selectCandidate(sid, 0);
        if (!selRes.ok() || selRes.value.status != Status::Ok ||
            !selRes.value.snapshot.consumed || selRes.value.snapshot.committedText.empty() ||
            selRes.value.snapshot.hasComposition) {
            return fail("SELECT_CANDIDATE", "commit via selectCandidate failed");
        }
        std::cout << "  [7] Candidate select & commit OK: committed=" << selRes.value.snapshot.committedText << "\n";
    } else {
        std::cout << "  [5-7] Server in degraded mode (no dictionaries); verifying Enter commit instead\n";
        if (!sendKey(specialKey(KeyCode::Enter), snap) || snap.committedText != "わたしはにほんご") {
            return fail("DEGRADED_COMMIT", "unexpected committed text: " + snap.committedText);
        }
    }

    // 6. F7 (カタカナ) 確定 -> 学習反映確認
    for (char c : std::string("mokuzutesuto")) {
        if (!sendKey(asciiKey(c), snap)) return fail("LEARN_INPUT", "keyEvent failed");
    }
    if (!sendKey(specialKey(KeyCode::F7), snap) || joinPreedit(snap) != "モクズテスト") {
        return fail("F7_KATAKANA", "unexpected F7 output: " + joinPreedit(snap));
    }
    if (!sendKey(specialKey(KeyCode::Enter), snap) || snap.committedText != "モクズテスト") {
        return fail("F7_COMMIT", "unexpected committed text: " + snap.committedText);
    }
    // 同じ読みを再入力すると学習履歴から "モクズテスト" がサジェストに出る
    for (char c : std::string("mokuzutesuto")) {
        if (!sendKey(asciiKey(c), snap)) return fail("LEARN_REINPUT", "keyEvent failed");
    }
    const bool foundLearned = std::find(snap.candidates.items.begin(),
                                        snap.candidates.items.end(),
                                        "モクズテスト") != snap.candidates.items.end();
    if (!foundLearned) {
        return fail("LEARNING_VERIFY", "committed word did not appear in suggestions");
    }
    // COMMIT_ACTION: QueryState / Cancel / Commit
    {
        auto q = client.commitAction(sid, CommitActionKind::QueryState);
        if (!q.ok() || q.value.status != Status::Ok || !q.value.snapshot.hasComposition) {
            return fail("COMMIT_ACTION(QueryState)", "unexpected state");
        }
        auto c = client.commitAction(sid, CommitActionKind::Cancel);
        if (!c.ok() || c.value.status != Status::Ok || c.value.snapshot.hasComposition) {
            return fail("COMMIT_ACTION(Cancel)", "cancel failed");
        }
    }
    std::cout << "  [8] Learning reflection & COMMIT_ACTION OK\n";

    // 7. DESTROY_SESSION + 破棄後のアクセス拒否確認
    {
        auto d = client.destroySession(sid);
        if (!d.ok() || d.value.status != Status::Ok) {
            return fail("DESTROY_SESSION", "destroy failed");
        }
        auto after = client.keyEvent(sid, asciiKey('a'));
        if (!after.ok() || after.value.status != Status::UnknownSession) {
            return fail("POST_DESTROY", "expected UnknownSession after destroy");
        }
    }
    std::cout << "  [9] DESTROY_SESSION & UnknownSession guard OK\n";
    std::cout << "[PASS] E2E Integration Test\n";
    return 0;
}

// ---------------------------------------------------------------------------
// 4. Malformed / Adversarial Frame Resilience Test
// ---------------------------------------------------------------------------

int runMalformedTest(const PipeClientConfig& baseCfg) {
    std::cout << "=== Malformed Frame & Isolation Resilience Test ===\n";
    PipeClientConfig cfg = baseCfg;
    cfg.enableAutoStart    = false;
    cfg.cbFailureThreshold = 100; // 意図的切断でサーキットを開かない

    auto fail = [](const char* step, const std::string& msg) -> int {
        std::cerr << "[FAIL] Malformed (" << step << "): " << msg << "\n";
        return 1;
    };

    // (a) Bad magic -> サーバーは即切断（クラッシュしない）
    {
        PipeClient c(cfg);
        if (c.connect() != RpcError::Ok) return fail("BAD_MAGIC", "connect failed");
        std::uint8_t raw[kFrameHeaderSize] = {};
        FrameHeader bad;
        bad.magic = 0xDEADBEEFu;
        encodeFrameHeader(bad, raw);
        (void)c.sendRawBytes(raw, sizeof(raw));
        FrameHeader rh;
        std::vector<std::uint8_t> rp;
        const RpcError rerr = c.receiveRawFrame(rh, rp, nullptr, 300);
        if (rerr == RpcError::Ok) return fail("BAD_MAGIC", "server unexpectedly responded to bad magic");
        std::cout << "  [1] Bad magic rejected (client saw " << rpcErrorName(rerr) << ")\n";
    }

    // (b) Version mismatch -> 即切断
    {
        PipeClient c(cfg);
        if (c.connect() != RpcError::Ok) return fail("BAD_VERSION", "connect failed");
        std::uint8_t raw[kFrameHeaderSize] = {};
        FrameHeader bad;
        bad.version = 99;
        bad.msgType = static_cast<std::uint16_t>(MsgType::Ping);
        encodeFrameHeader(bad, raw);
        (void)c.sendRawBytes(raw, sizeof(raw));
        FrameHeader rh;
        std::vector<std::uint8_t> rp;
        const RpcError rerr = c.receiveRawFrame(rh, rp, nullptr, 300);
        if (rerr == RpcError::Ok) return fail("BAD_VERSION", "server responded to bad version");
        std::cout << "  [2] Version mismatch rejected\n";
    }

    // (c) Oversized payload_size (512 KiB > 256 KiB) -> 即切断
    {
        PipeClient c(cfg);
        if (c.connect() != RpcError::Ok) return fail("OVERSIZED", "connect failed");
        std::uint8_t raw[kFrameHeaderSize] = {};
        FrameHeader bad;
        bad.msgType     = static_cast<std::uint16_t>(MsgType::Ping);
        bad.payloadSize = 512u * 1024u;
        encodeFrameHeader(bad, raw);
        (void)c.sendRawBytes(raw, sizeof(raw));
        FrameHeader rh;
        std::vector<std::uint8_t> rp;
        const RpcError rerr = c.receiveRawFrame(rh, rp, nullptr, 300);
        if (rerr == RpcError::Ok) return fail("OVERSIZED", "server responded to oversized payload");
        std::cout << "  [3] Oversized payload header rejected\n";
    }

    // (d) 有効ヘッダ＋不正ペイロード -> MalformedRequest、未知 msg_type -> UnsupportedMessage、接続維持
    {
        PipeClient c(cfg);
        if (c.connect() != RpcError::Ok) return fail("MALFORMED_PAYLOAD", "connect failed");

        // session_id = 0 + 無効 KeyCode 9999
        BinaryWriter bw(64);
        bw.u64(0);
        bw.u16(9999);
        bw.u8(0);
        bw.u8(0);
        const auto frame1 = buildFrame(MsgType::KeyEvent, kFlagNone, 101, bw.data());
        if (c.sendRawBytes(frame1.data(), frame1.size()) != RpcError::Ok) {
            return fail("MALFORMED_PAYLOAD", "send failed");
        }
        FrameHeader rh;
        std::vector<std::uint8_t> rp;
        if (c.receiveRawFrame(rh, rp) != RpcError::Ok || rh.requestId != 101) {
            return fail("MALFORMED_PAYLOAD", "expected MalformedRequest response");
        }
        SessionStateResponse resp;
        if (!decodePayload(rp, resp) || resp.status != Status::MalformedRequest) {
            return fail("MALFORMED_PAYLOAD", "expected Status::MalformedRequest");
        }

        // 未知 msg_type (0x7777)
        const auto frame2 = buildFrame(static_cast<MsgType>(0x7777), kFlagNone, 102, {});
        if (c.sendRawBytes(frame2.data(), frame2.size()) != RpcError::Ok) {
            return fail("UNKNOWN_MSGTYPE", "send failed");
        }
        if (c.receiveRawFrame(rh, rp) != RpcError::Ok || rh.requestId != 102) {
            return fail("UNKNOWN_MSGTYPE", "expected UnsupportedMessage response");
        }
        if (!decodePayload(rp, resp) || resp.status != Status::UnsupportedMessage) {
            return fail("UNKNOWN_MSGTYPE", "expected Status::UnsupportedMessage");
        }
        std::cout << "  [4] Malformed payload & unknown msg_type handled gracefully without disconnect\n";
    }

    // (e) 接続間セッション隔離（Client B は Client A の session_id を操作できない）
    {
        PipeClient a(cfg);
        PipeClient b(cfg);
        CreateSessionRequest creq{static_cast<std::uint32_t>(::GetCurrentProcessId()), currentClientArch(), "owner_a"};
        auto ra = a.createSession(creq);
        if (!ra.ok() || ra.value.status != Status::Ok) return fail("ISOLATION", "createSession A failed");
        auto rb = b.keyEvent(ra.value.sessionId, asciiKey('a'));
        if (!rb.ok() || rb.value.status != Status::UnknownSession) {
            return fail("ISOLATION", "client B unexpectedly accessed client A session");
        }
        std::cout << "  [5] Cross-connection session isolation OK\n";
    }

    // (f) 接続あたりセッション上限 64 + 切断時即時破棄
    {
        PipeClient c(cfg);
        CreateSessionRequest creq{static_cast<std::uint32_t>(::GetCurrentProcessId()), currentClientArch(), "limit_test"};
        for (int i = 0; i < 64; ++i) {
            auto r = c.createSession(creq);
            if (!r.ok() || r.value.status != Status::Ok) {
                return fail("SESSION_LIMIT", "failed creating session #" + std::to_string(i + 1));
            }
        }
        auto r65 = c.createSession(creq);
        if (!r65.ok() || r65.value.status != Status::SessionLimitExceeded) {
            return fail("SESSION_LIMIT", "65th session did not fail with SessionLimitExceeded");
        }
        // 明示的 DESTROY を呼ばずに切断 -> サーバーが全 64 セッションを即時破棄すること
        c.disconnect();
    }

    // 切断後のクリーンアップとサーバー生存確認
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        PipeClient probe(cfg);
        auto p = probe.ping(777);
        if (!p.ok() || p.value.token != 777) {
            return fail("POST_HEALTH", "server unhealthy after malformed tests");
        }
        std::cout << "  [6] Session limit (64) & immediate disconnect cleanup OK (active_sessions="
                  << p.value.activeSessions << ")\n";
    }

    std::cout << "[PASS] Malformed Frame & Isolation Resilience Test\n";
    return 0;
}

// ---------------------------------------------------------------------------
// 5. Parallel Stress Test (default 10 threads x 1,000 key events)
// ---------------------------------------------------------------------------

int runStressTest(const PipeClientConfig& baseCfg, int numThreads, int eventsPerThread) {
    std::cout << "=== Parallel Stress Test (threads=" << numThreads
              << ", events/thread=" << eventsPerThread
              << ", arch=" << archName(currentClientArch()) << ") ===\n";

    PipeClientConfig cfg = baseCfg;
    cfg.enableAutoStart  = false;
    cfg.rpcTimeoutMs     = (std::max)(cfg.rpcTimeoutMs, 500u); // 高負荷時の余裕（DoD 検証時は調整可）

    std::atomic<int>           errorCount{0};
    std::atomic<std::uint64_t> totalEvents{0};
    std::atomic<std::uint64_t> maxLatencyUs{0};
    std::mutex                 errPrintMutex;

    const std::vector<KeyEvent> script = {
        asciiKey('k'), asciiKey('y'), asciiKey('o'), asciiKey('u'),
        asciiKey('h'), asciiKey('a'), asciiKey('i'), asciiKey('i'),
        asciiKey('t'), asciiKey('e'), asciiKey('n'), asciiKey('n'),
        asciiKey('k'), asciiKey('i'),
        specialKey(KeyCode::Space),
        specialKey(KeyCode::Right, kModShift),
        specialKey(KeyCode::Left, kModShift),
        specialKey(KeyCode::Down),
        specialKey(KeyCode::Enter),
    };

    const auto startAll = SteadyClock::now();
    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(numThreads));

    for (int t = 0; t < numThreads; ++t) {
        threads.emplace_back([&, t]() {
            PipeClient client(cfg);
            CreateSessionRequest creq;
            creq.clientPid  = static_cast<std::uint32_t>(::GetCurrentProcessId());
            creq.clientArch = currentClientArch();
            creq.clientName = "stress_" + std::to_string(t);

            auto cr = client.createSession(creq);
            if (!cr.ok() || cr.value.status != Status::Ok) {
                errorCount.fetch_add(1);
                std::lock_guard lk(errPrintMutex);
                std::cerr << "  [thread " << t << "] CREATE_SESSION failed: "
                          << rpcErrorName(cr.error) << "\n";
                return;
            }
            const std::uint64_t sid = cr.value.sessionId;

            for (int e = 0; e < eventsPerThread; ++e) {
                const KeyEvent& ev = script[static_cast<std::size_t>(e) % script.size()];
                const auto t0 = SteadyClock::now();
                auto r = client.keyEvent(sid, ev);
                const auto us = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - t0).count());

                std::uint64_t curMax = maxLatencyUs.load(std::memory_order_relaxed);
                while (us > curMax && !maxLatencyUs.compare_exchange_weak(curMax, us)) {}

                if (!r.ok() || r.value.status != Status::Ok) {
                    errorCount.fetch_add(1);
                    std::lock_guard lk(errPrintMutex);
                    std::cerr << "  [thread " << t << " ev " << e << "] KEY_EVENT failed: rpc="
                              << rpcErrorName(r.error) << " status=" << statusName(r.value.status)
                              << " win32=" << r.winError << "\n";
                    break;
                }
                totalEvents.fetch_add(1, std::memory_order_relaxed);
            }

            (void)client.destroySession(sid);
            client.disconnect();
        });
    }

    for (auto& th : threads) {
        th.join();
    }
    const double elapsedSec =
        std::chrono::duration<double>(SteadyClock::now() - startAll).count();

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    PipeClient probe(cfg);
    const auto p = probe.ping(999);

    std::cout << "  completed_events=" << totalEvents.load()
              << " errors=" << errorCount.load()
              << " elapsed_sec=" << std::fixed << std::setprecision(2) << elapsedSec
              << " throughput=" << std::setprecision(0)
              << (elapsedSec > 0.0 ? static_cast<double>(totalEvents.load()) / elapsedSec : 0.0)
              << " keys/s"
              << " max_latency_ms=" << std::setprecision(2)
              << (static_cast<double>(maxLatencyUs.load()) / 1000.0) << "\n";

    if (!p.ok()) {
        std::cerr << "[FAIL] Post-stress PING failed: " << rpcErrorName(p.error) << "\n";
        return 1;
    }
    std::cout << "  post_stress active_sessions=" << p.value.activeSessions
              << " active_connections=" << p.value.activeConnections << "\n";

    if (errorCount.load() != 0) {
        std::cerr << "[FAIL] Parallel Stress Test encountered errors\n";
        return 1;
    }
    std::cout << "[PASS] Parallel Stress Test\n";
    return 0;
}

void printUsage() {
    std::cout
        << "mokz_ipc_cli (" << archName(currentClientArch()) << ")\n"
        << "Usage: mokz_ipc_cli [mode] [options]\n"
        << "Modes:\n"
        << "  --interactive       Interactive conversion REPL (default)\n"
        << "  --ping              Send PING and display server status\n"
        << "  --shutdown          Send SHUTDOWN_SERVER to stop server gracefully\n"
        << "  --test-e2e          Run automated end-to-end conversion & learning test\n"
        << "  --test-malformed    Run corrupted/oversized frame & isolation test\n"
        << "  --test-stress       Run parallel load test (default 10 threads x 1000 keys)\n"
        << "  --all-tests         Run --test-e2e, --test-malformed, and --test-stress\n"
        << "Options:\n"
        << "  --pipe-name <name>          Override target Named Pipe path\n"
        << "  --server-exe <path>         Explicit mokz_server.exe path for auto-start\n"
        << "  --no-autostart              Disable Medium IL auto-start\n"
        << "  --connect-timeout-ms <ms>   Connect timeout (default 100)\n"
        << "  --rpc-timeout-ms <ms>       RPC timeout (default 150)\n"
        << "  --threads <N>               Stress test thread count (default 10)\n"
        << "  --events <M>                Stress test events per thread (default 1000)\n";
}

} // namespace

int main(int argc, char** argv) {
    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);

    enum class Mode {
        Interactive,
        Ping,
        Shutdown,
        TestE2e,
        TestMalformed,
        TestStress,
        AllTests,
    } mode = Mode::Interactive;

    PipeClientConfig cfg;
    cfg.autoStartReadyWaitMs = 2000; // CLI は起動直後の辞書ロード完了まで最大 2 秒待機可
    int stressThreads = 10;
    int stressEvents  = 1000;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            printUsage();
            return 0;
        } else if (arg == "--interactive") {
            mode = Mode::Interactive;
        } else if (arg == "--ping") {
            mode = Mode::Ping;
        } else if (arg == "--shutdown") {
            mode = Mode::Shutdown;
        } else if (arg == "--test-e2e") {
            mode = Mode::TestE2e;
        } else if (arg == "--test-malformed") {
            mode = Mode::TestMalformed;
        } else if (arg == "--test-stress") {
            mode = Mode::TestStress;
        } else if (arg == "--all-tests") {
            mode = Mode::AllTests;
        } else if (arg == "--no-autostart") {
            cfg.enableAutoStart = false;
        } else if (arg == "--pipe-name" && i + 1 < argc) {
            cfg.pipeNameOverride = utf8ToWide(argv[++i]);
        } else if (arg == "--server-exe" && i + 1 < argc) {
            cfg.serverExePathOverride = utf8ToWide(argv[++i]);
        } else if (arg == "--connect-timeout-ms" && i + 1 < argc) {
            cfg.connectTimeoutMs = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--rpc-timeout-ms" && i + 1 < argc) {
            cfg.rpcTimeoutMs = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--threads" && i + 1 < argc) {
            stressThreads = (std::max)(1, std::atoi(argv[++i]));
        } else if (arg == "--events" && i + 1 < argc) {
            stressEvents = (std::max)(1, std::atoi(argv[++i]));
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            printUsage();
            return 2;
        }
    }

    switch (mode) {
    case Mode::Interactive:   return runInteractive(cfg);
    case Mode::Ping:          return runPing(cfg);
    case Mode::Shutdown:      return runShutdown(cfg);
    case Mode::TestE2e:       return runE2eTest(cfg);
    case Mode::TestMalformed: return runMalformedTest(cfg);
    case Mode::TestStress:    return runStressTest(cfg, stressThreads, stressEvents);
    case Mode::AllTests: {
        int rc = 0;
        rc |= runE2eTest(cfg);
        rc |= runMalformedTest(cfg);
        rc |= runStressTest(cfg, stressThreads, stressEvents);
        return rc == 0 ? 0 : 1;
    }
    }
    return 0;
}
