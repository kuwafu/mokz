> **非正本（履歴・アーカイブ）**: 現行仕様は [docs/SPEC.md](SPEC.md) を参照してください。

# Mokz Windows (TSF) 移植 設計仕様・引き継ぎドキュメント

> **現行ステータス（アーカイブ追記）**: Out-of-Process 構成・**IPC v5**・`mokz_settings.exe`（「辞書を書き出す…」導線含む）・通知領域トレイアイコン・ZIP + `install.bat`/`install.ps1` 配布方式（`configure.bat`/`configure.ps1` は残置）。最新仕様の正本は [docs/SPEC.md](SPEC.md) です。
>
> （以下 §2〜§3 の一部は Phase 0〜2 完了時点の検証スナップショットです。最新仕様は §1.4・§4・§5 および [IME_SPEC_NEXT.md](IME_SPEC_NEXT.md) を参照してください。）

本ドキュメントは、`fcitx5-mokz` を Linux (Fcitx5) のビルド・動作互換性を維持したまま Windows (TSF) へ移植するための確定設計方針、Phase 0〜2 完了内容・CI 検証結果、Windows 実機セットアップ＆検証手順、および Phase 3 ロードマップをまとめた引き継ぎ資料です。

---

## 1. 確定アーキテクチャ方針

「作りやすさよりもバグらない堅牢さ」を最優先とし、以下を確定方針とします。

### 1.1 モノレポ構成・Linux 互換維持
- 現行リポジトリ内で共通コア `mokz_core`、Linux フロントエンド `frontends/fcitx5`、Windows フロントエンド `frontends/windows` を分離管理する。
- 既存の Linux ビルド出力先（`build/libmokz.so`）、`libmarisa` 静的リンク、ローカルパス非混入（`-ffile-prefix-map`）、`.deb` / Arch 配布スクリプトの互換性を全フェーズ通じて維持する。

### 1.2 Out-of-Process サーバー型アーキテクチャ
- 最初から **薄い TSF TIP DLL（`mokz_tsf_x64.dll` / `mokz_tsf_x86.dll`）＋ 常駐変換サーバー（`mokz_server.exe`, x64 のみ）＋ Named Pipe IPC** を採用する。
- 採用理由：ホストアプリとのメモリ・クラッシュ隔離、Windows 11 AppContainer 対応、単一プロセスでの学習履歴排他・整合性保証、32bit アプリ仮想空間圧迫回避。
- **TSF DLL のビルド原則**:
  - `mokz_core`・`hp_ime_static`・`marisa_static` には**一切リンクしない**（`mokz_ipc` と OS 標準 DLL のみリンク）。
  - **静的 CRT (`/MT`) ＋ Control Flow Guard (`/guard:cf`)** を必須とし、ホストアプリとの `vcruntime` 競合や AppContainer での外部 DLL ロード失敗を防ぐ。
  - **Loader Lock 回避要件（厳守）**: `DllMain` では `g_hInst` 保存と `DisableThreadLibraryCalls` のみを行い、IPC 接続・COM 初期化・スレッド生成・ファイル I/O・Direct2D 初期化などの重たい処理を一切実行しない。すべて `ITfTextInputProcessorEx::ActivateEx` 以降へ遅延させる。

### 1.3 辞書・モデルバイナリ互換
- ベース辞書バイナリ（`dict.bin` / `kenlm.binary` / `reranker.bin`）は固定幅リトルエンディアン構造のため、Linux 版と同一ファイルを Windows へ流用する（`connection.bin` は実行時未使用だが、配布ディレクトリに存在する場合は同梱可能）。
- v2 追加アセット（`en_dict.bin` / `bio_tagger.bin` / `reranker_v2.bin`、`dict_tools/` 同梱）は Stage 1 / Stage 2 で利用され、`reranker_v2.bin` 不在時は 2 層 INT8 GRU（`GruV1`）へフォールバックする。

### 1.4 Named Pipe IPC バイナリ規約＆セキュリティ設計

#### パイプ命名・同期オブジェクト
- Named Pipe: `\\.\pipe\mokz-ipc-v1-<SessionId>-<UserSidHash>`
- サーバー単一インスタンス Mutex: `Local\mokz-server-mutex-v1-<UserSidHash>`
- サーバー起動完了通知 Event: `Local\mokz-server-ready-v1-<UserSidHash>`

※ オブジェクト名サフィックスは互換維持のため `v1` のままですが、フレームヘッダの `protocol_version` は現行 **`5`** です（[protocol.hpp](../frontends/windows/ipc/include/mokz/ipc/protocol.hpp)）。

#### AppContainer 対応 SDDL ACL ＋ 二段認証
- 初回パイプ作成時に **`FILE_FLAG_FIRST_PIPE_INSTANCE`**（パイプハイジャック防止）、全インスタンスに **`PIPE_REJECT_REMOTE_CLIENTS`**・**`FILE_FLAG_OVERLAPPED`** を必須指定。
- Named Pipe 用 SDDL 文字列（[pipe_names.hpp](../frontends/windows/ipc/include/mokz/ipc/pipe_names.hpp)）:
  ```text
  O:<ServerUserSID>D:P(A;;GA;;;<ServerUserSID>)(A;;0x0012019B;;;AC)(A;;0x0012019B;;;S-1-15-2-2)S:(ML;;NW;;;ME)
  ```
  - `O:<ServerUserSID>`: 明示的 Owner により、昇格（High IL）起動時でも Owner SID が User SID と一致するようにする。
  - `D:P`: Protected DACL（継承遮断）。
  - 権限マスク **`0x0012019B`**（`FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_EA | FILE_WRITE_EA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE`）を `AC` (`ALL APPLICATION PACKAGES`, `S-1-15-2-1`) および `S-1-15-2-2` (`ALL RESTRICTED APPLICATION PACKAGES`, Win11 LPAC) へ付与。**`FILE_CREATE_PIPE_INSTANCE (0x0004)` を明示除外**し、AppContainer 側からのパイプインスタンス乗っ取りを防止。
  - `S:(ML;;NW;;;ME)`: オブジェクト整合性レベルを Medium (`ME`) に設定し、Low IL / AppContainer からの偽装作成を拒否しつつ、DACL 上許可済みの正規 AppContainer / LPAC クライアント接続を許可する。
- **サーバー側二段認証**: クライアントは `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION` で接続し、サーバーは接続直後に `ImpersonateNamedPipeClient` → `OpenThreadToken` → `RevertToSelf` で `TokenUser`（User SID）と `TokenSessionId` がサーバー自身と完全一致することを検証する（High IL 昇格アプリに対しても `ACCESS_DENIED` なく本人確認可能）。

#### バイナリフレーミング＆フェイルセーフ
- x86 DLL ↔ x64 Server 間の ABI 差を吸収するため、生構造体の `memcpy` を禁止し、固定幅リトルエンディアンの明示的 `BinaryWriter` / `BinaryReader` を用いる。文字列は全フィールド UTF-8（TSF 境界でのみ UTF-8 ↔ UTF-16 変換）。
- **固定フレームヘッダ（24 bytes、現行 IPC v5）**:
  - `magic (u32 = 0x5A4B4F4D 'MOKZ')` / `protocol_version (u16 = 5)` / `msg_type (u16)` / `flags (u32)` / `payload_size (u32, 上限 256 KiB)` / `request_id (u64)`
  - 旧 `v1`〜`v4` や未来バージョンとの混在時は `HeaderError::VersionMismatch` でペイロード読取前に安全切断し、直接入力パススルーへフォールバックする。
- **メッセージ種別**: `PING`/`PONG`, `CREATE_SESSION`, `DESTROY_SESSION`, `TEST_KEY_EVENT`, `KEY_EVENT`, `SELECT_CANDIDATE`, `COMMIT_ACTION`, `SESSION_STATE_RESP`, `SHUTDOWN_SERVER`。
- **応答形式**: 状態ズレ防止のため毎回 `SessionSnapshot` の完全スナップショットを返却。IPC v5 では未使用の `pendingRomaji` を削除し、`KeyCode::Convert` / `NonConvert`・`CandidateList::gridCols`（グリッド表示列数、上限 `16`）・`SessionSnapshot::canUndoLastCommit`・`UndoCommitRequest`（`active` / `utf8Chars` / `utf16Units` / `expectedText`）を含む。
- **境界値**: `kMaxTextBytes = 64 KiB`、`kMaxClientNameBytes = 256 B`、`kMaxPreeditSegments = 256`、`kMaxCandidates = 1024`、`kMaxCandidatePageSize = 64`、`kMaxCandidateGridCols = 16`。
- **Status**: `Ok` / `MalformedRequest` / `UnknownSession` / `SessionLimitExceeded` / `UnsupportedMessage` / `ServerShuttingDown` / `InternalError` / `ResponseTooLarge` / `PermissionDenied`。
- **TSF 2 段階キー通知最適化**: DLL 側に最小ミラーフラグ（`has_composition`, `mode`, `candidate_visible`, `ime_open`, `canUndoLastCommit` 等）をキャッシュし、非対象キーは `OnTestKeyDown` で IPC なし即通過（`pfEaten = FALSE`）、対象キーのみ `OnKeyDown` で 1 往復 RPC。
- **厳格タイムアウト＆サーキットブレーカー**: クライアントはすべて `FILE_FLAG_OVERLAPPED` + `WaitForSingleObject`（接続 100 ms / RPC 150 ms）。タイムアウト時は `CancelIoEx` + `GetOverlappedResult(..., TRUE)` で未完了 I/O を回収後に切断し、進行中 Composition を安全に閉じて `DISCONNECTED`（直接入力パススルー）へ遷移。ホストアプリ UI スレッドを絶対に凍結させない。
- **サーバー起動**: 標準運用はサインイン時（`HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Run` の `MokzServer`）常駐。Medium IL アプリからのパイプ不在時のみ信頼済みレジストリ絶対パス（`HKLM\SOFTWARE\Mokz\ServerPath`）から指数バックオフ付きで起動（AppContainer 内では `CreateProcessW` を行わず再接続のみ）。

---

## 2. Phase 0 完了内容と検証結果

### 2.1 ディレクトリ構成・CMake ターゲット

```text
fcitx5-mokz/
├── CMakeLists.txt                       # ルート: OS/x64/x86 自動分岐
├── CMakePresets.json                    # linux-fcitx5-release / linux-asan / win-x64-release / win-x86-tsf-release
├── core/                                # 共通コア (mokz_core) — 純粋 C++20・Fcitx5/Win32 UI非依存
│   ├── CMakeLists.txt
│   ├── include/mokz/
│   │   ├── platform/                    # mapped_file.hpp, storage_paths.hpp
│   │   ├── input/                       # key_event.hpp, kana_utils.hpp, romaji_converter.hpp
│   │   ├── nlp/                         # pos_matrix.hpp, engine_workspace.hpp, viterbi.hpp
│   │   ├── storage/                     # decay_history.hpp, history_manager.hpp
│   │   ├── session/                     # candidate_builder.hpp, session_types.hpp, mokz_session.hpp
│   │   └── engine_runtime.hpp
│   └── src/
│       ├── platform/                    # storage_paths_posix.cpp / storage_paths_win32.cpp
│       ├── session/mokz_session.cpp
│       └── engine_runtime.cpp
├── frontends/
│   └── fcitx5/                          # Linux Fcitx5 薄いアダプタ (build/libmokz.so)
├── tests/                               # CTest 統合の単体・並列テスト (外部依存ゼロ)
├── third_party/
│   ├── marisa/                          # marisa_static (MSVC は局所 /W0)
│   └── hp-ime/                          # hp_ime_static (SIMD カーネル TU 分離 + ヒープ Workspace)
│       ├── CMakeLists.txt
│       ├── include/                     # dict_format.hpp, kenlm4_format.hpp, mapped_file.hpp, stage1_engine.hpp, reranker_engine.hpp 等
│       └── src/                         # mapped_file.cpp, reranker_engine.cpp, reranker_kernel_{scalar,avx2,avx512}.cpp
└── .github/workflows/ci.yml             # Linux 4 ディストロ + Windows MSVC x64 CI
```

### 2.2 完了した技術改修
1. **MSVC ビルド阻害要因の解消 (`third_party/hp-ime`)**:
   - `kenlm4_format.hpp` のゼロ長配列 `char padding[0]`（C2466）を削除し、`static_assert(sizeof(QuantCodebook) == 7168)` でバイナリ互換を固定。
   - `reranker_engine.cpp` の `__attribute__((target))` / `__builtin_cpu_supports()` を廃止し、`reranker_kernel_scalar.cpp` / `reranker_kernel_avx2.cpp` / `reranker_kernel_avx512.cpp` へ TU 分離（MSVC `/arch:AVX2`・`/arch:AVX512`、GCC/Clang `-mavx2 -mfma` 等をソース単位指定）。
   - CPU 機能検出を `__cpuidex` + `_xgetbv(0)`（OSXSAVE + XCR0 ビット検証込み）のクロスコンパイラ実装へ置換。
2. **スタックオーバーフロー対策＆スレッド安全化**:
   - `stage1_engine.hpp` の `buckets[121][96]`（約 363 KiB）・`arena_[8192]`（256 KiB）および `reranker_engine.cpp` の `p_cache[384][64]`（96 KiB）・`trie_arena_[384]`（約 418 KiB）をヒープ確保の `Stage1Workspace` / `RerankerWorkspace`（`EngineWorkspace`）へ分離。
   - 変換エンジン本体を完全 `const` 化＋バイナリロード時境界チェックを追加。
   - `HistoryManager` を `std::shared_mutex` 保護し、複数セッションからの同時読み書きに対応。
3. **OS 抽象化層 (`core/include/mokz/platform/`, `third_party/hp-ime/include/mapped_file.hpp`)**:
   - `MappedFile`: POSIX `mmap` / Win32 `CreateFileW` + `CreateFileMappingW` + `MapViewOfFile`（UTF-8→UTF-16 変換込み）。
   - `storage_paths`: Linux `$HOME/.local/share/fcitx5/mokz` / Windows `SHGetKnownFolderPath(FOLDERID_LocalAppData)` + UTF-16 `std::wstring`、アトミック置換（`rename` / `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`）、排他ファイルロック（`flock` / `LockFileEx`）。
4. **Fcitx5 依存分離・`MokzSession` 抽出**:
   - `kana_utils.hpp`, `candidate_builder.hpp` から `FcitxKey_*` を除去し `mokz::KeyCode` / `mokz::FnKey` へ置換。
   - `viterbi.hpp` の固定パス `/usr/share/fcitx5/mokz/` を `EngineRuntime` による引数注入へ変更し、未使用レガシー 5 ファイルを含む旧 `src/` を整理。
   - 全状態機械を `mokz::MokzSession` へ抽出し、`frontends/fcitx5/mokz_addon.cpp` を薄いアダプタ化。

### 2.3 Linux 検証結果（Phase 0 完了時点）

| 検証項目 | 結果 |
|---|---|
| GCC 16.2.1 Release (`libmokz.so` + `mokz_core` + CTest) | **警告 0 件・4/4 テスト全パス** |
| `libmokz.so` バイナリ検査 (`ldd` / `strings`) | `libmarisa` 静的リンク確認・ローカルパス非混入（`NO_PATH_LEAK`） |
| GCC `-Wstack-usage=8192`（`hp_ime_static` / `mokz_core`） | **警告 0 件**（全関数のスタックフレームが 8 KiB 未満） |
| Clang 22.1.8 + ASan + UBSan | **警告 0 件・4/4 テスト全パス**（メモリエラー・UB・リークなし） |
| Clang 22.1.8 + ThreadSanitizer (TSan) | **警告 0 件・4/4 テスト全パス**（16 スレッド並列変換＆履歴並列読み書きでデータ競合 0 件） |

---

## 3. Phase 1 / Phase 2 完了内容と CI 検証結果

### 3.1 Phase 1 / Phase 2 追加ディレクトリ・ファイル構成

```text
frontends/windows/
├── ipc/                                 # mokz_ipc (x64 / x86 両対応, mokz_core 非依存)
│   ├── CMakeLists.txt                   # /MT + /guard:cf + NOMINMAX + WIN32_LEAN_AND_MEAN
│   ├── include/mokz/ipc/
│   │   ├── binary_io.hpp                # 固定幅 LE 明示シリアライザ (BinaryWriter / BinaryReader)
│   │   ├── protocol.hpp                 # 24-byte 固定フレームヘッダ / 境界値定義
│   │   ├── messages.hpp                 # 全 IPC メッセージ & SessionSnapshot
│   │   ├── utf8.hpp                     # UTF-8 厳格バリデーション・安全切り詰め
│   │   ├── pipe_names.hpp               # SHA-256 / SID 検証 / パイプ名 & SDDL 生成
│   │   ├── pipe_security.hpp            # ProcessIdentity / PipeSecurityAttributes / 二段認証
│   │   ├── pipe_client.hpp              # Overlapped RPC クライアント・サーキットブレーカー
│   │   └── pipe_server.hpp              # Named Pipe マルチインスタンスサーバー
│   └── src/
│       ├── utf8.cpp, protocol.cpp, messages.cpp, pipe_names.cpp
│       └── pipe_io_win32.{hpp,cpp}, pipe_security_win32.cpp, pipe_client_win32.cpp, pipe_server_win32.cpp
├── server/                              # mokz_server_core + mokz_server.exe (x64 ONLY, /SUBSYSTEM:WINDOWS)
│   ├── CMakeLists.txt
│   ├── include/mokz/server/
│   │   ├── structured_logger.hpp        # JSON Lines ロガー (4 MiB ローテーション)
│   │   ├── session_manager.hpp          # 64bit 乱数 session_id・接続単位 EngineWorkspace 並列変換・TTL 回収
│   │   └── server_dispatcher.hpp        # IPC ディスパッチ・例外ファイアウォール・応答サイズ切り詰め・履歴デバウンス保存
│   └── src/
│       ├── structured_logger.cpp, session_manager.cpp, server_dispatcher.cpp
│       └── win_main.cpp                 # Mutex 単一インスタンス・Ready Event・辞書探索・WM_ENDSESSION 終了処理
├── cli/                                 # mokz_ipc_cli.exe (x64 / x86 両対応 CLI テストクライアント)
│   ├── CMakeLists.txt
│   └── src/main.cpp                     # --interactive / --ping / --shutdown / --test-e2e / --test-malformed / --test-stress / --all-tests
└── tsf/                                 # mokz_tsf_logic + mokz_tsf_x64.dll / mokz_tsf_x86.dll (/MT, /guard:cf)
    ├── CMakeLists.txt
    ├── mokz_tsf.def                     # COM 4 エントリエクスポート
    ├── include/mokz/tsf/
    │   ├── key_translator.hpp           # Win32 VK_* -> IPC KeyEvent 変換 & OnTestKeyDown ローカルミラーキャッシュ
    │   └── candidate_layout.hpp         # 候補ウィンドウ配置 & モニター作業領域クランプ
    └── src/
        ├── tsf_compat.hpp               # Windows SDK / MinGW msctf.h 互換吸収
        ├── com_ptr.hpp, globals.hpp, guids.hpp
        ├── dll_main.cpp                 # DllMain (Loader Lock 厳守)・DllCanUnloadNow・DllGetClassObject
        ├── class_factory.cpp, registration.cpp, display_attribute.cpp, edit_session.cpp
        ├── key_translator.cpp, candidate_window.cpp, text_service.cpp
tests/
├── test_ipc_protocol.cpp                # 24B ヘッダ・全メッセージ往復・不正ペイロード・SDDL 検証
├── test_tsf_logic.cpp                   # トグルキー・OnTestKeyDown キャッシュ・マルチモニタ座標クランプ検証
└── test_server_session.cpp              # 接続隔離・TTL 回収・不正フレーム耐性・10 並列サーバー変換検証
```

### 3.2 実装した設計上の要点

1. **IPC フレーム＆シリアライズ（`mokz_ipc`）**:
   - 現行は 24 byte 固定リトルエンディアンヘッダ（`magic = 0x5A4B4F4D 'MOKZ'`, `version = 4`（Phase 1 初期は `1`）, `msg_type`, `flags`, `payload_size <= 256 KiB`, `request_id`）と `BinaryWriter` / `BinaryReader` により、x86 TSF DLL ↔ x64 `mokz_server.exe` 間の構造体パディング・ポインタ幅差異を完全に排除。
   - 文字列はすべて UTF-8 厳格検証を行い、応答は常に `SessionSnapshot` の完全スナップショットを返却。サーバー側で上限超過時は候補数を安全に切り詰めて `ResponseTooLarge` フォールバックを実装。
2. **AppContainer 対応 SDDL ＆ サーバー側二段認証**:
   - サーバー初回インスタンスは `FILE_FLAG_FIRST_PIPE_INSTANCE` + `PIPE_REJECT_REMOTE_CLIENTS` + `FILE_FLAG_OVERLAPPED` で作成。
   - 現行 SDDL は `O:<ServerUserSID>D:P(A;;GA;;;<ServerUserSID>)(A;;0x0012019B;;;AC)(A;;0x0012019B;;;S-1-15-2-2)S:(ML;;NW;;;ME)` を適用し、`AC` / `S-1-15-2-2`（LPAC）から `FILE_CREATE_PIPE_INSTANCE (0x0004)` を明示除外（Phase 1 初期の `S:(ML;;NW;;;LW)` から強化済み）。
   - クライアントは `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION` で接続し、サーバーは `ImpersonateNamedPipeClient` → `OpenThreadToken(OpenAsSelf=TRUE)` → `RevertToSelf` で `TokenUser` (`EqualSid`) と `TokenSessionId` の一致を検証。
3. **`OnTestKeyDown` ローカルミラーキャッシュ（`key_translator.cpp`）**:
   - DLL 側に最小状態 `LocalMirrorState`（`imeOpen`, `hasComposition`, `mode`, `candidateVisible`）をキャッシュ。
   - `!imeOpen && !hasComposition` や未変換中の非対象キー（矢印・Space・Enter・修飾ショートカット等）は `KeyDecision::PassThrough` として IPC 0 回で即通過。
   - 未変換中の印字可能 ASCII は `KeyDecision::EatLocallyThenKey`（`OnTestKeyDown` で即 `TRUE`、`OnKeyDown` で 1 往復 `KEY_EVENT`）、変換中のみ `KeyDecision::QueryServerTestKey`（`TEST_KEY_EVENT`）を実行。
4. **COM 登録・Loader Lock 厳守・TSF 統合（`frontends/windows/tsf/`）**:
   - `DllMain` では `g_hInst` 保存と `DisableThreadLibraryCalls` のみ実行し、IPC・COM・UI 初期化をすべて `ITfTextInputProcessorEx::ActivateEx` 以降へ遅延。
   - `DllRegisterServer` / `DllUnregisterServer` で CLSID `{7E4A6F10-3C8B-4D2E-9A51-8F2C4D7E1001}`（`ThreadingModel=Apartment`）、日本語入力プロファイル（`0x0411`）、および `GUID_TFCAT_TIP_KEYBOARD`・`GUID_TFCAT_DISPLAYATTRIBUTEPROVIDER`・Immersive/Systray/UIElement/InputModeCompartment カテゴリを登録。
   - 候補ウィンドウは `WS_POPUP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST` の GDI ダブルバッファ描画で、`ITfContextView::GetTextExt` の矩形に基づきモニター作業領域内へクランプ配置。
5. **厳格タイムアウト＆サーキットブレーカー（`pipe_client_win32.cpp`）**:
   - 全パイプ I/O を `FILE_FLAG_OVERLAPPED` + `WaitForSingleObject`（既定: 接続 100 ms / RPC 150 ms）で制御し、タイムアウト時は `CancelIoEx` + `GetOverlappedResult(..., TRUE)` で未完了 I/O を確実に回収してから切断。
   - 連続失敗（既定 3 回）で `CircuitOpen` に遷移し、指数バックオフ（500 ms〜15,000 ms）の間は IPC をスキップして直接入力へパススルー（`handleServerFailure` で進行中 Composition を安全終了）。Medium IL 非 AppContainer プロセスからのみ `HKLM\SOFTWARE\Mokz\ServerPath` の検証済みパスでサーバー自動起動を試行。

### 3.3 Multi-Distro CI 全パス検証結果（Run [`46779352584`](https://github.com/kuwafu/mokz/actions/runs/46779352584) / コミット `66c4223`）

| CI ジョブ | 対象コンポーネント / 検証内容 | 結果 |
|---|---|---|
| **Windows MSVC x64 Release** | `marisa_static`, `hp_ime_static`, `mokz_core`, `mokz_ipc`, `mokz_server.exe`, `mokz_ipc_cli.exe`, `mokz_tsf_x64.dll` | **ビルド成功・CTest 7/7 全パス** |
| **Windows MSVC x86 Release** | `mokz_ipc`, `mokz_tsf_logic`, `mokz_ipc_cli.exe`, `mokz_tsf_x86.dll` | **ビルド成功・CTest 2/2 全パス** (`test_ipc_protocol`, `test_tsf_logic`) |
| **Ubuntu 22.04 / 24.04 / Fedora / Arch Linux** | `libmokz.so` ビルド・`ldd` 依存検証（`libmarisa` 静的リンク）・CTest 7/7・配布/パッケージ検証 | **全 4 ディストロ全パス** |

---

## 4. Windows 実機セットアップ＆検証手順

一般利用者向けには、GitHub Releases から `mokz-v<VERSION>-windows-x64.zip` を展開して `install.bat`（実体は `bin\install.ps1`、管理者昇格・原子差し替え・ロールバック・`regsvr32` 登録・スタートメニュー「Mokz 設定」作成・`mokz_server.exe` 起動を実行）を使うのが標準手順です。以下は開発者向けのソースビルド・手動検証手順です。

Visual Studio 2022（C++ デスクトップ開発ワークロード + CMake）をインストールした Windows 10 / 11 (x64) 実機でのセットアップおよび動作確認手順です。

### 4.1 CMake プリセットによるビルド（x64 全体 ＋ x86 TSF DLL）

```powershell
git clone https://github.com/kuwafu/mokz.git
cd mokz
git checkout feat/windows-tsf-port

# 1. Windows x64 Release (Core + IPC + Server + CLI + TSF x64 + 全 7 CTest)
cmake --preset win-x64-release
cmake --build --preset win-x64-release
ctest --preset win-x64-release -V

# 2. Windows x86 Release (IPC + CLI + TSF x86 + IPC/TSF CTest 2 件)
cmake --preset win-x86-tsf-release
cmake --build --preset win-x86-tsf-release
ctest --preset win-x86-tsf-release -V
```

> **補足**: `CMakePresets.json` の Windows プリセットはジェネレータに `"Visual Studio 17 2022"` を指定しています。Visual Studio 2022 以外のバージョン（VS 2026 等）を使う場合は、以下のように `-B` / `-A` 指定でビルドしてください：
> ```powershell
> cmake -B build\win-x64 -A x64 -DMOKZ_BUILD_CORE=ON -DMOKZ_BUILD_FCITX5=OFF -DMOKZ_BUILD_IPC=ON -DMOKZ_BUILD_WIN_SERVER=ON -DMOKZ_BUILD_WIN_CLI=ON -DMOKZ_BUILD_WIN_TSF=ON -DMOKZ_BUILD_TESTS=ON
> cmake --build build\win-x64 --config Release --parallel
> ctest --test-dir build\win-x64 -C Release --output-on-failure -V
>
> cmake -B build\win-x86 -A Win32 -DMOKZ_BUILD_CORE=OFF -DMOKZ_BUILD_FCITX5=OFF -DMOKZ_BUILD_IPC=ON -DMOKZ_BUILD_WIN_SERVER=OFF -DMOKZ_BUILD_WIN_CLI=ON -DMOKZ_BUILD_WIN_TSF=ON -DMOKZ_BUILD_TESTS=ON
> cmake --build build\win-x86 --config Release --parallel
> ctest --test-dir build\win-x86 -C Release --output-on-failure -V
> ```

主な生成物パス（プリセット使用時）:
- サーバー (x64): `build\win-x64\frontends\windows\server\Release\mokz_server.exe`
- 設定 UI (x64): `build\win-x64\frontends\windows\settings\Release\mokz_settings.exe`（`MOKZ_BUILD_WIN_SETTINGS=ON` が既定）
- 設定 CLI (x64): `build\win-x64\cli\Release\mokz.exe`
- CLI テストクライアント (x64): `build\win-x64\frontends\windows\cli\Release\mokz_ipc_cli.exe`
- CLI テストクライアント (x86): `build\win-x86\frontends\windows\cli\Release\mokz_ipc_cli.exe`
- ベンチマーク CLI (x64): `build\win-x64\frontends\windows\bench\Release\mokz_bench.exe`
- TSF TIP DLL (x64): `build\win-x64\frontends\windows\tsf\Release\mokz_tsf_x64.dll`
- TSF TIP DLL (x86): `build\win-x86\frontends\windows\tsf\Release\mokz_tsf_x86.dll`

### 4.2 辞書・モデル・設定ファイルの配置先仕様と環境変数

`mokz_server.exe` は起動時に `dict.bin`, `kenlm.binary`, `reranker.bin` の 3 ファイルが揃っているディレクトリを以下の優先順で探索します（見つからない場合は辞書なしの degraded mode で起動し、`%LOCALAPPDATA%\Mokz\logs\mokz_server.log` に警告を記録します）。

1. `--data-dir <パス>` コマンドライン引数
2. 環境変数 `%MOKZ_DATA_DIR%`
3. 実行ファイル隣接 `<exe_dir>\data\` および `<exe_dir>\`
4. `%ProgramData%\Mokz\data\`（例: `C:\ProgramData\Mokz\data\`）および `%ProgramData%\Mokz\`
5. `<user_data_dir>\data\`（既定: `%LOCALAPPDATA%\Mokz\data\`）

#### 環境変数オーバーライドの役割整理
| 環境変数 | 対象 | 役割 |
| --- | --- | --- |
| `MOKZ_CONFIG_PATH` | 共通（`mokz_config` / `mokz_server.exe` / `mokz_settings.exe` / `mokz` CLI） | `config.ini` の配置パスを最優先で上書き（Windows で `--user-data-dir` 未指定時は `user_dict.tsv` も同ディレクトリへ統一）。 |
| `MOKZ_DATA_DIR` | 共通（`mokz_server.exe` / Fcitx5 / IBus） | 辞書・モデルディレクトリの探索先を上書き（`mokz_server.exe` では `--data-dir` の次点）。 |
| `MOKZ_USER_DATA_DIR` | Linux 共通（Fcitx5 / IBus / CLI） | ユーザーデータディレクトリを最優先で上書き（Windows `mokz_server.exe` では `--user-data-dir` を使用）。 |

#### `mokz_server.exe` の主なコマンドラインオプションと通知領域トレイアイコン
- オプション（[win_main.cpp](../frontends/windows/server/src/win_main.cpp)）: `--data-dir` / `--user-data-dir` / `--log-dir` / `--pipe-name` / `--idle-ttl-sec`（既定 `1800`）/ `--history-flush-sec`（既定 `5`）/ `--debug-log`
- 通知領域トレイアイコン（[tray_icon.cpp](../frontends/windows/server/src/tray_icon.cpp)）:
  - ダブルクリック: 同一ディレクトリの `mokz_settings.exe` を起動。
  - 右クリックメニュー: 「設定...」「設定・辞書フォルダを開く」「user_dict.tsv を開く」（誤操作による IME 停止を防ぐため、サーバー終了項目は意図的に非配置）。
- 設定 UI: 別プロセスの軽量 Win32 GUI `mokz_settings.exe`（TSF DLL 非同梱、スタートメニュー「Mokz 設定」・通知領域アイコン・直接起動対応。D&D 取り込み・`PreserveExistingParent` 契約の「辞書を書き出す…」導線を含む）。互換・初回ウィザード用途として `configure.bat` / `configure.ps1` および `mokz.exe config` も残置同梱。

#### ユーザーデータディレクトリ（`%LOCALAPPDATA%\Mokz\`）内の主なファイル
- `config.ini`（設定正本） / `user_dict.tsv`（手動ユーザー辞書） / `history.bin`（学習履歴正本。旧 `user_history.dat`・`user_history.dat.decay` は初回移行読込互換のみ）/ `logs\mokz_server.log`（JSON Lines ログ）

### 4.2.1 `mokz_bench.exe` による計測

```powershell
# 既定の探索先は C:\Program Files\Mokz\data、iterations=1000、warmup=20
.\build\win-x64\frontends\windows\bench\Release\mokz_bench.exe `
  --data-dir "C:\Program Files\Mokz\data" `
  --iterations 1000 `
  --warmup 20
```

- `--data-dir <path>`: モデルディレクトリを指定（既定 `C:\Program Files\Mokz\data`）。
- `--iterations <n>`: 計測回数（既定 `1000`、最小 `1`）。
- `--warmup <n>`: ウォームアップ回数（既定 `20`、最小 `0`）。
- `--skip-ipc`: 変換エンジン単体のみ計測し、`mokz_server.exe` 経由の Named Pipe E2E 計測を省略する。

サーバー実行ファイル隣接の `data\` へ直接配置する例（PowerShell）:

```powershell
$ModelDir = "build\win-x64\frontends\windows\server\Release\data"
New-Item -ItemType Directory -Force -Path $ModelDir | Out-Null

# Fedora 環境からモデルバイナリ (dict.bin, kenlm.binary, reranker.bin 等) を取得
scp fedora:~/hp-ime/models/* $ModelDir
```

> 共用配置先（`C:\ProgramData\Mokz\data` 等）に置く場合は `$ModelDir = "$env:ProgramData\Mokz\data"` に読み替えてください。ユーザー学習履歴は `%LOCALAPPDATA%\Mokz\`、サーバーログは `%LOCALAPPDATA%\Mokz\logs\mokz_server.log` へ保存されます。

### 4.3 `mokz_server.exe` 起動 → `mokz_ipc_cli.exe --all-tests` 結合テスト

```powershell
# 1. 常駐変換サーバーを起動（詳細ログが必要な場合は --debug-log を付与）
Start-Process .\build\win-x64\frontends\windows\server\Release\mokz_server.exe -ArgumentList "--debug-log"

# 2. x64 CLI による疎通確認 & 全自動結合テスト (E2E / 不正フレーム耐性 / 10並列×1000キー負荷)
.\build\win-x64\frontends\windows\cli\Release\mokz_ipc_cli.exe --ping
.\build\win-x64\frontends\windows\cli\Release\mokz_ipc_cli.exe --all-tests

# 3. x86 CLI -> x64 Server 異ビット IPC 結合テスト（Wow64 互換確認）
.\build\win-x86\frontends\windows\cli\Release\mokz_ipc_cli.exe --all-tests

# （任意）対話 REPL で変換・候補操作を確認する場合
.\build\win-x64\frontends\windows\cli\Release\mokz_ipc_cli.exe --interactive

# （任意）サーバーを正常停止する場合
.\build\win-x64\frontends\windows\cli\Release\mokz_ipc_cli.exe --shutdown
```

### 4.4 管理者権限での `regsvr32` 登録（x64 / x86）および解除手順

**管理者権限の PowerShell** を開いて実行します（x64 OS 上で x86 DLL を登録する場合は必ず `SysWOW64\regsvr32.exe` を使用してください）。

```powershell
# --- 登録（管理者権限 PowerShell） ---
# 1. 64bit TSF TIP DLL 登録
C:\Windows\System32\regsvr32.exe .\build\win-x64\frontends\windows\tsf\Release\mokz_tsf_x64.dll

# 2. 32bit (Wow64) TSF TIP DLL 登録
C:\Windows\SysWOW64\regsvr32.exe .\build\win-x86\frontends\windows\tsf\Release\mokz_tsf_x86.dll
```

> 自動起動（Medium IL アプリからのパイプ未起動時起動）を有効にする場合は、管理者権限でサーバーの絶対パスをレジストリに登録します：
> ```powershell
> New-Item -Path "HKLM:\SOFTWARE\Mokz" -Force | Out-Null
> Set-ItemProperty -Path "HKLM:\SOFTWARE\Mokz" -Name "ServerPath" -Value (Resolve-Path .\build\win-x64\frontends\windows\server\Release\mokz_server.exe).Path
> ```

登録を解除してクリーンアップする場合は以下を実行します：

```powershell
# --- 登録解除（管理者権限 PowerShell） ---
C:\Windows\System32\regsvr32.exe /u .\build\win-x64\frontends\windows\tsf\Release\mokz_tsf_x64.dll
C:\Windows\SysWOW64\regsvr32.exe /u .\build\win-x86\frontends\windows\tsf\Release\mokz_tsf_x86.dll

# サーバー停止（通常権限でも実行可）
.\build\win-x64\frontends\windows\cli\Release\mokz_ipc_cli.exe --shutdown
```

> 再ビルドや DLL 差し替え時はホストアプリが DLL を掴んでいる場合があるため、先に `regsvr32 /u` とサーバー停止（`--shutdown`）を行い、必要に応じて対象アプリを再起動してから差し替えてください。

---

## 5. Phase 1 〜 Phase 3 進捗・残課題ロードマップ

### Phase 1: `mokz_server.exe` ＋ Named Pipe IPC ＋ CLI テストクライアント（実装＆CI 完了 / 実機最終確認）

- **完了済み**: `mokz_ipc`（x64/x86）、`mokz_server.exe`（x64）、`mokz_ipc_cli.exe`（x64/x86）、`test_ipc_protocol` / `test_server_session`、Windows MSVC x64/x86 CI 全パス。
- **実機引き継ぎ確認項目（DoD）**:
  - 実モデル配置状態で `mokz_ipc_cli.exe --all-tests`（x64 / x86 双方）がパスすること。
  - `taskkill /F /IM mokz_server.exe` 強制終了時に 200 ms 以内に切断検知・フェイルセーフ遷移し、再起動後に自動復帰すること。
  - 別ユーザーアカウントからのパイプ接続が ACL / トークン検証で拒否されること。

### Phase 2: TSF TIP DLL ＋ 基本候補ウィンドウ（実装＆CI 完了 / 実機入力確認）

- **完了済み**: `mokz_tsf_x64.dll` / `mokz_tsf_x86.dll`（`/MT`, `/guard:cf`, `DllMain` Loader Lock 回避, COM/TSF 登録, `CTextService` + `ITfEditSession` + `OnTestKeyDown` ミラーキャッシュ + GDI 候補ウィンドウ）、`test_tsf_logic`、Windows MSVC x64/x86 CI 全パス。
- **実機引き継ぎ確認項目（DoD）**:
  - `regsvr32` 登録後に Windows 言語バーへ「Mokz Japanese IME」が表示され、半角/全角・Alt+` で ON/OFF 切替できること。
  - 64bit / 32bit デスクトップアプリ（メモ帳・Chrome/Edge・VS Code・PowerShell 等）でローマ字入力→変換→候補ウィンドウ選択→確定・学習、フォーカス移動確定、サーバー強制終了時のフォールバックが破綻なく動作すること。

### Phase 3: 配布・UI 仕上げ・AppContainer 実機検証（現行状態）

- **実装済みの項目**:
  1. **配布・導入基盤**: ZIP（`mokz-v<VERSION>-windows-x64.zip`、`packaging/windows/package.ps1`）＋ `install.bat` / `install.ps1` / `uninstall.bat` / `uninstall.ps1` による導入・更新（サーバー停止・原子差し替え・ロールバック・`regsvr32` x64/x86 登録・タスクスケジューラ `\MokzServer` 登録〔登録失敗時のみ `HKLM\...\Run` へフォールバック〕・スタートメニュー「Mokz 設定」作成・`AppContainer` 向け `icacls` RX 権限付与）。
  2. **設定 UI・トレイアイコン**: 軽量 Win32 GUI `mokz_settings.exe`（TSF DLL 非同梱）と `mokz_server.exe` 通知領域アイコン（`tray_icon.cpp`）、および互換・初回ウィザード用 `configure.bat` / `configure.ps1`・`mokz.exe config`。
  3. **候補ウィンドウ テーマ・DPI 対応（GDI）**: `candidate_window.cpp` で `AppsUseLightTheme` によるライト／ダーク／ハイコントラスト配色切替および DPI スケーリングを実装済み（Direct2D / DirectWrite 移行は未着手）。
- **今後の継続検証・検討項目**:
  1. **AppContainer / 昇格アプリ実機検証**: Win11 標準メモ帳（MSIX）・検索ボックス・設定（UWP）・Edge（LPAC）・管理者権限 PowerShell での入力・パイプ接続・候補ウィンドウ Z オーダー検証。
  2. **Direct2D / DirectWrite 移行（任意）**: 現行 GDI ダブルバッファから移行する場合に `D2DERR_RECREATE_TARGET` 復旧・角丸（`DWMWA_WINDOW_CORNER_PREFERENCE`）等を検討。
  3. **WiX `.msi` 化（将来候補・未実装）**: 現行は ZIP + `install.bat` / `install.ps1` 方式を正とする。

- **完了条件（DoD）**
  - 64bit Win32 / 32bit Win32 / Win11 AppContainer（新メモ帳・設定・検索・Edge）/ 管理者権限アプリの 4 カテゴリすべてで日本語入力・候補表示・確定・学習保存が安定動作する。
  - 異 DPI（例: 100% + 175%）混在マルチモニタ環境で候補ウィンドウの位置ズレ・ぼやけ・見切れが発生しない。
  - 現行 ZIP + `install.bat` / `uninstall.bat` での新規インストール → 利用 → 上書き更新 → アンインストール（残骸なし）が一貫して成功する。
  - 最終時点で Linux (Fcitx5 / IBus) のビルド・全テストがグリーンを維持している。
