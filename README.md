# Mokz

C++20 製の完全ローカル日本語 IME です（**非 LLM・GPU 不要・外部通信ゼロ**）。
文章生成ではなく、辞書 + 多層 LM + 軽量識別モデル（候補の生成と並び替えの 2 段階構成）で変換します。
単一コア（`mokz_core`）を **Windows 10/11（TSF）** と **Linux（Fcitx5 / IBus）** で共有します。

## 多層 LM 変換パイプライン

LLM による文章生成は行わず、**候補の生成**と**並び替え**の 2 段階（ハイブリッド構成）で変換します。

![Mokz 多層 LM 変換パイプライン](docs/pipeline.svg)

### その他の主な特徴

- **軽量・高速なメモリ展開（mmap）**：システム辞書・ユーザー辞書・学習履歴をメモリマップで直接扱うことで、省メモリかつ高速な起動・変換を実現しています。ユーザー辞書は再起動なしで反映され、学習履歴は破損時も自動で退避・復旧します。
- **納得感のあるユーザー辞書・学習反映**：登録語や学習語を無条件に先頭へ割り込ませるのではなく、文脈スコアと組み合わせて自然に順位付けします。確定直後に `Ctrl+BackSpace` で取り消すと、その誤学習も自動で弱まります。
- **最新の多層変換モデルを同梱**：語彙を拡張した言語モデル（`trie200k` ベース）と再学習済みリランカーを標準搭載し、精度と平均 ~0.5 ms の応答速度を両立しています。
- **Windows / Linux で同じ変換エンジン**：Windows は軽量な TSF DLL と常駐サーバーにプロセスを分離し、Linux は Fcitx5 / IBus で共通の `mokz_core` エンジンを使用します。
- **GUI フレームワーク依存ゼロ**：Electron や Qt を使わず、Windows の設定画面も軽量な Win32 UI として分離しています。
- **`config.ini` 1 枚でシンプルに制御**：キー配列プロファイル（`mozc` 既定 / `msime`）や、ユーザー辞書・自動学習の ON/OFF（ファイルは消さずに切替可能）を単一ファイルにまとめています。

<details>
<summary>技術詳細・ベンチマーク</summary>

- **3 本立て `mmap` 構成**:
  - `dict.bin`: 不変 RO `mmap`（`d_v226_drop_web_auto` / `61,192,960 B`）
  - `user_dict.bin`（`MKZUDIC1`）: 世代ファイル方式の差し替え式 RO `mmap`（Windows のファイルロックを回避しつつホットリロード、CRC32C 検証付き）
  - `history.bin`（`MKZHIST1`）: 128 B 固定長ハッシュ（既定 16,384 スロット / 約 2 MiB）RW `mmap`（`seqlock` によるロックフリー読取・破損ヘッダ退避復旧・GC/リサイズ・既存 `.dat`/`.decay` からの非破壊シード対応）
- **統一スコア再計算と負フィードバック**:
  - Stage 1 はユーザー辞書の Recall 確保のみに留め、強制先頭差し込みを廃止。Stage 2 後段の統一対数オッズ再計算フック `S = S_base + Δ_user + Δ_hist` に一本化しています（`CnnGbdtV2` / `GruV1` 共通、`S1F_HISTORY_*` 二値特徴量は二重計上防止のため `0.0f` 固定）。
  - 確定直後の `Ctrl+BackSpace`（`undoLastCommit()`）から `recordUndo()` を呼び出し、スコアを減衰させます。
- **モデル・ベンチマーク（`v2.3.0` / `trie200k`）**:
  - `kenlm.binary`（`kenlm_200k_clean.trie.bin` / `46,689,350 B`、query-only KenLM を既定 `ON` で同梱）・`reranker_v2.bin`（87 木 / `178,560 B`）
  - `kwdlc_clean_all`（15,795 文・空履歴/空ユーザー辞書）: Top-1 exact `36.14%`（`5,708`）/ Top-1 norm `40.77%`（`6,440`）/ Miss@16 `8,297`、mean `0.520 ms`（p50 `0.492 ms` / p95 `0.958 ms`）
- **Windows IPC**: `mokz_tsf_x64.dll` / `mokz_tsf_x86.dll` と `mokz_server.exe` を Named Pipe IPC v4 で分離。
- **詳細トグル（`config.ini` / `mokz config` / 各設定 UI）**: 親トグル `user_dict` / `learning` 配下に `user_dict_rescore` / `learning_rescore`（既定 `true`）を備え、再算出のみ個別に無効化できます（例: `mokz config --user-dict-rescore off` / `mokz config --learning-rescore off`。`mokz_settings.exe`・`configure.ps1`・`fcitx5-configtool` からも変更可能、親が `false` の場合は全遮断。`user_dict_rescore = false` でも Stage 1 候補注入は維持されます）。

</details>

## インストール

[GitHub Releases](https://github.com/kuwafu/mokz/releases) から対象環境の配布物を取得します（以下の `<VERSION>` はダウンロードしたファイル名に合わせて置き換えてください）。

| 対象環境 | 配布ファイル |
| --- | --- |
| Windows 10 / 11 (x64) | `mokz-v<VERSION>-windows-x64.zip` |
| Ubuntu / Debian (amd64) | `mokz_<VERSION>_amd64.deb` |
| Linux 汎用 (x86_64) | `mokz-v<VERSION>-x86_64.tar.gz` |
| ソースコード | `mokz-v<VERSION>-source.tar.gz` |

### Windows 10 / 11 (x64)

1. ZIP を**すべて展開**し、直下の `install.bat` を実行します（UAC で「はい」）。
2. `Win + Space` で **Mokz Japanese IME** を選択します（更新前から起動中のアプリは反映のため再起動または再サインイン）。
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
- **Linux**: `mokz config`（例: `mokz config --show` / `mokz config --profile msime`）。

| OS | `config.ini` | ユーザー辞書・学習履歴の保存先（`user_dict.tsv` 等） |
| --- | --- | --- |
| Windows | `%LOCALAPPDATA%\Mokz\config.ini` | `%LOCALAPPDATA%\Mokz\` |
| Linux | `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini` | `$HOME/.local/share/fcitx5/mokz/` |

## ビルド

辞書・言語モデル（`mokz-models-v2.3.0.tar.gz`）はビルド時または配布物から別途取得します。リポジトリ未同梱のベースモデル 3 点は `dict.bin` / `kenlm.binary` / `reranker.bin` です（`MOKZ_ENABLE_KENLM_TRIE` は既定 `ON` で、`third_party/kenlm/` の query-only ソースを静的リンクします）。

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
