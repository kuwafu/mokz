# Mokz

C++20 製の完全ローカル日本語 IME です（**非 LLM・GPU 不要・外部通信ゼロ**）。
文章生成ではなく、辞書 + 多層 LM + 軽量識別モデルで変換します。
単一コア（`mokz_core`）を **Windows 10/11（TSF）** と **Linux（Fcitx5 / IBus）** で共有します。
## 多層 LM 変換パイプライン

LLM による文章生成は行わず、以下の 2 段ハイブリッド構成で変換します。

![Mokz 多層 LM 変換パイプライン](docs/pipeline.svg)

### その他の主な特徴

- **3 本立て `mmap` ストレージ**: 不変 RO の `dict.bin`、世代ファイル方式で差し替え可能な RO `user_dict.bin`（Windows のファイルロックを回避しつつホットリロード）、128 B 固定長ハッシュ（約 2 MiB）RW の `history.bin`（`seqlock` によるロックフリー読取・破損退避・GC/リサイズ対応）を共通ラッパーで管理します。
- **統一スコア再計算と負フィードバック**: ユーザー辞書・学習履歴の強制先頭差し込みを廃止し、Stage 2 後段の統一対数オッズ再計算フック（$S = \tilde{S}_{\text{base}} + \Delta_{\text{user}} + \Delta_{\text{hist}}$、`CnnGbdtV2` / `GruV1` 共通）へ一本化しています。確定直後の `Ctrl+BackSpace`（`undoLastCommit`）から `recordUndo()` による減衰フィードバックを接続しています。
- **更新済みモデル（`trie200k` ベース）**: `kenlm.binary`（`trie200k`、query-only KenLM を既定 `ON` で同梱）・`dict.bin`（`d_v226_drop_web_auto`）・再学習済み `reranker_v2.bin`（87 木）を収録し、`kwdlc_clean_all`（15,795 文）で Top-1 exact `36.14%`（5,708）/ Top-1 norm `40.77%`（6,440）、平均レイテンシ `~0.52 ms` を維持しています。
- **プロセス分離とクロスプラットフォーム**: Windows は薄い TSF DLL（`mokz_tsf_x64.dll` / `mokz_tsf_x86.dll`）と常駐 `mokz_server.exe` を Named Pipe IPC v4 で分離し、Linux は Fcitx5 / IBus で同じ `mokz_core` を共有します。
- **GUI フレームワーク依存ゼロ**: Electron / Qt 等に依存せず、設定 UI は別プロセスの軽量 Win32 GUI として TSF DLL から分離しています。
- **`config.ini` 1 枚で制御**: `mozc`（既定）/ `msime` プロファイルの切替、ユーザー辞書・自動学習の非破壊 ON/OFF（ファイルは削除しません）、および非公開の再算出子トグル `user_dict_rescore` / `learning_rescore`（既定 `true`）を単一ファイルに集約しています。

## インストール

[GitHub Releases](https://github.com/kuwafu/mokz/releases) から対象環境の配布物を取得します。

| 対象環境 | 配布ファイル |
| --- | --- |
| Windows 10 / 11 (x64) | `mokz-v<VERSION>-windows-x64.zip` |
| Ubuntu / Debian (amd64) | `mokz_<VERSION>_amd64.deb` |
| Linux 汎用 (x86_64) | `mokz-v<VERSION>-x86_64.tar.gz` |
| ソースコード | `mokz-v<VERSION>-source.tar.gz` |

### Windows 10 / 11 (x64)

1. ZIP を**すべて展開**し、直下の `install.bat` を実行します（UAC で「はい」）。
2. `Win + Space` で **Mokz Japanese IME** を選択します（更新前から起動中のアプリは再起動または再サインイン）。
3. アンインストールは `uninstall.bat` を実行します（ユーザーデータは保持されます）。

### Linux

- **Ubuntu / Debian（`.deb`）**: `sudo apt install ./mokz_<VERSION>_amd64.deb`
- **汎用（`tar.gz`）**: `tar -xzf mokz-v<VERSION>-x86_64.tar.gz && cd mokz-v<VERSION>-x86_64 && sudo ./install.sh`
  - **Fcitx5**: X11 は `fcitx5 -r -d`、Wayland は再ログイン後に設定から **Mokz** を追加。
  - **IBus**: `ibus write-cache && ibus restart` 後に「日本語 → **Mokz**」を追加。
- **Arch Linux**: 同梱の [packaging/arch/PKGBUILD](packaging/arch/PKGBUILD) を使用できます。

## 設定

設定・ユーザー辞書の変更は再インストール不要で反映されます。

- **Windows**: 通知領域の Mokz アイコン（ダブルクリック／右クリック）、スタートメニュー「Mokz 設定」、または `C:\Program Files\Mokz\mokz_settings.exe` / `mokz.exe config`（互換・初回ウィザード用の `configure.bat` / `configure.ps1` も同梱）。
- **Linux**: `mokz config`（例: `mokz config --show` / `mokz config --profile msime` / `mokz config --user-dict-rescore off` / `mokz config --learning-rescore off`）。

| OS | `config.ini` | `user_dict.tsv`・学習履歴 |
| --- | --- | --- |
| Windows | `%LOCALAPPDATA%\Mokz\config.ini` | `%LOCALAPPDATA%\Mokz\` |
| Linux | `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini` | `$HOME/.local/share/fcitx5/mokz/` |

## ビルド

ベース辞書 3 点（`dict.bin` / `kenlm.binary` / `reranker.bin`）はリポジトリ未同梱で、リリース配布物または `mokz-models-v2.3.0.tar.gz`（GitHub Release アセット）由来です。`MOKZ_ENABLE_KENLM_TRIE` は既定 `ON`（`third_party/kenlm/` の query-only ソースを静的リンク）です。

### Linux

依存例: Ubuntu/Debian `build-essential cmake pkg-config libfcitx5core-dev fcitx5 libibus-1.0-dev libglib2.0-dev` / Fedora `gcc-c++ cmake make pkgconf-pkg-config fcitx5 fcitx5-devel ibus-devel glib2-devel` / Arch `base-devel cmake pkgconf fcitx5 ibus`。

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DMOKZ_BUILD_IBUS=AUTO
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
sudo cmake --install build
```

Fedora 等の `lib64` 環境では `-DFCITX5_INSTALL_ADDON_DIR=lib64/fcitx5` を追加してください。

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

## 詳細ドキュメント・ライセンス

- 仕様・キーバインド・設定詳細: [docs/IME_SPEC_NEXT.md](docs/IME_SPEC_NEXT.md)
- Windows 構成・IPC・セットアップ詳細: [docs/WINDOWS_PORT.md](docs/WINDOWS_PORT.md)
- ライセンス: [LICENSE](LICENSE) / [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)
