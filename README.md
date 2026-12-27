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

**中身はれっきとした AI、ただし推論時に LLM は使わない。**<br />
KenLM trie 4-gram（`44.53 MiB`）× 軽量識別リランカー `Bi-CNN + GBDT`（87 木 / `174.4 KiB`）で、<br />
**完全ローカル約 `0.5 ms`** を叩き出す C++20 製日本語 IME です（Linux Fcitx5 / IBus・Windows TSF）。

</div>

## なぜこの設計なのか

日本語 IME に必要なのは「文章を新しく生成すること」ではなく、「与えられた読みから適切な候補を瞬時に選び出すこと」です。Mokz は推論を軽量な 2 段階構成に絞り、精度改善にはオフラインの LLM だけを使うことで、応答速度と識別精度を両立しています。

| 比較項目 | LLM 直結型 IME | 従来型の非 LLM IME | **Mokz** |
| --- | --- | --- | --- |
| 推論エンジン | 大規模生成モデル（LLM） | 辞書 + 統計 LM / ルール中心 | **辞書 + KenLM trie 4-gram + 軽量識別モデル（Bi-CNN + GBDT）** |
| 推論時の LLM / GPU | 必要（または外部 API） | 不要 | **不要（完全ローカル・外部通信ゼロ）** |
| 平均変換レイテンシ | 数十〜数百 ms 以上になりやすい | 数 ms 以下 | **約 `0.5 ms`**（`v2.3.0`: `0.506 ms` / `v2.3.1`: `0.511 ms`） |
| 辞書・学習の改善手段 | プロンプト / 再学習（高コスト） | 手動ルール・人手辞書整備 | **オフライン LLM で辞書精査・知識蒸留して軽量モデルへ反映** |

## アーキテクチャ

普段の入力では「候補生成（Stage 1）」と「並び替え（Stage 2）」だけがローカルで動作し、LLM は開発時の辞書精査と教師データ作成（知識蒸留）にのみ使います。

```mermaid
flowchart TB
  subgraph RT["ランタイム（完全ローカル・推論時 LLM なし・平均 約 0.5 ms）"]
    direction LR
    IN["読み入力"] --> S1["Stage 1: 候補生成\n辞書 + KenLM trie 4-gram\n200k / 44.53 MiB"]
    S1 --> S2["Stage 2: 並び替え\nBi-CNN + GBDT\n87 木 / 174.4 KiB"]
    S2 --> OUT["変換候補・確定"]
  end

  subgraph OFF["オフライン開発（推論経路とは完全分離）"]
    direction LR
    LLM["deepseek-flash"] --> AUDIT["辞書精査\n約 2.7 万語 / $3.69"]
    LLM --> DIST["知識蒸留\n2,319 クエリ採点 / $0.40"]
  end

  AUDIT -. "dict.bin へ反映" .-> S1
  DIST -. "174.4 KiB モデルへ蒸留" .-> S2
```

| 層 | 役割 | モデル・サイズ |
| --- | --- | --- |
| **Stage 1（候補生成）** | かな漢字・英日混在ラティスから上位候補を生成 | システム辞書（`d_v226_drop_web_auto` / `61,192,960 B`）+ KenLM trie 4-gram（`kenlm_200k_clean.trie.bin` / `200k`・`44.53 MiB`）+ 英単語辞書（`en_dict.bin` / `483.6 KiB`）+ OOV 限定 BIO Tagger（`bio_tagger.bin` / `54.4 KiB`） |
| **Stage 2（並び替え）** | 候補と直前文脈から最適な順序へ再ランキング | `reranker_v2.bin`（`Bi-CNN + GBDT`、87 木・69 特徴量 / **`174.4 KiB`**、不在時は `GruV1` `reranker.bin` へフォールバック） |
| **オフライン LLM** | 開発時のノイズ除去とソフトラベル生成のみ | `deepseek-flash`（配布バイナリ・実行時環境には含まれません） |

## 実測・改善スコア

LLM の判断力をオフラインで辞書と `174.4 KiB` の識別モデルへ移し替えることで、実運用速度を保ったまま精度を引き上げてきました。

| 項目 | 内容・実測値 |
| --- | --- |
| **平均レイテンシ** | 約 **`0.5 ms`**（`v2.3.0`: `0.506 ms` / `v2.3.1`: `0.511 ms`） |
| **オフライン辞書精査**（`deepseek-flash`） | **`$3.69`** で約 **2.7 万語** を精査（`1,297` 件救済・悪化 `0` 件） |
| **オフライン知識蒸留**（`deepseek-flash`） | **`$0.40`** で **`2,319` クエリ**（`9,915` 候補）を 0〜3 点ブラインド採点し、`174.4 KiB` モデルへ蒸留 |
| **`v2.3.0`**（KenLM trie 移行 + 蒸留投入） | `kwdlc_clean_all` **`+136` exact**、平均レイテンシ **`-9.3%`**（`0.558 → 0.506 ms`） |
| **`v2.3.1`**（二重罰則スコープ化） | `kwdlc_clean_all` **`+121` exact**、`stage2_test` **`194 → 199/300`** |

> `v2.5.0` でもモデル・辞書は `mokz-models-v2.3.0`（＋同梱 `reranker_v2.bin`）から据え置きのため、上記スコアのモデル構成をそのまま利用できます。

## インストール

[GitHub Releases](https://github.com/kuwafu/mokz/releases/tag/v2.5.0) から対象環境の配布物を取得します（例は `v2.5.0`）。

| 対象環境 | 配布ファイル |
| --- | --- |
| Windows 10 / 11 (x64) | `mokz-v2.5.0-windows-x64.zip` |
| Ubuntu / Debian (amd64) | `mokz_2.5.0_amd64.deb` |
| Linux 汎用 (x86_64) | `mokz-v2.5.0-x86_64.tar.gz` |
| ソースコード | `mokz-v2.5.0-source.tar.gz` |

### Windows 10 / 11 (x64)

1. ZIP を**すべて展開**し、直下の `install.bat` を実行します（UAC で「はい」）。
2. `Win + Space` で **Mokz Japanese IME** を選択します（更新前から起動中のアプリは反映のため再起動または再サインイン）。
3. アンインストールは `uninstall.bat` を実行します（ユーザーデータは保持されます）。

### Linux

- **Ubuntu / Debian（`.deb`）**: `sudo apt install ./mokz_2.5.0_amd64.deb`
- **汎用（`tar.gz`）**: `tar -xzf mokz-v2.5.0-x86_64.tar.gz && cd mokz-v2.5.0-x86_64 && sudo ./install.sh`
  - **Fcitx5**: X11 は `fcitx5 -r -d`、Wayland は再ログイン後に設定から **Mokz** を追加。
  - **IBus**: `ibus write-cache && ibus restart` 後に「日本語 → **Mokz**」を追加。
- **Arch Linux**: 同梱の [packaging/arch/PKGBUILD](packaging/arch/PKGBUILD) を使用できます（`v2.5.0` からアイコン配置にも対応）。

## 設定

設定・ユーザー辞書の変更は再インストール不要で反映されます。

- **Windows**: 通知領域の Mokz アイコン（ダブルクリック／右クリック）、スタートメニュー「Mokz 設定」、または `C:\Program Files\Mokz\mokz_settings.exe` / `mokz.exe config`（互換・初回ウィザード用の `configure.bat` / `configure.ps1` も同梱）。
- **Linux**: `mokz config`（例: `mokz config --show` / `mokz config --profile msime`）。

| OS | `config.ini` | ユーザー辞書・学習履歴の保存先（`user_dict.tsv` 等） |
| --- | --- | --- |
| Windows | `%LOCALAPPDATA%\Mokz\config.ini` | `%LOCALAPPDATA%\Mokz\` |
| Linux | `${XDG_CONFIG_HOME:-$HOME/.config}/mokz/config.ini` | `$HOME/.local/share/fcitx5/mokz/` |

## その他の実用機能

毎日の入力・移行・運用で使いやすい実用機能も、`v2.5.0` まででひと通り揃えています。

- **確定履歴・ユーザー辞書の自然な反映**：登録語や学習語を無条件に先頭へ割り込ませず、文脈スコアと合成して順位付けします。確定直後に `Ctrl+BackSpace` で取り消すとテキスト復元と同時に誤学習スコアも弱まります。
- **ユーザー辞書の D&D 取り込み・エクスポート（`v2.5.0`）**：Windows 設定画面（`mokz_settings.exe`）の「ユーザー辞書を取り込む」から専用 D&D モーダルを開き、`.txt` / `.tsv`（UTF-8 / CP932）をドラッグ＆ドロップで取り込めます。端末移行用に `mokz dict export <path>`（UTF-8 TSV）も追加しました。
- **上書き更新時のデータ保護・破損検知（`v2.5.0`）**：通常の上書き更新では `user_dict.tsv`・`history.bin`・`user_history.dat*`・`config.ini` を保持します。キャッシュ破損／非互換ヘッダ時は自動退避して警告を記録します。
- **4 カラー「藻」アイコン・バージョン統一（`v2.5.0`）**：`kelp` / `dark` / `light` / `mono` の SVG・ICO・PNG を同梱し、Windows はライト／ダークテーマ連動で切替、Linux は `hicolor` / `/usr/share/fcitx5/mokz/icons/` に配置します。`mokz --version`・設定画面・サーバー起動ログで `2.5.0` を確認できます。
- **Windows / Linux で同一コア・GUI 依存ゼロ**：Electron や Qt を使わず、Windows は軽量 TSF DLL と常駐サーバー＋別プロセス Win32 設定 UI に分離しています。
- **`config.ini` 1 枚でシンプルに制御**：キー配列プロファイル（`mozc` 既定 / `msime`）や、ユーザー辞書・自動学習の非破壊 ON/OFF を単一ファイルにまとめています。

<details>
<summary>技術詳細（mmap・スコア再計算・IPC・詳細設定）</summary>

低レイヤー実装や詳細オプションを確認したい方向けの補足です。

- **3 本立て `mmap` 構成**:
  - `dict.bin`: 不変 RO `mmap`（`d_v226_drop_web_auto` / `61,192,960 B`）
  - `user_dict.g*.bin`（`MKZUDIC1`）: 世代ファイル方式の差し替え式 RO `mmap`（Windows のファイルロックを回避しつつホットリロード、ヘッダ・テーブル境界・CRC32C 検証付き）。Stage 1 の同一開始位置あたり接頭辞マッチ上限は `64`（`v2.5.0` で `16` → `64` へ拡張）。
  - `history.bin`（`MKZHIST1`）: 128 B 固定長ハッシュ（既定 16,384 スロット / 約 2 MiB）RW `mmap`（`seqlock` によるロックフリー読取・破損ヘッダ退避復旧・GC/リサイズ・既存 `.dat`/`.decay` からの非破壊シード対応）。`v2.5.0` で未使用 `bigramHistory_` / `type == 2` 書出を廃止し、既存 `user_history.dat` 内の `type == 2` レコードは読込時にスキップして互換維持。
- **モデル内訳（`mokz-models-v2.3.0` + 同梱 v2 アセット）**:
  - `dict.bin`: `61,192,960 B` / `kenlm.binary`: `46,689,350 B`（`44.53 MiB`、query-only KenLM を既定 `ON` で静的リンク） / `reranker.bin`（フォールバック用 `GruV1`）: `513,088 B`
  - `en_dict.bin`: `495,168 B`（`483.6 KiB`）/ `bio_tagger.bin`: `55,744 B`（`54.4 KiB`）/ `reranker_v2.bin`: `178,560 B`（`174.4 KiB`、87 木・69 特徴量）
  - 旧パイプライン図: [docs/pipeline.svg](docs/pipeline.svg)
- **統一スコア再計算と負フィードバック**:
  - Stage 1 はユーザー辞書の Recall 確保のみに留め、強制先頭差し込みを廃止。Stage 2 後段の統一対数オッズ再計算フック `S = S_base + Δ_user + Δ_hist` に一本化しています（`CnnGbdtV2` / `GruV1` 共通、`S1F_HISTORY_*` 二値特徴量は二重計上防止のため `0.0f` 固定）。
  - 確定直後の `Ctrl+BackSpace`（`undoLastCommit()`）から `recordUndo()` を呼び出し、`history.bin` と `DecayHistory` 双方を減衰させます。
- **詳細トグル（`config.ini` / `mokz config` / 各設定 UI）**:
  - 親トグル `user_dict` / `learning` 配下に `user_dict_rescore` / `learning_rescore`（既定 `true`）を備え、再算出のみ個別に無効化できます（例: `mokz config --user-dict-rescore off` / `mokz config --learning-rescore off`。`mokz_settings.exe`・`configure.ps1`・`fcitx5-configtool` からも変更可能、親が `false` の場合は全遮断。`user_dict_rescore = false` でも Stage 1 候補注入は維持されます）。
- **Windows プロセス分離・IPC**:
  - `mokz_tsf_x64.dll` / `mokz_tsf_x86.dll` と `mokz_server.exe` を Named Pipe IPC v4 で分離。サーバー自動起動はタスクスケジューラ（`\MokzServer`、`RunLevel=Limited`、`MultipleInstances=Parallel`）を既定とし、制限環境での登録失敗時のみ `HKLM\...\Run\MokzServer` へフォールバック。
- **ベンチマーク基準（補足）**:
  - `kwdlc_clean_all`（15,795 文・空履歴／空ユーザー辞書）、`stage2_test`（300 文）。
  - 現行 `v2.5.0` の `mokz_models` 変更はなし（`mokz-models-v2.3.0` 据え置き）。

</details>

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
