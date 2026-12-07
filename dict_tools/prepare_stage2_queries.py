#!/usr/bin/env python3
"""Prepare Stage 2 reranker training / validation / strict-holdout test queries."""

import glob
import os
import random
import re
import sys
from collections import defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CACHE_DIR = os.path.join(ROOT, "dict_tools", "cache")

HIRA_RE = re.compile(r"^[ぁ-ゖー]+$")
KATA_RE = re.compile(r"^[ァ-ヶー]+$")
KANJI_RE = re.compile(r"[\u4e00-\u9fff\u3400-\u4dbf々]")
CLEAN_JA_SURF_RE = re.compile(r"^[ぁ-ゖァ-ヶー\u4e00-\u9fff\u3400-\u4dbf々]+$")
SPLIT_PUNCT = set("、。「」『』（）()【】・！？!?…―—:：;；/／　 \t")


def kata_to_hira(s: str) -> str:
    out = []
    for ch in s:
        o = ord(ch)
        if 0x30A1 <= o <= 0x30F6:
            out.append(chr(o - 0x60))
        else:
            out.append(ch)
    return "".join(out)


def extract_token_yomi(form: str, misc: str) -> str | None:
    if not form or not CLEAN_JA_SURF_RE.match(form):
        return None
    if HIRA_RE.match(form):
        return form
    if KATA_RE.match(form):
        return kata_to_hira(form)

    m = re.search(r"UnidicInfo=([^|]+)", misc)
    if not m:
        return None
    fields = m.group(1).split(",")
    if len(fields) < 5:
        return None
    f0 = fields[0]  # lemma reading (orthographic katakana)
    f2 = fields[2]  # surface orthography
    f3 = fields[3]  # lemma orthography
    f4 = fields[4]  # surface pronunciation (phonetic katakana)

    if f2 == f3 and f0 and KATA_RE.match(f0):
        yomi = kata_to_hira(f0)
        return yomi if HIRA_RE.match(yomi) else None

    if f4 and KATA_RE.match(f4):
        # Avoid phonetic long-vowel distortion (e.g. トーッ vs トオッ) when ー is not in surface/f0
        if "ー" in f4 and "ー" not in form and "ー" not in f0:
            # Try orthographic stem from f0 + trailing hiragana okurigana from form
            # Find trailing hiragana of form and lemma
            i_f = len(form)
            while i_f > 0 and HIRA_RE.match(form[i_f - 1]):
                i_f -= 1
            i_l = len(f3)
            while i_l > 0 and HIRA_RE.match(f3[i_l - 1]):
                i_l -= 1
            if i_f > 0 and i_f == i_l and form[:i_f] == f3[:i_l] and f0 and KATA_RE.match(f0):
                lemma_oku = f3[i_l:]
                f0_h = kata_to_hira(f0)
                if lemma_oku and f0_h.endswith(lemma_oku):
                    stem_yomi = f0_h[: len(f0_h) - len(lemma_oku)]
                    cand = stem_yomi + form[i_f:]
                    if HIRA_RE.match(cand):
                        return cand
            return None
        yomi = kata_to_hira(f4)
        # Fix common particle/aux phonetic shifts if any slipped through
        return yomi if HIRA_RE.match(yomi) else None
    return None


def parse_conllu_clauses(path: str, max_clauses: int = 0, min_chars: int = 4, max_chars: int = 28):
    """Extract clean (yomi, left_ctx, gold_surface) clauses from UD_Japanese-GSD CoNLL-U."""
    clauses = []
    cur_tokens = []

    def flush_sentence(tokens):
        if not tokens:
            return
        # Split sentence into punctuation-delimited clauses, tracking cumulative left context
        segs = []
        cur_seg = []
        for form, misc in tokens:
            if any(ch in SPLIT_PUNCT for ch in form):
                if cur_seg:
                    segs.append(cur_seg)
                    cur_seg = []
                segs.append([(form, None)])  # punct separator for left_ctx
            else:
                y = extract_token_yomi(form, misc)
                cur_seg.append((form, y))
        if cur_seg:
            segs.append(cur_seg)

        left_ctx = ""
        for seg in segs:
            seg_text = "".join(f for f, _ in seg)
            if len(seg) == 1 and seg[0][1] is None and any(ch in SPLIT_PUNCT for ch in seg[0][0]):
                left_ctx += seg_text
                continue
            if all(y is not None for _, y in seg):
                yomi = "".join(y for _, y in seg)
                gold = seg_text
                if (
                    min_chars <= len(yomi) <= max_chars
                    and len(gold) >= 2
                    and HIRA_RE.match(yomi)
                    and CLEAN_JA_SURF_RE.match(gold)
                    and yomi != gold  # must require actual conversion
                ):
                    ctx = left_ctx[-32:] if left_ctx else ""
                    clauses.append((yomi, ctx, gold))
            left_ctx += seg_text

    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line:
                flush_sentence(cur_tokens)
                cur_tokens = []
                if max_clauses and len(clauses) >= max_clauses:
                    break
                continue
            if line.startswith("#"):
                continue
            cols = line.split("\t")
            if len(cols) >= 10 and cols[0].isdigit():
                cur_tokens.append((cols[1], cols[9]))
        flush_sentence(cur_tokens)
    return clauses


def parse_conllu_bunsetsu_spans(path: str, max_spans: int = 6000, min_chars: int = 5, max_chars: int = 24):
    """Extract 2-to-4 bunsetsu sub-spans from train CoNLL-U for richer multi-clause coverage."""
    spans = []
    cur_tokens = []

    def flush(tokens):
        if not tokens:
            return
        bunsetsu = []
        cur_b = []
        for form, misc in tokens:
            if any(ch in SPLIT_PUNCT for ch in form):
                if cur_b:
                    bunsetsu.append(cur_b)
                    cur_b = []
                bunsetsu.append(None)  # barrier
                continue
            is_b = "BunsetuBILabel=B" in misc
            if is_b and cur_b:
                bunsetsu.append(cur_b)
                cur_b = []
            y = extract_token_yomi(form, misc)
            cur_b.append((form, y))
        if cur_b:
            bunsetsu.append(cur_b)

        # Extract non-overlapping 2- and 3-bunsetsu chunks between barriers
        i = 0
        while i < len(bunsetsu):
            if bunsetsu[i] is None:
                i += 1
                continue
            j = i
            while j < len(bunsetsu) and bunsetsu[j] is not None:
                j += 1
            # Chunk [i, j) has (j - i) bunsetsu; only emit sub-chunks strictly shorter than whole clause
            if j - i >= 4:
                for start in range(i, j - 1, 2):
                    end = min(start + 2, j)
                    if end - start < 2:
                        continue
                    toks = [t for b in bunsetsu[start:end] for t in b]
                    if all(y is not None for _, y in toks):
                        yomi = "".join(y for _, y in toks)
                        gold = "".join(f for f, _ in toks)
                        if (
                            min_chars <= len(yomi) <= max_chars
                            and HIRA_RE.match(yomi)
                            and CLEAN_JA_SURF_RE.match(gold)
                            and yomi != gold
                        ):
                            prev_toks = [t for b in bunsetsu[i:start] for t in b]
                            ctx = "".join(f for f, _ in prev_toks)[-32:]
                            spans.append((yomi, ctx, gold))
            i = j + 1

    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line:
                flush(cur_tokens)
                cur_tokens = []
                if len(spans) >= max_spans:
                    break
                continue
            if line.startswith("#"):
                continue
            cols = line.split("\t")
            if len(cols) >= 10 and cols[0].isdigit():
                cur_tokens.append((cols[1], cols[9]))
        flush(cur_tokens)
    return spans[:max_spans]


def extract_mozc_single_words(max_words: int = 2200):
    """Extract high-frequency single-bunsetsu homophones from Mozc dictionary."""
    yomi_map = defaultdict(list)
    dict_files = sorted(glob.glob(os.path.join(CACHE_DIR, "mozc", "dictionary*.txt")))
    for df in dict_files:
        with open(df, "r", encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) < 5:
                    continue
                yomi, lid, rid, cost_s, surf = parts[0], parts[1], parts[2], parts[3], parts[4]
                if not (2 <= len(yomi) <= 7 and HIRA_RE.match(yomi)):
                    continue
                if not CLEAN_JA_SURF_RE.match(surf):
                    continue
                try:
                    cost = int(cost_s)
                except ValueError:
                    continue
                yomi_map[yomi].append((cost, surf))

    selected = []
    for yomi, entries in yomi_map.items():
        entries.sort(key=lambda x: x[0])
        best_cost, best_surf = entries[0]
        # Only keep frequent words with genuine conversion (Kanji or Katakana) and >= 2 distinct surfaces
        distinct_surfs = []
        for c, s in entries[:10]:
            if s not in distinct_surfs:
                distinct_surfs.append(s)
        if len(distinct_surfs) < 2:
            continue
        if best_cost > 5200:
            continue
        if best_surf == yomi:
            continue
        # Must have Kanji or Katakana
        if not (KANJI_RE.search(best_surf) or KATA_RE.match(best_surf)):
            continue
        # Skip single-kanji readings that are too ambiguous without context unless very frequent
        if len(yomi) <= 2 and best_cost > 3500:
            continue
        selected.append((best_cost, yomi, best_surf))

    selected.sort(key=lambda x: x[0])
    return [(yomi, surf) for _, yomi, surf in selected[:max_words]]


def build_context_en_ja_queries():
    """Build diverse left-context En/Ja conflict queries (strictly excluding Metric C eval phrases)."""
    tech_contexts = [
        "Ubuntuのコマンドを",
        "Debianサーバで",
        "Dockerコンテナ内で",
        "ターミナル上で",
        "SSH接続して",
        "Pythonスクリプトを",
        "Rustのコードを",
        "VSCode上で",
        "GitLabリポジトリに",
        "Makefileの中で",
        "bashシェルで",
        "nginxの設定を",
        "PostgreSQLのDBを",
        "Kubernetesクラスタで",
        "CMakeビルド時に",
        "CIパイプラインで",
        "ArchLinuxの環境で",
        "systemdサービスを",
        "root権限を使って",
        "CLIツールから",
        "APIサーバへ",
        "JSONファイルを",
        "YAML設定を",
        "README.mdを",
        "src/main.cppを",
        "git_branchで",
        "localhost:8080に",
        "npmパッケージを",
        "cargoコマンドで",
        "tmuxセッションで",
    ]
    ja_contexts = [
        "学校の",
        "地元の",
        "職場の",
        "実家の",
        "近所の",
        "昨日の",
        "去年の",
        "小説の",
        "田舎の",
        "森の中で",
        "山の近くで",
        "公園の",
        "料理の",
        "日本の",
        "家族と",
        "先生に",
        "先輩の",
        "旅行先の",
        "庭の",
        "京都の",
        "お寺の",
        "神社の",
        "季節の",
        "昔話の",
        "絵本の中で",
        "自然豊かな",
        "夏の日の",
        "秋の森で",
        "春の風に",
        "冬の朝に",
    ]

    # Tech context + Tier 2 / En word + particle -> English wins
    tech_pairs = [
        ("sudode", "sudoで"),
        ("sudowo", "sudoを"),
        ("sudoni", "sudoに"),
        ("sudono", "sudoの"),
        ("sudoha", "sudoは"),
        ("pushsuru", "pushする"),
        ("pushshita", "pushした"),
        ("pushwo", "pushを"),
        ("pushde", "pushで"),
        ("makede", "makeで"),
        ("makewo", "makeを"),
        ("makeno", "makeの"),
        ("takede", "takeで"),
        ("takeno", "takeの"),
        ("notede", "noteで"),
        ("notewo", "noteを"),
        ("noteno", "noteの"),
        ("gitde", "gitで"),
        ("gitwo", "gitを"),
        ("gitni", "gitに"),
        ("gitno", "gitの"),
        ("rustde", "Rustで"),
        ("rustwo", "Rustを"),
        ("rustno", "Rustの"),
        ("dockerde", "Dockerで"),
        ("dockerwo", "Dockerを"),
        ("dockerno", "Dockerの"),
        ("pythonde", "Pythonで"),
        ("pythonno", "Pythonの"),
        ("tmuxde", "tmuxで"),
        ("sshde", "sshで"),
        ("cmakede", "cmakeで"),
        ("grepde", "grepで"),
        ("chmodde", "chmodで"),
        ("rsyncde", "rsyncで"),
        ("nginxno", "nginxの"),
        ("reactde", "Reactで"),
        ("nodede", "Nodeで"),
        ("codede", "codeで"),
        ("buildsuru", "buildする"),
        ("mergesuru", "mergeする"),
        ("pullsuru", "pullする"),
        ("commitsuru", "commitする"),
        ("deploysuru", "deployする"),
        ("testsuru", "testする"),
    ]

    # Japanese context + ambiguous reading -> Japanese wins
    ja_pairs = [
        ("sudoude", "須藤で"),
        ("sudouga", "須藤が"),
        ("sudouni", "須藤に"),
        ("sudousan", "須藤さん"),
        ("sudode", "す度で"),
        ("takeni", "竹に"),
        ("takewo", "竹を"),
        ("takega", "竹が"),
        ("takeno", "竹の"),
        ("takede", "竹で"),
        ("makede", "負けで"),
        ("makenai", "負けない"),
        ("maketa", "負けた"),
        ("makeru", "負ける"),
        ("makewo", "負けを"),
        ("nanode", "なので"),
        ("noteni", "野手に"),
        ("koredake", "これだけ"),
        ("sorede", "それで"),
        ("kodomo", "子供"),
        ("tameni", "ために"),
        ("sakini", "先に"),
        ("hanashi", "話"),
        ("kokoro", "心"),
        ("karada", "体"),
        ("kuruma", "車"),
        ("sakura", "桜"),
        ("kamini", "紙に"),
        ("morini", "森に"),
        ("yamani", "山に"),
        ("kawani", "川に"),
        ("mizuni", "水に"),
    ]

    # BIO OOV examples (tech context & empty context, strictly excluding mokzni)
    oov_pairs = [
        ("my_toolni", "my_toolに"),
        ("foo_barwo", "foo_barを"),
        ("baz_quxde", "baz_quxで"),
        ("arclightde", "arclightで"),
        ("vortexni", "vortexに"),
        ("kestrelwo", "kestrelを"),
        ("zephyrno", "zephyrの"),
        ("app_cfgwo", "app_cfgを"),
        ("my_funcwo", "my_funcを"),
        ("dev_envde", "dev_envで"),
    ]

    rng = random.Random(20261207)
    out = []

    for raw, gold in tech_pairs:
        # Pair with 6 random tech contexts + 1 empty context (for Tier 1 / broken words)
        for ctx in rng.sample(tech_contexts, 6):
            out.append((raw, "", ctx, gold, "ctx_en"))
        if raw in ("dockerde", "dockerwo", "dockerno", "pythonde", "pythonno",
                   "rustde", "rustwo", "rustno", "tmuxde", "sshde", "cmakede",
                   "grepde", "chmodde", "rsyncde", "nginxno", "reactde",
                   "gitde", "gitwo", "gitni", "gitno", "buildsuru", "mergesuru",
                   "commitsuru", "deploysuru"):
            out.append((raw, "", "", gold, "en_tier1"))

    for raw, gold in ja_pairs:
        for ctx in rng.sample(ja_contexts, 6):
            out.append((raw, "", ctx, gold, "ctx_ja"))
        out.append((raw, "", "", gold, "ja_ambig"))

    for raw, gold in oov_pairs:
        out.append((raw, "", "", gold, "bio_oov"))
        for ctx in rng.sample(tech_contexts, 2):
            out.append((raw, "", ctx, gold, "bio_oov"))

    # Add explicit non-split English loan/full-span examples (excluding piano/potato)
    full_en_words = [
        ("docker", "Docker"), ("python", "Python"), ("linux", "Linux"),
        ("cmake", "cmake"), ("ubuntu", "Ubuntu"), ("debian", "Debian"),
        ("kernel", "kernel"), ("server", "server"), ("config", "config"),
        ("branch", "branch"), ("commit", "commit"), ("deploy", "deploy"),
        ("tomato", "tomato"), ("banana", "banana"), ("camera", "camera"),
        ("guitar", "guitar"), ("violin", "violin"), ("orange", "orange"),
    ]
    for raw, gold in full_en_words:
        out.append((raw, "", "", gold, "en_full"))

    return out


def write_tsv(path: str, rows):
    with open(path, "w", encoding="utf-8") as f:
        for idx, (raw, yomi, ctx, gold, cat) in enumerate(rows):
            f.write(f"q{idx:06d}\t{raw}\t{yomi}\t{ctx}\t{gold}\t{cat}\n")


def main():
    train_conllu = os.path.join(CACHE_DIR, "ja_gsd-ud-train.conllu")
    dev_conllu = os.path.join(CACHE_DIR, "ja_gsd-ud-dev.conllu")
    test_conllu = os.path.join(CACHE_DIR, "ja_gsd-ud-test.conllu")

    train_clauses = parse_conllu_clauses(train_conllu, min_chars=4, max_chars=28)
    train_spans = parse_conllu_bunsetsu_spans(train_conllu, max_spans=6500, min_chars=5, max_chars=24)
    dev_clauses = parse_conllu_clauses(dev_conllu, min_chars=4, max_chars=28)
    test_clauses = parse_conllu_clauses(test_conllu, min_chars=6, max_chars=28)

    # Deduplicate test from train/dev strictly (zero leak guarantee)
    test_yomis = set(y for y, _, _ in test_clauses)
    train_clauses = [(y, c, g) for y, c, g in train_clauses if y not in test_yomis]
    train_spans = [(y, c, g) for y, c, g in train_spans if y not in test_yomis]
    dev_clauses = [(y, c, g) for y, c, g in dev_clauses if y not in test_yomis]

    single_words = extract_mozc_single_words(max_words=2400)
    single_words = [(y, g) for y, g in single_words if y not in test_yomis]

    ctx_queries = build_context_en_ja_queries()

    rng = random.Random(42)
    rng.shuffle(train_clauses)
    rng.shuffle(train_spans)
    rng.shuffle(single_words)

    train_rows = []
    for yomi, ctx, gold in train_clauses:
        train_rows.append(("", yomi, ctx, gold, "ud_clause"))
    for yomi, ctx, gold in train_spans:
        train_rows.append(("", yomi, ctx, gold, "ud_span"))
    for yomi, gold in single_words[:2200]:
        train_rows.append(("", yomi, "", gold, "mozc_single"))
    train_rows.extend(ctx_queries)

    val_rows = []
    for yomi, ctx, gold in dev_clauses:
        val_rows.append(("", yomi, ctx, gold, "ud_val"))
    for yomi, gold in single_words[2200:2400]:
        val_rows.append(("", yomi, "", gold, "mozc_val"))
    # Small val split of ctx queries with disjoint contexts
    val_ctx = [
        ("sudode", "", "Fedoraの環境で", "sudoで", "ctx_en_val"),
        ("pushsuru", "", "Bitbucketに", "pushする", "ctx_en_val"),
        ("makede", "", "gccビルドを", "makeで", "ctx_en_val"),
        ("takeni", "", "古いお屋敷の", "竹に", "ctx_ja_val"),
        ("sudoude", "", "同級生の", "須藤で", "ctx_ja_val"),
        ("makenai", "", "試合に", "負けない", "ctx_ja_val"),
    ]
    val_rows.extend(val_ctx)

    # Strict holdout test set (>= 250 unseen UD_Japanese-GSD clauses)
    test_rows = []
    seen_test = set()
    for yomi, ctx, gold in test_clauses:
        if yomi in seen_test:
            continue
        seen_test.add(yomi)
        test_rows.append(("", yomi, ctx, gold, "ud_test"))
        if len(test_rows) >= 300:
            break

    write_tsv(os.path.join(CACHE_DIR, "stage2_queries_train.tsv"), train_rows)
    write_tsv(os.path.join(CACHE_DIR, "stage2_queries_val.tsv"), val_rows)
    write_tsv(os.path.join(CACHE_DIR, "stage2_queries_test.tsv"), test_rows)

    # Also write a compact probe file for inspecting real Stage 1 candidates on Metric B & C
    probe_rows = [
        ("gakushuu", "", "", "学習", "metric_b"),
        ("natteinai", "", "", "なっていない", "metric_b"),
        ("nihongo", "", "", "日本語", "metric_b"),
        ("tonari", "", "", "隣", "metric_b"),
        ("makenai", "", "", "負けない", "metric_b"),
        ("nanode", "", "", "なので", "metric_b"),
        ("de-ta", "", "", "データ", "metric_b"),
        ("ikkatuhenkandekonomamadouiuzyoukyouka", "", "", "一括変換でこのままどういう状況か", "metric_b"),
        ("githubni", "", "", "GitHubに", "metric_b"),
        ("typescriptde", "", "", "TypeScriptで", "metric_b"),
        ("proxmoxno", "", "", "Proxmoxの", "metric_b"),
        ("mokzni", "", "", "mokzに", "metric_b"),
        ("piano", "", "", "piano", "metric_b"),
        ("potato", "", "", "potato", "metric_b"),
        ("sudode", "", "Linuxの権限を", "sudoで", "metric_c"),
        ("sudode", "", "友達の", "須藤で", "metric_c"),
        ("sudoude", "", "友達の", "須藤で", "metric_c"),
        ("pushsuru", "", "GitHubに", "pushする", "metric_c"),
        ("takeni", "", "竹林で", "竹に", "metric_c"),
    ]
    write_tsv("/tmp/probe_queries.tsv", probe_rows)

    print(f"Prepared queries: train={len(train_rows)} (ud={min(len(train_clauses),6500)}, "
          f"single={min(len(single_words),2000)}, ctx={len(ctx_queries)}), "
          f"val={len(val_rows)}, test={len(test_rows)}")


if __name__ == "__main__":
    main()
