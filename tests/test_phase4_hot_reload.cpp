#include "test_framework.hpp"

#include "mokz/config/mokz_config.hpp"
#include "mokz/engine_runtime.hpp"
#include "mokz/ipc/binary_io.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/protocol.hpp"
#include "mokz/server/server_dispatcher.hpp"
#include "mokz/server/session_manager.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

namespace fs = std::filesystem;
using namespace mokz::ipc;
using namespace mokz::server;

namespace {

template <class Req, class Resp>
bool dispatchTyped(ServerDispatcher& disp,
                   std::uint64_t connId,
                   MsgType reqType,
                   std::uint64_t reqId,
                   const Req& req,
                   Resp& outResp) {
    BinaryWriter w(kMaxPayloadSize);
    if (!encode(w, req) || !w.ok()) return false;

    FrameHeader hdr;
    hdr.msgType     = static_cast<std::uint16_t>(reqType);
    hdr.flags       = kFlagNone;
    hdr.payloadSize = static_cast<std::uint32_t>(w.size());
    hdr.requestId   = reqId;

    bool shutdown = false;
    const auto respFrame = disp.handleMessage(connId, hdr, w.data(), shutdown);
    if (respFrame.size() < kFrameHeaderSize) return false;

    FrameHeader rh;
    if (decodeFrameHeader(respFrame.data(), respFrame.size(), rh) != HeaderError::None) return false;
    if (!rh.isResponse() || rh.requestId != reqId) return false;
    if (rh.type() != expectedResponseType(reqType)) return false;

    return decodePayload(respFrame.data() + kFrameHeaderSize, rh.payloadSize, outResp);
}

void writeFileAndBumpMtime(const fs::path& path,
                           std::string_view content,
                           int bumpSeconds) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    const auto newTime = fs::file_time_type::clock::now() + std::chrono::seconds(bumpSeconds);
    fs::last_write_time(path, newTime, ec);
}

void typeAscii(ServerDispatcher& disp,
               std::uint64_t connId,
               std::uint64_t sid,
               std::uint64_t& reqId,
               std::string_view text,
               SessionStateResponse& resp) {
    for (char c : text) {
        EXPECT_TRUE(dispatchTyped(
            disp, connId, MsgType::KeyEvent, reqId++,
            KeyEventRequest{sid, KeyEvent{KeyCode::PrintableAscii, kModNone, static_cast<std::uint8_t>(c)}},
            resp));
        EXPECT_EQ(resp.status, Status::Ok);
    }
}

std::string joinPreedit(const SessionSnapshot& s) {
    std::string out;
    for (const auto& seg : s.preedit) out += seg.text;
    return out;
}

} // namespace

MOKZ_TEST(Phase4StartupConfigLoadMissingNoCreateAndDisabledIsolation) {
    const fs::path tmpDir  = fs::temp_directory_path() / "mokz_test_p4_startup";
    const fs::path userDir = tmpDir / "user";
    const fs::path cfgPath = tmpDir / "config.ini";
    const fs::path tsvPath = userDir / "user_dict.tsv";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(userDir, ec);

    // 1. config.ini / user_dict.tsv 未配置時の明示ロード:
    //    自動作成せず、既定値 (mozc / user_dict=true / learning=true) へフォールバックする
    {
        auto rt = std::make_unique<mokz::EngineRuntime>();
        const auto cfgWarnings = rt->loadAndApplyConfigFile(cfgPath);
        rt->initHistoryOnly(userDir);
        std::vector<std::string> udWarnings;
        if (rt->userDictEnabled()) {
            udWarnings = rt->loadUserDictFile(tsvPath);
        }

        EXPECT_TRUE(cfgWarnings.empty());
        EXPECT_TRUE(udWarnings.empty());
        EXPECT_FALSE(fs::exists(cfgPath, ec));
        EXPECT_EQ(rt->config().profile, mokz::KeymapProfile::Mozc);
        EXPECT_TRUE(rt->userDictEnabled());
        EXPECT_TRUE(rt->learningEnabled());
        EXPECT_FALSE(rt->config().commitOnSegmentMove);
        EXPECT_EQ(rt->formatConfigSummary(), std::string("profile=mozc user_dict=true learning=true"));

        SessionManager sessions(*rt);
        ServerDispatcher disp(*rt, sessions);
        disp.onConnectionOpened(1);

        SessionStateResponse resp;
        std::uint64_t reqId = 1;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{100, ClientArch::X64, "p4_default"}, resp));
        const std::uint64_t sid = resp.sessionId;
        typeAscii(disp, 1, sid, reqId, "tesuto", resp);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        // mozc 既定なので BS in β は ε ではなく α (Inputting) へ戻る
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sid, KeyEvent{KeyCode::BackSpace, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::Inputting);
        disp.onConnectionClosed(1);
    }

    // 2. 既存の履歴・user_dict.tsv がある状態で profile=msime / user_dict=false / learning=false 起動
    {
        mokz::HistoryManager seed;
        seed.initFromDirectory(userDir);
        seed.recordCommit("がくしゅう", "事前学習語");
        seed.save();
    }
    writeFileAndBumpMtime(tsvPath, "もくず\t藻屑辞書\t名詞\n", 1);
    writeFileAndBumpMtime(
        cfgPath,
        "profile = msime\n"
        "user_dict = false\n"
        "learning = false\n"
        "commit_on_segment_move = true\n",
        1);

    {
        auto rt = std::make_unique<mokz::EngineRuntime>();
        const auto cfgWarnings = rt->loadAndApplyConfigFile(cfgPath);
        rt->initHistoryOnly(userDir);
        if (rt->userDictEnabled()) {
            (void)rt->loadUserDictFile(tsvPath);
        }

        EXPECT_TRUE(cfgWarnings.empty());
        EXPECT_EQ(rt->config().profile, mokz::KeymapProfile::MsIme);
        EXPECT_FALSE(rt->userDictEnabled());
        EXPECT_FALSE(rt->learningEnabled());
        EXPECT_TRUE(rt->config().commitOnSegmentMove);
        EXPECT_EQ(rt->userDict().size(), static_cast<size_t>(0));
        EXPECT_TRUE(rt->history().getExact("がくしゅう").empty());
        EXPECT_TRUE(fs::exists(tsvPath, ec));
        EXPECT_TRUE(fs::exists(userDir / "history.bin", ec));
        EXPECT_FALSE(fs::exists(userDir / "user_history.dat", ec));
        EXPECT_FALSE(fs::exists(userDir / "user_history.dat.decay", ec));
    }

    fs::remove_all(tmpDir, ec);
}

MOKZ_TEST(Phase4HotReloadIdleSyncAndHotPathNoStat) {
    const fs::path tmpDir  = fs::temp_directory_path() / "mokz_test_p4_hot_reload";
    const fs::path userDir = tmpDir / "user";
    const fs::path cfgPath = tmpDir / "config.ini";
    const fs::path tsvPath = userDir / "user_dict.tsv";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(userDir, ec);

    writeFileAndBumpMtime(tsvPath, "もくず\t藻屑テスト\t名詞\n", 0);

    {
        auto rt = std::make_unique<mokz::EngineRuntime>();
        (void)rt->loadAndApplyConfigFile(cfgPath); // 未配置 -> 既定 mozc
        rt->initHistoryOnly(userDir);
        if (rt->userDictEnabled()) {
            (void)rt->loadUserDictFile(tsvPath);
        }

        {
            const auto words = rt->userDict().getExact("もくず");
            EXPECT_EQ(words.size(), static_cast<size_t>(1));
            EXPECT_EQ(words[0], std::string("藻屑テスト"));
        }

        rt->history().recordCommit("がくしゅう", "学習語保持");
        rt->saveHistory();
        EXPECT_FALSE(rt->history().getExact("がくしゅう").empty());

        SessionManager sessions(*rt);
        ServerDispatcher disp(*rt, sessions);
        disp.onConnectionOpened(1);

        std::uint64_t reqId = 1;
        SessionStateResponse resp;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{101, ClientArch::X64, "idle"}, resp));
        const std::uint64_t sidIdle = resp.sessionId;
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{102, ClientArch::X64, "busy"}, resp));
        const std::uint64_t sidBusy = resp.sessionId;

        // sidBusy を未確定入力中にする
        typeAscii(disp, 1, sidBusy, reqId, "tesuto", resp);
        EXPECT_TRUE(resp.snapshot.hasComposition);
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("てすと"));

        // config.ini を更新（msime / user_dict=false / learning=false / commit_on_segment_move=true）
        writeFileAndBumpMtime(
            cfgPath,
            "profile = msime\n"
            "user_dict = false\n"
            "learning = false\n"
            "commit_on_segment_move = true\n",
            10);

        // ホットパス確認: KeyEvent 実行だけでは stat / リロードされない
        typeAscii(disp, 1, sidBusy, reqId, "a", resp);
        EXPECT_EQ(rt->activeProfile(), mokz::KeymapProfile::Mozc);
        EXPECT_TRUE(rt->userDictEnabled());
        EXPECT_TRUE(rt->learningEnabled());

        // 低頻度リロード実行
        EXPECT_TRUE(disp.reloadConfigIfChanged());
        EXPECT_EQ(rt->activeProfile(), mokz::KeymapProfile::MsIme);
        EXPECT_TRUE(rt->config().commitOnSegmentMove);
        EXPECT_FALSE(rt->userDictEnabled());
        EXPECT_EQ(rt->userDict().size(), static_cast<size_t>(0));
        EXPECT_TRUE(fs::exists(tsvPath, ec)); // 非破壊
        EXPECT_FALSE(rt->learningEnabled());
        EXPECT_TRUE(rt->history().getExact("がくしゅう").empty());
        EXPECT_TRUE(fs::exists(userDir / "history.bin", ec)); // 非破壊
        EXPECT_FALSE(fs::exists(userDir / "user_history.dat", ec));
        EXPECT_FALSE(fs::exists(userDir / "user_history.dat.decay", ec));
        rt->history().recordCommit("しんき", "書込禁止");

        // sidBusy の未確定入力は壊れていない
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sidBusy, CommitActionKind::QueryState}, resp));
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("てすとあ"));

        // sidIdle は即座に msime へ切り替わっている（Space -> BS で B2 フラット編集 Inputting + 1文字削除 "てす"）
        typeAscii(disp, 1, sidIdle, reqId, "tesuto", resp);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sidIdle, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::ConvertStage2);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sidIdle, KeyEvent{KeyCode::BackSpace, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::Inputting);
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("てす"));
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sidIdle, CommitActionKind::Cancel}, resp));

        // sidBusy を Enter で確定して IDLE に戻す -> 遅延していた msime 反映が適用される
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sidBusy, KeyEvent{KeyCode::Enter, kModNone, 0}}, resp));
        EXPECT_FALSE(resp.snapshot.hasComposition);
        EXPECT_FALSE(disp.reloadConfigIfChanged()); // ファイル未変更だが遅延同期が走る（no-op 可）
        typeAscii(disp, 1, sidBusy, reqId, "tesuto", resp);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sidBusy, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sidBusy, KeyEvent{KeyCode::BackSpace, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::Inputting);
        EXPECT_EQ(joinPreedit(resp.snapshot), std::string("てす"));
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CommitAction, reqId++,
                                  CommitActionRequest{sidBusy, CommitActionKind::Cancel}, resp));

        // user_dict = true / learning = true へ復帰（commit_on_segment_move = true 維持）
        writeFileAndBumpMtime(
            cfgPath,
            "profile = msime\n"
            "user_dict = true\n"
            "learning = true\n"
            "commit_on_segment_move = true\n",
            20);
        EXPECT_TRUE(disp.reloadConfigIfChanged());
        EXPECT_TRUE(rt->config().commitOnSegmentMove);
        EXPECT_TRUE(rt->userDictEnabled());
        EXPECT_EQ(rt->userDict().getExact("もくず").size(), static_cast<size_t>(1));
        EXPECT_TRUE(rt->learningEnabled());
        EXPECT_FALSE(rt->history().getExact("がくしゅう").empty());
        EXPECT_TRUE(rt->history().getExact("しんき").empty());

        // user_dict.tsv 単体編集もホットリロード検知される
        writeFileAndBumpMtime(
            tsvPath,
            "もくず\t藻屑テスト\t名詞\n"
            "しんご\t新語追加\t名詞\n",
            30);
        EXPECT_TRUE(disp.reloadConfigIfChanged());
        {
            const auto words = rt->userDict().getExact("しんご");
            EXPECT_EQ(words.size(), static_cast<size_t>(1));
            EXPECT_EQ(words[0], std::string("新語追加"));
        }

        // CreateSession が低頻度リロードを起動し、新規セッションへ mozc を即反映する
        writeFileAndBumpMtime(
            cfgPath,
            "profile = mozc\n"
            "user_dict = true\n"
            "learning = true\n"
            "commit_on_segment_move = true\n",
            40);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::CreateSession, reqId++,
                                  CreateSessionRequest{103, ClientArch::X64, "new_mozc"}, resp));
        const std::uint64_t sidNew = resp.sessionId;
        typeAscii(disp, 1, sidNew, reqId, "tesuto", resp);
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sidNew, KeyEvent{KeyCode::Space, kModNone, 0}}, resp));
        EXPECT_TRUE(dispatchTyped(disp, 1, MsgType::KeyEvent, reqId++,
                                  KeyEventRequest{sidNew, KeyEvent{KeyCode::BackSpace, kModNone, 0}}, resp));
        EXPECT_EQ(resp.snapshot.mode, ImeMode::Inputting);

        disp.onConnectionClosed(1);
    }

    fs::remove_all(tmpDir, ec);
}

MOKZ_TEST_MAIN()
