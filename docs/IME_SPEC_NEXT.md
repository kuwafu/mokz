> **非正本（履歴・アーカイブ）**: 現行仕様は [docs/SPEC.md](SPEC.md) を参照してください。

# Mokz 次期仕様書（IME_SPEC_NEXT）

## 0. 設計原則

1. **1バイナリ・1コア・正本設定ファイル1枚**
   - `msime` / `mozc` の切り替えで別ビルドは作らない。
   - コアは外部 GUI 依存ゼロのヘッドレス設計とし、設定 UI・インストーラーは `config.ini` を読み書きする薄い皮に限定する。
2. **テーブル駆動の状態機械（Mozc 流 `(State, Key) -> Command`）**
   - `MokzSession` 内に `if (profile == MSIME)` のような条件分岐を散らさない。
   - キーマップテーブルを 2 枚（`mozc` / `msime`）持ち、セッション本体は `Command` を実行するだけにする。
3. **単一真実源（SSOT）と履歴フラグの排除**
   - 候補窓の開閉や選択中フォーカスは `SessionState`（`β` / `γ` 等）から一意に決定し、「一度 `γ` に入った」等の残留しやすい別フラグを持たない。
4. **状態数の最小化と `ε` の完全隔離**
   - 基本コアは `OFF` / `IDLE` / `α` / `β` / `γ`（＋確定アクション `Δ`）とする。
   - `ζ`（文節長変更専用状態）は廃止し、`β` / `γ` 状態のまま伸縮を実行する。
   - `ε`（`SEGMENT_EDITING`）は `msime` プロファイル専用の隔離サブ状態とし、`mozc` プロファイルからは到達不能にする。

## 1. 設定ファイル仕様（`config.ini`）

### 1.1 配置パス・環境変数オーバーライド
- **Windows**: `%LOCALAPPDATA%\Mokz\config.ini`
- **Linux**: `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini`
- 辞書ファイル・学習履歴は既存のデータディレクトリ（Windows: `%LOCALAPPDATA%\Mokz\`、Linux: `$HOME/.local/share/fcitx5/mokz`）に配置し、`config.ini` とは関心を分離する。
- **学習履歴ファイル名**: データディレクトリ直下の `history.bin`（`MKZHIST1`、128 B 固定長ハッシュ・既定 `16,384` スロット / 約 `2 MiB` RW `mmap`・`seqlock` 読取・破損時退避復旧）および互換・移行用の `user_history.dat` / `user_history.dat.decay`（`core/include/mokz/storage/history_manager.hpp`・`core/include/mokz/storage/history_bin.hpp`。旧 `bigramHistory_` / `type == 2` 書出は廃止し、既存 `user_history.dat` 内の `type == 2` レコードは読込時にスキップして互換維持）。
- **ユーザー辞書バイナリ**: `user_dict.tsv` から世代ファイル方式でコンパイルされる `user_dict.g*.bin`（`MKZUDIC1`、RO `mmap`・CRC32C 検証付き）。
- **詳細リスコア制御**: `config.ini` の `user_dict_rescore` / `learning_rescore`（既定 `true`）で統一対数オッズ再計算（Stage 2 後段 `S = S_base + Δ_user + Δ_hist`）を個別に切替可能。親トグル `user_dict` / `learning` が `false` の場合は全遮断。なお `S1F_HISTORY_*` 二値特徴量は二重計上防止のため `0.0f` 固定。
- **環境変数オーバーライド**:
  - `MOKZ_CONFIG_PATH`: `config.ini` のパスを最優先で上書きする（`core/src/config/mokz_config.cpp`・`frontends/windows/server/src/win_main.cpp`）。
  - `MOKZ_DATA_DIR`: 辞書・言語モデルディレクトリの探索先を上書きする（Fcitx5・IBus・Windows `mokz_server.exe`）。Windows `mokz_server.exe` では `--data-dir` の次点。
  - `MOKZ_USER_DATA_DIR`: Linux 共通（`mokz::platform::defaultUserDataDir()`）でユーザーデータディレクトリを上書きする（Windows `mokz_server.exe` は `--user-data-dir` を使用）。現行の IPC v5・`history.bin` 単一正本仕様は [docs/SPEC.md](SPEC.md) を参照。

### 1.1.1 手動ユーザー辞書仕様（`user_dict.tsv`）
- 配置先: 各 OS のユーザーデータディレクトリ直下の `user_dict.tsv`（Windows: `%LOCALAPPDATA%\Mokz\user_dict.tsv`、Linux: `$HOME/.local/share/fcitx5/mokz/user_dict.tsv`）。
- 形式: **UTF-8（BOM 任意）**、タブ区切り `読み\t表記\t品詞`（`#` コメント行と空行は無視）。
- **取り込み（`user_dict_import`）**: 設定 UI への D&D / ファイル選択および CLI `mokz dict import` に対応。UTF-8 に加え **CP932（Shift_JIS）** を自動変換し、最大 **10 MiB** まで読込可能。`#` に加え `!` 行もコメントとして無視し、4 列目以降は無視、未知品詞は `"名詞"` へ変換する。各フィールドは最大 **128 文字**、C0/C1 制御文字・不正 UTF-8 は無効行としてスキップする。
- **上限（`core/src/storage/user_dict.cpp` / `core/include/mokz/storage/user_dict.hpp`）**:
  - ファイルサイズ上限: **2 MiB**（`kMaxFileBytes = 2u * 1024u * 1024u`）。超過時はファイル全体を読み込まずスキップし警告を出す。
  - エントリ件数上限: **20,000 件**（`kMaxEntries = 20000u`）。上限到達時点で読み込みを打ち切り警告を出す。
  - Stage 1 接頭辞マッチ上限: 同一開始位置あたり **`64` 件**（`Stage1Engine::kMaxUserDictMatchesPerPos = 64u`）。
- **`user_dict_rescore = false` 時の挙動**: Stage 2 後段の対数オッズ再計算加算（`Δ_user`）のみ無効化する。`user_dict = true` のままのため、Stage 1 の候補注入（Recall 確保）は継続する（完全遮断する場合は `user_dict = false`）。
- スキップ・警告対象（1 行警告を出して継続）:
  - 非通常ファイル / シンボリックリンク、サイズ検査・オープン・読込失敗
  - NUL バイトを含む行、不正 UTF-8 を含む行
  - タブ区切り欠落、4 列以上、読みまたは表記が空／ASCII 空白のみ
  - 重複エントリ（同一 `読み`・`表記` ペア）
- 品詞列を省略した場合、または未知・未検証カテゴリ（`副詞`・`感動詞`・`組織` 等）の場合は **`1851`（名詞,一般）へフォールバック**し、未知カテゴリ時は 1 行警告を出す（リポジトリ内で検証済みの Mozc `id.def` 品詞 ID のみ固定マップ）。

| 指定できるカテゴリ名（`user_dict.cpp` 照合済み） | Mozc 品詞 ID |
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

### 1.2 スキーマ（最小構成）

    # UI 公開項目（3項目固定）
    profile = mozc                 # mozc | msime
    user_dict = true               # true | false（手動TSVユーザー辞書）
    learning = true                # true | false（自動学習・変換履歴）

    # 上級者向け非公開項目（UI には表示しない）
    # パターンB: → で先頭文節を Δ 部分確定して進む（複数列グリッド表示中はグリッド移動優先）
    commit_on_segment_move = false # false | true

### 1.3 各キーの厳密定義・バリデーション
- **パース規則**: UTF-8（BOM 任意）、`key = value` 形式、`#` および `;` 以降をコメントとして無視。キー名・値はトリムし小文字化して解釈する。
- **異常値・欠損時**: クラッシュや起動拒否はせず、該当キーのみ既定値へフォールバックし、診断ログに 1 行警告を出す。既存ファイルは自動上書きしない。
- **既定値**:
  - `profile`: `mozc`（配布時ウィザードや初期設定で選択した値を書き込む。未指定・非対話導入時は既定値を使用）
  - `user_dict`: `true`
  - `learning`: `true`
  - `commit_on_segment_move`: `false`
- **OFF 時の挙動（ファイル非破壊）**:
  - `user_dict = false`: ユーザー辞書ファイルは削除せず、読み込み・適用をメモリ上でスキップする。
  - `learning = false`: 既存学習ファイル（`user_history.dat` / `user_history.dat.decay`）は削除せず、**読み込み・書き込み（確定時更新）・履歴パージをカット**し、素の辞書＋言語モデルのみで動作する。
- **反映タイミング**: 設定ファイル変更後、再インストールや DLL 再登録なしで反映する（`EngineRuntime::reloadConfigAndUserDictIfChanged()` により、変換ホットパス外で `mtime` / サイズ変化を軽量検知して再読込する。Windows `mokz_server` は保守タイマー／`CreateSession` 時、Linux `fcitx5` は `activate()` 時、Linux `ibus` は初期化／`focus_in()`／`enable()` 時。進行中の未確定入力を壊さないよう、プロファイル切替はアイドル時へ遅延適用する）。

## 2. CLI / 初回ウィザード / 設定 UI 仕様

### 2.1 共通窓口: `mokz config`（C++20 標準ライブラリのみ・依存ゼロ）

| 呼び出し | 挙動 |
| :--- | :--- |
| `mokz config`（引数なし・TTY） | 対話式ウィザード（`1) Mozc互換 2) MS-IME互換` → `user_dict` → `learning` → 保存確認） |
| `mokz config`（引数なし・非TTY） | 対話待ちせず終了コード `2` で終了（`isatty()` ガード必須） |
| `--profile <mozc\|msime>` | 非対話で `profile` のみ更新 |
| `--user-dict <on\|off>` | 非対話で `user_dict` のみ更新 |
| `--learning <on\|off>` | 非対話で `learning` のみ更新 |
| `--show` | 現在の有効設定と `config.ini` パスを出力（診断用） |
| `--reset` | 既定値で `config.ini` を再生成 |

- 複数フラグ同時指定可（例: `mokz config --profile mozc --user-dict on --learning off`）。
- 指定されなかった既存キー（`commit_on_segment_move` を含む）は必ず保持して書き戻す。
- 書き込みは一時ファイル出力 → アトミックリネームで破損を防ぐ。
- 終了コード: `0` = 成功 / `1` = I/O・内部エラー / `2` = 引数不正・非 TTY。
- その他の CLI サブコマンド・オプション:
  - `mokz --version` / `-V`: ビルド時の `MOKZ_VERSION`（例: `mokz 2.5.0`）を出力。
  - `mokz dict export <path>`: 現在の `user_dict.tsv` を UTF-8 TSV 形式で `<path>` へ書き出す（端末移行用）。

### 2.2 OS 別導入・設定導線
- **アイコン仕様（共通）**: 4 カラー「藻」アイコン（`kelp` / `dark` / `light` / `mono`）の SVG・ICO・PNG を `assets/icons/` に同梱（既定 `kelp`）。Windows（`mokz_settings.exe` / `mokz_server.exe` トレイ）は `SystemUsesLightTheme` に連動して切替し、Linux は `hicolor`（`mokz.svg` / 各サイズ `mokz.png`）および `/usr/share/fcitx5/mokz/icons/` に配置する。
- **Linux（`.deb` / Arch 等）**:
  - パッケージのインストールスクリプト（`postinst` 等）は完全非対話で既定値を配置する。
  - 導入後メッセージと README で `mokz config` を案内する。
  - `fcitx5-configtool` 連携は `packaging/conf/inputmethod/mokz.conf`（`Configurable=True`・`getConfigForInputMethod()` / `setConfigForInputMethod()` → `getConfig()` / `setConfig()` 委譲）の入力メソッドタブへ一本化済み（`packaging/conf/addon/mokz.conf` は `Configurable=False`）。
  - IBus エンジン定義（`frontends/ibus/mokz.xml.in` / `frontends/ibus/main.cpp`）は `<layout>default</layout>`・`<language>ja</language>` を出力する。
  - Debian / Ubuntu `.deb` の再生成コマンド（`packaging/deb/build-deb.sh`）:
    - `./packaging/deb/build-deb.sh --archive /path/to/mokz-v<VERSION>-x86_64.tar.gz`
    - `./packaging/deb/build-deb.sh --from-build --build-dir ./build --data-dir /usr/share/fcitx5/mokz`
- **Windows（TSF）**:
  - 設定 UI の正本は別プロセスの軽量 Win32 GUI `mokz_settings.exe`（スタートメニュー「Mokz 設定」・通知領域の `mokz_server.exe` アイコンから起動、TSF DLL 非同梱）。
  - 初回ウィザード・互換用途として `packaging/windows/configure.ps1` / `configure.bat`（`PowerShell + WinForms`、`install.ps1 -NoWizard` 対応）も同梱する。
  - サーバー自動起動はタスクスケジューラ（`\MokzServer`、`RunLevel=Limited`、`MultipleInstances=Parallel`）を既定とし、制限環境等で登録に失敗した場合のみ `HKLM\...\Run\MokzServer` へフォールバックする（配置先の非管理者書込可 ACL / リパースポイント検知時は登録拒否）。

## 3. 状態機械仕様（`MokzSession`）

### 3.1 状態一覧

| 状態 | 内部名 | 説明 | 到達可能 |
| :--- | :--- | :--- | :--- |
| `OFF` | `DIRECT_INPUT` | IME 無効（全キー通過） | 共通 |
| `IDLE` | `PRECOMPOSITION` | 有効・未確定文字なし | 共通 |
| `α` | `INPUTTING` | 未変換の読み入力中 | 共通 |
| `β` | `CONVERTING_HIDDEN` | 変換済み（候補窓 **閉**） | 共通 |
| `γ` | `CONVERTING_POPUP` | 変換済み（候補窓 **開**） | 共通 |
| `ε` | `SEGMENT_EDITING` | 文節編集（3分割: `leftSegments` + `editPreedit` + `rightSegments`） | `msime` のみ |
| `η` | `CONVERT_STAGE1` (`PREDICTING`) | 予測候補選択サブ状態（`α` の `Tab` / `↓` / `PgDn`、`Tab+1..9` を含む） | 共通（隔離サブ状態） |
| `Δ` | （遷移アクション） | 確定出力（`commit`）。状態に留まらない | 共通 |

※ `η`（予測変換）は廃止せず独立サブ状態として分離温存するが、`α + Space → β` および変換候補窓（`γ`）の SSOT とは混ぜない。
※ `ε`（`SEGMENT_EDITING`）のデータモデルは `leftSegments + editPreedit + rightSegments` の 3 分割方式とし、`RevertSegmentToEdit` は `editPreedit = 読み`・末尾カーソル、`EnterSegmentEditDelete` は `editPreedit = 読み` の先頭 1 文字削除・先頭カーソルで開始する（`8f975ab` で到達不能な `fixedPrefix` / `remainingPrefixYomi` は削除済み）。
※ IPC プロトコル v4 では `ImeMode::SegmentEditing = 3` を維持しつつ、`CandidateList::gridCols`、`SessionSnapshot::canUndoLastCommit`、`UndoCommitRequest`（`active` / `utf8Chars` / `utf16Units` / `expectedText`）を追加する（旧 v1〜v3 とは `version_mismatch` で安全切断）。

### 3.2 状態不変条件（バグ再発防止契約）
1. **変換候補窓表示の SSOT**: `conversion_popup_visible == (state == γ)` を常に満たす。変換候補窓は `γ` 以外では常に閉じ、予測 UI（`α` サジェスト / `η`）とは明確に分離する。
2. **バッファ空時の遷移**: `α` / `β` / `γ` / `η` でコンポジション全文が空になったら必ず `IDLE` へ遷移（`ε` のみ 3.3 に従う）。
3. **非残留**: `γ`（または `η`）を抜けて他状態へ移るとき、古い候補リスト・候補インデックス参照・単漢字展開状態・バックアップフラグ（`gammaBackup`）を残さない。
4. **文節境界**: `β` / `γ` では常に `0 <= focus_index < segments.size()`。
5. **`ε` 隔離**: `leftSegments` / `rightSegments` は非空の確定候補保持文節群、編集中文節（`editPreedit` + `cursorInSeg`）のみが文節内編集状態を持つ。

### 3.3 `ε` の 0 文字化契約（案2：待機脱出型）
- 編集中文節の 0 文字判定は **`editPreedit.empty() && romajiConverter_.pending().empty()`** とする。
- `BS` / `Delete` で 0 文字にしても **`ε` のまま待機**し、勝手に隣接文節へフォーカスを飛ばさない。
- **msime の `β + BS`（B2 フラット編集）**: `ε`（1 文節閉じ込め・0 文字待機壁）へ入らず、確定前全文を漢字混じりのまま 1 本のフラットバッファとして `α`（`INPUTTING`）へ展開し、末尾 1 文字を削除してキャレット末尾に置く。以後の `BS` は文節境界を突き抜けて全消し（`IDLE`）まで連続削除できる。`flatConvertedEdit_ = true` の間は不要な予測ポップアップおよび漢字混じりバッファの学習記録（`Enter` / `Space` 再変換後確定 / `Ctrl+↓` を含む）を抑止し、`Space` 再変換・`F6`〜`F10`・追加入力・`←`/`→` を安全に継続できる。
- `RevertSegmentToEdit`（`β`/`γ` の `Esc` / `Ctrl+BS` / `Shift+BS`）および `EnterSegmentEditDelete`（`β` の `Delete`）は既存互換のため `ε`（`SEGMENT_EDITING`）を維持し、引き続きフォーカス文節を対象とする。
- `mozc` の `β`/`γ + BS`（`CancelToComposition -> α` 全ひらがな戻し・非削除）および `msime` の `γ + BS`（`ClosePopup -> β`）は変更しない。
- `ε` では全読みが常に `editPreedit` 上にあるため、`←` / `Shift+←` / `Ctrl+←` は `editPreedit` 内のカーソルを直接移動する。
- 待機中（0 文字時）の各キー挙動:
  - **印字文字**: 空の同位置へそのまま入力して打ち直し（`ε` 継続）。
  - **`←` / `→` / `Shift+←` / `Shift+→`**: 空文節を破棄し、`leftSegments` と `rightSegments` を結合して `β` へ遷移（全体が空なら `IDLE`）。着地先は `→` なら旧右先頭（なければ旧左末尾）、`←` なら旧左末尾（なければ旧右先頭）。`Enter` 必須の閉じ込めを完全に排除する。
  - **`BS` / `Delete` / `Ctrl+←` / `Ctrl+→`**: 無反応（`consumed = true`、隣接文節を誤って削らない）。
  - **`Enter` / `Ctrl+Enter`**: 空文節を破棄し、残り全文を `Δ` 確定して `IDLE` へ（全体が空なら無出力で `IDLE`）。
  - **`Esc` / `Shift+Esc`**: 単発 `Esc` は編集開始前の変換状態（`β` / `γ`）へロールバック、`Shift+Esc` は `CancelToComposition` で `α` へ全戻し（Table B と統一）。
  - **`Space` / `Shift+Space`**: 空文節を破棄し、残りが存在すれば再変換して `β` へ（全体が空なら `IDLE`）。
  - **`Ctrl+↓` / `Ctrl+N`**: 空文節を破棄し、残りがあれば先頭文節を `Δ` 部分確定して `β`（最後の 1 文節なら `IDLE`）、全体が空なら `IDLE`。
  - **`F6`〜`F10`**: 空文節を破棄し、残りがあれば対象へ文字種変換して `β`（全体が空なら `IDLE`）。
- 非空 `ε` での `Space` / `Shift+Space` / `F6`〜`F10` は `β` へ遷移する。
- UI 契約: 0 文字待機中でも編集位置のキャレット（または空の編集中セグメント表現）を表示し、完全に消えたように見せない。

### 3.4 パターンB（`commit_on_segment_move = true`）
- **単一列数判定（SSOT）**: `core` の `computeCandidateGridCols()` で表示列数 `gridCols` を 1 箇所算出し、判定とスナップショット（IPC v4 `CandidateList::gridCols` → `CandidateWindow`）で同一値を使う（フロントエンド側の独自再計算は禁止）。
- **`γ`（候補表示中）**:
  - `gridCols == 1`（1 列表示）: `←` は no-op、`→` は先頭文節 `segments[0]` を `Δ` 部分確定して次文節へ進む（最後の 1 文節なら `IDLE`）。
  - `gridCols >= 2`（複数列グリッド表示中）: `←` / `→` はグリッド内列移動とし、端列でも誤確定・離脱せず `Enter` / `Esc` / `BS` 等で抜けるまでグリッド内移動を継続する。
- **`β`（候補窓非表示）**: `→` で先頭文節 `segments[0]` を `Δ` 部分確定して次文節へ進み、`←` / `Home` / `Ctrl+←` は no-op。
- `commit_on_segment_move = false`（既定）の挙動は変更しない。

### 3.5 確定取消 Undo（`IDLE + Ctrl+BackSpace`、両プロファイル共通）
- 全文確定時に `lastCommit`（確定文字列、UTF-8 文字数、UTF-16 コード単位長、元の読み・文節分割・復元先モード）を単発（1 件）保持する。
- 確定後に別入力・カーソル移動・フォーカス喪失・リセット・部分確定が来た場合は即座に `lastCommit` を破棄する。
- `IDLE` かつ `lastCommit` 有効時の `Ctrl+BackSpace` で、周囲削除要求（`UndoCommitRequest`: `utf8Chars` / `utf16Units` / `expectedText`）と復元状態（`α` / `β`）を返す。`lastCommit` 無効時は `consumed = false` でアプリへ貫通する。
- **誤爆防止**: Windows TSF は `TS_SD_READONLY`・非空選択・`ShiftStart(-utf16Units)` 後の完全一致を確認。Fcitx5 / IBus は SurroundingText 対応・選択なし・直前文字列完全一致を確認。不一致・非対応時は絶対に削除せずセッションをリセットして終了する。
- 学習履歴ロールバックは確定取消 `undoLastCommit()` から `HistoryManager::recordUndo()` 経由で `historyBin_.recordUndo()` ＋ `decayHistory_.recordUndo()`（および `score <= 0` / `Removed` 時の `commitHistory_` 除去）を実装済み。
- `history.bin` への記録は `HistoryBin::isStorableKey()`（読み・表記とも最大 47 B）で判定し、`DecayHistory` / `user_history.dat` 側は既存フォーマット互換の `MAX_WORD_YOMI_BYTES = 24`（読み 8 文字）上限を維持する。

## 4. コマンド一覧

| コマンド名 | 概要 | `Δ` | 次状態 |
| :--- | :--- | :---: | :--- |
| `PassThrough` | キーをアプリへそのまま渡す | – | 不変 |
| `InsertChar` | 読み追記（`β`/`γ`時は全文を先に`Δ`） | 条件付 | `α` / `ε` |
| `InsertSpace` / `InsertAltSpace` | 空白入力 | – | `IDLE` |
| `Convert` | 連文節変換（`ε`中は3分割を結合し再変換） | – | `β` |
| `ConvertNext` / `ConvertPrev` | 次 / 前候補選択（`β`なら窓を開く） | – | `γ` |
| `ConvertNextPage` / `ConvertPrevPage` | 次 / 前候補ページ | – | `γ` |
| `ClosePopup` | 候補窓のみ閉じる（候補は保持） | – | `β` |
| `Commit` | 全文確定出力（学習ONなら記録） | ○ | `IDLE` |
| `CommitOnlyFirstSegment` | 先頭文節のみ部分確定し残りを`index 0`に | ○ | `β` / `IDLE` |
| `CancelToComposition` | 変換取消し・未変換読みへ全戻し | – | `α` |
| `ClearComposition` | 未確定内容を全消去 | – | `IDLE` |
| `BackspaceChar` / `DeleteChar` | カーソル前後1字削除（0字で`IDLE`） | – | `α` / `IDLE` |
| `EnterFlatEditBackspace` | 確定前全文を漢字混じり 1 本バッファへ展開し末尾 1 字削除で `α` へ（`msime` 専用・B2 フラット編集） | – | `α` / `IDLE` |
| `EnterSegmentEditDelete` | フォーカス文節を全読み化し先頭1字削除し`ε`へ（`msime`専用） | – | `ε` |
| `RevertSegmentToEdit` | 選択文節を読みに戻し`ε`へ（`msime`専用） | – | `ε` |
| `SegmentEditBackspace` / `Delete` | `ε`内で1字削除（0字時は3.3待機） | – | `ε` |
| `SegmentEditMoveLeft` / `Right` | `ε`内カーソル移動（0字時は脱出） | – | `ε`/`β`/`IDLE` |
| `MoveCursorLeft` / `Right` / `Home` / `End` | `α`内カーソル移動 | – | `α` |
| `SegmentFocusLeft` / `Right` / `First` / `Last` | 文節移動（Bモード時の`Right`は3.4） | 条件付 | `β` / `γ` |
| `SegmentWidthShrink` / `Expand` | 文節区切りを±1文字伸縮し再変換 | – | `β` / `γ`維持 |
| `ConvertTo*` | F6〜F10文字種変換 | – | `β` |
| `Revert` / `Undo` | 直前学習取消 / 確定取消（§3.5 で `recordUndo()` 連動済み） | – | `IDLE` |
| `IMEOff` / `IMEOn` | IME有効 / 無効切替 | – | `IDLE` / `OFF` |

## 5. キーマップテーブル

### 5.1 Table A: `mozc` プロファイル（5状態・`ε` 不使用）

| キー | `IDLE` | `α` | `β` | `γ` |
| :--- | :--- | :--- | :--- | :--- |
| 印字文字 | `InsertChar` → `α` | `InsertChar` → `α` | `Commit`+`InsertChar` → `α` | `Commit`+`InsertChar` → `α` |
| `Space` | `InsertSpace` | `Convert` → `β` | `ConvertNext` → `γ` | `ConvertNext` → `γ` |
| `Shift+Space` | `InsertAltSpace` | `Convert` → `β` | `ConvertPrev` → `γ` | `ConvertPrev` → `γ` |
| `Enter` / `Ctrl+Enter` | 通過 | `Commit` → `IDLE` | `Commit` → `IDLE` | `Commit` → `IDLE` |
| `Esc` / `Shift+Esc` / `Ctrl+Z` | 通過 | `ClearComposition` → `IDLE` | `CancelToComposition` → `α` | `CancelToComposition` → `α` |
| `BS` | `Revert`*(予約)* | `BackspaceChar` | `CancelToComposition` → `α` | `CancelToComposition` → `α` |
| `Ctrl+BS` | `Undo`*(予約)* | `BackspaceChar` | `CancelToComposition` → `α` | `CancelToComposition` → `α` |
| `Shift+BS` / `Delete` | 通過 | `BackspaceChar` / `DeleteChar` | `CancelToComposition` → `α` | `CancelToComposition` → `α` |
| `←` / `→` | 通過 | `MoveCursorLeft`/`Right` | `SegmentFocusLeft`/`Right` | `SegmentFocusLeft`/`Right`*(注1)* |
| `Shift+←` / `→` | 通過 | `MoveCursorLeft`/`Right` | `SegmentWidthShrink`/`Expand` | `SegmentWidthShrink`/`Expand` |
| `↑` / `↓` | 通過 | 無効 | `ConvertPrev`/`Next` → `γ` | `ConvertPrev`/`Next` → `γ` |
| `Ctrl+↓` / `Ctrl+N` | 通過 | `MoveCursorEnd` | `CommitOnlyFirstSegment` | `CommitOnlyFirstSegment` |
| `PgUp/Dn`・`Shift+↑/↓` | 通過 | 無効 | `ConvertPrev/NextPage` → `γ` | `ConvertPrev/NextPage` → `γ` |
| `Home/End`・`Ctrl+←/→` | 通過 | `MoveCursorHome`/`End` | `SegmentFocusFirst`/`Last` | `SegmentFocusFirst`/`Last` |
| `F6`〜`F10` | 通過 | `ConvertTo*` → `β` | `ConvertTo*` → `β` | `ConvertTo*` → `β` |

### 5.2 Table B: `msime` プロファイル（`ε` 隔離サブ状態あり）

| キー | `IDLE` | `α` | `β` | `γ` | `ε` |
| :--- | :--- | :--- | :--- | :--- | :--- |
| 印字文字 | `InsertChar` → `α` | `InsertChar` → `α` | `Commit`+`InsertChar` → `α` | `Commit`+`InsertChar` → `α` | `InsertChar` → `ε` |
| `Space` | `InsertSpace` | `Convert` → `β` | `ConvertNext` → `γ` | `ConvertNext` → `γ` | `Convert` → `β`*(空破棄)* |
| `Shift+Space` | `InsertAltSpace` | `Convert` → `β` | `ConvertPrev` → `γ` | `ConvertPrev` → `γ` | `Convert` → `β`*(空破棄)* |
| `Enter` / `Ctrl+Enter` | 通過 | `Commit` → `IDLE` | `Commit` → `IDLE` | `Commit` → `IDLE` | `Commit` → `IDLE`*(空破棄)* |
| `Esc` | 通過 | `ClearComposition` → `IDLE` | `RevertSegmentToEdit` → `ε` | `ClosePopup` → `β` | `Rollback` → 編集前`β`/`γ` |
| `Shift+Esc` | 通過 | `ClearComposition` → `IDLE` | `CancelToComposition` → `α` | `CancelToComposition` → `α` | `CancelToComposition` → `α` |
| `BS` | 通過 | `BackspaceChar` | `EnterFlatEditBackspace` → `α` / `IDLE` | `ClosePopup` → `β` | `SegmentEditBackspace`*(0字待機)* |
| `Ctrl+BS` | `Undo`*(§3.5)* | `BackspaceChar` | `RevertSegmentToEdit` → `ε` | `RevertSegmentToEdit` → `ε` | `SegmentEditBackspace`*(0字待機)* |
| `Shift+BS` | 通過 | `BackspaceChar` | `RevertSegmentToEdit` → `ε` | `RevertSegmentToEdit` → `ε` | `SegmentEditBackspace`*(0字待機)* |
| `Delete` | 通過 | `DeleteChar` | `EnterSegmentEditDelete` → `ε` | `ClosePopup` → `β` | `SegmentEditDelete`*(0字待機)* |
| `←` / `→` | 通過 | `MoveCursorLeft`/`Right` | `SegmentFocusLeft`/`Right` | `SegmentFocusLeft`/`Right`*(注1)* | `SegmentEditMoveLeft`/`Right`*(0字脱出)* |
| `Shift+←` / `→` | 通過 | `MoveCursorLeft`/`Right` | `SegmentWidthShrink`/`Expand` | `SegmentWidthShrink`/`Expand` | `SegmentEditMoveLeft`/`Right` |
| `↑` / `↓` | 通過 | 無効 | 無効 | `ConvertPrev`/`Next` → `γ` | 無効 |
| `Ctrl+↓` / `Ctrl+N` | 通過 | `MoveCursorEnd` | `CommitOnlyFirstSegment` | `CommitOnlyFirstSegment` | `CommitOnlyFirstSegment`*(3.3)* |
| `PgUp/Dn`・`Shift+↑/↓` | 通過 | 無効 | 無効 | `ConvertPrev/NextPage` → `γ` | 無効 |
| `Home` / `End` | 通過 | `MoveCursorHome`/`End` | `SegmentFocusFirst`/`Last` | 候補先頭 / 末尾 | 無効 |
| `Ctrl+←` / `→` | 通過 | `MoveCursorHome`/`End` | `SegmentFocusFirst`/`Last` | 候補先頭 / 末尾 | `MoveCursorHome`/`End`*(文節内)* |
| `F6`〜`F10` | 通過 | `ConvertTo*` → `β` | `ConvertTo*` → `β` | `ConvertTo*` → `β` | `ConvertTo*` → `β`*(空破棄)* |

*(注1)*: `commit_on_segment_move = false`（既定）時の `γ + → / ←` は**候補窓を開いたまま隣接文節へ追従する `γ` 維持**（前文節の一時状態は必ずリセット）で固定する。`commit_on_segment_move = true` 時は §3.4（`gridCols == 1` のみ左確定＋次文節、`gridCols >= 2` はグリッド移動継続）に従う。
*(注2)*: `OFF` ⇄ `IDLE`/`α`/`β`/`γ`/`ε`/`η` の切替キー（半角/全角 等）は現行のフロントエンド契約を維持する。未確定時の `IMEOff` は全文 `Δ` 確定後に `OFF` へ遷移する。
*(注3)*: 履歴パージキー（`isPurgeKeyEvent()`）は `Shift+BS` / `Shift+Delete` から退避し、`γ` / `η` 限定の `Ctrl+D` / `Ctrl+Delete` とする（`learning = false` 時は安全に no-op）。
*(注4)*: Windows TSF は `hasComposition == false`（`OFF` / `IDLE`）では `canUndoLastCommit == true` 時の `Ctrl+BackSpace` のみ転送し、他の `Ctrl+*`（および `Ctrl+Shift/Alt/Win` 併用）は IPC 0 回で透過する。`hasComposition == true` 時は 9 キー（`Ctrl+Z/N/Enter/BS/←/→/↓/D/Delete`、`Ctrl+Shift+*` 除外）をホワイトリスト転送する。

## 6. フロントエンド境界契約（TSF / Fcitx5 共通）

`MokzSession` の公開 API は純粋なコマンド結果（副作用命令）のみを返す。

- `commit_text`: アプリへ確定出力する文字列（空でなければ確定＋`learning = true` 時のみ学習記録）。
- `preedit_segments`: 未確定文節列と各属性（`β` / `γ` ではフォーカス文節を `Highlight`・他文節を `Underline`。`ε` では全セグメントを `Underline` とし、IPC v4 でも `ImeMode::SegmentEditing = 3` を維持して `mode == SEGMENT_EDITING && segIdx == activeSegmentIndex` を編集対象として識別する。Windows TSF は編集対象を点線入力下線 `TF_LS_DOT` / `atomInput_`、左右の非編集文節を細実線 `TF_LS_SOLID` / `atomConverted_` で描画し、Fcitx5 / IBus は非強調の下線で描画する）。
- `caret_pos`: 表示キャレット位置（`α` / `ε` は実編集位置（`ε` の `pending` ローマ字含む）。`β` / `γ` は全フロントエンド統一でコンポジション全体の右端）。
- `popup_visible`: `state == γ` をそのまま反映。
- `candidates` / `selected_candidate_index`: `γ` 時のみ有効値、`γ` 以外は空 / `0`。

TSF / Fcitx5 アダプタは「部分確定時に一部アプリでチラつく」等のプラットフォーム差異のみを吸収し、状態遷移判断を持たない。

## 7. 回帰テスト必須ケース（`tests/test_mokz_session.cpp`）

1. **`mozc` で `ε` 到達不能**: `β` / `γ` の全キー入力で `state != ε`。
2. **`γ` 通過後の遷移無傷**: `α → Space(β) → Space(γ) → →`（両プロファイル、`commit_on_segment_move = false / true` の全組み合わせ）で残留フラグにより確定や移動が壊れないこと。
3. **`commit_on_segment_move = true` 片道確定（実装済み / §3.4）**: 先頭・中間文節で `→` を叩いたとき、`β` および `γ`（`gridCols == 1`）では先頭文節が `commit_text` へ出力されて次文節が `index 0` になり、`←` は no-op となること。`γ`（`gridCols >= 2`）では端列でも誤確定・離脱せずグリッド内列移動を継続すること（`tests/test_phase3_msime_and_user_dict.cpp`・`tests/test_phase4_hot_reload.cpp` で検証）。
4. **`msime` `ε` 0 文字化（案2）**:
   - `editingSegment` を `BS` で空にしても `ε` に留まり、追加 `BS` で右文節が削れないこと。
   - 空のまま新文字を打てば同位置で再構成・`Space` で再変換できること。
   - 空のまま `→` / `←` を押せば `Enter` 不要で空文節が破棄され `β`（全空なら `IDLE`）へ脱出できること。
   - 空のまま `Enter` を押せば空文節を破棄し残りだけ確定すること。
5. **設定ファイル / `mokz config`**:
   - `user_dict = false` で手動 TSV 単語が出ないこと（ファイル自体は残存）。
   - `learning = false` で既存学習の参照も新規学習の書込も発生しないこと。
   - 異常値・非 TTY でのフォールバックおよび `commit_on_segment_move` キーの保持。

## 8. 推奨実装順

1. **Phase 1**: `config.ini` パーサー＋`mokz config` CLI＋`tests` のテストハーネス整備。
2. **Phase 2**: `MokzSession` を `(State, Key) -> Command` テーブル駆動へ刷新し、`mozc` プロファイル（5状態）を先行開通させて `γ` 関連の遷移バグを根治。
3. **Phase 3**: `msime` プロファイル（`kMsImeTable` 差分・`ε` §3.3 の 0 文字待機脱出。当時の `fixedPrefix` `←` 展開は `8f975ab` で削除済み）、`γ + →/←` の `γ` 維持追従、`user_dict.tsv` ローダーを実装。
4. **Phase 4（完了）**: 各フロント起動時の `loadAndApplyConfigFile()` / `loadUserDictFile()` 明示接続（`win_main.cpp` / `mokz_addon.cpp` / `ibus_mokz_engine.cpp`）、低頻度 `mtime`/サイズ検知リロード（`EngineRuntime::reloadConfigAndUserDictIfChanged()`・`SessionManager::syncIdleSessionProfiles()`）、全配布スクリプト／CI への `mokz` / `mokz.exe` 同梱、Windows 薄い WinForms 設定 UI（`packaging/windows/configure.ps1` / `configure.bat`・`install.ps1 -NoWizard`）を実装。その後、`commit_on_segment_move = true`（§3.4）、IPC v4（`CandidateList::gridCols`・`UndoCommitRequest` / `canUndoLastCommit`）、Win32 設定 UI `mokz_settings.exe`、および `mokz_server.exe` 通知領域トレイアイコンを追加済み。
5. **Phase 5（候補・未実装）**: 未検証品詞 ID 拡充（`副詞`・`感動詞`・`組織` 等は現行 `1851` フォールバック）。（`fcitx5-configtool` の `inputmethod/mokz.conf` タブ一本化は実装済み。）
