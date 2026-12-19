#include "test_framework.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/ipc/binary_io.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/protocol.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/server/server_dispatcher.hpp"
#include "mokz/server/session_manager.hpp"
#include "mokz/server/structured_logger.hpp"
#include "mokz/tsf/key_translator.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace mokz::ipc;
using namespace mokz::server;

namespace {

template <class Req, class Resp>
bool dispatchTyped(ServerDispatcher& disp,
                   std::uint64_t connId,
                   MsgType reqType,
                   std::uint64_t reqId,
                   const Req& req,
                   Resp& outResp,
                   bool* outShutdown = nullptr) {
    BinaryWriter w(kMaxPayloadSize);
    if (!encode(w, req) || !w.ok()) return false;

    FrameHeader hdr;
    hdr.msgType     = static_cast<std::uint16_t>(reqType);
    hdr.flags       = kFlagNone;
    hdr.payloadSize = static_cast<std::uint32_t>(w.size());
    hdr.requestId   = reqId;

    bool shutdown = false;
    const auto respFrame = disp.handleMessage(connId, hdr, w.data(), shutdown);
    if (outShutdown) *outShutdown = shutdown;
    if (respFrame.size() < kFrameHeaderSize) return false;

    FrameHeader rh;
    if (decodeFrameHeader(respFrame.data(), respFrame.size(), rh) != HeaderError::None) return false;
    if (!rh.isResponse() || rh.requestId != reqId) return false;
    if (rh.type() != expectedResponseType(reqType)) return false;

    return decodePayload(respFrame.data() + kFrameHeaderSize, rh.payloadSize, outResp);
}

std::string joinPreedit(const SessionSnapshot& s) {
    std::string out;
    for (const auto& seg : s.preedit) out += seg.text;
    return out;
}

} // namespace

MOKZ_TEST(DispatcherLifecycleIsolationLimitsAndShutdown) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_server_session_basic";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        StructuredLogger logger;
        EXPECT_TRUE(logger.init(tmpDir / "logs" / "mokz_server.log", LogLevel::Debug, 1024));

        mokz::EngineRuntime runtime;
        runtime.initHistoryOnly(tmpDir / "user");

        SessionManagerConfig cfg;
        cfg.maxSessionsPerConnection = 64;
        cfg.idleTtl                  = std::chrono::seconds(10);

        SessionManager sessions(runtime, cfg);
        ServerDispatcher disp(runtime, sessions, &logger, true, 12345);

        VerifiedClientInfo medClient1{111, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidMedium};
        VerifiedClientInfo medClient2{222, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidMedium};
        disp.onConnectionOpened(1, medClient1);
        disp.onConnectionOpened(2, medClient2);

        // 1. PING / PONG
        PongResponse pong;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::Ping, 1, PingRequest{0xABCD}, pong));
        EXPECT_EQ(pong.token, 0xABCDu);
        EXPECT_EQ(pong.serverPid, 12345u);
        EXPECT_EQ(pong.serverFlags, static_cast<std::uint32_t>(kServerFlagHistoryPersistent));
        EXPECT_EQ(pong.activeSessions, 0u);

        // 2. CREATE_SESSION (64bit 非ゼロ乱数 ID)
        SessionStateResponse resp;
        CreateSessionRequest creq{111, ClientArch::X86, "test_client_x86"};
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, 2, creq, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        EXPECT_TRUE(resp.sessionId != 0);
        const std::uint64_t sid1 = resp.sessionId;

        // 3. 接続間セッション隔離（conn 2 は conn 1 の sid1 を操作できない）
        EXPECT_TRUE(dispatchTyped(disp, 2, MsgType::KeyEvent, 3,
                                  KeyEventRequest{sid1, KeyEvent{KeyCode::PrintableAscii, 0, 'a'}}, resp));
        EXPECT_EQ(resp.status, Status::UnknownSession);

        // 4. TEST_KEY_EVENT は状態を変更しない
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::TestKeyEvent, 4,
                                  KeyEventRequest{sid1, KeyEvent{KeyCode::PrintableAscii, 0, 'n'}}, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_FALSE(resp.snapshot.hasComposition);

        // 5. ローマ字入力 -> F7 カタカナ -> Enter 確定 -> 学習反映 -> SELECT_CANDIDATE
        for (char c : std::string("tesuto")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, 5,
                                      KeyEventRequest{sid1, KeyEvent{KeyCode::PrintableAscii, 0, static_cast<std::uint8_t>(c)}},
                                      resp));
            EXPECT_EQ(resp.status, Status::Ok);
            EXPECT_TRUE(resp.snapshot.consumed);
        }
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("てすと"));

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, 6,
                                  KeyEventRequest{sid1, KeyEvent{KeyCode::F7, 0, 0}}, resp));
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("テスト"));

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, 7,
                                  KeyEventRequest{sid1, KeyEvent{KeyCode::Enter, 0, 0}}, resp));
        EXPECT_EQ(resp.snapshot.committedText, std::string("テスト"));
        EXPECT_FALSE(resp.snapshot.hasComposition);

        // 再入力すると学習済み候補 "テスト" が出て SELECT_CANDIDATE(0) で確定できる
        for (char c : std::string("tesuto")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, 8,
                                      KeyEventRequest{sid1, KeyEvent{KeyCode::PrintableAscii, 0, static_cast<std::uint8_t>(c)}},
                                      resp));
        }
        EXPECT_TRUE(resp.snapshot.candidates.visible);
        EXPECT_FALSE(resp.snapshot.candidates.items.empty());
        EXPECT_EQ(resp.snapshot.candidates.items[0], std::string("テスト"));

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::SelectCandidate, 9,
                                  SelectCandidateRequest{sid1, 0}, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        EXPECT_EQ(resp.snapshot.committedText, std::string("テスト"));

        // 6. 接続あたり上限 64（既に 1 個作成済みなのであと 63 個成功、65 個目で SessionLimitExceeded）
        std::set<std::uint64_t> ids = {sid1};
        for (int i = 0; i < 63; ++i) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, 100 + static_cast<std::uint64_t>(i), creq, resp));
            EXPECT_EQ(resp.status, Status::Ok);
            EXPECT_TRUE(ids.insert(resp.sessionId).second);
        }
        EXPECT_EQ(sessions.activeSessionCount(), 64u);

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, 200, creq, resp));
        EXPECT_EQ(resp.status, Status::SessionLimitExceeded);

        // 7. パイプ切断時の即時セッション破棄
        disp.onConnectionClosed(1);
        EXPECT_EQ(sessions.activeSessionCount(), 0u);

        // 8. アイドル TTL 回収
        EXPECT_TRUE(dispatchTyped(disp, 2, MsgType::CreateSession, 201, creq, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        EXPECT_EQ(sessions.activeSessionCount(), 1u);
        const std::size_t reaped = sessions.reapIdleSessions(
            SessionManager::Clock::now() + std::chrono::seconds(20));
        EXPECT_EQ(reaped, static_cast<std::size_t>(1));
        EXPECT_EQ(sessions.activeSessionCount(), 0u);

        // 9. 不正ペイロード & 未知 msgType 耐性
        {
            FrameHeader badPayloadHdr;
            badPayloadHdr.msgType     = static_cast<std::uint16_t>(MsgType::KeyEvent);
            badPayloadHdr.payloadSize = 3;
            badPayloadHdr.requestId   = 300;
            bool shut = false;
            const auto rf = disp.handleMessage(2, badPayloadHdr, {1, 2, 3}, shut);
            EXPECT_FALSE(shut);
            SessionStateResponse errResp;
            EXPECT_TRUE(decodePayload(rf.data() + kFrameHeaderSize, rf.size() - kFrameHeaderSize, errResp));
            EXPECT_EQ(errResp.status, Status::MalformedRequest);
        }
        {
            FrameHeader unknownHdr;
            unknownHdr.msgType     = 0x7777;
            unknownHdr.payloadSize = 0;
            unknownHdr.requestId   = 301;
            bool shut = false;
            const auto rf = disp.handleMessage(2, unknownHdr, {}, shut);
            EXPECT_FALSE(shut);
            SessionStateResponse errResp;
            EXPECT_TRUE(decodePayload(rf.data() + kFrameHeaderSize, rf.size() - kFrameHeaderSize, errResp));
            EXPECT_EQ(errResp.status, Status::UnsupportedMessage);
        }

        // 10. SHUTDOWN_SERVER -> outRequestShutdown == true & 以降は ServerShuttingDown
        bool reqShutdown = false;
        EXPECT_TRUE(dispatchTyped(disp, 2, MsgType::ShutdownServer, 400, ShutdownServerRequest{}, resp, &reqShutdown));
        EXPECT_EQ(resp.status, Status::Ok);
        EXPECT_TRUE(reqShutdown);

        EXPECT_TRUE(dispatchTyped(disp, 2, MsgType::CreateSession, 401, creq, resp));
        EXPECT_EQ(resp.status, Status::ServerShuttingDown);

        // ログファイルが実際に書き出されていること
        EXPECT_TRUE(std::filesystem::exists(tmpDir / "logs" / "mokz_server.log", ec));
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(MultithreadedParallelServerDispatch) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_server_mt";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::EngineRuntime runtime;
        const auto dataDir = mokz::platform::defaultSystemDataDir();
        const bool hasModels = std::filesystem::exists(dataDir / "dict.bin", ec) &&
                               std::filesystem::exists(dataDir / "kenlm.binary", ec) &&
                               std::filesystem::exists(dataDir / "reranker.bin", ec);
        if (hasModels) {
            EXPECT_TRUE(runtime.init(dataDir, tmpDir));
        } else {
            runtime.initHistoryOnly(tmpDir);
        }

        SessionManager   sessions(runtime);
        ServerDispatcher disp(runtime, sessions, nullptr, true, 999);

        constexpr int kThreads = 10;
        constexpr int kRounds  = 20;
        std::atomic<int> failures{0};

        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t]() {
                const std::uint64_t connId = static_cast<std::uint64_t>(t + 1);
                disp.onConnectionOpened(connId);

                SessionStateResponse resp;
                CreateSessionRequest creq{static_cast<std::uint32_t>(1000 + t), ClientArch::X64, "mt_worker"};
                if (!dispatchTyped(disp, connId, MsgType::CreateSession, 1, creq, resp) ||
                    resp.status != Status::Ok || resp.sessionId == 0) {
                    failures.fetch_add(1);
                    disp.onConnectionClosed(connId);
                    return;
                }
                const std::uint64_t sid = resp.sessionId;
                std::uint64_t reqId = 2;

                for (int r = 0; r < kRounds; ++r) {
                    for (char c : std::string("kyouhaiitenki")) {
                        if (!dispatchTyped(disp, connId, MsgType::KeyEvent, reqId++,
                                           KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, 0, static_cast<std::uint8_t>(c)}},
                                           resp) ||
                            resp.status != Status::Ok) {
                            failures.fetch_add(1);
                        }
                    }
                    if (hasModels) {
                        if (!dispatchTyped(disp, connId, MsgType::KeyEvent, reqId++,
                                           KeyEventRequest{sid, KeyEvent{KeyCode::Space, 0, 0}}, resp) ||
                            resp.status != Status::Ok || resp.snapshot.mode != ImeMode::ConvertStage2) {
                            failures.fetch_add(1);
                        }
                        if (!dispatchTyped(disp, connId, MsgType::KeyEvent, reqId++,
                                           KeyEventRequest{sid, KeyEvent{KeyCode::Right, kModShift, 0}}, resp) ||
                            resp.status != Status::Ok) {
                            failures.fetch_add(1);
                        }
                    } else {
                        if (!dispatchTyped(disp, connId, MsgType::KeyEvent, reqId++,
                                           KeyEventRequest{sid, KeyEvent{KeyCode::F7, 0, 0}}, resp) ||
                            resp.status != Status::Ok) {
                            failures.fetch_add(1);
                        }
                    }
                    if (!dispatchTyped(disp, connId, MsgType::KeyEvent, reqId++,
                                       KeyEventRequest{sid, KeyEvent{KeyCode::Enter, 0, 0}}, resp) ||
                        resp.status != Status::Ok || resp.snapshot.committedText.empty()) {
                        failures.fetch_add(1);
                    }
                }

                disp.onConnectionClosed(connId);
            });
        }

        for (auto& th : workers) th.join();

        EXPECT_EQ(failures.load(), 0);
        EXPECT_EQ(sessions.activeSessionCount(), 0u);
        EXPECT_EQ(sessions.activeConnectionCount(), 0u);

        disp.flushHistoryNow();
    }
    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(CompositionPreservingImeModeToggleInServer) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_server_ime_toggle";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::EngineRuntime runtime;
        runtime.initHistoryOnly(tmpDir / "user");

        SessionManager sessions(runtime);
        ServerDispatcher disp(runtime, sessions);
        disp.onConnectionOpened(1);

        SessionStateResponse resp;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, 1,
                                  CreateSessionRequest{100, ClientArch::X64, "toggle_test"}, resp));
        const std::uint64_t sid = resp.sessionId;
        EXPECT_TRUE(resp.snapshot.imeOpen);

        std::uint64_t reqId = 2;
        // "nihon" -> "にほ" + 未確定 'n' を残して SetImeClose -> "ん" へフラッシュし未確定維持
        for (char c : std::string("nihon")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
        }
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_EQ(joinPreedit(resp.snapshot), "にほn");

        // かな -> 半角英数切替 (コンポジション維持・未確定 'n' フラッシュ)
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeClose}, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_EQ(joinPreedit(resp.snapshot), "にほん");
        EXPECT_EQ(resp.snapshot.charPos, 3u);

        // 半角英数中はローマ字変換なしで生 ASCII ("go") を挿入
        for (char c : std::string("go")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
            EXPECT_TRUE(resp.snapshot.consumed);
            EXPECT_FALSE(resp.snapshot.imeOpen);
        }
        EXPECT_EQ(joinPreedit(resp.snapshot), "にほんgo");
        EXPECT_EQ(resp.snapshot.charPos, 5u);

        // 再度かなモードへ復帰 (コンポジション維持) し、"no" を入力 -> "にほんgoの"
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeOpen}, resp));
        EXPECT_TRUE(resp.snapshot.imeOpen);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_EQ(joinPreedit(resp.snapshot), "にほんgo");

        for (char c : std::string("no")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
            EXPECT_TRUE(resp.snapshot.consumed);
        }
        EXPECT_EQ(joinPreedit(resp.snapshot), "にほんgoの");
        EXPECT_EQ(resp.snapshot.charPos, 6u);

        // Enter で全体を確定
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Enter, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_FALSE(resp.snapshot.hasComposition);
        EXPECT_EQ(resp.snapshot.committedText, "にほんgoの");

        // 変換状態（Space -> CONVERT_STAGE2）から SetImeClose で未確定保持のまま英数追記 -> Enter 確定
        for (char c : std::string("tesuto")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
        }
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_FALSE(resp.snapshot.candidates.visible);
        EXPECT_EQ(resp.snapshot.activeSegmentIndex, 0u);
        EXPECT_EQ(resp.snapshot.preeditCursorByte, static_cast<std::uint32_t>(joinPreedit(resp.snapshot).size()));

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeClose}, resp));
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_TRUE(resp.snapshot.committedText.empty());

        for (char c : std::string("v2!")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::TestKeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
            EXPECT_TRUE(resp.snapshot.consumed);
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
            EXPECT_TRUE(resp.snapshot.consumed);
        }
        EXPECT_EQ(joinPreedit(resp.snapshot), "てすとv2!");

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Enter, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.committedText, "てすとv2!");
        EXPECT_FALSE(resp.snapshot.hasComposition);

        // かなモードへ復帰し、予測選択（CONVERT_STAGE1）および文節変換（CONVERT_STAGE2）からの
        // 次文字入力による強制確定（committedText 送出＋新規 INPUTTING コンポジション開始）を検証
        runtime.history().recordCommit("あっしりあ", "アッシリア");
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeOpen}, resp));
        EXPECT_TRUE(resp.snapshot.imeOpen);

        for (char c : std::string("asshiria")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
        }
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Tab, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage1);
        EXPECT_EQ(joinPreedit(resp.snapshot), "アッシリア");

        // 確定せず 't' 入力 -> 「アッシリア」が committedText で確定し、新規プリエディット "t" から INPUTTING 開始
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, 't'}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_EQ(resp.snapshot.committedText, "アッシリア");
        EXPECT_EQ(resp.snapshot.mode, ImeMode::Inputting);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_EQ(joinPreedit(resp.snapshot), "t");
        EXPECT_EQ(resp.snapshot.charPos, 1u);
        EXPECT_EQ(resp.snapshot.preeditCursorByte, 1u);

        // 続けて "e" -> "て" -> Space (CONVERT_STAGE2) -> 'a' 入力で強制確定＋新規 "あ" 開始
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, 'e'}}, resp));
        EXPECT_EQ(joinPreedit(resp.snapshot), "て");
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, 'a'}}, resp));
        EXPECT_EQ(resp.snapshot.committedText, "て");
        EXPECT_EQ(resp.snapshot.mode, ImeMode::Inputting);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_EQ(joinPreedit(resp.snapshot), "あ");

        // Issue #4 回帰: 変換・予測選択中の BackSpace は表示文字列の末尾1文字を削除して即確定しコンポジションを終了する
        // (1) 1文字（「あ」）-> Space -> BackSpace -> 空文字確定でコンポジション終了
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::BackSpace, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_FALSE(resp.snapshot.hasComposition);
        EXPECT_TRUE(resp.snapshot.preedit.empty());

        // (2) 複数文字（「アッシリア」/ 読み "あっしりあ"）-> Space (β) -> BackSpace ->
        //     α へ戻してコンポジション全体末尾 1 文字を削除（「あっしり」、カーソル位置 4・全体末尾、確定せず未確定継続）
        for (char c : std::string("asshiria")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
        }
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_EQ(joinPreedit(resp.snapshot), "アッシリア");
        EXPECT_EQ(resp.snapshot.preeditCursorByte, static_cast<std::uint32_t>(joinPreedit(resp.snapshot).size()));

        // Issue #29: 状態 γ (1列リスト) で Right / Enter を押すと選択候補を反映してポップを閉じ β へ戻る（縦棒は全体末尾）
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.candidates.visible);
        EXPECT_EQ(resp.snapshot.activeSegmentIndex, 0u);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Right, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_FALSE(resp.snapshot.candidates.visible);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_EQ(resp.snapshot.activeSegmentIndex, 0u);
        EXPECT_EQ(resp.snapshot.preeditCursorByte, static_cast<std::uint32_t>(joinPreedit(resp.snapshot).size()));
        // 再度 γ に入り Enter で γ -> β 復帰を確認（Δ 確定しない）
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.candidates.visible);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Escape, kModNone, 0}}, resp));
        EXPECT_FALSE(resp.snapshot.candidates.visible);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        // Issue #28 / #39: 状態 β で BackSpace -> α へ戻らず専用状態 ε (SEGMENT_EDITING) へ遷移し
        // 選択中文節の末尾 1 文字を削除 ("アッシリ" / 4文字)。IPC v2 互換のため ConvertStage1 へ射影される。
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::BackSpace, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage1);
        EXPECT_FALSE(resp.snapshot.candidates.visible);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_EQ(joinPreedit(resp.snapshot).size(), resp.snapshot.preeditCursorByte);
        EXPECT_EQ(resp.snapshot.charPos, 4u);
        // 削除後に Space -> 残り文字列で再度イベント β（再変換・候補展開）が発火
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_TRUE(resp.snapshot.candidates.visible);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_EQ(resp.snapshot.preeditCursorByte, static_cast<std::uint32_t>(joinPreedit(resp.snapshot).size()));
        // Escape (γ->β) -> Escape (β->α) -> Escape (α->IDLE) でクリアして次テストへ
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Escape, kModNone, 0}}, resp));
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Escape, kModNone, 0}}, resp));
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Escape, kModNone, 0}}, resp));
        EXPECT_FALSE(resp.snapshot.hasComposition);

        // (3) 複数文字（「アッシリア」）-> Tab (CONVERT_STAGE1) -> BackSpace -> 「アッシリ」確定・コンポジション終了
        for (char c : std::string("asshiria")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
        }
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Tab, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage1);
        EXPECT_EQ(joinPreedit(resp.snapshot), "アッシリア");
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::BackSpace, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_EQ(resp.snapshot.committedText, "アッシリ");
        EXPECT_FALSE(resp.snapshot.hasComposition);
        EXPECT_TRUE(resp.snapshot.preedit.empty());

        // Issue #6 回帰: 半角/全角で OFF -> ON 往復したあとも未確定文字列が MokzSession へ復元され
        // そのまま Space 変換・Enter 確定できること
        for (char c : std::string("asshiria")) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
                                      resp));
        }
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeClose}, resp));
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_EQ(joinPreedit(resp.snapshot), "あっしりあ");

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeOpen}, resp));
        EXPECT_TRUE(resp.snapshot.imeOpen);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_EQ(joinPreedit(resp.snapshot), "あっしりあ");

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_EQ(joinPreedit(resp.snapshot), "アッシリア");

        // Issue #8 回帰: 変換中に Shift+大文字を入力しても直前文を確定せず未確定保持＋tempAsciiMode=true
        // かつ公開 imeOpen=false（「A」）となり、Enter 確定で imeOpen=true（「あ」）へ自動復帰すること
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModShift, 'A'}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_TRUE(resp.snapshot.tempAsciiMode);
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_EQ(joinPreedit(resp.snapshot), "アッシリアA");

        for (char c : std::string("BC!")) {
            const std::uint8_t mod = (c >= 'A' && c <= 'Z') ? kModShift : kModNone;
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, mod, static_cast<std::uint8_t>(c)}},
                                      resp));
            EXPECT_TRUE(resp.snapshot.tempAsciiMode);
            EXPECT_FALSE(resp.snapshot.imeOpen);
        }
        EXPECT_EQ(joinPreedit(resp.snapshot), "アッシリアABC!");

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Enter, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.committedText, "アッシリアABC!");
        EXPECT_FALSE(resp.snapshot.hasComposition);
        EXPECT_FALSE(resp.snapshot.tempAsciiMode);
        EXPECT_TRUE(resp.snapshot.imeOpen);

        disp.onConnectionClosed(1);
    }
    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(Issue8And9TsfTranslateToServerSessionUiWoFlow) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_server_tsf_uiwo";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::EngineRuntime runtime;
        runtime.initHistoryOnly(tmpDir);

        SessionManager   sessions(runtime);
        ServerDispatcher disp(runtime, sessions, nullptr, false, 12345);
        disp.onConnectionOpened(1);

        std::uint64_t        reqId = 1;
        SessionStateResponse resp;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{1001, ClientArch::X64, "notepad.exe"}, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        const std::uint64_t sid = resp.sessionId;

        mokz::tsf::LocalMirrorState mirror;
        mirror.imeOpen = true;

        auto sendTsfKey = [&](const mokz::tsf::RawKeyInput& testRaw,
                              const mokz::tsf::RawKeyInput& downRaw,
                              mokz::tsf::KeyDecision expectedDecision) {
            KeyEvent testIpcKey;
            const auto dTest = mokz::tsf::classifyKeyEvent(mirror, testRaw, testIpcKey);
            EXPECT_EQ(dTest, expectedDecision);
            if (dTest == mokz::tsf::KeyDecision::QueryServerTestKey) {
                EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::TestKeyEvent, reqId++,
                                          KeyEventRequest{sid, testIpcKey}, resp));
                EXPECT_EQ(resp.status, Status::Ok);
                EXPECT_TRUE(resp.snapshot.consumed);
            }

            const mokz::tsf::RawKeyInput merged = mokz::tsf::mergeTestedShiftIntoKeyDown(testRaw, downRaw);
            KeyEvent downIpcKey;
            const auto dDown = mokz::tsf::classifyKeyEvent(mirror, merged, downIpcKey);
            EXPECT_EQ(dDown, expectedDecision);
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, downIpcKey}, resp));
            EXPECT_EQ(resp.status, Status::Ok);
            EXPECT_TRUE(resp.snapshot.consumed);
            mirror.updateFromSnapshot(resp.snapshot);
        };

        // 1. 文頭で Shift+U（OnKeyDown 時に Shift が離されたレースも同時検証）
        sendTsfKey(mokz::tsf::RawKeyInput{'U', true, false, false, false, 'U', false, 0x16},
                   mokz::tsf::RawKeyInput{'U', false, false, false, false, 'u', false, 0x16},
                   mokz::tsf::KeyDecision::EatLocallyThenKey);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_TRUE(resp.snapshot.tempAsciiMode);
        EXPECT_FALSE(resp.snapshot.imeOpen);     // 公開 IME 状態が英数（「A」）へ遷移
        EXPECT_FALSE(mirror.effectiveImeOpen()); // タスクバー表示も英数「A」
        EXPECT_EQ(joinPreedit(resp.snapshot), "U");

        // 2. 続けて Shift+I（ToUnicodeEx が 0 を返した場合でも 'I' として伝達）
        sendTsfKey(mokz::tsf::RawKeyInput{'I', true, false, false, false, 0, false, 0x17},
                   mokz::tsf::RawKeyInput{'I', true, false, false, false, 0, false, 0x17},
                   mokz::tsf::KeyDecision::QueryServerTestKey);
        EXPECT_TRUE(resp.snapshot.tempAsciiMode);
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_EQ(joinPreedit(resp.snapshot), "UI");

        // 3. 後続の助詞 "wo" で日本語入力へ自動復帰 ("UIを", imeOpen=true / 「あ」)
        sendTsfKey(mokz::tsf::RawKeyInput{'W', false, false, false, false, 'w', false, 0x11},
                   mokz::tsf::RawKeyInput{'W', false, false, false, false, 'w', false, 0x11},
                   mokz::tsf::KeyDecision::QueryServerTestKey);
        EXPECT_TRUE(resp.snapshot.tempAsciiMode);
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_EQ(joinPreedit(resp.snapshot), "UIw");

        sendTsfKey(mokz::tsf::RawKeyInput{'O', false, false, false, false, 'o', false, 0x18},
                   mokz::tsf::RawKeyInput{'O', false, false, false, false, 'o', false, 0x18},
                   mokz::tsf::KeyDecision::QueryServerTestKey);
        EXPECT_FALSE(resp.snapshot.tempAsciiMode);
        EXPECT_TRUE(resp.snapshot.imeOpen);     // 公開 IME 状態が日本語（「あ」）へ自動復帰
        EXPECT_TRUE(mirror.effectiveImeOpen()); // タスクバー表示も日本語「あ」へ自動復帰
        EXPECT_EQ(joinPreedit(resp.snapshot), "UIを");

        // 4. 後続のローマ字入力 ("tsukuru") がそのまま日本語入力されること
        for (char c : std::string("tsukuru")) {
            const std::uint16_t vk = static_cast<std::uint16_t>(c - 'a' + 'A');
            const mokz::tsf::RawKeyInput raw{vk, false, false, false, false, static_cast<std::uint32_t>(c), false, 0};
            sendTsfKey(raw, raw, mokz::tsf::KeyDecision::QueryServerTestKey);
            EXPECT_FALSE(resp.snapshot.tempAsciiMode);
            EXPECT_TRUE(resp.snapshot.imeOpen);
        }
        EXPECT_EQ(joinPreedit(resp.snapshot), "UIをつくる");

        // Enter 確定
        sendTsfKey(mokz::tsf::RawKeyInput{mokz::tsf::kVkReturn, false, false, false, false, 0, false, 0},
                   mokz::tsf::RawKeyInput{mokz::tsf::kVkReturn, false, false, false, false, 0, false, 0},
                   mokz::tsf::KeyDecision::QueryServerTestKey);
        EXPECT_EQ(resp.snapshot.committedText, "UIをつくる");
        EXPECT_TRUE(resp.snapshot.imeOpen);

        // 5. Issue #24: 一時英数状態 α で Space を押しても半角スペース確定にせず α -> β (ConvertStage2) へ遷移し
        //    tempAsciiMode 解除＋公開 imeOpen=true（「あ」）へ復帰、Enter で "UI" 確定すること
        sendTsfKey(mokz::tsf::RawKeyInput{'U', true, false, false, false, 'U', false, 0x16},
                   mokz::tsf::RawKeyInput{'U', true, false, false, false, 'U', false, 0x16},
                   mokz::tsf::KeyDecision::EatLocallyThenKey);
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_FALSE(mirror.effectiveImeOpen());

        sendTsfKey(mokz::tsf::RawKeyInput{'I', true, false, false, false, 'I', false, 0x17},
                   mokz::tsf::RawKeyInput{'I', true, false, false, false, 'I', false, 0x17},
                   mokz::tsf::KeyDecision::QueryServerTestKey);
        EXPECT_FALSE(resp.snapshot.imeOpen);

        sendTsfKey(mokz::tsf::RawKeyInput{mokz::tsf::kVkSpace, false, false, false, false, ' ', false, 0},
                   mokz::tsf::RawKeyInput{mokz::tsf::kVkSpace, false, false, false, false, ' ', false, 0},
                   mokz::tsf::KeyDecision::QueryServerTestKey);
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_FALSE(resp.snapshot.tempAsciiMode);
        EXPECT_TRUE(resp.snapshot.imeOpen);
        EXPECT_TRUE(mirror.effectiveImeOpen());
        EXPECT_EQ(joinPreedit(resp.snapshot), "UI");

        sendTsfKey(mokz::tsf::RawKeyInput{mokz::tsf::kVkReturn, false, false, false, false, 0, false, 0},
                   mokz::tsf::RawKeyInput{mokz::tsf::kVkReturn, false, false, false, false, 0, false, 0},
                   mokz::tsf::KeyDecision::QueryServerTestKey);
        EXPECT_EQ(resp.snapshot.committedText, "UI");
        EXPECT_FALSE(resp.snapshot.hasComposition);
        EXPECT_FALSE(resp.snapshot.tempAsciiMode);
        EXPECT_TRUE(resp.snapshot.imeOpen);
        EXPECT_TRUE(mirror.effectiveImeOpen());

        // 6. 半角/全角による手動 OFF (SetImeClose) は Enter / Space で勝手に「あ」へ戻らないこと
        //    かつ Issue #23: Direct（英数）モードでは IDLE の Space / Shift+Space を非消費でアプリへ透過し半角スペースを維持、
        //    JSIME（日本語 ON）モード IDLE では単体 Space -> 全角 U+3000 / Shift+Space -> 半角 U+0020 を確定出力すること
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeClose}, resp));
        EXPECT_FALSE(resp.snapshot.imeOpen);
        mirror.imeOpen = false;
        {
            KeyEvent dummyKey;
            EXPECT_EQ(mokz::tsf::classifyKeyEvent(
                          mirror, mokz::tsf::RawKeyInput{mokz::tsf::kVkSpace, false, false, false, false, ' ', false, 0},
                          dummyKey),
                      mokz::tsf::KeyDecision::PassThrough);
            EXPECT_EQ(mokz::tsf::classifyKeyEvent(
                          mirror, mokz::tsf::RawKeyInput{mokz::tsf::kVkSpace, true, false, false, false, ' ', false, 0},
                          dummyKey),
                      mokz::tsf::KeyDecision::PassThrough);
        }
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Enter, kModNone, 0}}, resp));
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_FALSE(resp.snapshot.consumed);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_FALSE(resp.snapshot.consumed);
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModShift, 0}}, resp));
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_FALSE(resp.snapshot.consumed);
        EXPECT_TRUE(resp.snapshot.committedText.empty());

        // 日本語モード（JSIME）へ復帰し IDLE 単体 Space -> 全角 U+3000、Shift+Space -> 半角 U+0020
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeOpen}, resp));
        EXPECT_TRUE(resp.snapshot.imeOpen);
        mirror.imeOpen = true;
        sendTsfKey(mokz::tsf::RawKeyInput{mokz::tsf::kVkSpace, false, false, false, false, ' ', false, 0x39},
                   mokz::tsf::RawKeyInput{mokz::tsf::kVkSpace, false, false, false, false, ' ', false, 0x39},
                   mokz::tsf::KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(resp.snapshot.committedText, std::string("\xE3\x80\x80"));
        EXPECT_FALSE(resp.snapshot.hasComposition);
        EXPECT_TRUE(resp.snapshot.imeOpen);

        sendTsfKey(mokz::tsf::RawKeyInput{mokz::tsf::kVkSpace, true, false, false, false, ' ', false, 0x39},
                   mokz::tsf::RawKeyInput{mokz::tsf::kVkSpace, true, false, false, false, ' ', false, 0x39},
                   mokz::tsf::KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(resp.snapshot.committedText, std::string(" "));
        EXPECT_FALSE(resp.snapshot.hasComposition);
        EXPECT_TRUE(resp.snapshot.imeOpen);

        disp.onConnectionClosed(1);
    }
    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(I2ShutdownServerPrivilegeRestrictionAndActiveSessionTracking) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_server_i2_shutdown";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::EngineRuntime runtime;
        runtime.initHistoryOnly(tmpDir / "user");

        SessionManager   sessions(runtime);
        ServerDispatcher disp(runtime, sessions, nullptr, false, 54321);

        const VerifiedClientInfo acLow{1001, 1, "S-1-5-21-1-2-3-1001", true, kIntegrityRidLow};
        const VerifiedClientInfo acMed{1002, 1, "S-1-5-21-1-2-3-1001", true, kIntegrityRidMedium};
        const VerifiedClientInfo lowNonAc{1003, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidLow};
        const VerifiedClientInfo untrusted{1004, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidUntrusted};
        const VerifiedClientInfo medClient{1005, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidMedium};

        disp.onConnectionOpened(10, acLow);
        disp.onConnectionOpened(11, acMed);
        disp.onConnectionOpened(12, lowNonAc);
        disp.onConnectionOpened(13, untrusted);
        disp.onConnectionOpened(14); // 既定引数（未特権＝フェイルクローズ）
        disp.onConnectionOpened(15, medClient);

        std::uint64_t reqId = 1;

        // 未特権・AppContainer・未登録接続からの ShutdownServer はすべて PermissionDenied で拒否され、サーバーは終了しない
        const std::uint64_t deniedConns[] = {10, 11, 12, 13, 14, 999 /* unregistered */};
        for (std::uint64_t cid : deniedConns) {
            SessionStateResponse resp;
            bool                 reqShutdown = true;
            EXPECT_TRUE(dispatchTyped(disp, cid, MsgType::ShutdownServer, reqId++,
                                      ShutdownServerRequest{}, resp, &reqShutdown));
            EXPECT_EQ(resp.status, Status::PermissionDenied);
            EXPECT_FALSE(reqShutdown);
            EXPECT_FALSE(disp.isShuttingDown());
        }

        // 拒否後もサーバーは正常稼働し、AppContainer 接続でも通常の入力セッションは利用可能
        PongResponse pong;
        EXPECT_TRUE(dispatchTyped(disp, 10, MsgType::Ping, reqId++, PingRequest{0x55AA}, pong));
        EXPECT_EQ(pong.token, 0x55AAu);

        EXPECT_FALSE(disp.hasActiveSession(10));
        SessionStateResponse createResp;
        EXPECT_TRUE(dispatchTyped(disp, 10, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{1001, ClientArch::X64, "notepad.exe"}, createResp));
        EXPECT_EQ(createResp.status, Status::Ok);
        EXPECT_TRUE(createResp.sessionId != 0);
        EXPECT_TRUE(disp.hasActiveSession(10));

        SessionStateResponse destroyResp;
        EXPECT_TRUE(dispatchTyped(disp, 10, MsgType::DestroySession, reqId++,
                                  DestroySessionRequest{createResp.sessionId}, destroyResp));
        EXPECT_EQ(destroyResp.status, Status::Ok);
        EXPECT_FALSE(disp.hasActiveSession(10));

        // 切断された接続の権限情報は確実に削除される（再利用されない）
        disp.onConnectionClosed(15);
        {
            SessionStateResponse resp;
            bool                 reqShutdown = true;
            EXPECT_TRUE(dispatchTyped(disp, 15, MsgType::ShutdownServer, reqId++,
                                      ShutdownServerRequest{}, resp, &reqShutdown));
            EXPECT_EQ(resp.status, Status::PermissionDenied);
            EXPECT_FALSE(reqShutdown);
            EXPECT_FALSE(disp.isShuttingDown());
        }

        // 非 AppContainer かつ Medium IL 接続からの ShutdownServer は許可される
        disp.onConnectionOpened(16, medClient);
        {
            SessionStateResponse resp;
            bool                 reqShutdown = false;
            EXPECT_TRUE(dispatchTyped(disp, 16, MsgType::ShutdownServer, reqId++,
                                      ShutdownServerRequest{}, resp, &reqShutdown));
            EXPECT_EQ(resp.status, Status::Ok);
            EXPECT_TRUE(reqShutdown);
            EXPECT_TRUE(disp.isShuttingDown());
        }
    }

    // 非 AppContainer かつ High IL 接続からの ShutdownServer も許可される
    {
        mokz::EngineRuntime runtime;
        runtime.initHistoryOnly(tmpDir / "user2");
        SessionManager   sessions(runtime);
        ServerDispatcher disp(runtime, sessions, nullptr, false, 54322);

        const VerifiedClientInfo highClient{2001, 1, "S-1-5-21-1-2-3-1001", false, kIntegrityRidHigh};
        disp.onConnectionOpened(20, highClient);
        SessionStateResponse resp;
        bool                 reqShutdown = false;
        EXPECT_TRUE(dispatchTyped(disp, 20, MsgType::ShutdownServer, 1,
                                  ShutdownServerRequest{}, resp, &reqShutdown));
        EXPECT_EQ(resp.status, Status::Ok);
        EXPECT_TRUE(reqShutdown);
        EXPECT_TRUE(disp.isShuttingDown());
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(I4PausedPreeditUpperBoundProtection) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_server_i4_paused_cap";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::EngineRuntime runtime;
        runtime.initHistoryOnly(tmpDir / "user");
        SessionManager   sessions(runtime);
        ServerDispatcher disp(runtime, sessions, nullptr, false, 54325);

        std::uint64_t reqId = 1;
        SessionStateResponse resp;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{1001, ClientArch::X64, "notepad.exe"}, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        const std::uint64_t sid = resp.sessionId;

        // "a" ("あ") 入力後に IME OFF へ切替え、pausedPreedit モードへ移行
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, 'a'}}, resp));
        EXPECT_EQ(joinPreedit(resp.snapshot), "あ");
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sid, CommitActionKind::SetImeClose}, resp));
        EXPECT_FALSE(resp.snapshot.imeOpen);
        EXPECT_EQ(joinPreedit(resp.snapshot), "あ");

        // pausedPreedit へ上限超過する大量 ASCII 文字を入力しても上限内に収まること
        for (size_t i = 0; i < mokz::kMaxPausedPreeditChars + 200u; ++i) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, 'x'}}, resp));
            EXPECT_EQ(resp.status, Status::Ok);
            EXPECT_TRUE(resp.snapshot.consumed);
        }
        const std::string capped = joinPreedit(resp.snapshot);
        EXPECT_TRUE(capped.size() <= mokz::kMaxPausedPreeditBytes);
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(capped), mokz::kMaxPausedPreeditChars);
        EXPECT_TRUE(mokz::KanaUtils::isValidUtf8(capped));

        // 上限到達後も BackSpace と Enter 確定が正常に動作すること
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::BackSpace, kModNone, 0}}, resp));
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(joinPreedit(resp.snapshot)), mokz::kMaxPausedPreeditChars - 1u);

        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Enter, kModNone, 0}}, resp));
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_EQ(mokz::KanaUtils::countUtf8Chars(resp.snapshot.committedText), mokz::kMaxPausedPreeditChars - 1u);
        EXPECT_FALSE(resp.snapshot.hasComposition);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(Batch6AServerIpcSingleKanjiExpandedAndShiftFnNoFalseGrid) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_server_batch6a";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::EngineRuntime runtime;
        runtime.initHistoryOnly(tmpDir / "user");

        SessionManager   sessions(runtime);
        ServerDispatcher disp(runtime, sessions, nullptr, false, 7777);
        disp.onConnectionOpened(1);

        std::uint64_t        reqId = 1;
        SessionStateResponse resp;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{1001, ClientArch::X64, "notepad.exe"}, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        const std::uint64_t sid = resp.sessionId;

        mokz::tsf::LocalMirrorState mirror;
        mirror.imeOpen = true;

        auto sendKey = [&](KeyEvent ev) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, ev}, resp));
            EXPECT_EQ(resp.status, Status::Ok);
            EXPECT_TRUE(resp.snapshot.consumed);
            mirror.updateFromSnapshot(resp.snapshot);
        };

        // 1. "a" ("あ") -> Space (β) -> Space (γ):
        //    候補末尾に型付き CandidateKind::ExpandSingleKanji が乗っており、singleKanjiExpanded == false
        sendKey(KeyEvent{KeyCode::PrintableAscii, kModNone, 'a'});
        sendKey(KeyEvent{KeyCode::Space, kModNone, 0});
        sendKey(KeyEvent{KeyCode::Space, kModNone, 0});
        EXPECT_TRUE(resp.snapshot.candidates.visible);
        EXPECT_FALSE(resp.snapshot.singleKanjiExpanded);
        EXPECT_FALSE(mirror.singleKanjiExpanded);
        EXPECT_EQ(resp.snapshot.candidates.itemKinds.size(), resp.snapshot.candidates.items.size());

        int triggerIdx = -1;
        for (std::size_t i = 0; i < resp.snapshot.candidates.itemKinds.size(); ++i) {
            if (resp.snapshot.candidates.itemKinds[i] == CandidateKind::ExpandSingleKanji) {
                triggerIdx = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(triggerIdx >= 0);

        // 2. 「単漢字...」表示後に F7 を押しても singleKanjiExpanded == false のままで誤グリッド化しないこと
        sendKey(KeyEvent{KeyCode::F7, kModNone, 0});
        EXPECT_FALSE(resp.snapshot.singleKanjiExpanded);
        EXPECT_FALSE(mirror.singleKanjiExpanded);

        // 3. ExpandSingleKanji を選択 -> IPC v2 で singleKanjiExpanded == true が明示伝達され、
        //    TSF 4x9 グリッドの Right (+9 列移動) が動作すること
        //    直前に F7 で先頭に 1 件挿入されているため最新スナップショットから型付きインデックスを再取得
        int triggerAfterF7 = -1;
        for (std::size_t i = 0; i < resp.snapshot.candidates.itemKinds.size(); ++i) {
            if (resp.snapshot.candidates.itemKinds[i] == CandidateKind::ExpandSingleKanji) {
                triggerAfterF7 = static_cast<int>(i);
                break;
            }
        }
        EXPECT_TRUE(triggerAfterF7 >= 0);
        if (triggerAfterF7 >= 0) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::SelectCandidate, reqId++,
                                      SelectCandidateRequest{sid, static_cast<std::uint32_t>(triggerAfterF7)}, resp));
            EXPECT_EQ(resp.status, Status::Ok);
            mirror.updateFromSnapshot(resp.snapshot);
            EXPECT_TRUE(resp.snapshot.singleKanjiExpanded);
            EXPECT_TRUE(mirror.singleKanjiExpanded);
            EXPECT_TRUE(resp.snapshot.candidates.items.size() >= 10u);

            // Windows Server は windowsTsfGrid() を注入しているため Right で +9 列移動する
            sendKey(KeyEvent{KeyCode::Right, kModNone, 0});
            EXPECT_TRUE(resp.snapshot.candidates.visible);
            EXPECT_TRUE(resp.snapshot.singleKanjiExpanded);
            EXPECT_TRUE(mirror.singleKanjiExpanded);
            EXPECT_EQ(resp.snapshot.candidates.selectedIndex, 9u);

            // F7 押下で単漢字展開フラグが解除され、IPC 経由で TSF ミラーも即 false に同期されること
            sendKey(KeyEvent{KeyCode::F7, kModNone, 0});
            EXPECT_FALSE(resp.snapshot.singleKanjiExpanded);
            EXPECT_FALSE(mirror.singleKanjiExpanded);
        }

        // 4. 複数文字 ("ai" = "あい") で「単漢字...」表示後に Shift+Left で文節伸縮しても
        //    singleKanjiExpanded == false を維持し誤グリッド化しないこと
        sendKey(KeyEvent{KeyCode::Escape, kModNone, 0});
        sendKey(KeyEvent{KeyCode::Escape, kModNone, 0});
        sendKey(KeyEvent{KeyCode::Escape, kModNone, 0});
        sendKey(KeyEvent{KeyCode::PrintableAscii, kModNone, 'a'});
        sendKey(KeyEvent{KeyCode::PrintableAscii, kModNone, 'i'});
        sendKey(KeyEvent{KeyCode::Space, kModNone, 0});
        sendKey(KeyEvent{KeyCode::Space, kModNone, 0});
        EXPECT_TRUE(resp.snapshot.candidates.visible);
        EXPECT_FALSE(resp.snapshot.singleKanjiExpanded);
        EXPECT_FALSE(mirror.singleKanjiExpanded);

        sendKey(KeyEvent{KeyCode::Left, kModShift, 0});
        EXPECT_FALSE(resp.snapshot.singleKanjiExpanded);
        EXPECT_FALSE(mirror.singleKanjiExpanded);

        disp.onConnectionClosed(1);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST(Batch6BPurgeKeyEventUnifiedParity) {
    // Batch 6B: MokzSession::isPurgeKeyEvent の共通判定検証
    // Shift+Delete / Shift+BackSpace / Ctrl+D(d) のみをパージ対象とし、単体 Delete / BackSpace / d は非対象
    EXPECT_TRUE(mokz::MokzSession::isPurgeKeyEvent(
        mokz::KeyEvent{mokz::KeyCode::Delete, mokz::KeyMod_Shift, 0}));
    EXPECT_TRUE(mokz::MokzSession::isPurgeKeyEvent(
        mokz::KeyEvent{mokz::KeyCode::BackSpace, mokz::KeyMod_Shift, 0}));
    EXPECT_TRUE(mokz::MokzSession::isPurgeKeyEvent(
        mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_Ctrl, 'd'}));
    EXPECT_TRUE(mokz::MokzSession::isPurgeKeyEvent(
        mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_Ctrl, 'D'}));

    EXPECT_FALSE(mokz::MokzSession::isPurgeKeyEvent(
        mokz::KeyEvent{mokz::KeyCode::Delete, mokz::KeyMod_None, 0}));
    EXPECT_FALSE(mokz::MokzSession::isPurgeKeyEvent(
        mokz::KeyEvent{mokz::KeyCode::BackSpace, mokz::KeyMod_None, 0}));
    EXPECT_FALSE(mokz::MokzSession::isPurgeKeyEvent(
        mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_None, 'd'}));
    EXPECT_FALSE(mokz::MokzSession::isPurgeKeyEvent(
        mokz::KeyEvent{mokz::KeyCode::PrintableAscii, mokz::KeyMod_Ctrl, 'c'}));
}

MOKZ_TEST(Batch8ServerIpcSegmentEditingProjectionAndCaretRoundTrip) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "mokz_test_batch8_ipc_eps";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    {
        mokz::EngineRuntime runtime;
        runtime.initHistoryOnly(tmpDir / "user");
        runtime.history().recordCommit("とうきょうと", "東京都");
        runtime.history().recordCommit("えき", "駅");

        SessionManager   sessions(runtime);
        ServerDispatcher disp(runtime, sessions, nullptr, false, 7788);
        disp.onConnectionOpened(1);

        std::uint64_t        reqId = 1;
        SessionStateResponse resp;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{1001, ClientArch::X64, "notepad.exe"}, resp));
        EXPECT_EQ(resp.status, Status::Ok);
        const std::uint64_t sid = resp.sessionId;

        mokz::tsf::LocalMirrorState mirror;
        mirror.imeOpen = true;
        auto sendKey = [&](KeyEvent ev) {
            EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                      KeyEventRequest{sid, ev}, resp));
            EXPECT_EQ(resp.status, Status::Ok);
            mirror.updateFromSnapshot(resp.snapshot);
        };

        // "toukyouto" -> Space -> β ("東京都", ConvertStage2, 縦棒キャレットは末尾 UTF-16=3)
        for (char c : std::string("toukyouto")) {
            sendKey(KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)});
        }
        sendKey(KeyEvent{KeyCode::Space, kModNone, 0});
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("東京都"));
        EXPECT_EQ(mokz::tsf::computePreeditCaretUtf16Offset(resp.snapshot), 3u);

        // BS -> ε (IPC v2 互換のため ConvertStage1 へ射影、"東京"、縦棒キャレット UTF-16=2)
        sendKey(KeyEvent{KeyCode::BackSpace, kModNone, 0});
        EXPECT_TRUE(resp.snapshot.consumed);
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage1);
        EXPECT_FALSE(resp.snapshot.candidates.visible);
        EXPECT_FALSE(resp.snapshot.singleKanjiExpanded);
        EXPECT_EQ(resp.snapshot.preedit[0].text, std::string("東京"));
        EXPECT_EQ(resp.snapshot.preedit[0].style, PreeditStyle::Highlight);
        EXPECT_EQ(resp.snapshot.charPos, 2u);
        EXPECT_EQ(mokz::tsf::computePreeditCaretUtf16Offset(resp.snapshot), 2u);

        // Left -> 文節内キャレット移動 (UTF-16=1) が TSF キャレット計算へそのまま反映されること
        sendKey(KeyEvent{KeyCode::Left, kModNone, 0});
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage1);
        EXPECT_EQ(resp.snapshot.charPos, 1u);
        EXPECT_EQ(mokz::tsf::computePreeditCaretUtf16Offset(resp.snapshot), 1u);

        // Right -> 末尾へ戻り "eki" 追記 ("東京えき", 自動確定せず ε 維持)
        sendKey(KeyEvent{KeyCode::Right, kModNone, 0});
        for (char c : std::string("eki")) {
            sendKey(KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)});
        }
        EXPECT_TRUE(resp.snapshot.committedText.empty());
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage1);
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("東京えき"));
        EXPECT_EQ(mokz::tsf::computePreeditCaretUtf16Offset(resp.snapshot), 4u);

        // Space -> 再変換 (ε -> γ: ["東京", "駅"], ConvertStage2, 候補窓表示, active=1)
        sendKey(KeyEvent{KeyCode::Space, kModNone, 0});
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_TRUE(resp.snapshot.candidates.visible);
        EXPECT_EQ(resp.snapshot.preedit.size(), size_t{2});
        EXPECT_EQ(resp.snapshot.preedit[0].text, std::string("東京"));
        EXPECT_EQ(resp.snapshot.preedit[1].text, std::string("駅"));
        EXPECT_EQ(resp.snapshot.activeSegmentIndex, 1u);

        // 再度 BS (ε) -> Esc で削除直前の γ (["東京", "駅"], 候補窓表示) へ完全ロールバック
        sendKey(KeyEvent{KeyCode::BackSpace, kModNone, 0});
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage1);
        EXPECT_FALSE(resp.snapshot.candidates.visible);
        sendKey(KeyEvent{KeyCode::Escape, kModNone, 0});
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_TRUE(resp.snapshot.candidates.visible);
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("東京駅"));

        disp.onConnectionClosed(1);
    }

    std::filesystem::remove_all(tmpDir, ec);
}

MOKZ_TEST_MAIN()
