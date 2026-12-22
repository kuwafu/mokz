# Mokz

C++20 製の完全ローカル日本語 IME です（**非 LLM・`llama.cpp` 不要・GPU 不要・外部通信ゼロ**）。
文章生成は行わず、**辞書 + 4-gram 言語モデル + 品詞連接行列で候補を生成**し、**軽量識別モデル（Bi-CNN + GBDT）で候補を並び替え**ます。
単一コア（`mokz_core`）を **Windows 10/11（TSF）** と **Linux（Fcitx5 / IBus）** で共有し、設定正本 `config.ini` 1 枚で **Mozc 互換 / MS-IME 互換** を切り替えられます。

> 現行バージョン: **`2.2.3`**（[CMakeLists.txt](CMakeLists.txt) / [mokz.conf](packaging/conf/addon/mokz.conf)）。`config.ini` / `mokz config` / `mokz_settings.exe`（通知領域トレイ対応）/ テーブル駆動 `MokzSession` / `user_dict.tsv` / IPC v4（確定取消 Undo・グリッド列数連携）/ ホットリロードを収録しています。

---

## 概要サマリー

| 項目 | 現行仕様・確認済み値 |
| --- | --- |
| LLM / GPU / 通信 | 非内蔵（`llama.cpp` 不要・GPU 不要・外部通信ゼロ） |
| 候補生成（Stage 1） | MARISA-Trie 辞書 + 8-bit 量子化 4-gram KenLM + 品詞連接行列 + 厳選英語辞書 + OOV 限定 1D-CNN BIO Tagger |
| 候補並び替え（Stage 2） | 既定 `CnnGbdtV2`（Bi-CNN + GBDT/LambdaMART、126 木 / 69 特徴量）。`reranker_v2.bin` 不在時は 2 層 INT8 GRU（`GruV1`）へフォールバック |
| 動的メモリ確保方針 | 探索・リランカーのスクラッチ領域を `EngineWorkspace` に事前確保して再利用（`RerankerV2` は推論時動的確保ゼロ、GCC `-Wstack-usage=8192` 準拠） |
| v2 追加アセット合計 | **743,936 B（726.5 KiB）**（`en_dict.bin` + `bio_tagger.bin` + `reranker_v2.bin`、リポジトリ同梱） |
| Windows 生成物サイズ | `mokz_server.exe` 1,242,112 B / `mokz_settings.exe` 301,056 B / `mokz_tsf_x64.dll` 301,056 B / `mokz_tsf_x86.dll` 254,464 B / `mokz.exe` 300,544 B（`v2.2.3` リリースビルド実測、静的 CRT） |
| 対応 OS / フロントエンド | Windows 10/11（TSF x64/x86 + 常駐サーバー）/ Linux（Fcitx5・IBus） |
| GUI フレームワーク依存 | ゼロ（Electron / Qt 非依存）。設定 UI は別プロセスの軽量 Win32 GUI `mokz_settings.exe`（通知領域の `mokz_server.exe` アイコンから起動可、初回ウィザード・互換用 PowerShell + WinForms 同梱、TSF DLL 非同梱） |
| CI 検証マトリクス | Ubuntu 22.04 / 24.04・Fedora・Arch Linux・Windows MSVC x64 / x86（[ci.yml](.github/workflows/ci.yml)） |

※ ベース辞書 3 点（`dict.bin` / `kenlm.binary` / `reranker.bin`）は本リポジトリ未同梱で、CI では `v1.0.1` リリースアーカイブから取得します。常駐メモリ（RSS）と変換レイテンシの最新実測ログはリポジトリ内にないため、上記表には記載していません（[ベンチマーク](#ベンチマーク) 参照）。

---

## 主な特徴

- **純粋 C++20・軽量変換コア（`mokz_core` / `hp_ime_static`）**
  - ゼロコピー読込（Linux: `mmap` + `madvise(MADV_WILLNEED)`、Windows: `CreateFileMappingW` + `MapViewOfFile` + `PrefetchVirtualMemory`）。
  - すべてのバイナリセクションを 64 バイト境界に配置し、パースやヒープコピーなしで直接参照。
  - `marisa-trie` は静的リンク。外部 ML ランタイム不要。
  - SIMD 対応: 既定の `RerankerV2Engine`（`CnnGbdtV2`）はコンパイル時 SSE4.1 / AVX2（`_mm_madd_epi16` 4 チャネルタイリング）＋ スカラフォールバック。フォールバックの `RerankerEngine`（`GruV1`）は起動時 CPUID / `xgetbv(0)` 判定による TU 分離ディスパッチ（AVX-512 / AVX2+FMA / Scalar）。
- **1 コア × 3 フロントエンド共通化**
  - Windows はホストアプリにロードされる薄い TSF TIP DLL（`mokz_tsf_x64.dll` / `mokz_tsf_x86.dll`、`mokz_core` 非リンク、`/MT`・`/guard:cf`、`DllMain` Loader Lock 回避）と、64bit 常駐変換サーバー `mokz_server.exe` を Named Pipe IPC v4 で分離。
  - Linux は Fcitx5 アドオン（`libmokz.so`）と IBus エンジン（`ibus-engine-mokz`）が同じ `mokz_core` を使用。
  - IPC v4（[protocol.hpp](frontends/windows/ipc/include/mokz/ipc/protocol.hpp)）は固定 24 バイトヘッダ + 明示 LE シリアライズ。`protocol_version` 不一致（旧 v1〜v3 混在）時は `HeaderError::VersionMismatch` で安全に切断。AppContainer / LPAC 向け SDDL と二段トークン認証（`TokenUser` / `TokenSessionId` 一致検証）を実装。
- **GUI フレームワークゼロ・設定正本 `config.ini` 1 枚**
  - `profile` / `user_dict` / `learning` の 3 項目のみを公開し、CLI（`mokz config`、C++20 標準ライブラリのみ）で対話・非対話の双方から更新可能。
  - Windows の設定画面は別プロセスの軽量 Win32 GUI `mokz_settings.exe`（スタートメニュー「Mokz 設定」、通知領域の `mokz_server.exe` アイコンのダブルクリック／右クリックから起動。TSF DLL に UI を混在させません）。初回ウィザード・互換用途として PowerShell + WinForms（`configure.bat` / `configure.ps1`、`ps2exe` 不使用）も同梱します。
- **テーブル駆動プロファイル切替（Mozc 互換 / MS-IME 互換）**
  - `MokzSession` を `(State, Key) -> Command` テーブル駆動で実装（1 バイナリ、プロファイル別の別ビルドなし）。
  - `mozc`（既定）では `ε`（文節編集 `SEGMENT_EDITING`）が `static_assert` で到達不能。`msime` のみ `ε` を隔離サブ状態として利用可能。
  - 予測変換（`Tab` / `↓` / `PgDn`、`Tab+1..9`）は独立サブ状態 `η`（`CONVERT_STAGE1`）として変換候補窓（`γ`）と分離。
  - 設定・ユーザー辞書の変更は再インストール・DLL 再登録なしで反映（変換ホットパスでは `stat()` ゼロ。`mokz_server` は 1 秒保守タイマー／`CreateSession` 時、Fcitx5 は `activate()` 時、IBus は初期化／`focus_in()`／`enable()` 時に `mtime`・サイズ変化を検知し、プロファイル切替は未確定入力がないタイミングで適用）。
- **シームレス日英入力・スコア調整**
  - `DualInputBuffer` でかな文字列と生 ASCII 列の 1 対 1 座標対応を維持し、`en_dict.bin`（名詞・技術用語 35,000 語）の並列ラティス注入と `bio_tagger.bin`（OOV 限定 1D-CNN）による英日境界判定を実施。
  - `NodeScoringConfig`（[node_scoring_config.hpp](third_party/hp-ime/include/node_scoring_config.hpp)）に単体漢字・短単語・英単語・アラビア数字・4-gram UNK バックオフのコスト定数を集約。
  - `SingleKanjiDict`（3,726 読み、Mozc `single_kanji.tsv` 由来、二分探索）、数詞・助数詞変換（`NumberConverter`）、記号・ギリシア文字全 24 文字（`SymbolDict`）を内蔵。
- **手動ユーザー辞書・自動学習の非破壊 ON/OFF**
  - `user_dict.tsv` と学習履歴（`HistoryManager` / `DecayHistory`）を個別に ON/OFF 可能。OFF 時はファイルを削除せずメモリ上の読込・適用（`learning` は書込も）のみ停止し、誤変換の切り分けや素の辞書での比較に利用可能。
- **堅牢な配布・保守基盤**
  - Windows `install.ps1` / `uninstall.ps1` は旧 `mokz_server.exe` 安全停止、ロック中 DLL の退避＋再起動後削除予約を伴う原子差し替え（失敗時ロールバック）、フルパス呼出・リパースポイント保護、AppContainer RX 権限付与（`icacls /L`）を実行。
  - Multi-Distro CI（Ubuntu 22.04 / 24.04・Fedora・Arch Linux・Windows MSVC x64 / x86）でビルド・`ldd` 依存検証・CTest を自動実行。

---

## モデル・辞書アセット構成

| ファイル | 格納元 | サイズ | 確認済み構造・役割 |
| --- | --- | --- | --- |
| `dict.bin` | ベース配布 (`v1.0.1`) | 61,342,848 B ※1 | `MYIMEDIC` v1。MARISA-Trie + 12 B `WordToken` + Mozc 品詞連接行列（`pos_count=2,672`） |
| `kenlm.binary` | ベース配布 (`v1.0.1`) | 9,600,576 B ※1 | `MYKENLM4` v1。8-bit 量子化 4-gram 言語モデル（`QuantCodebook` 7,168 B） |
| `reranker.bin` | ベース配布 (`v1.0.1`) | 513,088 B ※1 | `MYGRULM1` v1。2 層 INT8 GRU（`embed=64, hidden=128`）。`reranker_v2.bin` 不在時のフォールバック |
| `en_dict.bin` | リポ同梱 (`dict_tools/`) | 483.6 KiB (495,168 B) | `MOKZENDC` v1。35,000 語（Tier 1: 32,285 / Tier 2: 2,715）の厳選英語辞書 |
| `bio_tagger.bin` | リポ同梱 (`dict_tools/`) | 54.4 KiB (55,744 B) | `MOKZBIO1` v1。OOV 限定 3 層 1D-CNN（`vocab=128, max_len=64, embed=64, hidden=64, kernels=5/3/3, 4 classes, 53,700 params`） |
| `reranker_v2.bin` | リポ同梱 (`dict_tools/`) | 188.5 KiB (193,024 B) | `MYRNKV2` v1。Bi-CNN（`vocab=2,863, emb=32, c1a=16, c1b=16, c2=32, fc1=16, out=5`）+ GBDT（126 木 / 69 特徴量 / 3,544 ノード） |
| 単漢字辞書 | `mokz_core` 内蔵 | — | 3,726 読み（Mozc `single_kanji.tsv` 由来、O(log N) 二分探索） |

※1: `dict.bin` / `kenlm.binary` / `reranker.bin` は本リポジトリ未同梱で、CI（[.github/workflows/release.yml](.github/workflows/release.yml)）は `v1.0.1` リリースアーカイブ（SHA-256 検証付き）から取得します。上記バイト数は `v2.2.3` リリース ZIP ビルドログ実測値です。

---

## インストール

[GitHub Releases](https://github.com/kuwafu/mokz/releases) の配布物を使用します（`2.1.1` 以降、`release.yml` が生成するファイル名基準）。

| 対象環境 | 配布ファイル |
| --- | --- |
| Windows 10 / 11 (x64) | `mokz-v<VERSION>-windows-x64.zip` |
| Ubuntu / Debian (amd64) | `mokz_<VERSION>_amd64.deb` |
| Linux 汎用 (x86_64) | `mokz-v<VERSION>-x86_64.tar.gz` |
| Linux ソースコード版 | `mokz-v<VERSION>-source.tar.gz` |

### Windows 10 / 11 (x64)

1. ZIP を任意のフォルダへ**すべて展開**します（ZIP 内から直接実行しない）。
2. 展開フォルダ直下の `install.bat` をダブルクリックし、UAC で「はい」を選択します。
   - SmartScreen が表示された場合は「詳細情報」→「実行」。
   - 配置先は `C:\Program Files\Mokz` です。`mokz_server.exe`・`mokz_settings.exe`・`mokz_tsf_x64.dll`・`mokz_tsf_x86.dll`・`mokz_ipc_cli.exe`・`mokz.exe`・辞書データ（および互換・初回ウィザード用 `configure.ps1` / `configure.bat`）が配置されます。
   - 対話実行時はインストール末尾で初期設定ダイアログが開きます（非対話／自動化時は `install.ps1 -NoWizard`）。
3. タスクバーの言語切替または `Win + Space` で **Mokz Japanese IME** を選択します。
4. 更新前から起動中のアプリに最新 DLL を反映するには、該当アプリの再起動または再サインインを行ってください。
5. アンインストールは展開フォルダ直下の `uninstall.bat` を実行します（`%LOCALAPPDATA%\Mokz` の設定・辞書・学習履歴は残ります）。

#### Windows での設定の開き方（再インストール不要で反映）
- **通知領域アイコン**: タスクトレイの `Mokz` アイコン（`mokz_server.exe`）をダブルクリック、または右クリック →「設定...」（フォルダや `user_dict.tsv` もここから開けます）
- **スタートメニュー**: 「Mokz 設定」
- **直接起動 / CLI**: `C:\Program Files\Mokz\mokz_settings.exe` または `mokz.exe config`（互換・初回ウィザード用の `configure.bat` / `configure.ps1` も同梱）

### Linux

#### Ubuntu / Debian（`.deb`）

```bash
sudo apt install ./mokz_<VERSION>_amd64.deb
```

配置先: `/usr/lib/x86_64-linux-gnu/fcitx5/libmokz.so`、`/usr/libexec/ibus-engine-mokz`、`/usr/share/ibus/component/mokz.xml`、`/usr/bin/mokz`、`/usr/share/fcitx5/mokz/`。`postinst` は完全非対話で、`mokz config` の案内のみ出力します。

手元ビルドやリリースアーカイブから `.deb` を生成する場合:

```bash
./packaging/deb/build-deb.sh --archive /path/to/mokz-v<VERSION>-x86_64.tar.gz
./packaging/deb/build-deb.sh --from-build --build-dir ./build --data-dir /usr/share/fcitx5/mokz
```

#### 汎用バイナリアーカイブ（Fedora / Ubuntu / Arch / x86_64）

```bash
tar -xzf mokz-v<VERSION>-x86_64.tar.gz
cd mokz-v<VERSION>-x86_64
sudo ./install.sh
```

- **Fcitx5**: X11 は `fcitx5 -r -d`、Wayland は再ログイン後、Fcitx5 設定から **Mokz** を追加。
- **IBus**: 一般ユーザー権限で `ibus write-cache && ibus restart` 実行後、設定から「日本語 → **Mokz**」を追加（`mokz.xml` は `<layout>default</layout>`）。

#### Arch Linux（`PKGBUILD`）

同梱の [packaging/arch/PKGBUILD](packaging/arch/PKGBUILD) を使用できます（`source` は現行の `mokz-v${pkgver}-x86_64.tar.gz` を参照します）。

---

## 基本操作・プロファイル別キーバインド

既定プロファイルは **`mozc`** です。`config.ini` / `mokz config` / Windows 設定 UI（`mokz_settings.exe`・通知領域アイコン・スタートメニュー「Mokz 設定」、互換用 `configure.bat`）で `msime` へ切り替えられます。

状態記号: `IDLE` = 未入力、`α` = 読み入力中、`β` = 変換済み（候補窓閉）、`γ` = 変換済み（候補窓開）、`ε` = 文節読み編集（`msime` 専用）、`η` = 予測候補選択（`Tab` / `↓` / `PgDn` 起点の隔離サブ状態）。

### 共通操作

| キー | 動作 |
| --- | --- |
| `半角/全角` / `Alt + \`` | 日本語（あ）⇔ 英数（A）切替（Windows では未確定文字列を保持したまま切替） |
| 印字文字（`β` / `γ` / `η` 中） | 現在の変換を自動確定し、新規読み入力（`α`）を開始 |
| `Shift + 英字 (A-Z)` | 未確定日本語を保持したまま一時英語入力モードへ切替（確定または日本語戻り目で復帰） |
| `Space`（`IDLE`） | 日本語モード中は全角スペース U+3000（`Shift+Space` で半角 U+0020）。英数モード時は透過 |
| `Space`（`α`） | 連文節変換開始 → `β`（候補窓は閉じたまま） |
| `Space` / `Shift + Space`（`β` / `γ`） | 次候補 / 前候補を選択 → `γ` |
| `Tab` / `Shift + Tab`（`α`） | 予測候補選択 → `η`（候補あり時） |
| `Tab + 1`〜`9`（`γ` / `η`・`α` サジェスト中） | 番号で候補選択確定（単体数字キーは通常入力） |
| `←` / `→`（`β` / `γ`） | 隣接文節へフォーカス移動（通常時は候補窓を開いたまま `γ` 維持。Windows 複数列グリッド時は端列越えで移動） |
| `Shift + ←` / `→`（`β` / `γ`） | フォーカス文節を伸縮して再分割 |
| `Ctrl + ↓` / `Ctrl + N`（`β` / `γ`） | 先頭文節のみ部分確定し、残りを先頭文節として継続 |
| `Ctrl + BackSpace`（`IDLE`） | 直前確定の取り消し Undo（`mozc` / `msime` 共通、周囲テキスト完全一致時のみテキスト復元。学習履歴は非ロールバック） |
| `Ctrl + D` / `Ctrl + Delete`（`γ` / `η`） | 選択中の学習履歴候補を削除（`learning = false` 時は no-op） |
| `F6`〜`F10` | ひらがな / 全角カタカナ / 半角カタカナ / 全角英数 / 半角英数へ変換 → `β` |

- 履歴削除キーは旧 `Shift + BackSpace` / `Shift + Delete` から `Ctrl + D` / `Ctrl + Delete`（`γ` / `η` 限定）へ移行しています。
- Windows TSF では `OFF` 時に `Ctrl+*` を IPC 0 回でアプリへ透過し、`IDLE` 時は直前確定が有効なときの `Ctrl+BackSpace` のみ転送、変換中のみ 9 キー（`Ctrl+Z` / `Ctrl+N` / `Ctrl+Enter` / `Ctrl+BS` / `Ctrl+←` / `Ctrl+→` / `Ctrl+↓` / `Ctrl+D` / `Ctrl+Delete`、`Ctrl+Shift/Alt/Win` 併用は除外）を転送します。

### `mozc`（既定）と `msime` の主な差分

| キー | 状態 | `mozc` | `msime` |
| --- | --- | --- | --- |
| `Enter` / `Ctrl+Enter` | `γ` | 通常確定（アクション項目は展開） | 候補を確定して窓を閉じる → `β`（アクション項目は展開） |
| `Escape` | `β` | 読みへ全戻し → `α` | 選択文節を読みに戻す → `ε` |
| `Escape` | `γ` | 読みへ全戻し → `α` | 候補窓を閉じる（選択保持）→ `β` |
| `Escape` | `ε` | （到達不能） | 編集開始前の `β` / `γ` へロールバック |
| `Shift + Escape` | `β` / `γ` / `ε` | 読みへ全戻し → `α` | 読みへ全戻し → `α` |
| `Ctrl + Z` | `α` / `β` / `γ` | 消去（`α`）または読みへ全戻し（`β`/`γ`） | アプリへ透過 |
| `BackSpace` | `β` | 読みへ全戻し → `α` | 確定前全文を漢字混じりのまま `α` へ展開し末尾 1 文字削除（B2 フラット編集・学習非汚染） |
| `BackSpace` | `γ` | 読みへ全戻し → `α` | 候補窓を閉じる（選択保持）→ `β` |
| `Delete` | `β` | 読みへ全戻し → `α` | 全読み展開して先頭 1 文字削除 → `ε` |
| `Delete` | `γ` | 読みへ全戻し → `α` | 候補窓を閉じる（選択保持）→ `β` |
| `Ctrl+BS` / `Shift+BS` | `β` / `γ` | 読みへ全戻し → `α` | 選択文節を読みに戻す → `ε` |
| `↑` / `↓` / `PgUp` / `PgDn` / `Shift+↑/↓` | `β` | 候補選択 / ページ移動 → `γ` | 無効（消費・透過しない） |
| `Home` / `End` / `Ctrl+←` / `Ctrl+→` | `γ` | 先頭 / 末尾文節へ移動 | 先頭 / 末尾候補へ移動 |

- `msime` の `ε` で編集中文節を 0 文字にしても `ε` のまま待機し、追加の `BS` / `Delete` で隣接文節を削りません。`←` / `→` / `Shift+←` / `Shift+→` で空文節を破棄して `β`（全空なら `IDLE`）、`Enter` で残り全文確定、`Space` で再変換、`F6`〜`F10` で文字種変換、`Ctrl+↓` / `Ctrl+N` で先頭文節部分確定、印字文字で同位置打ち直しが可能です。

---

## 設定・ホットリロード

### 配置パス

| OS | 設定ファイル (`config.ini`) | ユーザー辞書 (`user_dict.tsv`)・学習履歴 |
| --- | --- | --- |
| Windows | `%LOCALAPPDATA%\Mokz\config.ini` | `%LOCALAPPDATA%\Mokz\` |
| Linux | `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini` | `$HOME/.local/share/fcitx5/mokz/` |

※ 環境変数 `MOKZ_CONFIG_PATH` が設定されている場合は `config.ini` のパスとして最優先されます（IBus のユーザーデータディレクトリは `MOKZ_USER_DATA_DIR` で上書き可能）。

### `config.ini` スキーマ

```ini
# UI 公開項目（3項目固定）
profile = mozc                 # mozc | msime
user_dict = true               # true | false（手動 TSV ユーザー辞書）
learning = true                # true | false（自動学習・変換履歴）

# 上級者向け非公開項目（UI 非表示）
# true: β および γ（1 列時）で → により先頭文節を部分確定して進む（複数列グリッド表示中はグリッド移動継続）
commit_on_segment_move = false # false | true
```

- 文字コードは UTF-8（BOM 任意）。`#` および `;` 以降をコメントとして無視し、キー・値は小文字化して解釈します。
- ファイル欠損時は自動作成せず既定値で起動します。異常値があるキーのみ既定値へフォールバックし、診断ログへ警告を記録します。

### `mokz config` CLI（依存ゼロ）

```bash
# 対話式ウィザード（TTY 専用。非 TTY では終了コード 2）
mokz config

# 非対話更新（複数指定可。未指定キーや commit_on_segment_move は保持）
mokz config --profile mozc --user-dict on --learning off

# 有効設定と config.ini パスの表示
mokz config --show

# 既定値で config.ini を再生成（更新フラグとの同時指定は不可）
mokz config --reset

# ヘルプ
mokz config --help
```

- 終了コード: `0` = 成功 / `1` = I/O・内部エラー / `2` = 引数不正・非 TTY。
- Windows ではスタートメニュー「Mokz 設定」、通知領域アイコン（`mokz_server.exe` のダブルクリック／右クリック）、または `C:\Program Files\Mokz\mokz_settings.exe` から同じ 3 項目と設定・辞書フォルダを開けます（初回ウィザード・互換用途の `configure.bat` / `configure.ps1` も同梱）。

### 学習機能 OFF（`learning = false`）の挙動

- 既存の学習ファイル（`user_history.dat` / `user_history.dat.decay`）は**削除しません**。
- 読み込み・参照・確定時書き込み・履歴パージをすべて停止し、素の辞書＋言語モデルのみで動作します。
- `learning = true` へ戻すと既存ファイルが再読み込みされます。

---

## 手動ユーザー辞書（`user_dict.tsv`）

各 OS のユーザーデータディレクトリ直下の `user_dict.tsv` を読み込みます。

- 形式: **UTF-8（BOM 任意）**、タブ区切り `読み\t表記\t品詞`
- `#` で始まるコメント行と空行は無視。サイズ上限 2 MiB、エントリ上限 20,000 件。
- 不正行（タブ欠落・4 列以上・不正 UTF-8・NUL バイト・重複）はスキップして 1 行警告を出します。
- `user_dict = false` 時はファイルを削除せずメモリから除外・読込スキップします。`true` へ戻すと再読み込みされます。
- 品詞列を省略した場合、または未知／未検証カテゴリの場合は **`1851`（名詞,一般）へフォールバック**し、1 行警告を出します（リポジトリ内で検証済みの ID のみ固定マップ）。

| 指定できるカテゴリ名 | Mozc 品詞 ID |
| --- | --- |
| `名詞` / `一般名詞` / `名詞,一般`（省略時の既定） | `1851` |
| `サ変名詞` / `サ変` / `名詞,サ変接続` | `1841` |
| `固有名詞` / `名詞,固有名詞,一般` | `1920` |
| `人名` / `名詞,固有名詞,人名,一般` | `1921` |
| `名` / `名詞,固有名詞,人名,名` | `1922` |
| `姓` / `名詞,固有名詞,人名,姓` | `1923` |
| `地名` / `地域` / `名詞,固有名詞,地域,一般` | `1924` |
| `接尾人名` / `名詞,接尾,人名` | `1999` |
| `数` / `数詞` / `名詞,数` | `2044` |

```tsv
# コメント行
もくず	Mokz	固有名詞
しんご	新語
```

---

## アーキテクチャ

```text
mokz/
├── cli/                        # 依存ゼロの設定 CLI (mokz / mokz.exe)
├── core/                       # OS・UI 非依存の純粋 C++20 共通コア (mokz_core, mokz_config)
│   ├── include/mokz/           #   config, input, nlp, platform, session, storage, engine_runtime
│   └── src/                    #   mokz_config, mokz_session, user_dict, single_kanji/number/symbol/en_jp
├── third_party/
│   ├── hp-ime/                 # ゼロコピー MappedFile, Stage1, BIO Tagger, Reranker v1/v2, NodeScoringConfig
│   └── marisa/                 # marisa-trie（静的リンク）
├── frontends/
│   ├── fcitx5/                 # Linux Fcitx5 アドオン (libmokz.so)
│   ├── ibus/                   # Linux IBus エンジン (ibus-engine-mokz + mokz.xml)
│   └── windows/                # Windows Out-of-Process 構成
│       ├── ipc/                #   Named Pipe IPC v4（SDDL / 二段認証 / Overlapped / サーキットブレーカー）
│       ├── server/             #   常駐サーバー mokz_server.exe (x64, 接続別 EngineWorkspace)
│       ├── settings/           #   軽量 Win32 設定 UI mokz_settings.exe (x64)
│       ├── tsf/                #   薄い TSF TIP DLL (mokz_tsf_x64.dll / mokz_tsf_x86.dll, コア非リンク)
│       ├── cli/                #   IPC 診断・E2E・負荷テスト CLI (mokz_ipc_cli.exe)
│       └── bench/              #   ロード・変換・IPC レイテンシ計測 CLI (mokz_bench.exe)
├── dict_tools/                 # en_dict.bin / bio_tagger.bin / reranker_v2.bin と生成・学習スクリプト
├── packaging/                  # Windows ZIP / 互換ウィザード / .deb / Arch PKGBUILD / Linux scripts
├── tests/                      # 外部依存ゼロの CTest スイート群
└── docs/                       # IME_SPEC_NEXT.md, WINDOWS_PORT.md
```

設計詳細は [docs/IME_SPEC_NEXT.md](docs/IME_SPEC_NEXT.md) および [docs/WINDOWS_PORT.md](docs/WINDOWS_PORT.md) を参照してください。

---

## ビルド・テスト手順

### Linux（Fcitx5 + IBus + `mokz` CLI + CTest）

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DMOKZ_BUILD_IBUS=AUTO
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
sudo cmake --install build
```

- 依存パッケージ例:
  - Ubuntu / Debian: `build-essential cmake pkg-config libfcitx5core-dev fcitx5 libibus-1.0-dev libglib2.0-dev`
  - Fedora: `gcc-c++ cmake make pkgconf-pkg-config fcitx5 fcitx5-devel ibus-devel glib2-devel`
  - Arch Linux: `base-devel cmake pkgconf fcitx5 ibus`
- Fedora 等の `lib64` 環境では `-DFCITX5_INSTALL_ADDON_DIR=lib64/fcitx5` を指定します。
- `MOKZ_BUILD_IBUS=AUTO`（既定）は `ibus-1.0` 検出時のみ IBus ターゲットを構築します。
- 既定プリセット `linux-fcitx5-release` / `linux-asan` も [CMakePresets.json](CMakePresets.json) に用意されています。

### Windows 10 / 11（MSVC x64 + x86 TSF + CTest）

Visual Studio 2022（C++ デスクトップ開発ワークロード + CMake）使用時:

```powershell
# x64 Release（Core + Config CLI + IPC + Server + Settings + IPC CLI + Bench + TSF x64 + CTest 21 件）
cmake --preset win-x64-release
cmake --build --preset win-x64-release
ctest --preset win-x64-release --output-on-failure

# x86 Release（IPC + Config CLI + IPC CLI + TSF x86 + CTest 2 件）
cmake --preset win-x86-tsf-release
cmake --build --preset win-x86-tsf-release
ctest --preset win-x86-tsf-release --output-on-failure
```

---

## ベンチマーク

最新の実モデル（`dict.bin` / `kenlm.binary` / `reranker.bin` + `en_dict.bin` / `bio_tagger.bin` / `reranker_v2.bin`）配置下での実測ログはリポジトリ内に保存されていないため、レイテンシおよび常駐メモリ（RSS）の数値は未掲載としています。計測には `mokz_bench.exe` を使用できます。

```powershell
# Windows（既定の辞書探索先は C:\Program Files\Mokz\data）
.\build\win-x64\frontends\windows\bench\Release\mokz_bench.exe `
  --data-dir "C:\Program Files\Mokz\data" `
  --iterations 1000 `
  --warmup 20
```

- `--skip-ipc` を付けるとコア単体のみ計測します（既定では `mokz_server.exe` 経由の IPC 往復も含めて計測）。
- `bio_tagger.bin` 単体推論（500 回）は `test_stage5_ux_and_bio` でも計測されます（参考閾値: ローカル P50 < 0.05 ms、CI P50 < 0.50 ms。環境負荷により揺らぎあり）。

---

## 未実装・将来候補（ロードマップ隔離）

以下は現行実装に**含まれていない予約・検討項目**です。

- **`fcitx5-configtool` の `inputmethod/` タブ統合**: `addon/mokz.conf`（`Configurable=True`・`FCITX_CONFIGURATION`）側は実装済み。`packaging/conf/inputmethod/mokz.conf` は `Configurable=False` のまま（入力メソッドタブへの一本化は未着手）。
- **未検証の品詞カテゴリ ID 拡充**: `副詞`・`感動詞`・`組織` 等は推測 ID を使わず `1851` へフォールバック。
- **`Revert` / `Undo` コマンド**: `mokz_session.cpp` 上で予約枠（非消費）のまま。
- **Windows `install.ps1` / WiX `.msi` 化**: 現行は ZIP + `install.bat` / `install.ps1` 方式。

---

## ライセンス

[LICENSE](LICENSE) および [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) を参照してください。
