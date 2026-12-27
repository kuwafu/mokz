# Mokz リポジトリ共通エージェント規約

調査・設計・実装に着手する前に、まず以下の正本リファレンスを参照すること。

- **全体仕様・アーキテクチャ・不変条件**: `docs/SPEC.md`（行番号ではなく `パス::シンボル名` で参照）
- **Fcitx5 ヘッダ照合規約**: `CONVENTIONS.md`（ヘッダ名は必ず実ファイルと照合する。現行 Fcitx5 実装の正本は `docs/SPEC.md` と `frontends/fcitx5/mokz_addon.cpp`）

## 検証限界とクロス OS 原則

1. **OS・環境別の確認限界を明示する**
   - 現在の OS / サンドボックスでコンパイル・実行・実機確認できない他 OS 仕様（Linux での Windows TSF / Explorer / スリープ復帰 / AppContainer）やローカル未配置の実モデル（`dict.bin`, `kenlm.binary`, `reranker.bin`）依存挙動は推測せず、必ず「この環境では確認不可」と明記する。
2. **クロスプラットフォーム再現性を事前検討する**
   - コアや UI 挙動を変更するときは、対象外のフロントエンド（Windows TSF / Linux Fcitx5 / Linux IBus）でも同等挙動が再現可能か、片方だけ壊れないか、OS 固有制約で差分が出ないかを必ず検討・報告する。
3. **ドキュメント・README との整合を確認する**
   - コード・仕様・挙動・バージョン・モデル構成を変更したら、メインの `README.md`、`docs/SPEC.md`、`docs/pipeline.svg`、GitHub About 欄との食い違いがないか確認する。
4. **GitHub メタ情報の命名を統一する**
   - Release タグは `vX.Y.Z`（プレリリースのみ `-rc.N` 等）、Issue ラベルは既存定義を基準に統一（角括弧接頭辞を増やさない）、Topics は小文字 kebab-case で維持する。
5. **完了条件（Issue クローズ制限）**
   - Linux の `ctest` 通過や CI 緑だけで Windows 固有・スリープ復帰・実モデル依存の Issue を完了扱いにしない。必ず実機再現コマンドとログ確認を完了条件とする。

## ローカル検証コマンド

- Linux ビルド＆テスト（`fedora-dev`、全 25 スイート・新規警告ゼロ）:
  - `cmake --build build -j && ctest --test-dir build --output-on-failure`
- CLI バージョン・PKGBUILD 構文確認:
  - `./build/cli/mokz --version`
  - `bash -n packaging/arch/PKGBUILD`
- Windows 専用コード / `.rc` / `.ps1`・他ディストロ検証:
  - 作業ブランチで `gh workflow run ci.yml --ref <branch>` を実行し、最終動作は Windows 実機で確認する（`.ps1` は UTF-8 BOM + LF 維持）。

## 変更・公開の境界

- 明示指示がない限り、`commit` / `push` / タグ打ち / GitHub Release 公開 / GitHub メタ情報変更は行わない。
- `debug/line-tsf-trace` 等の保留ブランチには触れない。
