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
| Stage 1（候補生成） | かな漢字・英日混在ラティス探索 | `dict.bin`（約 58.4 MiB）+ `kenlm.binary`（200k trie / 44.53 MiB）+ `en_dict.bin`（483.6 KiB）+ `bio_tagger.bin`（54.4 KiB） |
| Stage 2（並び替え） | 候補と直前文脈の再ランキング | `reranker_v2.bin`（Bi-CNN + GBDT、87 木・69 特徴量 / 174.4 KiB。不在時は `reranker.bin` へフォールバック） |
| オフライン開発 | 辞書精査・知識蒸留 | deepseek-flash（推論時は未使用） |

## ベンチマーク

| 項目 | 内容・実測値 |
| --- | --- |
| 平均レイテンシ | 約 0.5 ms（`kwdlc_clean_all` 実測: v2.3.0 `0.520 ms` / v2.3.1 `0.506 ms`） |
| 辞書精査（deepseek-flash） | $3.69 で約 2.7 万語を精査（1,297 件救済、悪化 0 件） |
| 知識蒸留（deepseek-flash） | $0.40 で 2,319 クエリ（9,915 候補）を 0〜3 点採点し、174.4 KiB モデルへ蒸留 |
| v2.3.0（KenLM trie 移行 + 蒸留投入） | `kwdlc_clean_all` +136 exact（5,708 / 36.14%）、mean `0.520 ms`（p50 `0.492 ms` / p95 `0.958 ms`） |
| v2.3.1（二重罰則スコープ化） | `kwdlc_clean_all` +121 exact（5,829 / 36.90%）、mean `0.506 ms`（p50 `0.479 ms` / p95 `0.934 ms`）、`stage2_test` 194 → 199/300 |

## インストール

[GitHub Releases](https://github.com/kuwafu/mokz/releases/tag/v2.5.2) から対象環境の配布物を取得する。

| 対象環境 | 配布ファイル |
| --- | --- |
| Windows 10 / 11 (x64) | `mokz-v2.5.2-windows-x64.zip` |
| Ubuntu / Debian (amd64) | `mokz_2.5.2_amd64.deb` |
| Linux 汎用 (x86_64) | `mokz-v2.5.2-x86_64.tar.gz` |
| ソースコード | `mokz-v2.5.2-source.tar.gz` |
| チェックサム | `SHA256SUMS.txt` |

### Windows 10 / 11 (x64)

1. ZIP を**すべて展開**し、直下の `install.bat` を実行する（UAC で「はい」）。
2. `Win + Space` で Mokz Japanese IME を選択する（IPC v4→v5 更新等のため、更新前から起動中のアプリは再起動または再サインインが必要）。
3. アンインストールは `uninstall.bat` を実行する（ユーザーデータは保持）。

### Linux

- **Ubuntu / Debian（.deb）**: `sudo apt install ./mokz_2.5.2_amd64.deb`
- **汎用（tar.gz）**: `tar -xzf mokz-v2.5.2-x86_64.tar.gz && cd mokz-v2.5.2-x86_64 && sudo ./install.sh`
  - Fcitx5: X11 は `fcitx5 -r -d`、Wayland は再ログイン後に設定から Mokz を追加。
  - IBus: `ibus write-cache && ibus restart` 後に「日本語 → Mokz」を追加。
- **Arch Linux**: 同梱の [packaging/arch/PKGBUILD](packaging/arch/PKGBUILD) を使用。

## 設定

設定・ユーザー辞書の変更は再インストール不要で反映される。

- **Windows**: 通知領域の Mokz アイコン、スタートメニュー「Mokz 設定」、`C:\Program Files\Mokz\mokz_settings.exe`、または `mokz.exe config`（互換・初回ウィザード用の `configure.bat` / `configure.ps1` も同梱）。
- **Linux**: `mokz config`（例: `mokz config --show` / `mokz config --profile msime`）。Fcitx5 では `fcitx5-configtool` の入力メソッド設定からも編集可能。

| OS | `config.ini` | ユーザー辞書・学習履歴（`user_dict.tsv` 等） |
| --- | --- | --- |
| Windows | `%LOCALAPPDATA%\Mokz\config.ini` | `%LOCALAPPDATA%\Mokz\` |
| Linux | `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini` | `$HOME/.local/share/fcitx5/mokz/` |

## 主な機能

- **履歴・ユーザー辞書の反映**: 登録語や学習語を文脈スコアと合成して順位付け。確定直後の `Ctrl+BackSpace` でテキスト復元と同時に誤学習スコアを弱める。
- **ユーザー辞書の取り込み・書き出し**: Windows 設定画面から `.txt` / `.tsv`（UTF-8 / CP932）のドラッグ＆ドロップ取り込みと「辞書を書き出す…」（親フォルダ権限非破壊）に対応。CLI の `mokz dict import <file...>` / `mokz dict export <path>` にも対応。
- **データ保護と復旧**: 上書き更新時は設定・ユーザー辞書・学習履歴を保持。キャッシュ破損や非互換時は自動で退避して警告を記録する。
- **テーマ連動アイコン・`config.ini` 集約**: ライト／ダークテーマに応じたアイコン表示に対応。`mozc` / `msime` のキー配列切替と辞書・学習の非破壊 ON/OFF を `config.ini` 1 枚で管理する。
- **軽量なプロセス構成**: Electron や Qt に依存せず、Windows は軽量な TSF DLL・常駐サーバー・Win32 設定 UI に分離。

<details>
<summary>技術詳細</summary>

- **同梱モデル**: ベース 3 点（`dict.bin` 61,192,960 B / `kenlm.binary` 46,689,350 B / `reranker.bin` 513,088 B）と、同梱 3 点（`en_dict.bin` 495,168 B / `bio_tagger.bin` 55,744 B / `reranker_v2.bin` 178,560 B）。query-only KenLM を既定で静的リンク。
- **高速化・データ保護**: システム辞書・学習履歴（`history.bin` 単一正本）をメモリマップで展開し、ユーザー辞書（`user_dict.tsv` / `UserDictSnapshot`）とともに再起動なしのホットリロードと破損時の自動退避復旧に対応。
- **Windows 構成**: x64 / x86 の薄い TSF DLL と常駐サーバー `mokz_server.exe` を名前付きパイプ（現行 IPC v5）で分離し、自動起動はタスクスケジューラを既定とする。
- **ベンチマーク条件**: `kwdlc_clean_all`（15,795 文・空履歴／空ユーザー辞書）、`stage2_test`（300 文）。

内部フォーマット・スコア再計算式・詳細トグル・IPC 仕様・クロス OS 差分は [docs/SPEC.md](docs/SPEC.md) を参照。

</details>

## ビルド

辞書・言語モデル（`mokz-models-v2.3.0.tar.gz`）はビルド時または配布物から別途取得する。リポジトリ未同梱のベースモデル 3 点は `dict.bin` / `kenlm.binary` / `reranker.bin`（`MOKZ_ENABLE_KENLM_TRIE` は既定 `ON`、`third_party/kenlm/` の query-only ソースを静的リンク）。

### Linux

依存例: Ubuntu/Debian `build-essential cmake pkg-config libfcitx5core-dev fcitx5 libibus-1.0-dev libglib2.0-dev` / Fedora `gcc-c++ cmake make pkgconf-pkg-config fcitx5 fcitx5-devel ibus-devel glib2-devel glibc-gconv-extra` / Arch `base-devel cmake pkgconf fcitx5 ibus`。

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

- 仕様リファレンス（正本）: [docs/SPEC.md](docs/SPEC.md)
- 設計履歴（アーカイブ）: [docs/IME_SPEC_NEXT.md](docs/IME_SPEC_NEXT.md) / [docs/WINDOWS_PORT.md](docs/WINDOWS_PORT.md)
- ライセンス: [LICENSE](LICENSE) / [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)
