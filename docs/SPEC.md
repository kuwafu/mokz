# Mokz 仕様書リファレンス (`docs/SPEC.md`)

> **位置づけ**: `kuwafu/mokz`（現行 `v2.5.4`）の一次ソース・CMake・CI/Release ワークフローに基づく正本リファレンス。行番号は陳腐化するため使わず、`ファイルパス::シンボル名` または定数名でアンカーする。
> **本リファレンス作成時の環境制約**: 本書は Linux（`fedora`、`x86_64`）環境の実ソースから編纂した。Windows でのコンパイル・実機挙動（TSF / Explorer / AppContainer / スリープ復帰 / タスクスケジューラ実行）およびローカル未配置のベースモデル 3 点（`dict.bin`, `kenlm.binary`, `reranker.bin`）の実推論挙動は **この環境では確認不可** であり、実コード照合と CI / 実機確認の境界を各章に明記している。

---

## 1. リポジトリ地図とビルドターゲット

### 1.1 主要ディレクトリと責務

| パス | 責務 |
| --- | --- |
| `core/` | OS 非依存の中核 IME ライブラリ群（`mokz_storage_paths`, `mokz_config`, `mokz_user_dict_import`, `mokz_core`）。設定、パス/ロック/原子的書出、RW mmap、ランタイム（`EngineRuntime`）、状態機械（`MokzSession`）、Viterbi/候補生成/数詞/記号/英日分割、履歴/ユーザー辞書 |
| `cli/` | 依存最小の設定・ユーザー辞書管理 CLI（`mokz` / `mokz.exe`、`mokz_core` 非依存） |
| `frontends/fcitx5/` | Linux Fcitx5 アドオン（`libmokz.so`、インプロセス動作、`fcitx5-configtool` 統合） |
| `frontends/ibus/` | Linux IBus エンジン（`ibus-engine-mokz`、別プロセス動作、`mokz.xml` 登録） |
| `frontends/windows/ipc/` | Named Pipe IPC プロトコル v5＋Win32 セキュリティ/トランスポート（`mokz_ipc`、`mokz_core` 非依存で x86/x64 共用） |
| `frontends/windows/server/` | OS 非依存サーバーコア（`mokz_server_core`）＋Windows x64 常駐変換サーバー・トレイアイコン（`mokz_server.exe`） |
| `frontends/windows/tsf/` | OS 非依存キー変換・ミラーキャッシュ・キュー（`mokz_tsf_logic`）＋薄い TSF TIP DLL（`mokz_tsf_x64.dll` / `mokz_tsf_x86.dll`、`mokz_core` 非依存） |
| `frontends/windows/settings/` | Windows Win32 設定 GUI（`mokz_settings.exe`、`mokz_core` 非依存） |
| `frontends/windows/cli/` | Windows x64/x86 両対応 IPC 対話・結合・耐性・負荷テスト CLI（`mokz_ipc_cli.exe`） |
| `frontends/windows/bench/` | Windows x64 コア単体 & Named Pipe E2E ベンチマーク（`mokz_bench.exe`） |
| `frontends/windows/common/` | Windows リソース共有アイコン ID 定義（`mokz_icon_ids.h`） |
| `third_party/{hp-ime,marisa,kenlm}/` | Stage 1/2 推論エンジン（`hp_ime_static`）、MARISA-Trie（`marisa_static`）、クエリ専用 KenLM（`kenlm_query_static`） |
| `dict_tools/` | 辞書・BIO Tagger・Reranker v2 構築/学習スクリプトおよび Git 同梱 v2 アセット 3 点（`en_dict.bin`, `bio_tagger.bin`, `reranker_v2.bin`） |
| `assets/icons/` & `scripts/generate_icons.py` | 4 カラー「藻」SVG・ICO・PNG アセットと再生成スクリプト |
| `packaging/` & `package.sh` | Linux（`install.sh`, `uninstall.sh`, `build_and_install.sh`, `deb/build-deb.sh`, `arch/PKGBUILD`, `conf/`）・Windows（`install.ps1`, `uninstall.ps1`, `mokz_deploy_helpers.ps1`, `configure.ps1`, `package.ps1`, `*.bat`）配布物 |
| `tests/` | CTest 単体・結合・MT・回帰テスト群（全 25 ターゲット） |
| `.github/workflows/` | `ci.yml`（Multi-Distro CI）および `release.yml`（Release 自動生成） |

### 1.2 CMake オプションとターゲット構成

- ルートバージョン定義: `CMakeLists.txt::project(fcitx5-mokz VERSION 2.5.4 LANGUAGES CXX)`（C++20 必須）。
- MSVC 共通設定: `CMakeLists.txt::CMAKE_MSVC_RUNTIME_LIBRARY` を静的 CRT（`MultiThreaded` / `MultiThreadedDebug`）に統一し、`vcruntime` 競合と AppContainer での外部 DLL ロード失敗を防ぐ。
- 主要オプション:
  - `CMakeLists.txt::MOKZ_BUILD_CORE`: 既定 `ON`（`WIN32` かつ 32-bit x86 の `_MOKZ_IS_X86` のみ `OFF`）
  - `CMakeLists.txt::MOKZ_BUILD_CONFIG_CLI` / `MOKZ_BUILD_IPC` / `MOKZ_BUILD_TESTS`: 既定 `ON`
  - `CMakeLists.txt::MOKZ_BUILD_FCITX5`: `UNIX AND NOT APPLE` で既定 `ON`
  - `CMakeLists.txt::MOKZ_BUILD_IBUS`: `UNIX AND NOT APPLE` で既定 `"AUTO"`（`PkgConfig` で `ibus-1.0 glib-2.0 gobject-2.0` 検出時 `MOKZ_IBUS_ENABLED=ON`）
  - `CMakeLists.txt::MOKZ_BUILD_WIN_SERVER` / `MOKZ_BUILD_WIN_SETTINGS` / `MOKZ_BUILD_WIN_BENCH`: Windows x64 で既定 `ON`
  - `CMakeLists.txt::MOKZ_BUILD_WIN_CLI` / `MOKZ_BUILD_WIN_TSF`: Windows x64/x86 両方で既定 `ON`
  - `third_party/hp-ime/CMakeLists.txt::MOKZ_ENABLE_KENLM_TRIE`: 既定 `ON`（`MOKZ_USE_KENLM_TRIE=1`, `KENLM_MAX_ORDER=4`）

| ターゲット | 成果物 | 依存・プラットフォーム特徴 |
| --- | --- | --- |
| `mokz_storage_paths` | static lib | POSIX (`storage_paths_posix.cpp`) / Win32 (`storage_paths_win32.cpp` + `shell32 ole32 advapi32`) |
| `mokz_config` | static lib | `config.ini` パーサ・原子的更新（`mokz_core` 非依存） |
| `mokz_user_dict_import` | static lib | 緩い TSV インポート/エクスポート（`mokz_config` + `mokz_storage_paths`） |
| `marisa_static`, `kenlm_query_static`, `hp_ime_static` | static lib | `MOKZ_BUILD_CORE=ON`。`hp_ime_static` は `reranker_kernel_avx2.cpp` / `reranker_kernel_avx512.cpp` を個別に SIMD 最適化コンパイル |
| `mokz_core` | static lib | `MOKZ_BUILD_CORE=ON`。`rw_mapped_file_{posix,win32}.cpp` を OS 分岐 |
| `mokz_cli` | `mokz` / `mokz.exe` | `mokz_config` + `mokz_user_dict_import` のみ。`MOKZ_VERSION="${PROJECT_VERSION}"` 注入 |
| `mokz` (`frontends/fcitx5`) | `libmokz.so` | `MOKZ_BUILD_FCITX5=ON`。`Fcitx5Core` + `mokz_core` |
| `mokz_ibus_key_translator`, `ibus-engine-mokz` | static lib / exec | `MOKZ_IBUS_ENABLED=ON`。`mokz.xml.in` から `mokz.xml` 生成 |
| `mokz_ipc` | static lib | Linux は OS 非依存プロトコル 4 ファイルのみ；Win32 は `pipe_*_win32.cpp` + `advapi32 kernel32`（MSVC `/guard:cf`） |
| `mokz_server_core` / `mokz_server` | static lib / `mokz_server.exe` | `mokz_server` は Win x64 専用（`/SUBSYSTEM:WINDOWS /guard:cf`、`mokz_server.rc` 埋込） |
| `mokz_tsf_logic` / `mokz_tsf_x64` / `mokz_tsf_x86` | static lib / `.dll` | TSF DLL は `mokz_core` 非依存（`/guard:cf`、`mokz_tsf.rc` 埋込） |
| `mokz_settings` | `mokz_settings.exe` | Win x64 専用、`mokz_config` + `mokz_user_dict_import` + `mokz_ipc`（`mokz_settings.rc` + `mokz_settings.manifest`） |
| `mokz_ipc_cli` / `mokz_bench` | `.exe` | `mokz_ipc_cli` は x64/x86 両対応（`mokz_core` 非依存）；`mokz_bench` は Win x64 専用 |

- **CTest 構成（`tests/CMakeLists.txt`、計 25 ターゲット）**:
  - `MOKZ_BUILD_CORE=ON` (19 件): `test_format_layout`, `test_rw_mapped_file`, `test_step3b_mmap_and_rescore`, `test_romaji_kana`, `test_dual_buffer`, `test_stage1_en_ja_lattice`, `test_stage5_ux_and_bio`, `test_stage6_reranker_ab`, `test_mokz_session`, `test_mokz_session_navigation`, `test_mokz_session_state_transitions`, `test_number_and_symbol`, `test_node_scoring`, `test_english_noun_boundary`, `test_viterbi_mt`, `test_config_and_cli`, `test_phase3_msime_and_user_dict`, `test_user_dict_import`, `test_linux_frontend_guards`
  - `MOKZ_BUILD_IPC=ON` (2 件、Win x86 実行対象): `test_ipc_protocol`, `test_tsf_logic`
  - `MOKZ_BUILD_CORE AND MOKZ_BUILD_IPC` (3 件): `test_server_session`, `test_issue_regressions`, `test_phase4_hot_reload`
  - `MOKZ_IBUS_ENABLED AND MOKZ_BUILD_CORE` (1 件): `test_ibus_frontend`
  - したがって標準構成のテスト総数は **Linux (IBus あり) 25 件 / Windows x64 24 件 / Windows x86 2 件**。

---

## 2. データ・モデル・ストレージ契約

### 2.1 モデル 6 ファイルの仕様とフォールバック

- **外部ベースモデルアーカイブ**: `.github/workflows/ci.yml::env.MODEL_ARCHIVE_URL` および `.github/workflows/release.yml::env.MODEL_ARCHIVE_URL` = `https://github.com/kuwafu/mokz/releases/download/v2.3.0/mokz-models-v2.3.0.tar.gz`（`MODEL_ARCHIVE_SHA256` = `ba291ecf5ee827eea42a449c1b5a2692fa7193d762f63ec16b00d205e7c912e6`）。ベースモデル 3 点は本 Linux 環境のローカルには未配置（実ファイルのバイト数は `release.yml`・CI パッケージングログで確認済み、ローカル再読込は **この環境では確認不可**）。
- **リポジトリ同梱 v2 アセット 3 点**: `dict_tools/{en_dict.bin,bio_tagger.bin,reranker_v2.bin}` は Git 追跡済み（実ファイル直接検証済み）。

| ファイル | 実バイト数 / 供給元 | ヘッダ・形式 | 必須区分 / 欠落・破損時フォールバック |
| --- | --- | --- | --- |
| `dict.bin` | `61,192,960 B` (`v2.3.0` アーカイブ) | `DictHeader` (`"MYIMEDIC"`, v1, 64B) + `WordToken` (12B) + MARISA-Trie + POS 連接行列 (`2672x2672 int16_t`) | **必須**。欠落・破損時は `EngineRuntime::initEnginesOnly` が `false`（`enginesReady_ = false`）となり全フロントエンドがクラッシュせず**縮退モード**（履歴/ユーザー辞書/数詞/ひらがな単文節）で継続 |
| `kenlm.binary` | `46,689,350 B` (`v2.3.0` アーカイブ) | 先頭 `"MYKENLM4"` なら `KenLM4Header` (64B) 量子化 4-gram；非 `"MYKENLM4"` かつ `MOKZ_USE_KENLM_TRIE` 時は公式 KenLM `QuantTrieModel` (`Stage1Engine::tryInitKenLmTrie`) | **必須**。欠落・破損時は `enginesReady_ = false`（縮退モード） |
| `reranker.bin` | `513,088 B` (`v2.3.0` アーカイブ) | `RerankerHeader` (`"MYGRULM1"`, v1, 2 層 INT8 GRU: `embed=64`, `hidden=128`, `scalar/avx2/avx512`) | **必須**（`RerankerBackend::GruV1`）。欠落・破損時は `enginesReady_ = false` |
| `en_dict.bin` | `495,168 B` (`dict_tools/en_dict.bin`) | `EnDictHeader` (`"MOKZENDC"`, v1, 64B, `entry_count=35000`, `tier1=32285`, `tier2=2715`) + `EnDictEntry` (8B) | **任意**。欠落時は `stage1_.hasEnDict() == false` で継続。Stage 1 英語エッジ無効化、`EnglishJapaneseSplitter::splitMixedToken` は組み込み `kFallbackEnglishNouns` のみで動作、`InputIntentEvaluator` は識別子判定のみ |
| `bio_tagger.bin` | `55,744 B` (`dict_tools/bio_tagger.bin`) | `BioTaggerHeader` (`"MOKZBIO1"`, v1, 64B, INT8 1D-CNN 3 層 `53,700` params, `max_len=64`, 4 クラス) | **任意**。欠落時は `stage1_.hasBioTagger() == false` で OOV BIO 注入のみ無効化 |
| `reranker_v2.bin` | `178,560 B` (`dict_tools/reranker_v2.bin`) | `RerankerV2Header` (`"MYRNKV2\0"`, v1, 64B, `vocab=2917`, `num_trees=87`, `gbdt_feature_dim=69`, `total_nodes=2505`) | **任意（既定メイン）**。欠落・検証失敗時は `EngineRuntime::activeRerankerBackend` が自動的に `RerankerBackend::GruV1`（`reranker.bin`）へフォールバック |

### 2.2 ユーザー辞書（`user_dict.tsv` / `UserDictSnapshot`）

- **正本 TSV (`core/include/mokz/storage/user_dict.hpp::UserDict`, `core/src/storage/user_dict.cpp`)**:
  - 形式: UTF-8（BOM 任意）、`読み\t表記\t品詞`（2〜3 列）、空行・`#` 行無視（インポート時のみ `!` 行コメント扱い・4 列目以降無視）。
  - 品詞マップ（`core/src/storage/user_dict_import.cpp::mapUserDictPosCategoryToId`）: 一般名詞/空欄 `1851` (`UserDict::kDefaultPosId`)、サ変名詞 `1841`、固有名詞 `1920`、人名 `1921`、名 `1922`、姓 `1923`、地名 `1924`、接尾人名 `1999`、数詞 `2044`（既定コスト `UserDict::kDefaultCost = 1500`）。未知カテゴリはロード時 `1851`＋警告、インポート時 `"名詞"` 正規化。
  - 上限: `UserDict::kMaxFileBytes = 2 MiB`、`UserDict::kMaxEntries = 20000u`、`UserDict::kMaxWarnings = 64u`。
- **インメモリ単一スナップショット (`core/include/mokz/storage/user_dict.hpp::UserDictSnapshot`)**:
  - 旧 `MappedUserDict` / `user_dict.g*.bin` 二重構成は廃止し、不変の `UserDictSnapshot`（`std::shared_ptr<const UserDictSnapshot>` で atomic 差替）に一本化。Stage 1 候補注入（`makeStage1View()`）と Stage 2 後段の $\Delta_{\text{user}}$ 計算が同一スナップショットを参照する。
- **インポート / エクスポート (`core/src/storage/user_dict_import.cpp`)**:
  - `importUserDictFile`: 元ファイル上限 `kUserDictImportMaxFileBytes = 10 MiB`、先頭 `4096 B` NUL 検査、1 フィールド上限 `kUserDictImportMaxFieldChars = 128` 文字、制御文字拒否、UTF-8 優先＋非 UTF-8 時 CP932 デコード（POSIX `iconv` 出力上限 `kMaxOutputBytes = 32 MiB`、オーバーフローガード付き）、不正行率 90% 超（対象 10 行以上）で中止。`targetDictPath.parent_path() / "user_dict.lock"` に `platform::ScopedFileLock` を取得して Read-Modify-Write を直列化し、重複スキップ＋2 MiB 以内確認後にアトミック置換（0 件追加・失敗時は非破壊）。
  - `exportUserDictFile`: 同一 `user_dict.lock` 下で 2 MiB 以内・UTF-8 検証済みの BOM 除去 TSV を `AtomicWriteParentPolicy::PreserveExistingParent` でアトミック書出（既存親ディレクトリの DACL / 権限を一切変更しない）。`entryCount` は空行・`#`/`!` コメント行・不正行・重複を除外した実エントリ件数を返す。
- **破損・失敗時復旧**: TSV 読込失敗時は直前の有効 `activeSnapshot_` を保持＋警告。

### 2.3 学習履歴（`history.bin` 単一正本・移行読込互換）

- **`history.bin` (`core/include/mokz/storage/history_bin.hpp::HistoryBin`, `core/src/storage/history_bin.cpp`)**:
  - RW mmap オープンアドレス表（単一正本）。`HistoryBinHeader` (64B, magic `"MKZHIST1"`, v1, `flags` の `kHeaderFlagRetired = 1u`, 先頭 56B CRC32C) + `HistoryBinSlot` (128B, FNV-1a `key_hash`, seqlock `seq`, `state`, `commit_count`, `undo_count`, `last_tick`, `last_undo_tick`, `score_ema`, `yomi[48]`, `surface[48]`)。
  - 容量: `kDefaultCapacity = 16384u`（約 2 MiB: `2,097,216 B`）〜 `kMaxCapacity = 65536u`（約 8 MiB: `8,388,672 B`）。キー上限 `kMaxKeyFieldBytes = 47u` B。
  - ロック・ホットパス最適化: プロセス内 `std::shared_mutex` ＋ プロセス間 `platform::ScopedFileLock`（`user_history.lock`、スレッドローカル再入カウンタ対応）。`collectExact` / `collectPrefix` / `collectSnapshot` は `seqlockSpinBackoff()`（syscall 0 回 pause/backoff）で競合読取し、読取側の `RwMappedFile::probeFileIdentity()` は `kReadIdentityProbeIntervalMs = 1000` ms に間引く。
  - 破損時退避: シンボリックリンクは即拒否、通常ファイルの不整合時は `<path>.corrupt.<unix_ts>` へ退避して新規作成し、`HistoryManager` が初回移行時のみレガシー履歴（`user_history.dat` / `user_history.dat.decay`）から再シード＋警告記録（`lastLoadWarnings_`）。`kHeaderFlagRetired` が立った旧 unlinked inode は再マップ対象として非 quarantine で安全に再オープンする。
  - GC・リサイズ (`compactOrResizeLocked`): 一時ファイル `<path>.gc.tmp.*` 書出＋`fsync`/`FlushFileBuffers` → `file_.close()` → `platform::atomicReplaceFile` → 置換成功後に旧ヘッダへ `kHeaderFlagRetired` を立てて再オープン＋ヘッダ検証。再オープン失敗時は警告フラグ（`lastWarning_`）を立て、以後の操作は安全に no-op 化。
- **レガシー移行・互換 (`core/include/mokz/storage/history_manager.hpp`, `decay_history.hpp`)**:
  - 現行の書出正本は `history.bin` のみ（`user_history.dat` / `user_history.dat.decay` は新規書出せず、既存ファイルからの初回再シード互換読込のみ残置）。
  - `learning = false`: ディスク上の既存ファイルを削除せず、メモリ解放・読込/書込/参照を全遮断。

### 2.4 `config.ini` とパス・原子的書出

- **形式 (`core/src/config/mokz_config.cpp`)**: セクションなしのフラット `key = value`（UTF-8、BOM・`#`/`;` コメント・ASCII 大小文字非区別、上限 `kMaxConfigFileBytes = 1 MiB`）。欠損時は自動作成せず既定値。未知キーは無視＋警告、既知キーの不正値は該当キーのみ既定値フォールバック＋警告。
- **原子的保存 (`updateConfigFileAtomically` / `writeTextFileAtomically` / `platform::writePrivateFileAtomically`)**:
  - 既存 BOM・改行コード・コメント・未知キー・未指定キーを保持し、`<target>.lock` でロックした上で排他一時ファイル（PID＋カウンタ＋乱数、POSIX `0600` + `O_CREAT|O_EXCL|O_NOFOLLOW` + `fsync` + `rename` + 親ディレクトリ `fsync` / Win32 `CREATE_NEW|FILE_FLAG_OPEN_REPARSE_POINT` + `FlushFileBuffers` + `MoveFileExW` リトライ）で置換。
  - Win32 `platform::ensurePrivateDirectory` (`core/src/platform/storage_paths_win32.cpp`): システム/プロファイルルート以外に対し、保護 DACL `D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;<CurrentUserSID>)` を設定。

---

## 3. 変換パイプラインとスコア式（不変条件）

### 3.1 エンドツーエンド経路

1. **入力・座標同期**: `RomajiConverter::feedWithUnits` → `DualInputBuffer`（かな文字単位 `KanaCharMeta`: `raw_start`, `raw_end`, `FLAG_ROMAJI_BROKEN / FLAG_EXPLICIT_ASCII / FLAG_MULTI_CHAR_CONT`）＋ `LeftContextBuffer`（直近 64 文字保持、`LeftContextView`: 8 次元特徴量＋直近 16 文字）。
2. **前処理分割 (`ViterbiEngine::convertToSegments` / `convertKanaSpan`)**: `FLAG_EXPLICIT_ASCII` と句読点・空白を分離し、英日混在トークンは `EnglishJapaneseSplitter::splitMixedToken` で分割。純複合漢数字（＋助数詞）は `NumberConverter::primarySurfaceForSegment` で単一文節変換。それ以外は `EnAlignmentView` と `UserDictSnapshot::makeStage1View()` を渡して `Stage1Engine::decodeTopN` を実行。
3. **Stage 1 ビーム探索 (`third_party/hp-ime/include/stage1_engine.hpp::Stage1Engine::decodeTopN`)**:
   - 定数: `kMaxChars = 120`, `kMaxArenaNodes = 8192`, `kBucketCap = 96`, `kPrePruneWidth = 36`, `kBeamWidth = 20`, `kMarginCutoff = 5500`。
   - 各位置展開: `[A]` 算用数字動的注入 → `[B]` `en_dict.bin` 英語名詞注入 → `[B2]` `bio_tagger.bin` OOV 限定注入（`pos == 0`, `raw_size ∈ [4, 64]`, 信頼度 `>= 0.75f`）→ `[C]` MARISA 日本語辞書＋連接行列＋ペナルティ/人名回復/数詞回復 → `[C2]` `user_dict` 接頭辞展開（上限 **`Stage1Engine::kMaxUserDictMatchesPerPos = 64u`**）→ OOV 1 文字進行（`18000`）。
   - 各位置確定 (`finalizePositionBeam`): KenLM 4-gram 評価（正規 QuantTrie 既定 `KenLmScoreMode::PureLogProb`, `kenlm_pure_logprob_weight = -300.0f`）＋英語最良時でも日本語パス最大 4 本保持。
   - **名字エイリアス整合**: `Stage1Engine::isSecondarySurnameAlias` により、同一読みスライス内で前方 POS `1923`（姓）と同表記の POS `1924`（地名）/ `1920`（固有名詞）へ `surname_base_penalty (2400)`（高コスト `>= 7500` なら `+1400`）を適用。さらに単独フルスパン 1 トークン候補（`p_len == 1`）では POS `1923` と `is_alias_surname` の両方を後段 `cand_node_penalties` の `surname_base_penalty` 減算から免除する。
   - 特徴量出力: 先頭最大 `kMaxRankCandidates = 16` 件について 46 次元 `Stage1CandidateFeatures` と `cand_node_penalties` を構築。
4. **Stage 2 リランキング (`ViterbiEngine::rankTopCandidates` / `convertKanaSpan`)**:
   - 既定は `RerankerBackend::CnnGbdtV2`（`RerankerV2Engine`: `[left_ctx(<=16)] <SEP> [cand(<=64)]` の INT8 双方向 1D-CNN → 69 次元 GBDT 87 木）。
   - **`topN > 16` 非降格の不変条件**: `ViterbiEngine::rankTopCandidates` は `cands.size() > 16` でも `GruV1` へ降格せず、先頭 `v2ScoredCount = min(cands.size(), cand_feature_count, 16)` 件を `RerankerV2`＋統一リスコアで降順ソートし、17 件目以降は Stage 1 コスト昇順で後続配置する。
   - `reranker_v2.bin` 不在時のみ `RerankerBackend::GruV1`（`RerankerEngine::scoreCandidatesTrie`）へフォールバック。

### 3.2 統一対数オッズ式と履歴減衰式（不変条件）

- **統一スコア式 (`core/include/mokz/nlp/viterbi.hpp::ViterbiEngine::applyUnifiedLogOddsRescore`)**:
  $$S = \mathrm{sanitize}(S_{\text{base}} + \Delta_{\text{user}} + \Delta_{\text{hist}})$$
  - **$S_{\text{base}}$**:
    - `CnnGbdtV2`: `RerankerV2` 出力から、読み文字数 `<= reranker_v2_guard_max_yomi_chars (3)` のときのみ `cand_node_penalties[i] * reranker_v2_penalty_scale (0.0012f)` を減算（4 文字以上は `0.0f`）。
    - `GruV1`: `-saturateCombineGruCost(stage1Cost, gruScore, gru_v1_lm_weight=600.0f) * unified_rescore_cost_scale (0.0012f)`。
  - **$\Delta_{\text{user}}$ (`computeUserDictDeltaLogOdds`)**: `effectiveUserDictRescore()` かつ `UserDictSnapshot` 有効時、全体一致または `kBeamFlagUserDict` セグメント合算で `clamp(Σ(0.85f + score_boost_q8 / 256.0f), -4.0f, 4.0f)`（`kUserDictBaseBoostLogOdds = 0.85f`, `kUserDictMaxBoostLogOdds = 4.0f`）。
  - **$\Delta_{\text{hist}}$ (`computeHistoryDeltaLogOdds`)**: `effectiveLearningRescore()` 時、`clamp(0.85f * log1p(effectiveScore), 0.0f, 2.4f)`（`kHistLogOddsWeight = 0.85f`, `kHistMaxBoostLogOdds = 2.4f`）。
  - **`S1F_HISTORY_*` 二重計上防止**: `ViterbiEngine::attachHistoryFeatures` が `S1F_HISTORY_DECAY_EXACT` / `S1F_HISTORY_COMMIT_EXACT` を常に `0.0f` 固定とする。
  - **強制先頭差し込み禁止**: `enginesReady() == true` の通常経路では `CandidateBuilder` 側での履歴・ユーザー辞書先頭強制挿入を行わず、統一対数オッズ式へ一本化。
- **`HistoryBin` 減衰・Undo・GC 式 (`core/src/storage/history_bin.cpp`)**:
  - 減衰 (`decayEma`): `ema * 2^(-(currentTick - lastTick) / 64.0f)`（`kHalfLifeTicks = 64.0f`）。
  - 確定 (`recordCommit`): `score_ema = clamp(decayed + 1.0f, 0.0f, 1024.0f)`。
  - Undo (`recordUndo`): `score_ema = max(0.0f, decayed * 0.5f - 0.35f)`（`kUndoPenaltyFactor = 0.5f`, `kUndoLinearPenalty = 0.35f`）、`undo_count++`。
  - 参照 (`computeEffectiveScore`): **`-0.35f` は `recordUndo` 側へ一本化済みのため再減算せず `decayEma` のみ返す**。
  - GC 回収条件 (`compactOrResizeLocked`): 負荷率 `>= 0.70` または tombstone 率 `>= 0.25` で起動。`eff < kGcMinEffectiveScore (0.02f)` かつ「`undo_count == 0`」または「`undo_count > 0` かつ `tick - max(last_tick, last_undo_tick) >= kGcUndoRetentionTicks (256u)`」なら回収。

### 3.3 学習・推論間の既知制約（現行モデル `mokz-models-v2.3.0` 互換境界）

1. **`gbdt_feature_dim == 69`・CNN 構造の厳格固定**: `RerankerV2Engine::initFromMemory` が `kStage1FeatureDim(46) + kLeftContextFeatureDim(8) + CNN(8) + 交互作用(7) == 69` と全層チャネル数をアサート検証。次元変更には `reranker_v2.bin` 再学習またはバージョンゲートが必須（Issue `#41`）。
2. **`user_dict` の `reranker_v2` 特徴量非包含**: `Stage1FeatIdx` にユーザー辞書フラグが無く、`dict_tools/collect_stage1_candidates.cpp` も `user_dict = nullptr` で収集（Issue `#41`）。
3. **`cand_node_penalties` の後段外付け**: 学習データには含まれず推論時の読み 3 文字以下のみ外付け減算（Issue `#41`）。
4. **`alignPtr` 適用条件の不均一**: `CandidateBuilder::buildConversionCandidatesDynamic` の文節 N-best 再採点および未確定ローマ字あり時の `updateInputtingSuggestions` は `dualView = nullptr` を渡すため `en_dict.bin` / `bio_tagger.bin` が発動しない（Issue `#41`）。
5. **長文・スクラッチ安全性**: `FallbackScratch::kBufCap` を `kMaxPreeditBytes * 2u + 64u`（8,256 B）へ拡張し、120 文字超入力のチャンク分割と `restoreGammaBackup` 配線を適用済み（`#56`, `#51`）。
6. **未登録カタカナ・長音符結合（`#64`）**: `ViterbiEngine::mergeRawSegments` および `CandidateBuilder::extractSingleBunsetsu` で、強制境界 (`localFbSet`) 非指定かつ直前文節が接尾付属語を持たない場合に限り、(a) 句読点・括弧・記号・空白直後以外の先頭長音符 `ー` (U+30FC) を直前文節の語幹（`word`/`yomi`/`stemYomi`）へ吸収し、(b) 少なくとも一方が 1 文字の純全角カタカナ片（中黒 `・` 除く）同士を結合する（`カメラ | ケース` のような 2 文字以上同士は非結合）。
7. **複数文節・助詞付き文節の完全一致 Recall 補完（`#65`）**: `CandidateBuilder::buildConversionCandidatesDynamic` ステップ 6 を複数文節（`size() >= 2`）および助詞付き文節（`stemYomi + suffixWord`、`exactLookupLen ∈ [1, 6]`）へ拡張し、既存上位候補の後ろへ重複排除付きで追加する。接尾結合時は句読点 POS (`2643..2658`) を除外し、`ViterbiSegment::{stemRightPosId, suffixLeftPosId}`（内部構造体のみ・IPC 非変更）を用いて `getPosCost` の相対コスト差 `<= 2000`（実モデル未参照の保守的ヒューリスティック）を検証する。

---

## 4. Windows IPC・TSF・サーバー状態機械

> 注: 以下は実コードの契約定義であり、Windows 実機（AppContainer・Explorer・スリープ復帰）での動作自体は **この環境では確認不可**（Windows CI のユニットテスト通過と実機確認は別扱い）。

### 4.1 Named Pipe セキュリティ・認証・プロトコル v5

- **オブジェクト命名 (`frontends/windows/ipc/src/pipe_names.cpp`)**:
  - パイプ: `\\.\pipe\mokz-ipc-v1-<SessionId>-<UserSidHash16>`（`UserSidHash16` は検証済み SID の SHA-256 先頭 16 桁）
  - サーバー Mutex: `Local\mokz-server-mutex-v1-<UserSidHash16>`
  - Ready Event: `Local\mokz-server-ready-v1-<UserSidHash16>`
- **SDDL 3 種 (`pipe_names.cpp::buildPipeSddl` / `buildOwnerOnlySddl` / `buildReadyEventSddl`)**:
  - パイプ: `O:<SID>D:P(A;;GA;;;<SID>)(A;;0x0012019B;;;AC)(A;;0x0012019B;;;S-1-15-2-2)S:(ML;;NW;;;ME)`（`kPipeAppContainerAccessMask = 0x0012019Bu` は `FILE_CREATE_PIPE_INSTANCE (0x0004)` を除外済みを `static_assert` 保証）
  - OwnerOnly Mutex: `O:<SID>D:P(A;;GA;;;<SID>)S:(ML;;NW;;;ME)`（`mokz_server.exe`・`mokz_settings.exe` 共用）
  - Ready Event: AC / LPAC には `SYNCHRONIZE (0x00100000)` のみ許可＋Medium IL SACL
- **双方向認証とハイジャック/スクワッティング対策**:
  - サーバー初回パイプ生成: `FILE_FLAG_FIRST_PIPE_INSTANCE | PIPE_REJECT_REMOTE_CLIENTS | FILE_FLAG_OVERLAPPED`。
  - クライアント→サーバー検証 (`pipe_security_win32.cpp::verifyConnectedPipeServer`): 送受信前に `verifyKernelObjectOwnerAndIntegrity(..., SECURITY_MANDATORY_MEDIUM_RID)` を全クライアント必須実行し、加えて `GetNamedPipeServerProcessId` / `OpenProcess` / `OpenProcessToken` で多層検証（`ERROR_ACCESS_DENIED` 許容範囲はクライアント IL に応じて制限）。
  - サーバー→クライアント二段認証 (`pipe_server_win32.cpp::PipeServer::workerLoop` + `verifyConnectedPipeClient`): 固定 24B ヘッダ読取完了直後に `ImpersonateNamedPipeClient` → `OpenThreadToken(..., OpenAsSelf=TRUE)` → 即 `RevertToSelf()`（失敗時 `std::terminate()`）で `TokenUser`・`TokenSessionId` 一致を検証し、未特権クォータへ昇格。
  - `readyEvent` スクワッティング対策: サーバー側は `ERROR_ALREADY_EXISTS` 時の所有者/IL 検証失敗または作成失敗でイベント無効化しつつ起動継続。クライアント側 (`PipeClient::waitForServerReadyEventLocked`) は検証失敗/`ERROR_ACCESS_DENIED` で `EventUntrusted` を返し、25ms 間隔で実パイプ出現をポーリングして `verifyConnectedPipeServer` で認証する。
- **プロトコル定数 (`frontends/windows/ipc/include/mokz/ipc/protocol.hpp`, `messages.hpp`)**:
  - `kMagic = 0x5A4B4F4Du` (`"MOKZ"`), `kProtocolVersion = 5`（`kProtocolVersionV4 = 4` 等旧版は `VersionMismatch` で安全切断）, `kFrameHeaderSize = 24`, `kMaxPayloadSize = 256 KiB`, `kMaxCandidates = 1024`, `kMaxCandidateGridCols = 16`。
  - v5 変更点: 未使用の `SessionSnapshot::pendingRomaji` を削除し、`KeyCode::Convert (21)` / `KeyCode::NonConvert (22)` を追加。
  - `MsgType` 全 10 種: `Ping`, `Pong`, `CreateSession`, `DestroySession`, `TestKeyEvent`, `KeyEvent`, `SelectCandidate`, `CommitAction` (`Commit`, `Cancel`, `QueryState`, `SetImeOpen`, `SetImeClose`), `SessionStateResp`, `ShutdownServer`（`VerifiedClientInfo::canShutdownServer()` = 非 AppContainer かつ Medium IL 以上のみ許可）。

### 4.2 タイムアウト・上限・TTL・サーキットブレーカー定数一覧

| 区分 | 定数 / フィールド | 値 | 定義箇所 |
| --- | --- | --- | --- |
| PipeServer 上限 | `kDefaultMaxConnections` / `PerPid` / `Unprivileged` / `Pending` / `UnknownPid` | `64` / `16` / `32` / `16` / `4` | `frontends/windows/ipc/include/mokz/ipc/pipe_server.hpp` |
| PipeServer タイムアウト | `InitialAuth` / `Frame` / `SessionlessIdle` / `ActiveSessionPoll` | `5000ms` / `2000ms` / `30000ms` / `60000ms` | 同上 |
| SessionManager | `maxSessionsPerConnection` / `maxTotal` / `UnprivTotal` / `UnprivPerPid` / `idleTtl` | `64` / `1024` / `256` / `32` / `1800s` (30分) | `frontends/windows/server/include/mokz/server/session_manager.hpp` |
| Server 保守周期 | `kMaintenanceTickMs` / `kReapIntervalTicks` / `historyFlushSec` / `kCreateSessionReloadMinInterval` | `1000ms` / `30` (30s) / `5s` / `1000ms` | `win_main.cpp`, `server_dispatcher.hpp` |
| PipeClient 既定 | `connectTimeoutMs` / `rpcTimeoutMs` / `cbThreshold` / `cbBackoff` / `autoStartBackoff` / `readyWait` | `100ms` / `150ms` / `3` / `500..15000ms` / `1000..30000ms` / `100ms` | `frontends/windows/ipc/include/mokz/ipc/pipe_client.hpp` |
| TSF DLL 上書き | `connectTimeoutMs` / `rpcTimeoutMs` / `cbThreshold` / `cbBackoff` / `autoStartReadyWaitMs` | `500ms` / `500ms` / `3` / `500..5000ms` / `3000ms` | `frontends/windows/tsf/src/text_service.cpp::CTextService::ActivateEx` |
| Server 自動起動条件 | `PipeClient::canAutoStartLocked` / `isValidTrustedServerPath` | 非 AppContainer かつ既定厳格 Medium IL、`HKLM\SOFTWARE\Mokz\ServerPath`（`KEY_WOW64_64KEY`）の検証済み `mokz_server.exe` | `frontends/windows/ipc/src/pipe_client_win32.cpp` |

### 4.3 TSF 状態機械と復旧パス (`frontends/windows/tsf/src/text_service.cpp`, `edit_session_queue.hpp`)

- **`ping(0)` ウォームアップ・中断・非ブロッキング競合回避 (`CTextService::scheduleWarmup` / `warmupThreadpoolCallback` / `WarmupLifecycle`)**:
  - `Disconnected` 時のみスレッドプールへ投入し、`ctx->client->ping(0, ctx->stopEvent.get())` でサーバー Step 1/2 認証を即完了させて `pipe_initial_auth_timeout` (5s) と `maxPendingConnections` 枠消費を解消。
  - `WarmupContext` は手動リセット `HANDLE stopEvent`（RAII 管理）と `WarmupLifecycle`（`std::memory_order_seq_cst` の Dekker パターン）を保持し、`Deactivate()` で `SetEvent` して待機・自動起動ポーリング・Overlapped I/O を即時中断する（キャンセル時は `RpcError::Cancelled` を返しサーキットブレーカー非汚染）。
  - UI スレッドの `OnTestKeyDown` / `ensureRemoteSession` は `PipeClient::tryConnect()` / `tryCreateSession()`（`std::try_to_lock`）を使い、バックグラウンド `ping(0)` と競合中は即 `RpcError::Busy` で `*pfEaten = FALSE` へ逃がす（`handleServerFailure` 非呼出）。
  - 通常完了後は UI スレッドの `createSession()` との競合および `OnSetFocus` ごとの再接続チャーンを防ぐため切断せず、`Deactivate()` キャンセル時のみ `disconnect()`。
- **スリープ復帰・再接続後の英語素通り対策 (`ensureRemoteSession` / `flushPendingServerImeOpenSync` / `sendKeyWithRecovery` / `sendTestKeyWithRecovery`)**:
  - `syncStateFromCompartments(false)` で OFF→ON 遷移かつ既存 `sessionId_ != 0` のとき `pendingServerImeOpenSync_ = true` を立て、次回 RPC 前に `SetImeOpen` を送出。
  - `!mirror_.hasComposition` の初回キー（`sendKeyWithRecovery`）に限り、非 `CircuitOpen` 時に `RpcError::Timeout` の再接続リトライ予算を全体で最大 1 回共有（`shouldRetryInitialKeyRpc`）。
  - 応答後に `shouldResyncServerImeOpen(mirror_, snap)`（`mirror.imeOpen && !mirror.hasComposition && !snap.consumed && !snap.hasComposition && !snap.tempAsciiMode && !snap.imeOpen`）を検知したら最大 1 回だけ `SetImeOpen` 再同期後にキー再送（手動 A モードは上書きしない）。
- **EditSession 安全性・ロック外遅延 Cancel**:
  - `EditSessionQueue`（`kMaxEditSessionQueueDepth = 64`、`inFlight_` + `inFlightToken_` による FIFO 直列化と破棄回収）。
  - 編集中再入 `OnCompositionTerminated` による `terminatedDuringMutation_` や、`InsertTextAtSelection` 失敗（`snap.hasComposition` の有無を問わず）・`StartComposition`/`SetText`/`EndComposition`/`Undo` 失敗時は `FAILED(hr)`（`E_ABORT` 等）を返し、`drainEditSessionQueueInEditSession` が同一コンテキストの後続スナップショットを全破棄して幽霊コンポジション・確定消失を防ぐ。
  - `PendingServerCancel`: `drainEditSessionQueueInEditSession` と `OnCompositionTerminated` は `enterDocumentLock()` 中の同期 IPC Cancel を禁止して `pendingSessionId_` へ遅延記録し、ロック外（`dispatchEditSession` 復帰直後・次回の各キー/フォーカス/終了入口）で `flushPendingServerCancel()` が現 `sessionId_` 一致時のみ送出。

### 4.4 `WM_POWERBROADCAST` と主要ログイベント (`frontends/windows/server/`)

- **ログファイル**: 既定 `%LOCALAPPDATA%\Mokz\logs\mokz_server.log`（JSON Lines、4 MiB で `.1` ローテーション、リパースポイント拒否、`PipeServer` `Warn` は 10 秒レート制限）。
- **電源イベント (`win_main.cpp::serverWindowProc`)**: `WM_POWERBROADCAST` の `PBT_APMSUSPEND` (`apm_suspend`) / `PBT_APMRESUMEAUTOMATIC` (`apm_resume_automatic`) / `PBT_APMRESUMESUSPEND` (`apm_resume_suspend`) を `LogLevel::Info` の `"power_event"`（`kind`, `active_sessions`, `active_connections`）として記録。
- **切り分け用主要イベント名**: `server_starting`, `server_ready`, `server_already_running`, `mutex_squatting_detected`, `ready_event_squatting_detected`, `engines_loaded`, `engines_not_found_degraded_mode`, `config_loaded`, `config_reloaded`, `user_dict_warning`, `history_warning`, `idle_sessions_reaped`, `power_event`, `pipe_initial_auth_timeout`, `pipe_client_authenticated`, `pipe_client_auth_rejected`, `pipe_client_quota_rejected`, `pipe_sessionless_idle_timeout`, `pipe_frame_read_timeout`, `pipe_shutdown_requested`。

---

## 5. アイコン・プロファイル登録・自動起動

### 5.1 4 カラー「藻」アイコンと OS 別配置

- **生成元**: `assets/icons/mokz-{kelp,dark,light,mono}.svg`（`fill-rule` 既定 `nonzero` 維持）→ `scripts/generate_icons.py`（4% 透明余白、1024px マスター、Pillow LANCZOS）で `assets/icons/mokz-{variant}.ico`（16/24/32/48/64/256px PNG-in-ICO）および `assets/icons/png/mokz-{variant}-{16..256}.png` を事前生成してリポジトリ同梱。
- **Windows 共通リソース ID (`frontends/windows/common/mokz_icon_ids.h`)**: `IDI_MOKZ_KELP = 101`（最小 ID＝index 0 既定）、`IDI_MOKZ_DARK = 102`、`IDI_MOKZ_LIGHT = 103`、`IDI_MOKZ_MONO = 104`。
- **Windows TSF プロファイルアイコン vs タスクバー「あ / A」の分離**:
  - `frontends/windows/tsf/mokz_tsf.rc`: 4 カラー `.ico` を `mokz_tsf_x64.dll` / `mokz_tsf_x86.dll` 両 DLL へ埋込。`registration.cpp::registerProfileAndCategories` は `RegisterProfile(..., uIconIndex = 0)` で先頭 `IDI_MOKZ_KELP` を登録（タスクバー「日本」枠・言語スイッチャー用。上書き更新時の反映には再登録＋Explorer 再起動またはサインアウト／インが必要）。
  - `frontends/windows/tsf/src/lang_bar_item.cpp::CLangBarItemButton`: プロファイルアイコンとは独立に、`SystemUsesLightTheme` とハイコントラスト連動の動的 32bpp HICON で「あ / A」を描画・維持。
- **Windows Server / Settings のテーマ連動**:
  - `frontends/windows/server/mokz_server.rc`（`tray_icon.cpp::loadTrayIconHandle`）および `frontends/windows/settings/mokz_settings.rc`（`settings/src/main.cpp::loadAppIcon`）が `HKCU\...\Personalize\SystemUsesLightTheme` に応じて `IDI_MOKZ_LIGHT` / `IDI_MOKZ_DARK`（取得不可時は `IDI_MOKZ_KELP`）を選択。
  - `mokz_settings.exe` は `Local\MokzSettingsWindowMutexV1-<userSidHash>` を `buildOwnerOnlySddl` で保護し、Low IL 先取り・先行ハングに耐える単一インスタンス制御、D&D 取り込みモーダル（`MokzDictImportDialogV1`, `DictImportDropTarget` + `WM_DROPFILES` フォールバック）、「辞書を書き出す…」ボタン（`GetSaveFileNameW` → `exportUserDictFile()` 経由で `PreserveExistingParent` 契約維持、2×2 レイアウト）、および `MOKZ_VERSION` 表示を持つ。
- **Linux アイコン配置**:
  - `hicolor` テーマ（`mokz-kelp` を `mokz` 名で配置）: `/usr/share/icons/hicolor/scalable/apps/mokz.svg` および `16..256` px の `mokz.png`（`CMakeLists.txt`, `packaging/install.sh`, `build_and_install.sh`, `deb/build-deb.sh`, `arch/PKGBUILD`）。
  - 4 カラー同梱先: `/usr/share/fcitx5/mokz/icons/`（SVG + `png/`）。
  - 参照アイコン名は `packaging/conf/inputmethod/mokz.conf`・`frontends/ibus/mokz.xml.in`・`frontends/fcitx5/mokz_addon.cpp::MokzAddon::listInputMethods`・`frontends/ibus/main.cpp` 非 `--ibus` 登録分岐のすべてで `"mokz"` へ統一済み。

### 5.2 自動起動と更新時ユーザーデータ非破壊

- **Windows 自動起動 (`packaging/windows/mokz_deploy_helpers.ps1`, `install.ps1`)**:
  - 既定はタスクスケジューラ `\MokzServer`（`Register-MokzServerLogonTask`: `AtLogOn`, `BUILTIN\Users` `S-1-5-32-545`, `RunLevel Limited`, `ExecutionTimeLimit = 0`, **`MultipleInstances Parallel`**, `RestartCount 3`）。
  - 登録前に `Test-MokzSafeAutoStartTarget` / `Assert-MokzNoAncestorReparsePoints` / `Test-MokzTrustedWriteSid` で、対象と親階層のリパースポイント不在および非管理者書込 ACE 不在（SYSTEM / Administrators / TrustedInstaller / `NT SERVICE\*` / Domain・Enterprise Admins のみ許可）を検証。満たさないカスタム `-InstallDir` は `install.ps1` がファイル配置前に即時中断し、タスク・`Run` キーとも登録拒否する。
  - タスク登録成功時は旧 `HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run\MokzServer` を削除。タスク登録失敗時のみ `Run` キーへフォールバック。
- **ユーザーデータ保護（全 OS 共通契約）**:
  - Windows `install.ps1` / `uninstall.ps1`（`Assert-MokzSafeInstallDir` 保護付き）、Linux `install.sh` / `uninstall.sh` / `build_and_install.sh` / `.deb` / `PKGBUILD` のいずれも、ユーザーデータ領域（Windows `%LOCALAPPDATA%\Mokz`、Linux `~/.config/mokz/config.ini`・`~/.local/share/fcitx5/mokz/`）を上書き・削除しない。

---

## 6. CLI・設定トグル・切り分けコマンド集

### 6.1 `config.ini` 全キー仕様 (`core/include/mokz/config/mokz_config.hpp::MokzConfig`)

| キー | 型 | 既定値 | INI 許容値 | CLI フラグ（`mokz config`） | 備考 |
| --- | --- | --- | --- | --- | --- |
| `profile` | `KeymapProfile` | `mozc` | `mozc`, `msime` | `--profile <mozc\|msime>` | UI 公開（Win 設定 / Fcitx5 configtool / CLI 対話） |
| `user_dict` | `bool` | `true` | `true`, `false` | `--user-dict <on\|off>` | UI 公開。`false` でも TSV ファイル保持 |
| `user_dict_rescore` | `bool` | `true` | `true`, `false` | `--user-dict-rescore <on\|off>` | UI 公開。親 `user_dict=false` 時は非破壊無効化 |
| `learning` | `bool` | `true` | `true`, `false` | `--learning <on\|off>` | UI 公開。`false` でも履歴 3 ファイル保持 |
| `learning_rescore` | `bool` | `true` | `true`, `false` | `--learning-rescore <on\|off>` | UI 公開。親 `learning=false` 時は非破壊無効化 |
| `commit_on_segment_move` | `bool` | `false` | `true`, `false` | なし（手編集のみ） | 上級者向け非公開。GUI/CLI 保存時は既存値温存 |

- **パス・環境変数（`mokz::platform::defaultUserDataDir()` / `mokz::resolveDefaultUserDictPath()` で統一）**:
  - `MOKZ_CONFIG_PATH`: `config.ini` 最優先パス（未設定時は Windows `%LOCALAPPDATA%\Mokz\config.ini`、Linux `$XDG_CONFIG_HOME/mokz/config.ini` または `~/.config/mokz/config.ini`）。Windows で `MOKZ_CONFIG_PATH` 設定時は CLI / `mokz_settings.exe` / `mokz_server.exe`（`--user-data-dir` 未指定時）の `user_dict.tsv` が同ディレクトリへ統一される。
  - `MOKZ_USER_DICT_PATH`: `mokz dict` CLI 対象の `user_dict.tsv` 最優先上書きパス。
  - `MOKZ_USER_DATA_DIR` / `XDG_DATA_HOME`: Linux で Fcitx5 / IBus / CLI 共通参照。優先順は `MOKZ_USER_DATA_DIR` > 既存 `$HOME/.local/share/fcitx5/mokz` 保護（`XDG_DATA_HOME` 側未作成かつ既存パスがある場合）> 絶対パス `$XDG_DATA_HOME/fcitx5/mokz` > `$HOME/.local/share/fcitx5/mokz`。
  - `MOKZ_DATA_DIR` / `XDG_DATA_DIRS`: システム辞書・モデル探索上書き。

### 6.2 CLI サブコマンド一覧

- **`mokz` / `mokz.exe` (`cli/src/main.cpp`)** — 終了コード: `0` 正常、`1` I/O・ロック・変換失敗、`2` 引数/利用法エラー
  - `mokz --version` / `-V` / `--help` / `-h`
  - `mokz config`（TTY 対話ウィザード）/ `--show` / `--reset` / `--profile` / `--user-dict` / `--user-dict-rescore` / `--learning` / `--learning-rescore`
  - `mokz dict import <file...>`（複数可、UTF-8 / CP932 自動判別、重複スキップ）
  - `mokz dict export <path>`（BOM 除去 UTF-8 TSV 書き出し）
- **`mokz_ipc_cli.exe` (`frontends/windows/cli/src/main.cpp`)**:
  - モード: `--interactive`（既定 REPL: `:ping`, `:state`, `:commit`, `:cancel`, `:select <idx>`, `:test <key>`, `:recreate`, `:shutdown`, `:quit`, 24 種 `<token>`）、`--ping`、`--shutdown`、`--test-e2e`、`--test-malformed`、`--test-stress`、`--all-tests`
  - 設定: `--pipe-name`, `--server-exe`, `--no-autostart`, `--connect-timeout-ms`, `--rpc-timeout-ms`, `--threads`, `--events`
- **`mokz_server.exe` (`frontends/windows/server/src/win_main.cpp::parseCommandLine`)**:
  - `--debug-log`, `--data-dir`, `--user-data-dir`, `--log-dir`, `--pipe-name`, `--idle-ttl-sec`, `--history-flush-sec`

### 6.3 Windows 実機切り分けコマンド（PowerShell）

> ※ 本 Linux 環境では実行確認不可。Windows 実機上で直接実行する。

```powershell
# 1. サーバー疎通・状態確認（自動起動なし）
& "C:\Program Files\Mokz\mokz_ipc_cli.exe" --ping --no-autostart

# 2. 変換再現確認（例: 学習リスコア無効での切り分け）
& "C:\Program Files\Mokz\mokz.exe" config --show
"iinndakedo<space>" | & "C:\Program Files\Mokz\mokz_ipc_cli.exe" --interactive
"iinndayoga<space>" | & "C:\Program Files\Mokz\mokz_ipc_cli.exe" --interactive

# 3. スリープ復帰・接続・警告ログの確認（最新 50 行 / イベント抽出）
Get-Content "$env:LOCALAPPDATA\Mokz\logs\mokz_server.log" -Tail 50
Select-String -Path "$env:LOCALAPPDATA\Mokz\logs\mokz_server.log" -Pattern "power_event|idle_sessions_reaped|pipe_sessionless_idle_timeout|pipe_initial_auth_timeout|pipe_client_authenticated|warning"
```

---

## 7. キー処理・互換キー・`Ctrl + 他キー` の現行仕様（Issue `#44` / `#62`）

> 追跡 Issue: [#44](https://github.com/kuwafu/mokz/issues/44)（`Ctrl + 他キーの組み合わせ挙動の棚卸し・クロスOS整理`）

### 7.1 Core 側（`core/src/session/mokz_session.cpp::MokzSession::classifyKeyId`）の確定仕様

- 先頭ガード `if (hasAlt || (hasCtrl && hasShift)) return KeyId::Unknown;` および `hasTab` 側の `!hasCtrl && !hasShift` により、**`Ctrl+Alt+*` / `Ctrl+Shift+*` / `Tab+Ctrl+*` は全状態・全プロファイルで無条件 `PassThrough`**。
- `CapsLock` ON 由来（`!hasShift` の `'A'..'Z'`）は `handleKeyEvent` 入口で小文字へ正規化し、通常ローマ字入力とする（`#55`）。
- 単独 `Ctrl` で認識されるのは **17 種**（既存 9 種 + `#62` 追加 8 種）:
  - 既存 9 種: `CtrlBackSpace`, `CtrlEnter`, `CtrlZ`, `CtrlD`, `CtrlDelete`, `CtrlLeft`, `CtrlRight`, `CtrlDown`, `CtrlN`
  - `#62` 追加 8 種（変換系状態のみ、`IDLE` は `PassThrough`）: `CtrlH`（BS 相当）, `CtrlM`（Enter 相当）, `CtrlG`（Cancel 相当）, `CtrlU/I/O/P/T`（`FnKey::F6..F10` 相当）
- **上記以外の全 `Ctrl+*` は未定義（常に `PassThrough`）**: `Ctrl+J/K/L/B/F/A/E/C/V/X/S/W/Y/Q/R`, `Ctrl+Space`, `Ctrl+数字`, `Ctrl+記号`, `Ctrl+Up`, `Ctrl+Tab`, `Ctrl+Escape`, `Ctrl+Home/End/PageUp/PageDown`, `Ctrl+F6..F10`。
- **JIS 専用キー・`F9`/`F10` サイクル・ローマ字互換（`#62`）**:
  - `KeyCode::Convert`（Windows `VK_CONVERT` / Fcitx5 `FcitxKey_Henkan` / IBus `IBUS_KEY_Henkan`）: `IDLE` は `PassThrough`、`ALPHA`/`ETA` で変換開始、`BETA`/`GAMMA` で次候補、`EPSILON` で再変換。
  - `KeyCode::NonConvert`（`VK_NONCONVERT` / `FcitxKey_Muhenkan` / `IBUS_KEY_Muhenkan`）: `IDLE` は `PassThrough`、変換系状態でひらがな（`F6`）→ 全角カナ（`F7`）→ 半角カナ（`F8`）サイクル。
  - `F9` / `F10` 連打サイクル（`Ctrl+P` / `Ctrl+T` 共有）: `F9` = 全角小 → 全角大 → 全角先頭大、`F10` = 生文字列 → 半角大 → 半角先頭大。
  - `RomajiConverter`: `xka/lka`=`ヵ`, `xke/lke`=`ヶ`, `ye`=`いぇ`。`mozc` プロファイル選択時のみ代表 `z` 記号（`z-`→`〜`, `z.`→`…`, `z,`→`‥`, `z/`→`・`, `z[`→`『`, `z]`→`』`, `zh/zj/zk/zl`→`←↓↑→`）を有効化し、`msime` では無効化。`KanaUtils::kanaToRomaji` に `ゔ` 系・`くぁ` 系・`ぐぁ` 系・`つぁ〜つぉ`・`てゃ/でゃ` 系・`いぇ`・`ヵ/ヶ` を追加。
  - フォーカス喪失・無効化（`MokzSession::commitOnDeactivate`）: `ALPHA` かつ非 `tempAsciiMode_`・非英語プレビュー（`LikelyEnglish` / `MixedEnJaPreview`）時は `flushPendingAtCursor()` で末尾 `'n'` を `"ん"` へ確定して返す。

### 7.2 入力状態別・プロファイル別 Eat / Pass-Through 一覧（Core 確定分）

> `OFF` 状態は全キー `PassThrough`。Windows Server 固有の IME OFF 未確定保持（`pausedPreedit`）でも `session_manager.cpp::wouldConsumePausedKey` が `ev.hasCtrl()` を全拒否するため全 `Ctrl+*` が `PassThrough`。

| `Ctrl` キー | `IDLE` (`!canUndo`) | `IDLE` (`canUndo`) | `ALPHA` 通常 / `tempAscii` | `BETA`（変換・窓閉） | `GAMMA`（変換・窓開） | `EPSILON`（`msime` 文節編集） | `ETA`（予測選択） |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `Ctrl+BackSpace` | Pass | **Eat** (`Undo`, 周囲削除成功後 `recordUndo`) | **Eat** (`BackspaceChar`) | `mozc`: **Eat** (`→ALPHA`) / `msime`: **Eat** (`→EPSILON`) | `mozc`: **Eat** (`→ALPHA`) / `msime`: **Eat** (`→EPSILON`) | **Eat** (`SegmentEditBackspace`) | **Eat** (`PredictEscape`) |
| `Ctrl+Enter` | Pass | Pass (`lastCommit_` 消去) | **Eat** (`Commit`) | **Eat** (`Commit`) | `mozc`: **Eat** (`CommitOrAction`) / `msime`: **Eat** (`MsImeEnterInGamma`→`BETA`) | **Eat** (`SegmentEditEnter`) | **Eat** (`PredictEnterCommit`) |
| `Ctrl+Z` | Pass | Pass (`lastCommit_` 消去) | `mozc`: **Eat** (`Clear→IDLE`) / `msime`: **Pass** | `mozc`: **Eat** (`→ALPHA`) / `msime`: **Pass** | `mozc`: **Eat** (`→ALPHA`) / `msime`: **Pass** | **Pass** | `mozc`: **Eat** (`PredictEscape`) / `msime`: **Pass** |
| `Ctrl+H` | Pass | Pass (`lastCommit_` 消去) | **Eat** (`BackspaceChar`) | `mozc`: **Eat** (`→ALPHA`) / `msime`: **Eat** (`EnterFlatEditBackspace`) | `mozc`: **Eat** (`→ALPHA`) / `msime`: **Eat** (`ClosePopup`) | **Eat** (`SegmentEditBackspace`) | **Eat** (`PredictEscape`) |
| `Ctrl+M` | Pass | Pass (`lastCommit_` 消去) | **Eat** (`Commit`) | **Eat** (`Commit`) | `mozc`: **Eat** (`CommitOrAction`) / `msime`: **Eat** (`MsImeEnterInGamma`→`BETA`) | **Eat** (`SegmentEditEnter`) | **Eat** (`PredictEnterCommit`) |
| `Ctrl+G` | Pass | Pass (`lastCommit_` 消去) | **Eat** (`Clear→IDLE`) | `mozc`: **Eat** (`→ALPHA`) / `msime`: **Eat** (`→EPSILON`) | `mozc`: **Eat** (`→ALPHA`) / `msime`: **Eat** (`ClosePopup`) | **Eat** (`SegmentEditRollback`) | **Eat** (`PredictEscape`) |
| `Ctrl+U/I/O/P/T` | Pass | Pass (`lastCommit_` 消去) | **Eat** (`F6..F10` 相当→`BETA`) | **Eat** (`F6..F10` 相当) | **Eat** (`F6..F10` 相当) | **Eat** (`F6..F10` 相当) | **Eat** (`F6..F10` 相当) |
| `Ctrl+D` / `Ctrl+Delete` | Pass | Pass (`lastCommit_` 消去) | **Pass** | **Pass** | **Eat** (`PurgeCandidate`, 候補空なら Pass) | **Pass** | **Eat** (`PurgeCandidate`, 候補空なら Pass) |
| `Ctrl+Left` | Pass | Pass (`lastCommit_` 消去) | **Eat** (`MoveCursorHome`) | **Eat** (`SegmentFocusFirst`) | `mozc`: **Eat** (`SegmentFocusFirst`) / `msime`: **Eat** (`CandidateFirst`) | **Eat** (`SegmentEditCursorHome`) | **Eat** (`CandidateFirst`) |
| `Ctrl+Right` | Pass | Pass (`lastCommit_` 消去) | **Eat** (`MoveCursorEnd`) | **Eat** (`SegmentFocusLast`) | `mozc`: **Eat** (`SegmentFocusLast`) / `msime`: **Eat** (`CandidateLast`) | **Eat** (`SegmentEditCursorEnd`) | **Eat** (`CandidateLast`) |
| `Ctrl+Down` / `Ctrl+N` | Pass | Pass (`lastCommit_` 消去) | **Eat** (`MoveCursorEnd`) | **Eat** (`CommitOnlyFirstSegment`) | **Eat** (`CommitOnlyFirstSegment`) | **Eat** (`SegmentEditCommitFirst`) | **Eat** (`PredictNext`) |
| その他全 `Ctrl+*` | Pass | Pass (`lastCommit_` 消去) | Pass | Pass | Pass | Pass | Pass |

### 7.3 フロントエンド別の `Ctrl` 扱いと解消済み／残存差分

- **Windows TSF (`key_translator.cpp::translateRawKeyToIpc` / `classifyKeyEvent`)**:
  - `Ctrl` 付き `PreservedKey` なし（`isImeToggleKey` も `raw.ctrlDown` 除外）。
  - ホワイトリスト制: IDLE は `canUndoLastCommit && Ctrl+BackSpace` のみ、未確定あり時は上記 Core 17 種のみ `QueryServerTestKey` とし、他の `Ctrl+C/V/S/A/Space` 等は IPC 0 回で即 `PassThrough`。
- **Linux Fcitx5 (`mokz_addon.cpp::translateFcitxKey`) / Linux IBus (`frontends/ibus/key_translator.cpp::translateIBusKey`)**:
  - フロント側 `Ctrl` ホワイトリストなし（Fcitx5 は `Super / Hyper / Meta`、IBus は `Mod3 (Hyper) / Mod4 (Super) / Super / Hyper / Meta` 除外後、`Ctrl` 修飾ごと `MokzSession::handleKeyEvent` へ直渡し）。IME トグル（`Ctrl+Space` 等）はフレームワーク側グローバルショートカットへ委任。
  - `tabHeld` / `tab_held` 状態遷移は共通の `mokz::nextTabHeldState()` を使用し、`Ctrl+Tab` / `Alt+Tab` / `Super+Tab` / `Meta+Tab` / `Hyper(Mod3)+Tab` / `ISO_Left_Tab` での誤点灯および離上取りこぼし固着を防止。
- **解消済み事項（Session 4〜7 / v2.5.3 準備パッチ）**:
  - `ETA` 状態の `Ctrl+*` / `BackSpace` 誤確定廃止（`#45` / `#62`）、Undo 周囲削除成功後の遅延 `recordUndo` 確定（`#46` / `tryApplyUndoSnapshotSync` 同期限定）、IDLE Undo クリア条件の全 OS 統一（`#47`）、`history.bin` 単一正本＋Linux 警告ログ出力（`#49`）、`nextTabHeldState()`（`#60`）。
  - Fcitx5 `KeyState::Meta` 除外、IBus `kMetaMask` / `kMod3Mask` 除外と `kTabBlockingMask` への `kMod3Mask` 追加、Windows TSF `LocalMirrorState::undoInvalidatedLocally`（`SetImeOpen` での Undo 復活抑止・IPC 0）および `pausedPreedit` 中の `!mirror.imeOpen && raw.ctrlDown` 即透過（IPC 0）（`#44`）。
- **残存事項（仕様どおり）**:
  - Windows のみ（`pausedPreedit` 中の全 `Ctrl+*` 透過）: IME OFF 未確定保持中は `wouldConsumePausedKey` および TSF 入口ガードにより全 `Ctrl+*` を素通しする。
- **この環境では確認不可（実機検証必須）**:
  - Windows 各アプリ（Chromium / Electron / Office / ターミナル / UWP）による `OnTestKeyDown` 到達前のアクセラレータ横取り、および `SetSelection`/`ShiftStart` 周囲削除の実動作。
  - Linux デスクトップ（GNOME / KDE / Wayland `text-input-v3` / XIM / GTK / Qt / Electron）による `Ctrl+Space`・`Ctrl+BackSpace`・`Ctrl+D`・`Ctrl+N` 横取りと `SurroundingText` 対応状況。
  - JIS/US/欧州配列（AltGr）や CapsLock ON 時の `ToUnicodeEx` / XKB 実キー値。

---

## 8. クロスプラットフォーム再現性マトリクス

| 機能 | Windows TSF | Linux Fcitx5 | Linux IBus | 差分・制約・確認状況 |
| --- | --- | --- | --- | --- |
| 基本変換・文節伸縮 | 同等（3 種下線、`EPSILON` 編集中文節を点線区別） | 同等（2 種属性、`EPSILON` 視覚区別なし） | 同等（2 種属性、`EPSILON` 視覚区別なし） | コアロジック共通。視覚属性のみ TSF が細分化 |
| 候補選択（キーボード/クリック） | 同等（`Tab+1..9` + クリック） | 同等（`Tab+1..9` + クリック） | 同等（`Tab+1..9` + クリック + パネルボタン） | 3 環境とも実装済み |
| 複数列グリッド候補 | **対応**（`windowsTsfGrid()` 最大 4 列×9 行） | **非対応**（`singleColumnList()` 1 列固定） | **非対応**（`singleColumnList()` 1 列固定） | Linux は `GAMMA` 左右=常に文節移動、`ETA` 左=NoOp/右=確定 |
| Undo (`Ctrl+BackSpace`) | 対応（TSF 同期 `tryApplyUndoSnapshotSync`＋遅延確定） | 対応（`SurroundingText` 検証＋遅延確定） | 対応（`SurroundingText` 検証＋遅延確定） | 失敗時 `abortUndoCommit()`・IDLE 破棄条件とも全 OS 統一済み。実機アプリ依存は未確認 |
| 一時英数（`Shift+英字`） | Core＋UI 連動（タスクバー「あ→A」、半角/全角解除） | Core のみ（UI 表示非連動） | Core のみ（UI 表示非連動） | 入力遷移は共通、UI 連動は TSF のみ |
| IME ON/OFF・未確定保持 | 自前管理（5 種 `PreservedKey`、`pausedPreedit` で未確定保持） | フレームワーク委任（切替時 `commitOnDeactivate()` 確定） | フレームワーク委任（切替時 `commitOnDeactivate()` 確定） | 未確定保持トグルは Windows 固有 |
| ユーザー辞書自動リロード | 1 秒 `WM_TIMER`＋`CreateSession`（フォーカス移動不要） | イベント駆動（`activate`/`getConfig`/`reloadConfig`） | イベント駆動（`init`/`focus_in`/`enable`） | パスは `resolveDefaultUserDictPath()` で全 OS 統一済み |
| ユーザー辞書 import/export | CLI 両対応＋GUI インポート（D&D モーダル）＋GUI エクスポート（「辞書を書き出す…」`PreserveExistingParent`） | CLI 両対応、GUI なし | CLI 両対応、GUI なし | CLI・書き出し保護契約は全 OS 共通 |
| 学習履歴 & 破損警告可視化 | `history.bin` 単一正本復旧＋`mokz_server.log` へ Warn 出力 | `history.bin` 単一正本復旧＋`FCITX_WARN` 出力 | `history.bin` 単一正本復旧＋`g_warning` 出力 | 3 環境とも初回／リロード時（`learning: false→true` 含む）警告ログ対応済み |
| 設定ホットリロード・GUI | 1 秒タイマー＋`mokz_settings.exe`＋`configure.{ps1,bat}`（互換残置・`#61`）＋CLI | イベント駆動＋`fcitx5-configtool`＋CLI | イベント駆動＋CLI のみ（GUI なし） | 5 項目公開スキーマ＋`commit_on_segment_move` 温存は共通 |
| アイコン・テーマ連動 | 4 色埋込＋`Apps/SystemUsesLightTheme`・ハイコントラスト・DPI 連動 | 静的 `kelp` 配置（`"mokz"` 統一済み） | 静的 `kelp` 配置（`"mokz"` 統一済み、強調色ハードコード） | 動的テーマ連動は Windows のみ |
| フォーカス喪失時挙動 | `Commit` 送出（末尾 `'n'` フラッシュ）＋未確定なしでも `LeftContextBuffer` クリア | `deactivate` で `commitOnDeactivate()` 明示確定（末尾 `'n'` フラッシュ） | `IBUS_ENGINE_PREEDIT_CLEAR` + `commitOnDeactivate()` 明示確定（末尾 `'n'` フラッシュ） | 3 環境とも明示確定＋末尾 `'n'` フラッシュに統一（Wayland/X11 実機未確認） |
| スリープ復帰・クラッシュ復旧 | `power_event` ログ＋初回 `Timeout` 1 回リトライ＋`imeOpen` 再同期＋プロセス分離＋CB＋タスク再起動 | インプロセス（C++ 例外ガードのみ、SIGSEGV は `fcitx5` 道連れ） | 別プロセス（例外ガード＋IBus 側再起動） | スリープ復帰実挙動は **この環境では確認不可** |

---

## 9. 環境別検証境界・CI・リリース手順（DoD）

### 9.1 検証環境の担当範囲

| 環境 | 検証できる範囲 | 検証できない範囲（確認不可） |
| --- | --- | --- |
| **`fedora-dev`（本 Linux 環境）** | Linux C++20 ビルド・`ctest` 25 スイート・`mokz --version`・`bash -n PKGBUILD`・`dict_tools/*.bin` 3 点ヘッダ検証・OS 非依存ロジック（`mokz_ipc`, `mokz_tsf_logic`, `mokz_server_core`） | Windows MSVC ビルド/リンク/`.rc`/`.ps1`、ベースモデル 3 点（`dict.bin`, `kenlm.binary`, `reranker.bin`）実推論、Windows/Linux 実デスクトップ GUI 挙動 |
| **Linux CI (`ci.yml::verify`)** | Ubuntu 22.04/24.04・Fedora・Arch のビルド・`ldd`・`ctest` 25 件・擬似 `install.sh`・`.deb` 生成＆アイコン検証 | 実デスクトップ（Wayland/X11）入力、`install.sh` 経由のアイコン配置（ステージング未コピー） |
| **Windows CI (`ci.yml::verify-windows-msvc`)** | MSVC x64（24 CTest）・x86（2 CTest）ビルド・`/W4 /permissive-` 警告・`.rc` 埋込・ZIP パッケージ生成（モデル 6 点同梱） | `install.ps1` 実機導入、`regsvr32`、Explorer タスクバー表示、AppContainer、スリープ復帰、実変換品質 |
| **Windows 実機** | TSF 実入力、タスクバーアイコン・`あ / A`、スリープ復帰、`mokz_server.log`、`mokz_ipc_cli.exe --interactive` 実モデル変換、AppContainer / UAC | （Linux 固有 Fcitx5/IBus 挙動） |

### 9.2 変更領域別 DoD チェックリスト

- **全変更共通**: `cmake --build build -j && ctest --test-dir build --output-on-failure`（新規警告 0）、`README.md`・`docs/SPEC.md` 整合確認、クロス OS 影響検討。
- **Windows 専用コード / `.rc` / `.ps1` 変更**: `.ps1` は UTF-8 BOM + LF 維持、作業ブランチで `gh workflow run ci.yml --ref <branch>` を実行し Windows MSVC x64/x86 全通過＋新規警告 0 を確認。Windows 固有・スリープ復帰 Issue は**必ず実機再現コマンドとログ確認を完了条件とし、CI 緑のみで閉じない**。
- **エンジン / 辞書 / モデル変更**: 実モデル A/B 評価・退行確認（`dict.bin`/`kenlm.binary`/`reranker.bin` 存在環境で実行）。
- **バージョン bump 対象（リリース前）**:
  1. `CMakeLists.txt::project(fcitx5-mokz VERSION X.Y.Z ...)`
  2. `packaging/arch/PKGBUILD::pkgver`
  3. `README.md` の配布ファイル名・タグリンク・導入コマンド
  4. `release.yml::build-linux` 同一正規表現での `CMAKE_V == PKG_V == <tag version>` 一致確認＋`./build/cli/mokz --version` 確認
- **リリース手順**: 作業ブランチ CI 全緑 → `main` へ `--ff-only` マージ＆push → `git tag -a vX.Y.Z -m "Mokz vX.Y.Z"` ＆push → `Multi-Distro CI` (`main`) と `Release` (`vX.Y.Z`) 完了監視 → 手動リリースノート反映（`gh release edit vX.Y.Z --title "vX.Y.Z" --notes-file ...`、`release.yml` の既存ノート保護または更新後 `isDraft=false`/`isPrerelease=false`/全アセット SHA-256 一致確認）。
- **GitHub メタ情報統一ルール**:
  - タグ: `vX.Y.Z`（プレリリースのみ `-rc.N` 等）。ローカル専用実験タグやタグ参照ズレを作らない。
  - ラベル: タイトル角括弧接頭辞（`[Bug][UI]` 等）を増やさず、GitHub ラベル（既定 `bug` / `enhancement` / `documentation` / `question`＋必要に応じ少量 `area:*`）へ統一する。
  - Topics: 小文字 kebab-case で既存 12 件を基準に維持。

---

## 10. 既知の制約・未解決 Issue（`gh issue list --state open` 全 17 件）

| # | タイトル | ラベル | 状況・残件 | URL |
| --- | --- | --- | --- | --- |
| `#40` | モデル再学習（mokz-models-v2.5.0）: 「いいんだけど → 委員だけど」等の口語誤変換改善 | `enhancement` | Phase 4（モデル再学習・A/B）。`v2.5.2` 実機再現例 `いいんだよが` を追記済み（Phase 3 ダンプ対象に含める） | https://github.com/kuwafu/mokz/issues/40 |
| `#41` | reranker_v2 / 学習・推論パイプラインの保留 3 点整合（モデル世代更新） | `enhancement` | Phase 4（モデル世代更新・A/B 評価） | https://github.com/kuwafu/mokz/issues/41 |
| `#42` | Windows 設定 UI（mokz_settings.exe）へ「辞書を書き出す…」導線を追加 | `enhancement` | 実装済み・Phase 2 Windows 実機確認待ち | https://github.com/kuwafu/mokz/issues/42 |
| `#44` | Ctrl + 他キーの組み合わせ挙動の棚卸し・クロスOS整理 | `documentation` | 棚卸し・コード整合済み・Phase 2 実機確認待ち | https://github.com/kuwafu/mokz/issues/44 |
| `#46` | Undo 周囲削除失敗時でも recordUndo 先行＋キー消費され無反応に見える | `bug` | 遅延確定実装済み・Phase 2 実機確認待ち | https://github.com/kuwafu/mokz/issues/46 |
| `#52` | mokz dict export が出力先親フォルダの Windows DACL を上書きする（AUD-01） | `bug` | `PreserveExistingParent` 実装済み・Phase 2 Windows 実機確認待ち | https://github.com/kuwafu/mokz/issues/52 |
| `#53` | install.ps1 が非安全な -InstallDir でも TSF COM DLL を HKLM 登録する（AUD-02） | `bug` | `install.ps1` 修正済み。残件 `install.bat` AUD-13（`$p`/`$p.ExitCode` null 非 `0` 終了＋ブロック内 `exit /b` 伝播）を未コミット修正済み（Windows 実機未確認） | https://github.com/kuwafu/mokz/issues/53 |
| `#55` | CapsLock ON 時の ShiftUpper 誤判定と GAMMA Shift+Space 前候補非対応（AUD-06） | `bug` | 修正済み・Phase 2 実機確認待ち | https://github.com/kuwafu/mokz/issues/55 |
| `#59` | TSF scheduleWarmup の PipeClient::mutex_ 長時間保持と Deactivate 中断不可（AUD-07） | `bug` | 修正済み・Phase 2 Windows 実機確認待ち | https://github.com/kuwafu/mokz/issues/59 |
| `#60` | クロス OS 差分整理：tabHeld 固着・環境変数パス分裂・IBus focus_out "n"（AUD-14, AUD-15） | `bug` | 修正済み・Phase 2 実機確認待ち | https://github.com/kuwafu/mokz/issues/60 |
| `#61` | LLM 製過剰設計・死にコード削減（MappedUserDict / 三重履歴 / 死にメンバ / 重複ヘルパー）（AUD-17, AUD-18, AUD-21, AUD-22） | `enhancement` | 削減実装済み。`packaging/windows/configure.{ps1,bat}` は互換残置方針（削除しない） | https://github.com/kuwafu/mokz/issues/61 |
| `#62` | MS-IME / Mozc 互換ギャップ：変換・無変換キー、F9/F10 サイクル、ETA+BS、Ctrl+H/M/G・U/I/O/P/T、z 記号（AUD-19, AUD-20） | `enhancement` | 一部実装済み・残キー/再変換仕様と Phase 2 実機確認待ち | https://github.com/kuwafu/mokz/issues/62 |
| `#64` | 未登録カタカナ＋長音「ー」が 1 文字ずつ分裂し「ー」が後続助詞を吸収する（例: ワンライナーという） | `bug` | 応急修正（`v2.5.3`）・Phase 3 実モデルダンプ確認待ち | https://github.com/kuwafu/mokz/issues/64 |
| `#65` | 複数文節・助詞付き文節で辞書完全一致候補が欠落する（例: きがいがある → 気概が 消失） | `bug` | Step 6 拡張（`v2.5.3`）・Phase 3 実モデルダンプ確認待ち | https://github.com/kuwafu/mokz/issues/65 |
| `#66` | 可能動詞「羽織れる（はおれる）」が変換候補に出ない（れる／られる・可能形の辞書/分割抜け調査） | `bug` | 未着手・Phase 3 実モデルダンプ切り分け待ち | https://github.com/kuwafu/mokz/issues/66 |
| `#67` | 確定済み履歴（history.bin）が複数文節・BETA/GAMMA切替・Step 6で照合漏れし Δ_hist = 0 になる | `bug` | 未コミット最小修正済み（`tests/test_issue_regressions.cpp` の MSVC `C4456` 警告解消含む・Linux 25/25 `ctest` 通過） | https://github.com/kuwafu/mokz/issues/67 |
| `#68` | 学習履歴の効き（Δ_hist 上限/半減期64 tick・ALPHA自己写像）見直しと、負けた1位への軽微減点（demotion）要否検討 | `enhancement` | Phase 4（実機 `history.bin` ダンプ・パラメータ A/B・demotion 要否検討） | https://github.com/kuwafu/mokz/issues/68 |

- **Phase 3 実モデル・`history.bin` ダンプ確認語群（一括診断対象）**: `いいんだけど` / `いいんだよが`（`#40`）、`ワンライナーという`（`#64`）、`きがい` / `きがいがある`（`#65`）、`はおる` / `はおれる` / `はおれ` / `うえからはおれる`（`#66`）、実機 `history.bin` 記録キー・自己写像・`Δ_hist`（`#67`, `#68`）。
- **CI / Release 運用状況（Session 1〜7・Phase 0 クローズ反映済み）**:
  - `#43`, `#50`, `#54`, `#57`, `#58` は `v2.5.2`〜`v2.5.3` のコード・CI 全通過および完了条件確認の上でクローズ済み。
  - `.github/workflows/ci.yml::verify` は `PKG_VERSION` を `CMakeLists.txt` から動的検証済み。`README.md::ビルド` の Fedora 依存に `glibc-gconv-extra` を記載済み。
  - `.github/workflows/release.yml::publish-release` の自動生成テンプレートは汎用化済みで、IPC v4→v5 非互換（更新時のアプリ再起動／再サインイン必須）の注意書きを反映済み。
