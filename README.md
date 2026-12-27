<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/icons/mokz-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="assets/icons/mokz-light.svg" />
  <img src="assets/icons/mokz-kelp.svg" alt="Mokz" width="72" height="72" />
</picture>

# Mokz

[![Latest Release](https://img.shields.io/github/v/release/kuwafu/mokz)](https://github.com/kuwafu/mokz/releases/latest)
[![CI](https://github.com/kuwafu/mokz/actions/workflows/ci.yml/badge.svg)](https://github.com/kuwafu/mokz/actions/workflows/ci.yml)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![Platform](https://img.shields.io/badge/Platform-Linux%20%7C%20Windows-10B981)
[![License](https://img.shields.io/github/license/kuwafu/mokz)](LICENSE)

LLM は開発時だけ。推論は KenLM 4-gram と 174.4 KiB の Bi-CNN + GBDT。<br />
完全ローカル約 0.5 ms で動く C++20 製日本語 IME（Linux Fcitx5 / IBus・Windows TSF）。

</div>

## 設計方針

推論経路は辞書・KenLM trie 4-gram・軽量識別リランカーの 2 段パイプラインでローカルに完結する（GPU・外部通信なし）。
LLM（`deepseek-flash`）は開発時の辞書精査と知識蒸留用ソフトラベル生成にのみ用い、配布バイナリには含めない。

## 構成

![Mokz 変換パイプライン](docs/pipeline.svg)

| 層 | 役割 | モデル・サイズ |
| --- | --- | --- |
| Stage 1（候補生成） | かな漢字・英日混在ラティス探索 | `dict.bin`（`d_v226_drop_web_auto` / `61,192,960 B`）+ `kenlm.binary`（`kenlm_200k_clean.trie.bin` / 200k・`44.53 MiB`）+ `en_dict.bin`（`483.6 KiB`）+ `bio_tagger.bin`（`54.4 KiB`） |
| Stage 2（並び替え） | 候補と直前文脈の再ランキング | `reranker_v2.bin`（Bi-CNN + GBDT、87 木・69 特徴量 / `174.4 KiB`。不在時は `GruV1` `reranker.bin` へフォールバック） |
| オフライン開発 | 辞書精査・知識蒸留 | `deepseek-flash`（推論時は未使用） |

## ベンチマーク

| 項目 | 内容・実測値 |
| --- | --- |
| 平均レイテンシ | 約 0.5 ms（`v2.3.0`: `0.506 ms` / `v2.3.1`: `0.511 ms`） |
| 辞書精査（`deepseek-flash`） | `$3.69` で約 2.7 万語を精査（`1,297` 件救済、悪化 `0` 件） |
| 知識蒸留（`deepseek-flash`） | `$0.40` で `2,319` クエリ（`9,915` 候補）を 0〜3 点採点し、`174.4 KiB` モデルへ蒸留 |
| `v2.3.0`（KenLM trie 移行 + 蒸留投入） | `kwdlc_clean_all` `+136 exact`、平均レイテンシ `-9.3%`（`0.558 → 0.506 ms`） |
| `v2.3.1`（二重罰則スコープ化） | `kwdlc_clean_all` `+121 exact`、`stage2_test` `194 → 199/300` |

`v2.5.0` のモデル・辞書は `mokz-models-v2.3.0`（＋同梱 `reranker_v2.bin`）据え置き。

## インストール

[GitHub Releases](https://github.com/kuwafu/mokz/releases/tag/v2.5.0) から対象環境の配布物を取得する（例は `v2.5.0`）。

| 対象環境 | 配布ファイル |
| --- | --- |
| Windows 10 / 11 (x64) | `mokz-v2.5.0-windows-x64.zip` |
| Ubuntu / Debian (amd64) | `mokz_2.5.0_amd64.deb` |
| Linux 汎用 (x86_64) | `mokz-v2.5.0-x86_64.tar.gz` |
| ソースコード | `mokz-v2.5.0-source.tar.gz` |

### Windows 10 / 11 (x64)

1. ZIP を**すべて展開**し、直下の `install.bat` を実行する（UAC で「はい」）。
2. `Win + Space` で **Mokz Japanese IME** を選択する（更新前から起動中のアプリは再起動または再サインイン）。
3. アンインストールは `uninstall.bat` を実行する（ユーザーデータは保持）。

### Linux

- **Ubuntu / Debian（`.deb`）**: `sudo apt install ./mokz_2.5.0_amd64.deb`
- **汎用（`tar.gz`）**: `tar -xzf mokz-v2.5.0-x86_64.tar.gz && cd mokz-v2.5.0-x86_64 && sudo ./install.sh`
  - **Fcitx5**: X11 は `fcitx5 -r -d`、Wayland は再ログイン後に設定から **Mokz** を追加。
  - **IBus**: `ibus write-cache && ibus restart` 後に「日本語 → **Mokz**」を追加。
- **Arch Linux**: 同梱の [packaging/arch/PKGBUILD](packaging/arch/PKGBUILD) を使用（`v2.5.0` からアイコン配置対応）。

## 設定

設定・ユーザー辞書の変更は再インストール不要で反映される。

- **Windows**: 通知領域の Mokz アイコン（ダブルクリック／右クリック）、スタートメニュー「Mokz 設定」、`C:\Program Files\Mokz\mokz_settings.exe`、または `mokz.exe config`（互換・初回ウィザード用の `configure.bat` / `configure.ps1` も同梱）。
- **Linux**: `mokz config`（例: `mokz config --show` / `mokz config --profile msime`）。

| OS | `config.ini` | ユーザー辞書・学習履歴（`user_dict.tsv` 等） |
| --- | --- | --- |
| Windows | `%LOCALAPPDATA%\Mokz\config.ini` | `%LOCALAPPDATA%\Mokz\` |
| Linux | `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini` | `$HOME/.local/share/fcitx5/mokz/` |

## 主な機能

- **履歴・ユーザー辞書の動的リスコア**: 登録語・学習語を先頭へ強制挿入せず、文脈スコアと合成して順位付け。確定直後の `Ctrl+BackSpace` でテキスト復元と同時に誤学習スコアを減衰。
- **ユーザー辞書 D&D 取り込み・エクスポート（`v2.5.0`）**: `mokz_settings.exe` の「ユーザー辞書を取り込む」から専用モーダルを開き、`.txt` / `.tsv`（UTF-8 / CP932）をドロップで取り込み可能。移行用に `mokz dict export <path>`（UTF-8 TSV）も用意。
- **更新時のデータ保護・破損検知（`v2.5.0`）**: 通常の上書き更新では `user_dict.tsv`・`history.bin`・`user_history.dat*`・`config.ini` を保持。キャッシュ破損や非互換ヘッダ時は自動退避して警告を記録。
- **4 カラーアイコン・バージョン表示（`v2.5.0`）**: `kelp` / `dark` / `light` / `mono` の SVG・ICO・PNG を同梱。Windows はテーマ連動切替、Linux は `hicolor` および `/usr/share/fcitx5/mokz/icons/` に配置。`mokz --version`・設定画面・サーバー起動ログで `2.5.0` を出力。
- **GUI 依存なし・`config.ini` 集約**: Electron / Qt 不使用。Windows は軽量 TSF DLL と常駐サーバー＋別プロセス Win32 設定 UI の構成。キー配列プロファイル（`mozc` 既定 / `msime`）とユーザー辞書・学習の非破壊 ON/OFF を `config.ini` 1 枚で管理。

<details>
<summary>技術詳細</summary>

- **3 本立て `mmap` 構成**:
  - `dict.bin`: 不変 RO `mmap`（`d_v226_drop_web_auto` / `61,192,960 B`）
  - `user_dict.g*.bin`（`MKZUDIC1`）: 世代ファイル方式の差し替え式 RO `mmap`（Windows ファイルロック回避ホットリロード、ヘッダ・テーブル境界・CRC32C 検証付き）。Stage 1 の同一開始位置あたり接頭辞マッチ上限は `64`（`v2.5.0` で `16` → `64` に拡張）。
  - `history.bin`（`MKZHIST1`）: 128 B 固定長ハッシュ（既定 16,384 スロット / 約 2 MiB）RW `mmap`（`seqlock` ロックフリー読取・破損ヘッダ退避復旧・GC/リサイズ・既存 `.dat`/`.decay` からの非破壊シード対応）。`v2.5.0` で未使用 `bigramHistory_` / `type == 2` 書出を廃止し、既存 `user_history.dat` の `type == 2` レコードは読込時にスキップ。
- **モデル内訳（`mokz-models-v2.3.0` + 同梱 v2 アセット）**:
  - `dict.bin`: `61,192,960 B` / `kenlm.binary`: `46,689,350 B`（`44.53 MiB`、query-only KenLM を既定 `ON` で静的リンク） / `reranker.bin`（フォールバック用 `GruV1`）: `513,088 B`
  - `en_dict.bin`: `495,168 B`（`483.6 KiB`） / `bio_tagger.bin`: `55,744 B`（`54.4 KiB`） / `reranker_v2.bin`: `178,560 B`（`174.4 KiB`、87 木・69 特徴量）
- **統一スコア再計算と負フィードバック**:
  - Stage 1 はユーザー辞書の Recall 確保のみ。Stage 2 後段の統一対数オッズ再計算フック `S = S_base + Δ_user + Δ_hist` に一本化（`CnnGbdtV2` / `GruV1` 共通、`S1F_HISTORY_*` 二値特徴量は二重計上防止のため `0.0f` 固定）。
  - 確定直後の `Ctrl+BackSpace`（`undoLastCommit()`）から `recordUndo()` を呼び、`history.bin` と `DecayHistory` 双方を減衰。
- **詳細トグル（`config.ini` / `mokz config` / 各設定 UI）**:
  - 親トグル `user_dict` / `learning` 配下に `user_dict_rescore` / `learning_rescore`（既定 `true`）を持ち、再計算のみ個別に無効化可能（例: `mokz config --user-dict-rescore off` / `mokz config --learning-rescore off`。`mokz_settings.exe`・`configure.ps1`・`fcitx5-configtool` から変更可、親が `false` の場合は全遮断。`user_dict_rescore = false` でも Stage 1 候補注入は維持）。
- **Windows プロセス分離・IPC**:
  - `mokz_tsf_x64.dll` / `mokz_tsf_x86.dll` と `mokz_server.exe` を Named Pipe IPC v4 で通信。自動起動はタスクスケジューラ（`\MokzServer`、`RunLevel=Limited`、`MultipleInstances=Parallel`）が既定、登録失敗時のみ `HKLM\...\Run\MokzServer` へフォールバック。
- **ベンチマーク対象**:
  - `kwdlc_clean_all`（15,795 文・空履歴／空ユーザー辞書）、`stage2_test`（300 文）。

</details>

## ビルド

辞書・言語モデル（`mokz-models-v2.3.0.tar.gz`）はビルド時または配布物から別途取得する。リポジトリ未同梱のベースモデル 3 点は `dict.bin` / `kenlm.binary` / `reranker.bin`（`MOKZ_ENABLE_KENLM_TRIE` は既定 `ON`、`third_party/kenlm/` の query-only ソースを静的リンク）。

### Linux

依存例: Ubuntu/Debian `build-essential cmake pkg-config libfcitx5core-dev fcitx5 libibus-1.0-dev libglib2.0-dev` / Fedora `gcc-c++ cmake make pkgconf-pkg-config fcitx5 fcitx5-devel ibus-devel glib2-devel` / Arch `base-devel cmake pkgconf fcitx5 ibus`。

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DMOKZ_BUILD_IBUS=AUTO
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
sudo cmake --install build
```

Fedora 等の `lib64` 環境では `-DFCITX5_INSTALL_ADDON_DIR=lib64/fcitx5` を追加。

### Windows 10 / 11

依存: Visual Studio 2022（C++ デスクトップ開発 + CMake）。

```powershell
cmake --preset win-x64-release
cmake --build --preset win-x64-release
ctest --preset win-x64-release --output-on-failure

cmake --preset win-x86-tsf-release
cmake --build --preset win-x86-tsf-release
ctest --preset win-x86-tsf-release --output-on-failure
```

## ドキュメント・ライセンス

- 仕様・キーバインド・設定詳細: [docs/IME_SPEC_NEXT.md](docs/IME_SPEC_NEXT.md)
- Windows 構成・IPC・セットアップ詳細: [docs/WINDOWS_PORT.md](docs/WINDOWS_PORT.md)
- ライセンス: [LICENSE](LICENSE) / [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)
