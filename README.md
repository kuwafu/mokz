# Mokz

**超低レイテンシ・完全ローカル動作のクロスプラットフォーム日本語 IME**（Linux Fcitx5 / Windows 10・11 TSF 対応）

C++20 ネイティブ実装の共通変換コア（`mokz_core`）に、ゼロコピー辞書ロード・x86_64 SIMD ランタイム自動最適化・2 段階ハイブリッド変換（MARISA-Trie + 4-gram KenLM + INT8 軽量 GRU リランカー）を組み合わせ、打鍵から変換候補表示までストレスのない応答速度と省フットプリントを実現しています。

---

## 技術的ハイライト

### 1. 異常なまでの低レイテンシ設計
- **ゼロコピー辞書・モデルロード**:
  Linux では `mmap(PROT_READ, MAP_SHARED)` ＋ `madvise(MADV_WILLNEED)`、Windows では `CreateFileMappingW(PAGE_READONLY)` ＋ `MapViewOfFile` ＋ `PrefetchVirtualMemory` を採用。64 バイト厳密アライメント済みのバイナリ辞書・言語モデルをパースやヒープコピーなしで直接参照します。
- **探索時の動的メモリアロケーション抑止**:
  ビーム探索の仮説バッファ（`buckets[121][96]`・`arena[8192]`）およびニューラルリランカー用 Trie アリーナ（`trie_arena[384]`・`p_cache[384][64]`）をセッション／接続ごとの `EngineWorkspace` に事前確保して再利用。変換エンジン本体（`Stage1Engine` / `RerankerEngine`）は完全 `const`・スレッド安全で、スタック消費も最小限（Linux GCC `-Wstack-usage=8192` 警告ゼロ）に抑えています。
- **2 段階ハイブリッド推論パイプライン**:
  - **Stage 1（高速ビーム／ビタビ探索）**: MARISA-Trie（1,605,223 トークン、12 バイト固定長 `WordToken`、Mozc 品詞連接行列 `2,672 × 2,672`）と 8-bit 量子化 4-gram 言語モデル（538,740 N-gram エントリ、FNV-1a 32-bit ハッシュ比較）で上位パスを高速探索。
  - **Stage 2（INT8 軽量 GRU リランカー）**: 2 層文字単位 GRU（`vocab=4,000` / `embed_dim=64` / `hidden_dim=128`、INT8 量子化、モデル容量 501 KiB）で上位候補を**共通接頭辞 Trie** 上で一括スコアリングし、重複する接頭辞の推論計算を排除します。

### 2. x86_64 SIMD アクセラレーター自動最適化
- 汎用配布バイナリのまま、起動時に 1 回のみ CPUID（`__cpuidex` / `__cpuid_count`）と `xgetbv(0)`（OSXSAVE および XCR0 の AVX `0x06` / AVX-512 `0xE6` 状態保存ビット）を検証し、CPU・OS 双方で安全に実行可能な最速演算カーネルへ関数ポインタを動的ディスパッチします。
- リランカー演算カーネルを翻訳単位（TU）ごとに分離コンパイルし、以下の優先順で自動選択します：
  1. **AVX-512 (`AVX512F + AVX512BW + FMA`)**: `reranker_kernel_avx512.cpp`（`/arch:AVX512` / `-mavx512f -mavx512bw -mfma`）
  2. **AVX2 + FMA**: `reranker_kernel_avx2.cpp`（`/arch:AVX2` / `-mavx2 -mfma`）
  3. **Scalar フォールバック**: `reranker_kernel_scalar.cpp`（古い CPU や非 x86 環境でも安全に動作）
- INT8 重みのオンザフライ FP32 展開＋FMA 積和演算に加え、Padé 有理近似を用いたベクトル化 `tanh` / `sigmoid` により、分岐や外部数学ライブラリ呼び出しなしで GRU ステップ演算を完結させています。

### 3. 完全ローカル・省フットプリント
- クラウド通信や巨大ランタイム（Python / Electron / JVM 等）を一切必要としない純粋な C++20 ネイティブ実装です。`marisa-trie` も静的リンクしており、外部ライブラリ依存を最小化しています。
- バイナリサイズも極めて軽量です（Windows x64/x86 Release ビルド実測・静的 CRT `/MT` および `/guard:cf` 込み）：
  - `mokz_server.exe`（x64 変換サーバー）: 約 896 KiB
  - `mokz_tsf_x64.dll`（64bit TSF TIP）: 約 275 KiB
  - `mokz_tsf_x86.dll`（32bit TSF TIP）: 約 226 KiB
- 同梱モデルデータ（計約 68.3 MiB）およびユーザー学習履歴（減衰スコア付き `HistoryManager`）はすべてローカルに完結します。

| データファイル | サイズ | 内容 |
| --- | --- | --- |
| `dict.bin` | 58.6 MiB | MARISA-Trie + 1,605,223 トークン + Mozc 品詞連接行列 (`2,672 × 2,672`) |
| `kenlm.binary` | 9.2 MiB | 8-bit 量子化 4-gram 言語モデル（538,740 エントリ） |
| `reranker.bin` | 501 KiB | INT8 量子化 2 層文字単位 GRU リランカー（`vocab=4,000, embed=64, hidden=128`） |
| 組み込み単漢字辞書 | `mokz_core` 内蔵 | Mozc `single_kanji.tsv` ベース（3,726 読み、O(log N) 二分探索） |

### 4. クロスプラットフォーム統一コア
- 入力状態機械・ローマ字変換・単漢字辞書・ビタビ探索・GRU リランカー・学習履歴を OS 非依存の共通コア（`mokz_core`）に集約し、**Linux（Fcitx5）** と **Windows 10/11（TSF）** で同一の変換品質と操作感を提供します。

---

## インストール手順（v1.1.2）

最新の配布ファイルは [GitHub Releases](https://github.com/kuwafu/mokz/releases) からダウンロードできます。

| 対象環境 | 配布ファイル |
| --- | --- |
| **Windows 10 / 11 (x64)** | `fcitx5-mokz-v1.1.2-windows-x64.zip` |
| **Ubuntu / Debian (amd64)** | `fcitx5-mokz_1.1.2_amd64.deb` |
| **Linux 汎用 (Fedora / Ubuntu / Arch / x86_64)** | `fcitx5-mokz-v1.1.2-x86_64.tar.gz` |
| **Linux ソースコード版（ローカルビルド）** | `fcitx5-mokz-v1.1.2-source.tar.gz` |

### Windows 10 / 11 (x64)

1. [Releases](https://github.com/kuwafu/mokz/releases) から `fcitx5-mokz-v1.1.2-windows-x64.zip` をダウンロードし、任意のフォルダへ**すべて展開（解凍）**します（ZIP の中から直接実行せず、必ず展開してください）。
2. 展開したフォルダ直下にある `install.bat` をダブルクリックします。
   - **Windows Defender SmartScreen（「Windows によって PC が保護されました」）が表示された場合**: 「**詳細情報**」をクリックし、「**実行**」を選択してください。
   - ユーザーアカウント制御（UAC）の昇格ダイアログで「**はい**」を選択すると、インストーラー（`install.ps1`）が展開ファイルおよびインストール先へ自動で `Unblock-File` を適用したうえで、`C:\Program Files\Mokz` への配置・x64/x86 TSF DLL 登録・常駐変換サーバー起動までを一括で行います。
3. 完了後、タスクバーの言語切替または **`Win + Space`** で **Mokz Japanese IME** を選択すると利用できます。
4. **アンインストールする場合**: 展開フォルダ内の `uninstall.bat` をダブルクリックします（学習履歴は `%LOCALAPPDATA%\Mokz` に保持されます）。

### Linux

#### Ubuntu / Debian 系（`.deb` パッケージ）

[Releases](https://github.com/kuwafu/mokz/releases) から `fcitx5-mokz_1.1.2_amd64.deb` をダウンロードしてインストールします（`/usr/lib/x86_64-linux-gnu/fcitx5/` および `/usr/share/fcitx5/` に配置されます）。

```bash
sudo apt install ./fcitx5-mokz_1.1.2_amd64.deb
```

手元のリリースアーカイブやローカルビルド成果物から `.deb` を生成することもできます：

```bash
# リリースアーカイブから生成
./packaging/deb/build-deb.sh --archive /path/to/fcitx5-mokz-v1.1.2-x86_64.tar.gz

# ローカルビルド成果物から生成
./packaging/deb/build-deb.sh --from-build --build-dir ./build --data-dir /usr/share/fcitx5/mokz
```

#### Arch Linux 系（`PKGBUILD`）

同梱の [`packaging/arch/PKGBUILD`](packaging/arch/PKGBUILD)（`fcitx5-mokz-bin`）を使用してパッケージを作成・インストールできます（`/usr/lib/fcitx5/` および `/usr/share/fcitx5/` に配置されます）。

```bash
git clone https://github.com/kuwafu/mokz.git
cd mokz/packaging/arch
makepkg -si
```

#### 汎用バイナリアーカイブ（Fedora / Ubuntu / Arch 共通 / x86_64）

[Releases](https://github.com/kuwafu/mokz/releases) から `fcitx5-mokz-v1.1.2-x86_64.tar.gz` をダウンロードして実行します（`/usr/lib64/fcitx5/` や `/usr/lib/x86_64-linux-gnu/fcitx5/` 等を自動判別して配置します）。

```bash
F=$(find . ~/Downloads ~/ダウンロード -maxdepth 1 -name "fcitx5-mokz-v1.1.2-x86_64.tar.gz" 2>/dev/null | head -n1) && \
tar -xzf "$F" && \
cd fcitx5-mokz-v1.1.2-x86_64 && \
sudo ./install.sh
```

> **Note:** インストール後の反映は、X11 環境では `fcitx5 -r -d`、Wayland 環境（KDE Plasma 6 / GNOME / Hyprland 等）では**ログアウト → 再ログイン**を推奨します。反映後、Fcitx5 の設定画面（`fcitx5-configtool` 等）から **Mokz** を入力メソッドに追加してください。

#### ディストロ別 依存パッケージ

| ディストリビューション | 実行時依存パッケージ | ソースビルド用依存パッケージ |
| --- | --- | --- |
| **Ubuntu / Debian** | `fcitx5` (`fcitx5-config-qt`) | `build-essential`, `cmake`, `pkg-config`, `libfcitx5core-dev` |
| **Fedora** | `fcitx5` (`fcitx5-configtool`) | `gcc-c++`, `cmake`, `make`, `pkgconf-pkg-config`, `fcitx5-devel` |
| **Arch Linux** | `fcitx5` (`fcitx5-configtool`) | `base-devel`, `cmake`, `pkgconf`, `fcitx5` |

---

## 主な機能・操作キーバインド

- **高精度な連文節変換・予測候補・単漢字／数詞／記号変換**:
  - 1 回目の `Space` で自動文節区切り変換を開始し、`Tab` / `↓` の予測候補選択と分離。
  - 通常の変換候補リスト末尾に **「単漢字...」専用枠**を配置し、選択・決定時に **3,726 読みの単漢字変換候補**（送り仮名除外語幹 `ちい` → `小`、`うつく` → `美` 等を含む）へ展開します。候補数が 1 列（9 件）を超えて 2 列目以降へ進むと、最大 **4 列 × 9 行のコンパクトな複数列グリッド表示**へ展開し、`←` / `→` キーで列移動できます。
  - 数詞・助数詞（`いちわ` → `一羽`・`1羽` 等）および複数桁漢数字（`一万五千七百` 等）の一括変換、さらに括弧・記号類（`かっこ` / `にじゅうかぎかっこ` / `きごう` → `『』`・`【】`・`〈〉`・`《》`・`〔〕`・`・`・`※`・`〒` 等）の変換に対応。
  - 1 文字目の未確定子音（例: `k`）からの前方一致リアルタイム予測に対応。
- **`Shift + 大文字` による一時英語入力モード & 日英自動境界判別**:
  - 入力中・変換中・予測選択中のいずれからでも、`Shift + 英字 (A-Z)` を入力すると**直前の未確定日本語文を確定せずそのまま保持**し、IME を一時英語入力モードへ切り替えます（Windows タスクバー表示も「A」へ連動）。
  - 確定されるまで半角英数字・半角スペース・記号をそのまま入力でき、`Enter` で確定した瞬間に自動で日本語入力（「あ」）へ復帰します。また、大文字起点の英語語幹に日本語ローマ字を続けて入力した場合（例: `GitHubwo` → `GitHubを`、`Windowsnosettei` → `Windowsの設定`）、境界を自動判別してシームレスに日本語入力・変換へ移行します。
- **未確定状態を維持したままの「半角/全角」切替**:
  - 確定前に `半角/全角`（または US 配列の `Alt + \``）を押しても未確定コンポジションを破棄・強制確定せず、そのまま英数入力⇔かな入力をシームレスに切り替えられます（管理者権限の Windows 11 モダンアプリにも対応）。

| キー | 動作 |
| --- | --- |
| `Space` | 自動文節区切り変換を開始（変換中は次候補へ移動） |
| `Tab` / `Shift + Tab` | 予測候補リストの選択移動（前候補・次候補） |
| `←` / `→` | 入力中はカーソル移動、変換中は文節選択移動（複数列グリッド展開中は列移動） |
| `Shift + ←` / `Shift + →` | 変換中のフォーカス文節境界を手動伸縮（後続のみ局所再分割） |
| `↑` / `↓` / `PageUp` / `PageDown` | 候補の選択移動・ページ切り替え |
| `Tab + 1` 〜 `9`（候補表示中） | 現在列の候補を番号で即時確定（単体数字キーは通常の数字入力） |
| `Enter` | 確定（「単漢字...」枠選択時は単漢字一覧へ展開、一時英語入力モード中は確定と同時に日本語入力へ復帰） |
| `BackSpace`（変換・予測選択中） | 表示中の変換テキストの末尾 1 文字を削除してその場で確定 |
| `Shift + 英字 (A-Z)` | 未確定日本語を保持したまま一時英語入力モードへ切替 |
| `半角/全角` / `Alt + \`` | 未確定コンポジションを保持したまま日本語（あ）⇔ 英数（A）切替 |
| `F6` / `F7` / `F8` / `F9` / `F10` | ひらがな / 全角カタカナ / 半角カタカナ / 全角英数 / 半角英数へ変換 |
| `Ctrl + D` / `Shift + BackSpace` / `Shift + Delete` | 選択中の学習履歴候補を削除 |
| `Escape` | 変換キャンセル／未確定入力の取り消し |

---

## 設定・プロファイル切替・ユーザー辞書

`mokz` は単一バイナリ・単一コアのまま、正本設定ファイル `config.ini` で **Mozc 互換（既定）** と **MS-IME 互換** を切り替えられます。再インストールや DLL 再登録は不要で、設定・ユーザー辞書の変更はフォーカス切替や保守タイマー等の低頻度タイミングで自動反映されます（未確定入力中のプロファイル変更は確定後に反映）。

### 設定・ユーザー辞書の配置パス

| OS | 設定ファイル (`config.ini`) | ユーザー辞書 (`user_dict.tsv`)・学習履歴 |
| --- | --- | --- |
| **Windows** | `%LOCALAPPDATA%\Mokz\config.ini` | `%LOCALAPPDATA%\Mokz\user_dict.tsv`（学習履歴と同フォルダ） |
| **Linux** | `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini` | `$HOME/.local/share/fcitx5/mokz/user_dict.tsv`（学習履歴と同フォルダ） |

### 設定 CLI（`mokz config`）と Windows 設定画面

```bash
# 対話式ウィザード（TTY のみ。非 TTY では終了コード 2）
mokz config

# 非対話更新（未指定キーや非公開キー commit_on_segment_move は保持）
mokz config --profile mozc --user-dict on --learning off

# 有効設定と config.ini パスの確認
mokz config --show

# 既定値で config.ini を再生成
mokz config --reset
```

- **Windows**: `C:\Program Files\Mokz\configure.bat`（PowerShell + WinForms 1 画面。内部で `mokz.exe config` を呼び出し、TSF DLL には UI を同梱しません）から同じ 3 項目（キー操作スタイル・ユーザー辞書・学習機能）の変更と `%LOCALAPPDATA%\Mokz\` の表示ができます。初回導入時 `install.ps1` は対話実行時のみウィザードを起動します（非対話／自動化時は `-NoWizard` を指定）。
- **Linux**: `fcitx5-configtool`（`FCITX_CONFIGURATION`）連携は未実装（Phase 5 候補）のため、`mokz config` を使用してください。

`user_dict = false` / `learning = false` を指定しても既存ファイルは削除されず、メモリ上での読み込み・適用（`learning` は書き込みも）のみ停止します。`true` へ戻すと再読み込みされます。

### 手動ユーザー辞書（`user_dict.tsv`）形式

- 文字コード: **UTF-8（BOM 任意）**、区切り: **タブ（`\t`）**、列構成: `読み\t表記\t品詞`
- `#` で始まるコメント行と空行は無視されます。品詞列を省略した場合は一般名詞（`1851`）として登録されます。
- 対応品詞カテゴリ（Mozc `id.def` 検証済み ID 固定マップ）:
  - `名詞` / `一般名詞` / `名詞,一般` → `1851`
  - `サ変名詞` / `サ変` / `名詞,サ変接続` → `1841`
  - `固有名詞` / `名詞,固有名詞,一般` → `1920`
  - `人名` / `名詞,固有名詞,人名,一般` → `1921`
  - `名` / `名詞,固有名詞,人名,名` → `1922`
  - `姓` / `名詞,固有名詞,人名,姓` → `1923`
  - `地名` / `地域` / `名詞,固有名詞,地域,一般` → `1924`
  - `接尾人名` / `名詞,接尾,人名` → `1999`
  - `数` / `数詞` / `名詞,数` → `2044`
- 未検証の品詞カテゴリ（例: `副詞` / `感動詞` / `組織` 等）や未知のカテゴリ名はクラッシュせず `1851`（一般名詞）へフォールバックし、1 行警告を出します。

---

## アーキテクチャ

共通コアと各プラットフォームフロントエンドを疎結合に分離したモノレポ構成を採用しています。

```text
mokz/
├── core/                       # OS・UI 非依存の純粋 C++20 共通コア (mokz_core)
│   ├── include/mokz/           #   RomajiConverter, MokzSession, CandidateBuilder, SingleKanjiDict, NumberConverter, SymbolDict, EnglishJapaneseSplitter, ViterbiEngine, HistoryManager
│   └── src/                    #   セッション状態機械・組み込み単漢字/数詞/記号辞書・日英境界判別・POSIX/Win32 パス抽象化
├── third_party/
│   ├── hp-ime/                 # ゼロコピー mmap・Stage1 (MARISA + 4-gram KenLM)・Stage2 (INT8 GRU + SIMD TU 分離)
│   └── marisa/                 # marisa-trie (静的リンク)
├── frontends/
│   ├── fcitx5/                 # Linux Fcitx5 アドオン (libmokz.so)
│   ├── ibus/                   # Linux IBus エンジン (ibus-engine-mokz + mokz.xml)
│   └── windows/                # Windows Out-of-Process 構成
│       ├── ipc/                #   Named Pipe バイナリ IPC (AppContainer SDDL・二段認証・タイムアウト/CB)
│       ├── server/             #   常駐変換サーバー mokz_server.exe (x64, 接続別 EngineWorkspace 並列変換)
│       ├── tsf/                #   薄い TSF TIP DLL (mokz_tsf_x64.dll / mokz_tsf_x86.dll, コア非リンク)
│       ├── cli/                #   IPC 診断・E2E・並列ストレステスト用 CLI (mokz_ipc_cli.exe)
│       └── bench/              #   SIMD・辞書ロード・変換/IPC レイテンシ実測ベンチマーク CLI (mokz_bench.exe)
├── dict_tools/                 # 辞書統合スクリプト (Mozc + single_kanji.tsv + SKK)
├── packaging/                  # Windows ZIP インストーラー / .deb / Arch PKGBUILD / Linux install.sh
└── tests/                      # 外部依存ゼロの CTest 単体・並列・IPC・TSF ロジックテスト群
```

Windows 版では、ホストアプリへロードされる TSF TIP DLL（`mokz_tsf_x64.dll` / `mokz_tsf_x86.dll`）から変換エンジンと巨大辞書を完全に分離し、単一の 64bit 常駐プロセス（`mokz_server.exe`）へ Named Pipe IPC で委譲しています。これにより、32bit アプリの仮想空間圧迫やクラッシュ波及を防ぎつつ、Windows 11 AppContainer（新メモ帳・Edge 等）でも安定して動作します。詳細は [`docs/WINDOWS_PORT.md`](docs/WINDOWS_PORT.md) を参照してください。

---

## ソースからのビルド方法

### Linux（Fcitx5 アドオン + CTest）

```bash
git clone https://github.com/kuwafu/mokz.git
cd mokz

cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
sudo cmake --install build
```

> **Fedora 等（`lib64` 環境）の場合**: `-DFCITX5_INSTALL_ADDON_DIR=lib64/fcitx5` を指定して configure してください。

### Linux（IBus エンジン `ibus-engine-mokz` / GNOME・Fedora 向け）

`ibus-1.0`（`ibus-devel` / `libibus-1.0-dev`）が導入されている Linux 環境では、`MOKZ_BUILD_IBUS=AUTO`（既定）により `ibus-engine-mokz` と `mokz.xml` が自動ビルドされます（未導入環境では IBus ターゲットのみ安全にスキップされます）。

```bash
# 依存パッケージ例:
#   Fedora:        sudo dnf install ibus-devel glib2-devel pkgconf-pkg-config cmake ninja-build gcc-c++
#   Ubuntu/Debian: sudo apt install libibus-1.0-dev libglib2.0-dev pkg-config cmake ninja-build g++

cmake -B build/ibus-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DMOKZ_BUILD_IBUS=ON \
  -DMOKZ_BUILD_FCITX5=OFF
cmake --build build/ibus-release -j"$(nproc)"
ctest --test-dir build/ibus-release --output-on-failure

# インストール（/usr/libexec/ibus-engine-mokz および /usr/share/ibus/component/mokz.xml）
sudo cmake --install build/ibus-release

# IBus レジストリキャッシュ更新とデーモン再起動
ibus write-cache
ibus restart
```

登録確認と有効化手順：
1. `/usr/libexec/ibus-engine-mokz --xml` および `ibus list-engine | grep -i mokz` で `mokz` が認識されていることを確認します。
2. **GNOME 設定 → キーボード → 入力ソース →「＋」→「日本語」→「Mokz」** を追加します（`mokz.xml` は `<layout>default</layout>` のため、US 配列環境でもキーボード配列を上書きしません）。
3. 辞書・モデルファイルは既定で `/usr/share/fcitx5/mokz`（または環境変数 `MOKZ_DATA_DIR` / XDG データディレクトリ配下の `mokz`）からゼロコピー `mmap` ロードされます。

### Windows 10 / 11（MSVC x64 + x86 TSF + CTest）

Visual Studio 2022（C++ デスクトップ開発ワークロード + CMake）環境で、付属の `CMakePresets.json` を利用して x64 全体および x86 TSF DLL をビルドできます。

```powershell
git clone https://github.com/kuwafu/mokz.git
cd mokz

# 1. Windows x64 Release (Core + IPC + Server + CLI + TSF x64 + 全 8 CTest)
cmake --preset win-x64-release
cmake --build --preset win-x64-release
ctest --preset win-x64-release -V

# 2. Windows x86 Release (IPC + CLI + TSF x86 + IPC/TSF CTest 2 件)
cmake --preset win-x86-tsf-release
cmake --build --preset win-x86-tsf-release
ctest --preset win-x86-tsf-release -V

# (任意) ベンチマーク CLI (mokz_bench.exe) をビルドする場合:
#   -DMOKZ_BUILD_WIN_BENCH=ON を指定して構成・ビルドします。
```

---

## ライセンス

[`LICENSE`](LICENSE) および [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) を参照してください。
