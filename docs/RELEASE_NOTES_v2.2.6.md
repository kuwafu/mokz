> **非正本（履歴・アーカイブ）**: 現行仕様は [docs/SPEC.md](SPEC.md) を参照してください。

# Mokz v2.2.6 Release Notes

## 概要

`v2.2.6` は、辞書精査（`audit_v3` Tier 1a / Tier 1b、Pass 1〜3）を反映した新 `dict.bin`（`NEW_DICT` 構成）向けのパッチリリースです。`reranker_v2.bin`・`kenlm.binary`・`en_dict.bin`・`bio_tagger.bin` は現行から据え置きです。

## 主な変更点

- **辞書精査（Tier 1a / Tier 1b, Pass 1〜3）の反映**
  - DeepSeek-Flash（`thinking=enabled, reasoning_effort=low`、`relaxed_pos` プロンプトでの再審査含む）により Tier 1a 11,675 件・Tier 1b 15,283 件を精査。
  - Tier 1a: `KEEP` 10,904（目視救済 4 件: `レプリカ 元妻の復讐`, `ヲタクに恋は難しい`, `警視庁臨海署安積班`, `いじはじ` を含む）/ `DEMOTE`（`+3000`）66 / `DROP` 705。
  - Tier 1b: 厳密 `(yomi, surface, lid)` 一致で適用（ペア: `KEEP` 12,911 / `DEMOTE` 87 / `DROP` 2,285、行: `KEEP` 14,602 / `DEMOTE` 87 / `DROP` 2,494）。
  - 複合語連濁 **`どけい → 時計`**（`row_id=1038573`, `lid=1851` 名詞/一般）を手動救済し、`kwdlc_clean_all`（15,795 文）で **悪化 0 件** を確認。
  - 合計: 元行 1,605,223 → `DROP` 3,198 行除外 / `DEMOTE`（`+3000`）153 行 / 出力 1,602,025 行（1,007,984 ユニーク読み）。
- **モデル構成・チェックサム**
  - `dict.bin`: **`61,360,704 B`**（旧 `61,419,008 B` 比 `-58,304 B`）
  - SHA-256: `f0a51e310917dd427385b02d247f2591fe39b2b2e56ad3caa0653af3e73d105f`
  - `reranker_v2.bin`・`kenlm.binary`・`en_dict.bin`・`bio_tagger.bin` は据え置き（アブレーション検証で `NEW_DICT` が新候補再学習のパターン A / パターン B を `kwdlc_clean_all`・`stage2_test` で上回ったため）。
  - なお、GitHub Actions の `Release` ワークフローが参照するベースモデルアーカイブは不変の `v1.0.1`（`b29fc095...`）のままです。新 `dict.bin` は `fedora-dev` 本番パス（`~/hp-ime/models/dict.bin` → `/usr/share/fcitx5/mokz/dict.bin`）に反映済みです。

## クリーンベンチ比較（`eval_reranker_ablation`、同一 `kenlm.binary` + 据え置き `reranker_v2.bin`）

- **`kwdlc_clean_all` (n=15,795)**
  - Top-1 完全: `35.66%` (5,633) → **`35.78%` (5,652)**（`+19`）
  - Top-1 正規化: `40.47%` (6,392) → **`40.61%` (6,414)**（`+22`）
  - Top-5 正規化: `46.57%` (7,356) → **`46.70%` (7,377)**（`+21`）
  - MRR: `0.3873` → **`0.3885`**
  - 文字正解率: `90.80%` → **`90.82%`**
  - Stage 1 単独差分（`bench_stage1_kenlm_trie`）: `top1_norm +18 / -0`（**悪化 0 件**、`ブランド時計` / `訳あり楽譜販売` / `通過時に` / `これまで通り` / `美肌や美髪` / `新しい家` / `とても細かった` を確認）。
- **`stage2_test` (n=300)**
  - Top-1 完全: `86.33%` (259) → **`86.67%` (260)**
  - Top-1 正規化: `87.00%` (261) → **`87.33%` (262)**
  - MRR: `0.8767` → **`0.8800`**
  - 文字正解率: `97.24%` → **`97.46%`**
- **`golden_8` (n=8)**: `100.00%` (8/8) 維持。
- **`meme_15` (n=15)**: Top-1 完全 `73.33%` (11) / 正規化 `80.00%` (12) / 文字正解率 `92.89%` 維持。
- **`kwdlc_short_200` (n=200)**: Top-5 正規化 `83.50%` (167) → `84.00%` (168)、MRR `0.7170` → `0.7186`。

## 更新時の注意点

- `dict.bin` をアトミック置換した場合、**`fcitx5-remote -r` は設定リロードのみで、プロセス内の既存 `mmap` を再オープンしません**（旧 `(deleted)` inode を保持したままになります）。
- KDE Plasma Wayland 等（`kwin_wayland` 配下で `fcitx5` が起動する環境）では、**システム設定 → 仮想キーボードでの Fcitx5 切替・再起動、または再ログイン** を行って新 `dict.bin` を確実に反映してください。

## 補足（今後の `v2.3.0` 向け保持資産）

- Phase 4 検証済みの `kenlm_200k_clean.trie.bin`（`~/hp-ime/data/phase4_prep/`）およびオフライン LLM 蒸留ソフトラベル `distill_hard_train.jsonl`（2,319 クエリ / 9,915 候補、`~/hp-ime/data/audit_v3/phase2_reranker_v226/`）は、今後の Stage 1 刷新・クエリ拡張に伴うリランカー再学習資産として保持しています（リポジトリには未コミット）。
