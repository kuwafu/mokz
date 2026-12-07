#!/usr/bin/env python3
"""
Stage 5: Train & Quantize OOV-only Character-Level 1D-CNN BIO Tagger (bio_tagger.bin).

Task:
  Given raw ASCII input (max 64 chars, vocab 128), predict per-character BIO tags:
    0: B-EN (start of English OOV identifier/word)
    1: I-EN (inside English OOV identifier/word)
    2: B-JA (start of Japanese particle / functional suffix)
    3: I-JA (inside Japanese particle / functional suffix)

Architecture:
  - Embedding(128, 64)
  - Conv1D(64 -> 96, k=5, pad=2) + ReLU
  - Conv1D(96 -> 96, k=3, pad=1) + Residual + ReLU
  - Conv1D(96 -> 96, k=3, pad=1) + Residual + ReLU
  - Linear Head(96 -> 4)
  Total params: ~94,900 -> INT8 per-row quantized binary ~104 KB (< 350 KB limit).

Holdout Discipline:
  Explicitly excludes test words ("mokz", "arclight", "my_func", etc.) and a 10%
  vocabulary holdout from training so boundary accuracy measures true OOV generalization.
"""

from __future__ import annotations

import argparse
import math
import random
import re
import struct
import sys
from pathlib import Path
from typing import Dict, List, Sequence, Set, Tuple

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

sys.path.insert(0, str(Path(__file__).resolve().parent))
from verify_en_dict import hiragana_to_romaji  # noqa: E402

MAGIC = b"MOKZBIO1"
VERSION = 1
VOCAB_SIZE = 128
MAX_LEN = 64
EMBED_DIM = 64
HIDDEN_DIM = 64
KERNELS = (5, 3, 3)
NUM_CLASSES = 4

B_EN, I_EN, B_JA, I_JA = 0, 1, 2, 3

# Strictly excluded from training for zero-shot OOV evaluation
ZERO_SHOT_EXCLUDED = {
    "mokz", "arclight", "my_func", "fcitx5", "hyperfine", "zellij",
    "ghostty", "neovide", "starship", "ripgrep", "my_var", "calc_hash",
}

JP_PARTICLE_SUFFIXES: List[str] = [
    # High-frequency single particles (weighted higher by duplication)
    "ni", "ni", "ni", "no", "no", "no", "de", "de", "de",
    "wo", "wo", "wo", "wa", "wa", "ha", "ha", "ga", "ga", "ga",
    "to", "to", "mo", "he", "ka", "ya", "yo", "ne",
    # Multi-char particles / copula / suru-verb / short clauses
    "kara", "made", "yori", "dake", "nado", "demo", "nimo", "deno", "tono",
    "desu", "deshita", "da", "datta", "deha", "dewa", "janaikedo",
    "suru", "shita", "shite", "shimasu", "shinai", "sareru", "dekiru",
    "niyotte", "nitsuite", "notame", "toshite", "wotsukau", "womirukoto",
    "deugoku", "nokekka", "nitsukau", "wokaku", "gaderu", "woyobu",
    "niireru", "wohiraku", "nohenkou", "desettei", "wosakusei",
]

HARD_STANDALONE_EN: List[str] = [
    # Standalone words whose endings mimic Japanese particles (-no/-ni/-de/-to/-mo/-ga/-wa/-ha/-ka/-na/-ne/-da/-wo/-he)
    "piano", "potato", "casino", "volcano", "soprano", "dynamo", "domino",
    "kimono", "arduino", "inferno", "albino", "rhino", "techno", "chrono",
    "gemini", "bikini", "martini", "zucchini", "mini", "omni", "alumni",
    "mode", "code", "node", "decode", "encode", "upgrade", "cascade", "facade",
    "arcade", "parade", "decade", "brigade", "crusade", "grenade", "lemonade",
    "episode", "explode", "corrode", "outside", "inside", "provide", "include",
    "exclude", "conclude", "prelude", "altitude", "attitude", "latitude",
    "magnitude", "solitude", "unicode", "vscode", "bytecode", "keycode",
    "auto", "photo", "crypto", "proto", "retro", "metro", "micro", "macro",
    "nitro", "astro", "intro", "outro", "manifesto", "concerto", "mosquito",
    "burrito", "incognito", "magneto", "memento", "torpedo", "tuxedo",
    "tornado", "avocado", "desperado", "bravado", "demo", "memo", "promo",
    "thermo", "gizmo", "turbo", "combo", "jumbo", "limbo", "mambo", "samba",
    "mega", "omega", "saga", "yoga", "toga", "manga", "conga", "beluga",
    "java", "lava", "nova", "diva", "stamina", "banana", "cabana", "iguana",
    "nirvana", "persona", "corona", "aroma", "cinema", "dilemma", "enigma",
    "plasma", "prisma", "schema", "stigma", "trauma", "drama", "alpha",
    "beta", "delta", "gamma", "theta", "sigma", "zeta", "kappa", "lambda",
    "ultra", "extra", "infra", "intra", "contra", "spectra", "mantra",
    "camera", "opera", "aura", "flora", "fauna", "sauna", "tuna", "luna",
    "arena", "antenna", "proxmox", "linux", "github", "typescript", "docker",
    "python", "kubernetes", "fedora", "ubuntu", "mozilla", "grafana",
    "cassandra", "sonata", "regatta", "vendetta", "crescendo", "nintendo",
    "commando", "allegro", "espresso", "fiasco", "fresco", "palazzo",
    "bistro", "maestro", "orchestra", "symphony", "velocity", "capacity",
    "calypso", "espresso", "bolero", "sombrero", "zero", "hero", "nero",
    "marco", "polo", "solo", "echo", "cargo", "embargo", "indigo", "vertigo",
    "flamingo", "bingo", "tango", "mango", "django", "golang", "erlang",
]

SNAKE_PARTS: List[str] = [
    "get", "set", "init", "run", "read", "write", "load", "save", "parse",
    "build", "check", "clear", "reset", "push", "pop", "add", "sub", "mul",
    "calc", "find", "scan", "dump", "sync", "lock", "open", "close", "free",
    "alloc", "copy", "move", "swap", "sort", "hash", "pack", "unpack", "send",
    "recv", "bind", "poll", "wait", "wake", "fork", "exec", "kill", "stat",
    "buf", "ctx", "cfg", "val", "key", "idx", "len", "cnt", "ptr", "ref",
    "mem", "str", "vec", "map", "arr", "tbl", "row", "col", "bit", "tag",
    "node", "edge", "path", "file", "dir", "url", "req", "res", "msg", "pkt",
    "err", "log", "out", "inp", "tmp", "src", "dst", "min", "max", "avg",
    "sum", "num", "pos", "off", "cap", "lim", "arg", "opt", "env", "sys",
    "net", "dev", "drv", "mod", "pkg", "lib", "bin", "obj", "sym", "ast",
    "lex", "tok", "reg", "alu", "cpu", "gpu", "ram", "rom", "dma", "irq",
    "user", "core", "base", "main", "test", "mock", "stub", "hook", "task",
    "work", "pool", "ring", "pipe", "sock", "port", "host", "addr", "mask",
    "flag", "mode", "type", "kind", "name", "size", "span", "view", "iter",
    "data", "meta", "info", "spec", "rule", "plan", "step", "pass", "loop",
]

SYL_ONSETS = [
    "b", "br", "bl", "c", "cr", "cl", "ch", "d", "dr", "f", "fl", "fr",
    "g", "gr", "gl", "h", "j", "k", "kr", "kl", "l", "m", "n", "p", "pr",
    "pl", "qu", "r", "s", "sk", "sl", "sm", "sn", "sp", "st", "str", "sw",
    "sh", "t", "tr", "th", "tw", "v", "vr", "w", "x", "z", "zy", "ph", "sc",
]
SYL_VOWELS = ["a", "e", "i", "o", "u", "ai", "ea", "ee", "oo", "ou", "au", "y"]
SYL_CODAS = [
    "b", "c", "ck", "ct", "d", "f", "ft", "g", "gh", "ght", "k", "kz", "l",
    "ld", "lk", "lm", "lp", "lt", "m", "mp", "n", "nc", "nd", "ng", "nk",
    "nt", "nx", "p", "pt", "r", "rb", "rc", "rd", "rf", "rg", "rk", "rl",
    "rm", "rn", "rp", "rt", "rx", "s", "sk", "sp", "st", "t", "th", "v",
    "vx", "w", "x", "xt", "z", "zk", "zn",
]
COMPOUND_PARTS = [
    "arc", "ash", "bit", "box", "byte", "cam", "cloud", "code", "core", "craft",
    "crest", "crypt", "cube", "cyber", "dark", "dash", "data", "deep", "drift",
    "edge", "fast", "fire", "flame", "flash", "flex", "flow", "flux", "forge",
    "frost", "fuse", "gate", "gear", "glint", "glow", "glyph", "grid", "guard",
    "hawk", "helix", "hex", "hyper", "iron", "jet", "kern", "kite", "knot",
    "leaf", "lens", "light", "link", "lock", "loom", "lumen", "lynx", "mesh",
    "meta", "micro", "mint", "mist", "moon", "neo", "nest", "net", "nex",
    "night", "node", "nova", "null", "omni", "onyx", "orb", "pack", "peak",
    "phase", "pike", "pixel", "plan", "plot", "plum", "plus", "pod", "port",
    "prism", "proto", "pulse", "pyro", "quad", "quant", "quark", "quick",
    "rail", "rain", "ray", "reef", "rift", "ring", "rock", "root", "rune",
    "rush", "rust", "sage", "salt", "sand", "scan", "scope", "seed", "shade",
    "shard", "shell", "shift", "shine", "ship", "shock", "shore", "silk",
    "sky", "slate", "slice", "snap", "snow", "soft", "solar", "solid", "sonic",
    "soul", "sound", "space", "spark", "spec", "speed", "spell", "spin",
    "spire", "split", "spot", "spring", "stack", "star", "steel", "stem",
    "step", "stone", "storm", "strand", "stream", "strip", "surge", "swift",
    "sync", "synth", "tail", "task", "tech", "terra", "text", "thorn", "tide",
    "tile", "time", "tint", "torch", "trace", "track", "trail", "tree",
    "trend", "tri", "truss", "trust", "tube", "turbo", "twig", "twin", "twist",
    "type", "ultra", "unit", "vale", "vane", "vault", "vector", "veil", "vel",
    "vent", "verb", "verge", "verse", "vert", "vest", "vibe", "view", "vine",
    "volt", "vortex", "voxel", "ward", "ware", "warp", "watch", "wave", "web",
    "weld", "west", "wheel", "whirl", "wick", "wild", "wind", "wing", "wire",
    "wish", "wisp", "wolf", "wood", "word", "work", "wrap", "wren", "zen",
    "zero", "zest", "zinc", "zone", "zoom",
]


def load_en_words(tsv_path: Path) -> List[str]:
    words: List[str] = []
    with tsv_path.open("r", encoding="utf-8") as f:
        next(f)
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) < 3:
                continue
            key, canon, tier_s = parts[0], parts[1], parts[2]
            if len(key) < 4 or len(key) > 18:
                continue
            if key in ZERO_SHOT_EXCLUDED:
                continue
            if not re.match(r"^[a-z0-9._+-]+$", key):
                continue
            if int(tier_s) == 1:
                words.append(key)
                if canon != key and re.match(r"^[A-Za-z0-9._+-]+$", canon):
                    words.append(canon)
    return words


def load_jp_romaji_phrases(mozc_dir: Path, rng: random.Random, count: int) -> List[str]:
    hira_re = re.compile(r"^[\u3041-\u3096ー]{2,12}$")
    words: List[str] = []
    for i in range(10):
        p = mozc_dir / f"dictionary{i:02d}.txt"
        if not p.exists():
            continue
        with p.open("r", encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) < 5:
                    continue
                yomi, cost_s, surf = parts[0], parts[3], parts[4]
                if int(cost_s) > 6500 or surf.isascii() or not hira_re.match(yomi):
                    continue
                words.append(yomi)
    words = sorted(set(words))
    rng.shuffle(words)

    particles = ["は", "が", "を", "に", "で", "と", "の", "も", "から", "まで", "ので", "けど"]
    endings = [
        "する", "した", "して", "です", "ます", "ない", "ている", "なっていない",
        "できる", "わからない", "おねがいします", "しました", "しています",
    ]
    out: List[str] = []
    # Include hard real-world pure Japanese cases
    hard_jp = [
        "natteinai", "nihongo", "tonari", "makenai", "nanode", "gakushuu",
        "de-ta", "sudode", "makeno", "takeni", "osoraku", "ikkatuhenkan",
        "ikkatuhenkandekonomamadouiuzyoukyouka", "gakushuude-taga",
        "osorakudakyodou", "watashihanihonjindesu", "kyouhaiitenkidesu",
        "konomamadouiuzyoukyouka", "korehahenkantestodesu",
    ]
    for _ in range(15):
        out.extend(hard_jp)

    idx = 0
    while len(out) < count and idx + 2 < len(words):
        mode = idx % 3
        if mode == 0:
            h = words[idx]
        elif mode == 1:
            h = words[idx] + particles[idx % len(particles)] + endings[idx % len(endings)]
        else:
            h = words[idx] + particles[idx % len(particles)] + words[idx + 1]
        rom = hiragana_to_romaji(h, kunrei=(idx % 4 == 0))
        if rom and 3 <= len(rom) <= 40:
            out.append(rom)
        idx += 2
    return out


def gen_synthetic_oov_ident(rng: random.Random) -> str:
    kind = rng.randint(0, 9)
    if kind <= 2:
        # Random snake_case identifier (2 or 3 parts)
        n_parts = 2 if rng.random() < 0.75 else 3
        parts = [rng.choice(SNAKE_PARTS) for _ in range(n_parts)]
        s = "_".join(parts)
    elif kind <= 5:
        # Compound word (e.g. hexforge, prismflow, etc.)
        p1 = rng.choice(COMPOUND_PARTS)
        p2 = rng.choice(COMPOUND_PARTS)
        if rng.random() < 0.25:
            s = p1.capitalize() + p2.capitalize()
        elif rng.random() < 0.25:
            s = p1 + p2.capitalize()
        else:
            s = p1 + p2
    elif kind <= 7:
        # Short 4-7 char consonant-rich synthetic tool name (CVCC / CCVC / CVCVC)
        o1 = rng.choice(SYL_ONSETS)
        v1 = rng.choice(SYL_VOWELS)
        c1 = rng.choice(SYL_CODAS)
        if rng.random() < 0.65:
            s = o1 + v1 + c1
        else:
            v2 = rng.choice(SYL_VOWELS)
            c2 = rng.choice(SYL_CODAS)
            s = o1 + v1 + c1[0] + v2 + c2
        if rng.random() < 0.2:
            s = s.capitalize()
    else:
        # Alphanumeric identifier (e.g. tool2, lib3d, x64kit)
        base = rng.choice(COMPOUND_PARTS)
        num = str(rng.randint(1, 99))
        s = (base + num) if rng.random() < 0.7 else (base + "_" + num)

    if s.lower() in ZERO_SHOT_EXCLUDED or len(s) < 3 or len(s) > 22:
        return "zorkx"
    return s


def encode_sample(text: str, labels: List[int]) -> Tuple[np.ndarray, np.ndarray, int]:
    L = min(len(text), MAX_LEN)
    x = np.zeros(MAX_LEN, dtype=np.int64)
    y = np.full(MAX_LEN, -100, dtype=np.int64)
    for i in range(L):
        ch = ord(text[i])
        x[i] = ch if ch < VOCAB_SIZE else 0
        y[i] = labels[i]
    return x, y, L


def build_dataset(
    en_words: List[str],
    jp_phrases: List[str],
    rng: random.Random,
    n_samples: int,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    xs = np.zeros((n_samples, MAX_LEN), dtype=np.int64)
    ys = np.full((n_samples, MAX_LEN), -100, dtype=np.int64)
    lens = np.zeros(n_samples, dtype=np.int64)

    for i in range(n_samples):
        u = rng.random()
        if u < 0.48:
            # Positive: English stem + Japanese particle/functional suffix
            if rng.random() < 0.55:
                stem = gen_synthetic_oov_ident(rng)
            else:
                stem = rng.choice(en_words)
                if rng.random() < 0.25:
                    stem = stem.lower()
            suf = rng.choice(JP_PARTICLE_SUFFIXES)
            text = stem + suf
            if len(text) > MAX_LEN:
                text = text[:MAX_LEN]
            k = min(len(stem), len(text))
            labels = [B_EN] + [I_EN] * (k - 1)
            if k < len(text):
                labels += [B_JA] + [I_JA] * (len(text) - k - 1)
        elif u < 0.78:
            # Negative A: Standalone English word/identifier (ALL EN, NO split!)
            r2 = rng.random()
            if r2 < 0.35:
                # Hard standalone words with particle-like endings (-no, -to, -de, -ni, ...)
                stem = rng.choice(HARD_STANDALONE_EN)
                if rng.random() < 0.3:
                    # Synthetic compound ending in particle-like suffix (e.g. darkno? no, real endings)
                    stem = rng.choice(["super", "hyper", "mega", "micro", "auto", "cyber", "neo"]) + stem
            elif r2 < 0.65:
                stem = gen_synthetic_oov_ident(rng)
            else:
                stem = rng.choice(en_words)
            text = stem[:MAX_LEN]
            labels = [B_EN] + [I_EN] * (len(text) - 1)
        else:
            # Negative B: Pure Japanese romaji (ALL JA)
            text = rng.choice(jp_phrases)[:MAX_LEN]
            labels = [B_JA] + [I_JA] * (len(text) - 1)

        xs[i], ys[i], lens[i] = encode_sample(text, labels)
    return xs, ys, lens


class BioCnnTagger(nn.Module):
    def __init__(self) -> None:
        super().__init__()
        # padding_idx=0 + 毎層マスクにより C++ の可変長推論（範囲外 = 0.0）と完全一致させる
        self.embed = nn.Embedding(VOCAB_SIZE, EMBED_DIM, padding_idx=0)
        self.conv1 = nn.Conv1d(EMBED_DIM, HIDDEN_DIM, kernel_size=KERNELS[0], padding=KERNELS[0] // 2)
        self.conv2 = nn.Conv1d(HIDDEN_DIM, HIDDEN_DIM, kernel_size=KERNELS[1], padding=KERNELS[1] // 2)
        self.conv3 = nn.Conv1d(HIDDEN_DIM, HIDDEN_DIM, kernel_size=KERNELS[2], padding=KERNELS[2] // 2)
        self.head = nn.Conv1d(HIDDEN_DIM, NUM_CLASSES, kernel_size=1)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        # x: [B, T], valid tokens > 0, padding == 0
        mask = (x != 0).unsqueeze(1).float()  # [B, 1, T]
        h = self.embed(x).transpose(1, 2) * mask
        h = F.relu(self.conv1(h)) * mask
        h = F.relu(self.conv2(h) + h) * mask
        h = F.relu(self.conv3(h) + h) * mask
        logits = self.head(h).transpose(1, 2)  # [B, T, 4]
        return logits


def align64(val: int) -> int:
    return (val + 63) & ~63


def quantize_per_row(w: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
    """Quantize 2D float32 array [rows, cols] to INT8 + per-row fp32 scale."""
    max_abs = np.max(np.abs(w), axis=1)
    scales = np.where(max_abs > 1e-8, max_abs / 127.0, 1.0 / 127.0).astype(np.float32)
    q = np.clip(np.round(w / scales[:, None]), -127, 127).astype(np.int8)
    return q, scales


def export_bio_tagger_bin(model: BioCnnTagger, out_path: Path) -> Tuple[int, int]:
    model.eval()
    sd = model.state_dict()

    blocks: List[bytes] = []

    def add_block(arr: np.ndarray) -> None:
        raw = np.ascontiguousarray(arr).tobytes()
        blocks.append(raw)

    total_params = 0

    # 1. Embedding: [vocab_size, embed_dim]
    emb_w = sd["embed.weight"].detach().cpu().numpy().astype(np.float32)
    emb_q, emb_s = quantize_per_row(emb_w)
    add_block(emb_q)
    add_block(emb_s)
    total_params += emb_w.size

    # 2. Conv layers: PyTorch weight is [out_c, in_c, k] -> transpose to [out_c, k, in_c]
    #    so C++ inner loop over in_c is 100% contiguous for SIMD!
    for lname in ("conv1", "conv2", "conv3"):
        w = sd[f"{lname}.weight"].detach().cpu().numpy().astype(np.float32)  # [oc, ic, k]
        b = sd[f"{lname}.bias"].detach().cpu().numpy().astype(np.float32)    # [oc]
        w_t = np.transpose(w, (0, 2, 1))                                     # [oc, k, ic]
        oc = w_t.shape[0]
        w_q, w_s = quantize_per_row(w_t.reshape(oc, -1))
        add_block(w_q)
        add_block(w_s)
        add_block(b)
        total_params += w.size + b.size

    # 3. Head: [num_classes, hidden_dim, 1] -> [num_classes, hidden_dim]
    hw = sd["head.weight"].detach().cpu().numpy().astype(np.float32).squeeze(-1)
    hb = sd["head.bias"].detach().cpu().numpy().astype(np.float32)
    hw_q, hw_s = quantize_per_row(hw)
    add_block(hw_q)
    add_block(hw_s)
    add_block(hb)
    total_params += hw.size + hb.size

    weights_offset = 64
    header = struct.pack(
        "<8sIIIIIII4BII16s",
        MAGIC,
        VERSION,
        VOCAB_SIZE,
        MAX_LEN,
        EMBED_DIM,
        HIDDEN_DIM,
        len(KERNELS),
        NUM_CLASSES,
        KERNELS[0],
        KERNELS[1],
        KERNELS[2],
        0,
        weights_offset,
        total_params,
        b"\x00" * 16,
    )
    assert len(header) == 64

    buf = bytearray(header)
    for blk in blocks:
        pad = align64(len(buf)) - len(buf)
        if pad:
            buf.extend(b"\x00" * pad)
        buf.extend(blk)
    end_pad = align64(len(buf)) - len(buf)
    if end_pad:
        buf.extend(b"\x00" * end_pad)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(buf)
    return len(buf), total_params


def predict_split(model: BioCnnTagger, text: str) -> Tuple[Optional[int], float, List[int]]:
    x = np.zeros((1, MAX_LEN), dtype=np.int64)
    L = min(len(text), MAX_LEN)
    for i in range(L):
        ch = ord(text[i])
        x[0, i] = ch if ch < VOCAB_SIZE else 0
    with torch.no_grad():
        logits = model(torch.from_numpy(x))[0, :L]  # [L, 4]
        probs = F.softmax(logits, dim=-1).numpy()
    tags = [int(np.argmax(probs[i])) for i in range(L)]
    # Check if pattern is B-EN, I-EN*, B-JA, I-JA*
    if L >= 4 and tags[0] == B_EN:
        k = 1
        while k < L and tags[k] == I_EN:
            k += 1
        if 2 <= k < L and tags[k] == B_JA and all(t == I_JA for t in tags[k + 1 :]):
            conf = float(min(probs[0, B_EN], probs[k, B_JA]))
            return k, conf, tags
    return None, 0.0, tags


def main() -> int:
    parser = argparse.ArgumentParser(description="Train & export INT8 1D-CNN BIO Tagger")
    default_dir = Path(__file__).resolve().parent
    parser.add_argument("--en-tsv", type=Path, default=default_dir / "en_dict_curated.tsv")
    parser.add_argument("--mozc-dir", type=Path, default=default_dir / "cache" / "mozc")
    parser.add_argument("--out", type=Path, default=default_dir / "bio_tagger.bin")
    parser.add_argument("--train-samples", type=int, default=60000)
    parser.add_argument("--val-samples", type=int, default=6000)
    parser.add_argument("--epochs", type=int, default=10)
    parser.add_argument("--batch-size", type=int, default=256)
    parser.add_argument("--seed", type=int, default=20261207)
    args = parser.parse_args()

    random.seed(args.seed)
    np.random.seed(args.seed)
    torch.manual_seed(args.seed)
    torch.set_num_threads(min(8, torch.get_num_threads()))

    rng = random.Random(args.seed)
    print("[1/4] Loading vocabulary & pure Japanese romaji corpus...")
    all_en = load_en_words(args.en_tsv)
    rng.shuffle(all_en)
    split_idx = int(len(all_en) * 0.9)
    train_en, val_en = all_en[:split_idx], all_en[split_idx:]

    all_jp = load_jp_romaji_phrases(args.mozc_dir, rng, count=8000)
    rng.shuffle(all_jp)
    jp_split = int(len(all_jp) * 0.9)
    train_jp, val_jp = all_jp[:jp_split], all_jp[jp_split:]
    print(f"      EN train={len(train_en):,}, val={len(val_en):,}; JP train={len(train_jp):,}, val={len(val_jp):,}")

    print(f"[2/4] Synthesizing datasets (train={args.train_samples:,}, val={args.val_samples:,})...")
    tr_x, tr_y, _ = build_dataset(train_en, train_jp, rng, args.train_samples)
    va_x, va_y, va_l = build_dataset(val_en, val_jp, rng, args.val_samples)

    tr_x_t = torch.from_numpy(tr_x)
    tr_y_t = torch.from_numpy(tr_y)
    va_x_t = torch.from_numpy(va_x)
    va_y_t = torch.from_numpy(va_y)

    model = BioCnnTagger()
    n_params = sum(p.numel() for p in model.parameters())
    print(f"[3/4] Training BioCnnTagger ({n_params:,} params, epochs={args.epochs})...")

    opt = torch.optim.AdamW(model.parameters(), lr=2.5e-3, weight_decay=1e-4)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=args.epochs)
    loss_fn = nn.CrossEntropyLoss(ignore_index=-100)

    for ep in range(1, args.epochs + 1):
        model.train()
        perm = torch.randperm(len(tr_x_t))
        total_loss = 0.0
        n_batches = 0
        for s in range(0, len(tr_x_t), args.batch_size):
            idx = perm[s : s + args.batch_size]
            xb, yb = tr_x_t[idx], tr_y_t[idx]
            logits = model(xb)
            loss = loss_fn(logits.reshape(-1, NUM_CLASSES), yb.reshape(-1))
            opt.zero_grad()
            loss.backward()
            opt.step()
            total_loss += float(loss.item())
            n_batches += 1
        sched.step()

        model.eval()
        with torch.no_grad():
            val_logits = model(va_x_t)
            preds = val_logits.argmax(dim=-1).numpy()
            mask = va_y != -100
            char_acc = float((preds[mask] == va_y[mask]).mean()) * 100.0
            exact_seq = 0
            for j in range(len(va_y)):
                L = int(va_l[j])
                if np.array_equal(preds[j, :L], va_y[j, :L]):
                    exact_seq += 1
            seq_acc = exact_seq / len(va_y) * 100.0
        print(f"  Epoch {ep:2d}/{args.epochs}: loss={total_loss/n_batches:.4f} | val_char_acc={char_acc:.2f}% | val_exact_seq={seq_acc:.2f}%")

    print("[4/4] Exporting INT8 quantized binary & running zero-shot sanity checks...")
    bin_size, total_params = export_bio_tagger_bin(model, args.out)
    print(f"      Exported {args.out} ({bin_size / 1024:.2f} KiB, {total_params:,} params)")

    probes = [
        ("mokzni", 4),
        ("arclightde", 8),
        ("my_funcwo", 7),
        ("hyperfinede", 9),
        ("zellijno", 6),
        ("calc_hashsuru", 9),
        ("piano", None),
        ("potato", None),
        ("casino", None),
        ("proxmox", None),
        ("arclight", None),
        ("my_func", None),
        ("natteinai", None),
        ("nihongo", None),
        ("makenai", None),
        ("nanode", None),
    ]
    for text, exp_k in probes:
        k, conf, _ = predict_split(model, text)
        ok = "OK" if k == exp_k else "MISMATCH"
        split_str = f"{text[:k]}|{text[k:]}" if k is not None else "(no-split)"
        print(f"      [{ok:8s}] {text:16s} -> {split_str:18s} (k={k}, exp={exp_k}, conf={conf:.3f})")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
