#!/usr/bin/env python3
"""
Stage 2 Verification Suite for en_dict.bin & en_dict_curated.tsv.

Verifies:
  1. Binary header, 64B alignment, and MARISA-Trie integrity.
  2. Zero forbidden words (0 lowercase-allowed <=2 char entries; to/no/ni/de/go/si/se/ki/tu/ik/rie never fire).
  3. Collision isolation (nat, make, take, note, sudo, nano, node, code never in Tier 1).
  4. Positive match & truecase restoration (githubni, typescriptde, proxmoxno, sudode, piano/potato, NAT/nat).
  5. Japanese romaji false-positive benchmark:
     - 8 real failure cases (target: 0 Tier 1 false positives)
     - >= 1,000 pure Japanese romaji sentences from tests + Mozc corpus (target: < 0.5% Tier 1 false-positive rate)
     - Prints top-20 false-hit words (both Tier 1 and Tier 2 diagnostics).
"""

from __future__ import annotations

import argparse
import collections
import random
import re
import struct
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
from marisa_bridge import MarisaTrie  # noqa: E402

MAGIC = b"MOKZENDC"
FORMAT_VERSION = 1
ENTRY_STRIDE = 8
CANONICAL_SAME_AS_KEY = 0xFFFFFFFF

TIER1_SAFE_EN = 1
TIER2_AMBIGUOUS_EN = 2

FLAG_CASE_SENSITIVE_ONLY = 0x01
FLAG_ALLOW_SUFFIX_PARTICLE = 0x02
FLAG_HAS_UPPERCASE_CANONICAL = 0x04
FLAG_CLI_OR_TECH_TERM = 0x08


@dataclass(frozen=True)
class EnDictMatch:
    key: str
    canonical: str
    length: int
    tier: int
    flags: int
    base_cost: int


class EnDictReader:
    """Zero-copy-style binary reader matching docs/en_dict_format.yaml."""

    def __init__(self, bin_path: Path) -> None:
        self.data = bin_path.read_bytes()
        if len(self.data) < 64:
            raise ValueError(f"en_dict.bin too small: {len(self.data)} bytes")

        (
            magic,
            version,
            entry_count,
            marisa_offset,
            marisa_size,
            entry_stride,
            entry_table_offset,
            string_pool_offset,
            string_pool_size,
            tier1_count,
            tier2_count,
            reserved,
        ) = struct.unpack_from("<8sIIQIIQQIIII", self.data, 0)

        assert magic == MAGIC, f"Bad magic: {magic!r}"
        assert version == FORMAT_VERSION, f"Bad version: {version}"
        assert entry_stride == ENTRY_STRIDE, f"Bad stride: {entry_stride}"
        assert marisa_offset % 64 == 0, f"marisa_offset not 64B aligned: {marisa_offset}"
        assert entry_table_offset % 64 == 0, f"entry_table_offset not 64B aligned: {entry_table_offset}"
        assert string_pool_offset % 64 == 0, f"string_pool_offset not 64B aligned: {string_pool_offset}"
        assert tier1_count + tier2_count == entry_count, "Tier counts do not sum to entry_count"

        self.entry_count = entry_count
        self.tier1_count = tier1_count
        self.tier2_count = tier2_count
        self.entry_table_offset = entry_table_offset
        self.string_pool_offset = string_pool_offset
        self.string_pool_size = string_pool_size

        marisa_blob = self.data[marisa_offset : marisa_offset + marisa_size]
        self.trie = MarisaTrie(marisa_blob)
        assert self.trie.num_keys == entry_count, (
            f"MARISA num_keys ({self.trie.num_keys}) != header entry_count ({entry_count})"
        )

    def _decode_entry(self, key_id: int, matched_lower: str) -> EnDictMatch:
        off = self.entry_table_offset + key_id * ENTRY_STRIDE
        canon_off, tier, flags, base_cost = struct.unpack_from("<IBBh", self.data, off)
        if canon_off == CANONICAL_SAME_AS_KEY:
            canonical = matched_lower
        else:
            start = self.string_pool_offset + canon_off
            end = self.data.index(0, start)
            canonical = self.data[start:end].decode("utf-8")
        return EnDictMatch(
            key=matched_lower,
            canonical=canonical,
            length=len(matched_lower),
            tier=tier,
            flags=flags,
            base_cost=base_cost,
        )

    def common_prefix_search(self, raw_query: str) -> List[EnDictMatch]:
        """Perform prefix search respecting CASE_SENSITIVE_ONLY flag."""
        lower_query = raw_query.lower()
        hits = self.trie.common_prefix_search(lower_query)
        out: List[EnDictMatch] = []
        for kid, length in hits:
            raw_slice = raw_query[:length]
            m = self._decode_entry(kid, lower_query[:length])
            if (m.flags & FLAG_CASE_SENSITIVE_ONLY) != 0:
                # Must contain at least one uppercase letter in raw input slice
                if not any("A" <= c <= "Z" for c in raw_slice):
                    continue
            out.append(m)
        return out

    def lookup(self, raw_query: str) -> Optional[EnDictMatch]:
        lower_query = raw_query.lower()
        kid = self.trie.lookup(lower_query)
        if kid is None:
            return None
        m = self._decode_entry(kid, lower_query)
        if (m.flags & FLAG_CASE_SENSITIVE_ONLY) != 0:
            if not any("A" <= c <= "Z" for c in raw_query):
                return None
        return m


# ---------------------------------------------------------------------------
# Hiragana -> Romaji converter for generating Japanese benchmark sentences
# ---------------------------------------------------------------------------
HIRA_TO_ROMAJI_DIGRAPH: Dict[str, Tuple[str, str]] = {
    "きゃ": ("kya", "kya"), "きゅ": ("kyu", "kyu"), "きょ": ("kyo", "kyo"),
    "ぎゃ": ("gya", "gya"), "ぎゅ": ("gyu", "gyu"), "ぎょ": ("gyo", "gyo"),
    "しゃ": ("sha", "sya"), "しゅ": ("shu", "syu"), "しょ": ("sho", "syo"),
    "じゃ": ("ja", "zya"),  "じゅ": ("ju", "zyu"),  "じょ": ("jo", "zyo"),
    "ちゃ": ("cha", "tya"), "ちゅ": ("chu", "tyu"), "ちょ": ("cho", "tyo"),
    "にゃ": ("nya", "nya"), "にゅ": ("nyu", "nyu"), "にょ": ("nyo", "nyo"),
    "ひゃ": ("hya", "hya"), "ひゅ": ("hyu", "hyu"), "ひょ": ("hyo", "hyo"),
    "びゃ": ("bya", "bya"), "びゅ": ("byu", "byu"), "びょ": ("byo", "byo"),
    "ぴゃ": ("pya", "pya"), "ぴゅ": ("pyu", "pyu"), "ぴょ": ("pyo", "pyo"),
    "みゃ": ("mya", "mya"), "みゅ": ("myu", "myu"), "みょ": ("myo", "myo"),
    "りゃ": ("rya", "rya"), "りゅ": ("ryu", "ryu"), "りょ": ("ryo", "ryo"),
}

HIRA_TO_ROMAJI_SINGLE: Dict[str, Tuple[str, str]] = {
    "あ": ("a", "a"), "い": ("i", "i"), "う": ("u", "u"), "え": ("e", "e"), "お": ("o", "o"),
    "か": ("ka", "ka"), "き": ("ki", "ki"), "く": ("ku", "ku"), "け": ("ke", "ke"), "こ": ("ko", "ko"),
    "が": ("ga", "ga"), "ぎ": ("gi", "gi"), "ぐ": ("gu", "gu"), "げ": ("ge", "ge"), "ご": ("go", "go"),
    "さ": ("sa", "sa"), "し": ("shi", "si"), "す": ("su", "su"), "せ": ("se", "se"), "そ": ("so", "so"),
    "ざ": ("za", "za"), "じ": ("ji", "zi"), "ず": ("zu", "zu"), "ぜ": ("ze", "ze"), "ぞ": ("zo", "zo"),
    "た": ("ta", "ta"), "ち": ("chi", "ti"), "つ": ("tsu", "tu"), "て": ("te", "te"), "と": ("to", "to"),
    "だ": ("da", "da"), "ぢ": ("di", "di"), "づ": ("du", "du"), "で": ("de", "de"), "ど": ("do", "do"),
    "な": ("na", "na"), "に": ("ni", "ni"), "ぬ": ("nu", "nu"), "ね": ("ne", "ne"), "の": ("no", "no"),
    "は": ("ha", "ha"), "ひ": ("hi", "hi"), "ふ": ("fu", "hu"), "へ": ("he", "he"), "ほ": ("ho", "ho"),
    "ば": ("ba", "ba"), "び": ("bi", "bi"), "ぶ": ("bu", "bu"), "べ": ("be", "be"), "ぼ": ("bo", "bo"),
    "ぱ": ("pa", "pa"), "ぴ": ("pi", "pi"), "ぷ": ("pu", "pu"), "ぺ": ("pe", "pe"), "ぽ": ("po", "po"),
    "ま": ("ma", "ma"), "み": ("mi", "mi"), "む": ("mu", "mu"), "め": ("me", "me"), "も": ("mo", "mo"),
    "や": ("ya", "ya"), "ゆ": ("yu", "yu"), "よ": ("yo", "yo"),
    "ら": ("ra", "ra"), "り": ("ri", "ri"), "る": ("ru", "ru"), "れ": ("re", "re"), "ろ": ("ro", "ro"),
    "わ": ("wa", "wa"), "を": ("wo", "wo"), "ー": ("-", "-"),
}


def hiragana_to_romaji(hira: str, kunrei: bool = False) -> Optional[str]:
    idx_style = 1 if kunrei else 0
    out: List[str] = []
    i = 0
    n = len(hira)
    while i < n:
        ch = hira[i]
        if ch == "っ":
            # Geminate next consonant
            if i + 1 < n:
                nxt = None
                if i + 2 < n and hira[i + 1 : i + 3] in HIRA_TO_ROMAJI_DIGRAPH:
                    nxt = HIRA_TO_ROMAJI_DIGRAPH[hira[i + 1 : i + 3]][idx_style]
                elif hira[i + 1] in HIRA_TO_ROMAJI_SINGLE:
                    nxt = HIRA_TO_ROMAJI_SINGLE[hira[i + 1]][idx_style]
                if nxt and nxt[0].isalpha() and nxt[0] not in "aiueo":
                    out.append(nxt[0])
                    i += 1
                    continue
            out.append("xtu")
            i += 1
            continue
        if ch == "ん":
            if i + 1 < n:
                nxt = None
                if i + 2 < n and hira[i + 1 : i + 3] in HIRA_TO_ROMAJI_DIGRAPH:
                    nxt = HIRA_TO_ROMAJI_DIGRAPH[hira[i + 1 : i + 3]][idx_style]
                elif hira[i + 1] in HIRA_TO_ROMAJI_SINGLE:
                    nxt = HIRA_TO_ROMAJI_SINGLE[hira[i + 1]][idx_style]
                if nxt and nxt[0] in "aiueoyn":
                    out.append("nn")
                else:
                    out.append("n")
            else:
                out.append("nn")
            i += 1
            continue
        if i + 1 < n and hira[i : i + 2] in HIRA_TO_ROMAJI_DIGRAPH:
            out.append(HIRA_TO_ROMAJI_DIGRAPH[hira[i : i + 2]][idx_style])
            i += 2
            continue
        if ch in HIRA_TO_ROMAJI_SINGLE:
            out.append(HIRA_TO_ROMAJI_SINGLE[ch][idx_style])
            i += 1
            continue
        return None
    return "".join(out)


def build_jp_romaji_corpus(mozc_dir: Path, target_count: int = 1200) -> List[str]:
    """Extract pure Japanese romaji sentences from Mozc high-frequency vocabulary."""
    rng = random.Random(20261207)
    nouns: List[str] = []
    verbs_adj: List[str] = []
    hira_re = re.compile(r"^[\u3041-\u3096ー]{2,12}$")

    for i in range(10):
        path = mozc_dir / f"dictionary{i:02d}.txt"
        if not path.exists():
            continue
        with path.open("r", encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) < 5:
                    continue
                yomi, cost_s, surf = parts[0], parts[3], parts[4]
                try:
                    cost = int(cost_s)
                except ValueError:
                    continue
                if cost > 6500:
                    continue
                if not hira_re.match(yomi):
                    continue
                # Skip entries whose surface is ASCII/English
                if surf.isascii():
                    continue
                if len(yomi) >= 3:
                    nouns.append(yomi)
                else:
                    verbs_adj.append(yomi)

    nouns = sorted(set(nouns))
    verbs_adj = sorted(set(verbs_adj))
    rng.shuffle(nouns)
    rng.shuffle(verbs_adj)

    particles = ["は", "が", "を", "に", "で", "と", "の", "も", "から", "まで", "ので", "けど", "ながら", "について"]
    endings = [
        "しています", "しました", "できます", "なっていない", "わからない", "おねがいします",
        "かんがえています", "かくにんしました", "へんこうしました", "もんだいないです",
        "ひつようです", "おわりました", "はじまりました", "つづけます", "ためしてみます",
        "きになります", "たすかります", "わかりました", "いそいでいます", "じゅんびしています",
    ]

    sentences: List[str] = []
    idx = 0
    while len(sentences) < target_count and idx + 3 < len(nouns):
        w1 = nouns[idx]
        w2 = nouns[idx + 1]
        w3 = nouns[idx + 2]
        p1 = particles[idx % len(particles)]
        p2 = particles[(idx * 3 + 1) % len(particles)]
        end = endings[idx % len(endings)]
        hira_sent = f"{w1}{p1}{w2}{p2}{w3}{end}"
        kunrei = (idx % 4 == 0)  # 25% Kunrei-shiki (si/ti/tu/zya) to stress-test both styles
        romaji = hiragana_to_romaji(hira_sent, kunrei=kunrei)
        if romaji and len(romaji) >= 12:
            sentences.append(romaji)
        idx += 3

    return sentences


def run_verification(bin_path: Path, tsv_path: Path, mozc_dir: Path) -> int:
    print(f"=== Loading {bin_path} ({bin_path.stat().st_size / 1024:.1f} KB) ===")
    reader = EnDictReader(bin_path)
    print(
        f"Header OK: entries={reader.entry_count:,}, "
        f"tier1={reader.tier1_count:,}, tier2={reader.tier2_count:,}"
    )

    failures: List[str] = []

    # -----------------------------------------------------------------------
    # 1. Zero Forbidden Words Check
    # -----------------------------------------------------------------------
    print("\n[Check 1] Zero Forbidden Words Check...")
    short_lowercase_allowed: List[str] = []
    with tsv_path.open("r", encoding="utf-8") as f:
        next(f)  # header
        for line in f:
            key, canon, tier_s, flags_s, cost_s, reason = line.rstrip("\n").split("\t")
            flags = int(flags_s, 16)
            if len(key) <= 2 and (flags & FLAG_CASE_SENSITIVE_ONLY) == 0:
                short_lowercase_allowed.append(key)

    if short_lowercase_allowed:
        failures.append(f"Found {len(short_lowercase_allowed)} <=2 char lowercase-allowed entries: {short_lowercase_allowed[:10]}")
    else:
        print("  PASS: <=2 char lowercase-allowed entries = 0")

    forbidden_lower = ["to", "no", "ni", "de", "go", "si", "se", "ki", "tu", "ik", "rie"]
    forbidden_hits = []
    for w in forbidden_lower:
        matches = reader.common_prefix_search(w)
        if matches:
            forbidden_hits.append((w, matches))
    if forbidden_hits:
        failures.append(f"Forbidden lowercase words fired: {forbidden_hits}")
    else:
        print(f"  PASS: All {len(forbidden_lower)} forbidden lowercase words returned 0 matches")

    # -----------------------------------------------------------------------
    # 2. Collision Word Isolation Check
    # -----------------------------------------------------------------------
    print("\n[Check 2] Collision Word Isolation Check...")
    nat_lower = reader.common_prefix_search("nat")
    if any(m.tier == TIER1_SAFE_EN for m in nat_lower):
        failures.append(f"'nat' fired in Tier 1 on lowercase: {nat_lower}")
    elif nat_lower:
        failures.append(f"'nat' fired on lowercase (expected CASE_SENSITIVE_ONLY / 0 hits): {nat_lower}")
    else:
        print("  PASS: 'nat' (lowercase) = 0 hits (isolated by CASE_SENSITIVE_ONLY)")

    tier2_required = ["make", "take", "note", "sudo", "nano", "node", "code"]
    for w in tier2_required:
        m = reader.lookup(w)
        if m is None:
            failures.append(f"'{w}' missing from dictionary (expected Tier 2)")
        elif m.tier != TIER2_AMBIGUOUS_EN:
            failures.append(f"'{w}' has tier={m.tier} (expected Tier 2)")
        else:
            print(f"  PASS: '{w}' -> canonical='{m.canonical}', tier={m.tier}, cost={m.base_cost}")

    # -----------------------------------------------------------------------
    # 3. Positive Match & Truecase Restoration Check
    # -----------------------------------------------------------------------
    print("\n[Check 3] Positive Match & Truecase Restoration Check...")
    pos_cases = [
        ("githubni", "github", "GitHub", TIER1_SAFE_EN, 6),
        ("typescriptde", "typescript", "TypeScript", TIER1_SAFE_EN, 10),
        ("proxmoxno", "proxmox", "Proxmox", TIER1_SAFE_EN, 7),
        ("sudode", "sudo", "sudo", TIER2_AMBIGUOUS_EN, 4),
    ]
    for query, exp_key, exp_canon, exp_tier, exp_len in pos_cases:
        matches = reader.common_prefix_search(query)
        found = [m for m in matches if m.key == exp_key and m.length == exp_len]
        if not found:
            failures.append(f"Prefix search '{query}' did not match '{exp_key}' (len {exp_len}); got {matches}")
        else:
            m = found[0]
            if m.canonical != exp_canon or m.tier != exp_tier:
                failures.append(
                    f"Prefix search '{query}' mismatch: got canon='{m.canonical}' tier={m.tier}, "
                    f"expected canon='{exp_canon}' tier={exp_tier}"
                )
            else:
                print(f"  PASS: '{query}' -> '{m.canonical}' (len={m.length}, tier={m.tier}, cost={m.base_cost})")

    # piano / potato exact match with NO partial prefix (pia / pota)
    for w in ("piano", "potato"):
        matches = reader.common_prefix_search(w)
        exact = [m for m in matches if m.length == len(w)]
        partials = [m for m in matches if m.length < len(w)]
        if not exact:
            failures.append(f"'{w}' did not full-match; got {matches}")
        elif partials:
            failures.append(f"'{w}' has unwanted partial prefixes: {partials}")
        else:
            print(f"  PASS: '{w}' exact match only (tier={exact[0].tier}, partials=0)")

    # NAT (uppercase) hits NAT; nat (lowercase) does not fire Tier 1
    nat_upper = reader.common_prefix_search("NAT")
    if not any(m.canonical == "NAT" and m.length == 3 for m in nat_upper):
        failures.append(f"'NAT' (uppercase) did not hit 'NAT'; got {nat_upper}")
    else:
        print(f"  PASS: 'NAT' (uppercase) -> {nat_upper[0].canonical} (flags=0x{nat_upper[0].flags:02x})")

    # -----------------------------------------------------------------------
    # 4. Japanese Romaji False-Positive Benchmark
    # -----------------------------------------------------------------------
    print("\n[Check 4] Japanese Romaji False-Positive Benchmark...")
    real_failure_cases = [
        "natteinai",
        "nihongo",
        "tonari",
        "makenai",
        "nanode",
        "ikkatuhenkandekonomamadouiuzyoukyouka",
        "gakushuude-taga",
        "osorakudakyodou",
    ]
    real_t1_hits: List[Tuple[str, int, EnDictMatch]] = []
    for sent in real_failure_cases:
        for pos in range(len(sent)):
            for m in reader.common_prefix_search(sent[pos:]):
                if m.tier == TIER1_SAFE_EN:
                    real_t1_hits.append((sent, pos, m))

    if real_t1_hits:
        failures.append(f"Real failure cases had {len(real_t1_hits)} Tier 1 false hits: {real_t1_hits[:10]}")
    else:
        print(f"  PASS: Real failure cases ({len(real_failure_cases)} cases) -> Tier 1 false hits = 0")

    # 1,200 pure Japanese romaji sentences from Mozc
    jp_sentences = build_jp_romaji_corpus(mozc_dir, target_count=1200)
    assert len(jp_sentences) >= 1000, f"Expected >= 1000 Japanese sentences, got {len(jp_sentences)}"

    t1_sent_hits = 0
    t1_total_hits = 0
    t1_word_counter: collections.Counter[str] = collections.Counter()
    t2_word_counter: collections.Counter[str] = collections.Counter()

    for sent in jp_sentences:
        sent_has_t1 = False
        for pos in range(len(sent)):
            for m in reader.common_prefix_search(sent[pos:]):
                if m.tier == TIER1_SAFE_EN:
                    sent_has_t1 = True
                    t1_total_hits += 1
                    t1_word_counter[f"{m.key} ({m.canonical})"] += 1
                else:
                    t2_word_counter[f"{m.key} ({m.canonical})"] += 1
        if sent_has_t1:
            t1_sent_hits += 1

    t1_rate = (t1_sent_hits / len(jp_sentences)) * 100.0
    print(
        f"  Corpus ({len(jp_sentences):,} pure JP romaji sentences): "
        f"Tier 1 hit sentences = {t1_sent_hits}/{len(jp_sentences)} ({t1_rate:.3f}%), "
        f"total Tier 1 hits = {t1_total_hits}"
    )

    if t1_word_counter:
        print("  Top 20 Tier 1 false-hit words:")
        for word, cnt in t1_word_counter.most_common(20):
            print(f"    {cnt:4d}x  {word}")
    else:
        print("  Top 20 Tier 1 false-hit words: (none - 0 hits!)")

    print("  [Diagnostic] Top 10 Tier 2 lattice-competing hits (expected, high-cost):")
    for word, cnt in t2_word_counter.most_common(10):
        print(f"    {cnt:4d}x  {word}")

    if t1_rate >= 0.5:
        failures.append(f"Tier 1 false-positive rate {t1_rate:.3f}% >= 0.5% target")

    print("\n" + "=" * 60)
    if failures:
        print(f"VERIFICATION FAILED ({len(failures)} error(s)):")
        for err in failures:
            print(f"  - {err}")
        return 1
    print("ALL VERIFICATION CHECKS PASSED!")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify en_dict.bin and run romaji false-positive benchmark")
    default_dir = Path(__file__).resolve().parent
    parser.add_argument("--bin", type=Path, default=default_dir / "en_dict.bin")
    parser.add_argument("--tsv", type=Path, default=default_dir / "en_dict_curated.tsv")
    parser.add_argument("--mozc-dir", type=Path, default=default_dir / "cache" / "mozc")
    args = parser.parse_args()
    return run_verification(args.bin, args.tsv, args.mozc_dir)


if __name__ == "__main__":
    raise SystemExit(main())
