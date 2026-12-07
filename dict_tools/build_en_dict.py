#!/usr/bin/env python3
"""
Stage 2: English Proper-Noun & Technical Dictionary (en_dict) Builder.

Collects English vocabulary from:
  1. Japanese Wikipedia title dump (jawiki-latest-all-titles-in-ns0.gz)
  2. CLI command names (tldr-pages common/ and linux/)
  3. General English frequency list (hermitdave/FrequencyWords en_50k.txt)
  4. Mozc OSS dictionary (dictionary00..09.txt) — both Japanese readings for
     collision detection and ASCII English entries for signal/cost.

Applies strict deterministic sanitization & 3-level Tier/Flag classification,
outputs human-inspectable TSV (en_dict_curated.tsv), and compiles a 64B-aligned
zero-copy mmap binary (en_dict.bin) per docs/en_dict_format.yaml.
"""

from __future__ import annotations

import argparse
import gzip
import os
import re
import struct
import sys
import urllib.request
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Set, Tuple

# Ensure sibling import works whether invoked as script or module
sys.path.insert(0, str(Path(__file__).resolve().parent))
from marisa_bridge import build_marisa_bytes  # noqa: E402

# ---------------------------------------------------------------------------
# Binary format constants (must match docs/en_dict_format.yaml)
# ---------------------------------------------------------------------------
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

# ---------------------------------------------------------------------------
# Download URLs (cached under dict_tools/cache/)
# ---------------------------------------------------------------------------
JAWIKI_URL = "https://dumps.wikimedia.org/jawiki/latest/jawiki-latest-all-titles-in-ns0.gz"
EN50K_URL = "https://raw.githubusercontent.com/hermitdave/FrequencyWords/master/content/2018/en/en_50k.txt"
TLDR_URL = "https://github.com/tldr-pages/tldr/releases/latest/download/tldr-pages.en.zip"
MOZC_BASE_URL = "https://raw.githubusercontent.com/google/mozc/master/src/data/dictionary_oss/dictionary{:02d}.txt"

# ---------------------------------------------------------------------------
# Core Japanese Romaji Table (aligned with core/include/mokz/input/romaji_converter.hpp)
# ---------------------------------------------------------------------------
CORE_ROMAJI_MORAS: Dict[str, str] = {
    "a": "あ", "i": "い", "u": "う", "e": "え", "o": "お",
    "ka": "か", "ki": "き", "ku": "く", "ke": "け", "ko": "こ",
    "ga": "が", "gi": "ぎ", "gu": "ぐ", "ge": "げ", "go": "ご",
    "sa": "さ", "si": "し", "su": "す", "se": "せ", "so": "そ", "shi": "し",
    "za": "ざ", "zi": "じ", "zu": "ず", "ze": "ぜ", "zo": "ぞ", "ji": "じ",
    "ta": "た", "ti": "ち", "tu": "つ", "te": "て", "to": "と", "chi": "ち", "tsu": "つ",
    "da": "だ", "di": "ぢ", "du": "づ", "de": "で", "do": "ど",
    "na": "な", "ni": "に", "nu": "ぬ", "ne": "ね", "no": "の",
    "nn": "ん",
    "ha": "は", "hi": "ひ", "hu": "ふ", "he": "へ", "ho": "ほ", "fu": "ふ",
    "ba": "ば", "bi": "び", "bu": "ぶ", "be": "べ", "bo": "ぼ",
    "pa": "ぱ", "pi": "ぴ", "pu": "ぷ", "pe": "ぺ", "po": "ぽ",
    "ma": "ま", "mi": "み", "mu": "む", "me": "め", "mo": "も",
    "ya": "や", "yu": "ゆ", "yo": "よ",
    "ra": "ら", "ri": "り", "ru": "る", "re": "れ", "ro": "ろ",
    "wa": "わ", "wo": "を",
    # Standard palatalized moras
    "kya": "きゃ", "kyu": "きゅ", "kyo": "きょ",
    "gya": "ぎゃ", "gyu": "ぎゅ", "gyo": "ぎょ",
    "sya": "しゃ", "syu": "しゅ", "syo": "しょ",
    "sha": "しゃ", "shu": "しゅ", "sho": "しょ",
    "zya": "じゃ", "zyu": "じゅ", "zyo": "じょ",
    "ja": "じゃ", "ju": "じゅ", "jo": "じょ",
    "jya": "じゃ", "jyu": "じゅ", "jyo": "じょ",
    "tya": "ちゃ", "tyu": "ちゅ", "tyo": "ちょ",
    "cha": "ちゃ", "chu": "ちゅ", "cho": "ちょ",
    "dya": "ぢゃ", "dyu": "ぢゅ", "dyo": "ぢょ",
    "nya": "にゃ", "nyu": "にゅ", "nyo": "にょ",
    "hya": "ひゃ", "hyu": "ひゅ", "hyo": "ひょ",
    "bya": "びゃ", "byu": "びゅ", "byo": "びょ",
    "pya": "ぴゃ", "pyu": "ぴゅ", "pyo": "ぴょ",
    "mya": "みゃ", "myu": "みゅ", "myo": "みょ",
    "rya": "りゃ", "ryu": "りゅ", "ryo": "りょ",
}

# Extended loanword moras that occur in Japanese romaji text (katakana words)
LOANWORD_ROMAJI_MORAS: Dict[str, str] = {
    **CORE_ROMAJI_MORAS,
    "she": "しぇ", "je": "じぇ", "che": "ちぇ",
    "fa": "ふぁ", "fi": "ふぃ", "fe": "ふぇ", "fo": "ふぉ",
    "wi": "うぃ", "we": "うぇ",
    "thi": "てぃ", "dhi": "でぃ",
    "xa": "ぁ", "xi": "ぃ", "xu": "ぅ", "xe": "ぇ", "xo": "ぉ",
}

CORE_MORA_PREFIXES: Set[str] = set()
for _m in CORE_ROMAJI_MORAS:
    for _k in range(1, len(_m)):
        CORE_MORA_PREFIXES.add(_m[:_k])

GEMINATE_CONSONANTS = frozenset("kstpgzdbchfjmry")
VOWELS = frozenset("aiueo")


def is_core_romaji(word: str, allow_trailing_prefix: bool = False) -> bool:
    """Return True if lowercase ASCII `word` is valid core Japanese romaji.

    When `allow_trailing_prefix=True`, also returns True if `word` is a valid
    prefix of a Japanese romaji sequence (e.g. 'nat' -> 'na'+'t', 'sent' -> 'se'+'n'+'t',
    'king' -> 'ki'+'n'+'g', 'tag' -> 'ta'+'g').
    """
    n = len(word)
    if n == 0:
        return False
    # Quick character check: core romaji never contains l, q, v, x, or non-alpha
    # (note: 'c' only appears in 'ch', '-' represents choonpu 'ー')
    for ch in word:
        if ch not in "abcdefghijkmnoprstuwyz-":
            return False

    dp = [False] * (n + 1)
    dp[0] = True
    for i in range(n):
        if not dp[i]:
            continue
        # 0. Choonpu '-' (ー)
        if word[i] == "-":
            dp[i + 1] = True
            continue
        # 1. Exact mora match (len 1..3)
        for length in (1, 2, 3):
            if i + length <= n and word[i : i + length] in CORE_ROMAJI_MORAS:
                dp[i + length] = True
        # 2. 'n' as ん before non-vowel/non-y/non-n, or at end of string
        if word[i] == "n":
            if i + 1 == n:
                dp[i + 1] = True
            elif word[i + 1] not in "aiueoyn":
                dp[i + 1] = True
        # 3. Geminate consonant (促音 っ): e.g. kk, ss, tt, pp, cc, gg, bb, zz, dd, mm, jj, hh
        if i + 1 < n and word[i] == word[i + 1] and word[i] in "kstpcgbzdmjh":
            dp[i + 1] = True

    if dp[n]:
        return True

    if allow_trailing_prefix:
        # Check if any reachable position i < n has a trailing valid mora prefix
        for i in range(n):
            if not dp[i]:
                continue
            rem = word[i:]
            if rem in CORE_MORA_PREFIXES:
                return True
            # Geminate + prefix at end, e.g. 'natt' -> 'na' + 't' + 't', 'judd' -> 'ju' + 'd' + 'd'
            if len(rem) >= 2 and rem[0] == rem[1] and rem[0] in "kstpcgbzdmjh":
                if rem[1:] in CORE_MORA_PREFIXES or len(rem) == 2:
                    return True
    return False


def romaji_to_hiragana_all(word: str, limit: int = 8) -> Set[str]:
    """Convert a core-romaji string to possible hiragana reading(s)."""
    n = len(word)
    memo: Dict[int, List[str]] = {}

    def dfs(i: int) -> List[str]:
        if i == n:
            return [""]
        if i in memo:
            return memo[i]
        out: List[str] = []
        for length in (3, 2, 1):
            if i + length <= n:
                seg = word[i : i + length]
                kana = CORE_ROMAJI_MORAS.get(seg)
                if kana:
                    for tail in dfs(i + length):
                        out.append(kana + tail)
                        if len(out) >= limit:
                            break
            if len(out) >= limit:
                break
        if len(out) < limit and word[i] == "n":
            if i + 1 == n or word[i + 1] not in "aiueoyn":
                for tail in dfs(i + 1):
                    out.append("ん" + tail)
                    if len(out) >= limit:
                        break
        if len(out) < limit and i + 1 < n and word[i] == word[i + 1] and word[i] in "kstpc":
            for tail in dfs(i + 1):
                out.append("っ" + tail)
                if len(out) >= limit:
                    break
        memo[i] = out
        return out

    return set(dfs(0))


# ---------------------------------------------------------------------------
# Curated Whitelists & Guards
# ---------------------------------------------------------------------------

# Manual whitelist of 2-character uppercase abbreviations ONLY (100% CASE_SENSITIVE_ONLY).
# Lowercase 1-2 char entries are STRICTLY FORBIDDEN.
WHITELIST_2CHAR_CASE_SENSITIVE: Tuple[str, ...] = (
    # Computing / OS / Dev
    "OS", "AI", "UI", "UX", "PC", "IP", "DB", "VM", "PR", "CI", "CD",
    "Go", "C#", "IT", "IO", "JS", "TS", "Py", "QA", "PM", "MR", "ID",
    "VR", "AR", "XR", "ML", "DL", "RL", "CV", "IR", "FS", "GC", "FD",
    "TX", "RX", "AC", "DC", "RF", "BT", "FM", "AM", "TV", "AV", "HD",
    "SD", "LD", "MD", "LP", "EP", "DJ", "MC", "MV", "PV", "CM", "NG",
    "OK", "VS", "EX", "DX", "SP", "HP", "MP", "XP", "LV", "KO", "GG",
    "QR", "2D", "3D", "4K", "8K", "5G", "6G", "4G", "3G", "UV", "PE",
    "LF", "X1", "M1", "M2", "M3", "M4", "S3", "R2", "EC", "AD", "CA",
    "CN", "DN", "OU", "HA", "DR", "BI", "SI", "SE", "PG", "PL", "HR",
    "PR", "IR", "VP", "CX", "CS", "FX", "VC", "PE", "MA", "IP", "EU",
    "UN", "UK", "US", "JP", "KR", "TW", "HK", "SG", "AU", "NZ", "DE",
    "FR", "ES", "NL", "CH", "BR", "MX", "IN", "JR", "GT", "EV", "HV",
    "F1", "NY", "LA", "SF",
)

# 3-character uppercase acronyms (ALWAYS CASE_SENSITIVE_ONLY to prevent romaji collisions
# such as nat -> natteinai, api -> あぴ, ime -> いめ, ram -> らm, ssh -> irasshai).
WHITELIST_3CHAR_CASE_SENSITIVE: Tuple[str, ...] = (
    "NAT", "API", "CPU", "GPU", "NPU", "TPU", "APU", "SoC", "CLI", "GUI",
    "TUI", "TSF", "IME", "RAM", "ROM", "SSD", "HDD", "USB", "SSH", "SSL",
    "TLS", "VPN", "DNS", "CDN", "WAF", "IAM", "KMS", "RDS", "EC2", "EKS",
    "ECS", "VPC", "ALB", "NLB", "SNS", "SQS", "AWS", "GCP", "IBM", "AMD",
    "ARM", "LLM", "NLP", "CNN", "RNN", "GAN", "GPT", "VAE", "RAG", "MCP",
    "LSP", "DAP", "ABI", "ISA", "ELF", "DLL", "APK", "IPA", "DMG", "DEB",
    "RPM", "ISO", "IMG", "PNG", "JPG", "GIF", "SVG", "PDF",
    "CSV", "TSV", "XML", "SQL", "CSS", "PHP",
    "GEM", "AUR", "WSL", "OSX", "BSD", "GNU", "FHS", "X11", "XDG",
    "IPC", "RPC", "FFI", "JNI", "TTY", "PTY", "EOF", "EOL", "BOM", "HEX",
    "BIN", "OCT", "DEC", "QoS", "BGP", "RIP", "ARP", "NDP", "DoH", "DoT",
    "SNI", "CRL", "PKI", "HSM", "TPM", "TEE", "SGX", "SEV", "TDX", "XDP",
    "ACL", "MAC", "DAC", "JWT", "XSS", "RFC", "MIT", "GPL", "SLA", "SLO",
    "SLI", "KPI", "ROI", "B2B", "B2C", "IoT", "NFT", "DAO", "UTF", "JIS",
    "EUC", "BMP", "ICO", "WAV", "MP3", "MP4", "MKV", "AVI", "MOV", "OGG",
    "AAC", "FLV", "WMV", "RAW", "HDR", "SDR", "RGB", "HSV", "HSL", "YUV",
    "DPI", "PPI", "FPS", "TPS", "QPS", "RPS", "BPS", "LED", "LCD", "CRT",
    "IPS", "PWM", "ADC", "DAC", "SPI", "I2C", "CAN", "PCI", "ATX", "SFX",
    "ITX", "NAS", "SAN", "DAS", "UPS", "PDU", "KVM", "BMC", "PXE", "MBR",
    "LVM", "ZFS", "FAT", "SMB", "NFS", "FTP", "SCP", "RDP", "VNC", "NTP",
    "POP", "MVC", "MVP", "DDD", "TDD", "BDD", "OOP", "AOP", "DRY", "W3C",
    "NHK", "NTT", "ANA", "JAL", "URL", "URI", "URN", "DOM", "AST", "CFG",
    "SSA", "JIT", "AOT", "AVX", "SSE", "IDE", "SDK", "NDK", "JDK", "JRE",
    "JVM", "CLR", "C++", "x86", "x64", "TCP", "UDP", "WWW", "TTL", "MTU",
    "MSS", "SYN", "ACK", "FIN", "RST", "NAK",
)

# High-value lowercase 3-char CLI commands allowed in Tier 2 (NEVER Tier 1).
# Note: excludes 'nat', 'rie', 'pia', 'ssh' (SSH is CASE_SENSITIVE_ONLY), etc.
CURATED_3CHAR_TIER2_CLI: Set[str] = {
    "git", "vim", "awk", "sed", "tar", "zip", "npm", "npx", "pip",
    "gcc", "gdb", "zsh", "fzf", "bat", "exa", "eza", "jq",  # jq skipped by len<=2
    "top", "man", "cat", "cut", "env", "pwd", "tee", "dig", "scp",
    "ftp", "apt", "dnf", "yum", "apk", "nix", "bun", "tsc", "cpp", "lua",
    "css", "sql", "xml", "pdf", "png", "jpg", "svg", "gif", "mp3",
    "mp4", "csv", "tsv", "log", "src", "tmp", "usr", "var", "bin",
    "lib", "dev", "opt", "etc", "sys", "app", "web", "bug", "fix",
    "pkg", "cfg", "doc", "img", "dir", "hex", "raw", "str", "int",
    "fmt", "err", "ptr", "ref", "val", "obj", "arg", "cmd", "msg",
    "req", "res", "eof", "nil", "nan", "inf", "min", "max", "sum",
    "avg", "len", "idx", "key", "map", "set", "get", "add", "run",
}
CURATED_3CHAR_TIER2_CLI.discard("jq")

# Words that MUST NEVER be Tier 1 (always Tier 2 AMBIGUOUS_EN if kept).
FORCED_TIER2_WORDS: Set[str] = {
    "make", "take", "note", "name", "mono", "kaze", "sake", "kare",
    "hero", "hito", "sudo", "nano", "node", "code", "gode", "piano",
    "potato", "data", "date", "mode", "core", "role", "rule", "site",
    "time", "home", "page", "rate", "case", "base", "save", "game",
    "same", "came", "have", "give", "live", "move", "none", "done",
    "more", "safe", "size", "side", "wide", "mine", "fine", "nine",
    "wine", "tone", "bone", "zone", "wake", "bake", "cake", "fake",
    "lake", "rake", "hate", "late", "mate", "gate", "fate", "made",
    "hide", "ride", "tide", "bite", "kite", "bike", "hike", "like",
    "hope", "rope", "tape", "care", "dare", "fare", "hare", "mare",
    "rare", "ware", "bare", "tame", "fame", "dame", "mama", "papa",
    "nana", "hana", "kana", "yama", "kama", "sama", "tama", "kuma",
    "sara", "tara", "kara", "nara", "hara", "kono", "sore", "kore",
    "dake", "demo", "kedo", "koto", "moto", "toki", "naka", "hoka",
    "tame", "yori", "hodo", "suki", "baka", "kawa", "mori", "sora",
    "yuki", "haru", "natsu", "fuyu", "neko", "tori", "kami", "mizu",
    "kuro", "shiro", "akai", "shin", "zen", "zenn", "sony", "honda",
    "toyota", "yamaha", "subaru", "nissan", "sega", "seiko", "nikon",
    "hatena", "rakuten", "hitachi", "toshiba", "fujitsu", "nintendo",
    "qiita", "kyoto", "tokyo", "osaka",
}

# Explicit drop list (non-English noise or dangerous prefixes that must not match lowercase)
EXPLICIT_DROP_LOWER: Set[str] = {
    "rie", "pia", "pota", "gode", "kono", "sore", "kore", "dake",
    "nara", "kara", "tara", "sara", "mama", "kaze", "sake", "kare",
    "hito", "mono", "koto", "moto", "toki", "naka", "hoka", "tame",
    "yori", "hodo", "demo", "kedo", "nani", "dare", "doko", "koko",
    "soko", "itsu", "naze", "suki", "baka", "kawa", "mori", "sora",
    "yuki", "haru", "natsu", "fuyu", "neko", "tori", "kami", "mizu",
    "kuro", "shiro", "akai", "shin", "hana", "yama", "kama", "sama",
    "tama", "kuma", "nana", "kana", "hara", "momo", "sato", "kato",
    "ito", "ono", "oda", "abe", "asou", "taka", "naka", "moto",
    "kuda", "raku", "gaku", "taga", "katu", "deko", "dou", "zyou",
    "kyou", "shuu", "hen", "kan", "ton", "nai", "tei", "inai",
}

# Curated high-priority tech / product proper nouns to guarantee truecase & inclusion
CURATED_TECH_PROPER_NOUNS: Dict[str, int] = {
    # Canonical -> priority boost (lower = better)
    "GitHub": 100, "GitLab": 120, "TypeScript": 100, "JavaScript": 100,
    "Proxmox": 100, "ThinkPad": 110, "MacBook": 110, "iPhone": 100,
    "iPad": 110, "macOS": 100, "Windows": 100, "Linux": 100,
    "Android": 100, "Ubuntu": 100, "Debian": 110, "Fedora": 110,
    "ArchLinux": 130, "NixOS": 120, "FreeBSD": 120, "OpenBSD": 130,
    "Python": 100, "Rust": 100, "Golang": 120, "Java": 100,
    "Kotlin": 110, "Swift": 110, "Scala": 120, "Ruby": 110,
    "Perl": 130, "Haskell": 130, "Elixir": 130, "Erlang": 130,
    "Clojure": 130, "OCaml": 130, "Julia": 120, "Dart": 120,
    "Docker": 100, "Podman": 120, "Kubernetes": 100, "Terraform": 110,
    "Ansible": 110, "Vagrant": 130, "Jenkins": 120, "Grafana": 110,
    "Prometheus": 110, "Datadog": 120, "Sentry": 120, "Cloudflare": 100,
    "Vercel": 110, "Netlify": 120, "Heroku": 120, "Supabase": 110,
    "Firebase": 110, "OpenAI": 100, "ChatGPT": 100, "Claude": 100,
    "Gemini": 100, "Anthropic": 110, "DeepMind": 110, "HuggingFace": 120,
    "PyTorch": 100, "TensorFlow": 100, "ONNX": 120, "CUDA": 110,
    "PostgreSQL": 100, "Postgres": 110, "MySQL": 100, "MariaDB": 110,
    "SQLite": 100, "MongoDB": 110, "Redis": 100, "DuckDB": 120,
    "ClickHouse": 120, "Elasticsearch": 110, "Kafka": 110, "RabbitMQ": 120,
    "Nginx": 100, "Apache": 110, "Caddy": 120, "HAProxy": 120,
    "Traefik": 120, "Envoy": 120, "React": 100, "Next.js": 110,
    "Vue.js": 110, "Nuxt": 120, "Svelte": 110, "SvelteKit": 120,
    "Angular": 110, "Astro": 120, "SolidJS": 130, "Node.js": 100,
    "Deno": 120, "Vite": 110, "Webpack": 110, "Esbuild": 120,
    "Rollup": 120, "Babel": 120, "Prettier": 120, "ESLint": 110,
    "Tailwind": 110, "TailwindCSS": 120, "GraphQL": 110, "gRPC": 110,
    "WebAssembly": 110, "Wasm": 120, "WebGL": 120, "WebGPU": 120,
    "Vulkan": 110, "DirectX": 110, "OpenGL": 110, "LLVM": 110,
    "Clang": 110, "CMake": 100, "Ninja": 110, "Meson": 120,
    "Bazel": 120, "Gradle": 110, "Maven": 110, "Cargo": 110,
    "Pytest": 120, "Mypy": 120, "Ruff": 120, "FastAPI": 110,
    "Django": 110, "Flask": 110, "Spring": 110, "Laravel": 110,
    "Rails": 110, "VSCode": 100, "Neovim": 110, "Emacs": 110,
    "Xcode": 110, "IntelliJ": 110, "PyCharm": 110, "WebStorm": 120,
    "Sublime": 120, "Cursor": 110, "Obsidian": 110, "Notion": 110,
    "Figma": 110, "Blender": 110, "Godot": 110, "Unity": 110,
    "Unreal": 110, "Steam": 100, "Discord": 100, "Slack": 100,
    "Zoom": 100, "Teams": 110, "Spotify": 100, "Netflix": 100,
    "YouTube": 100, "Twitter": 100, "Bluesky": 110, "Mastodon": 120,
    "Reddit": 100, "Wikipedia": 100, "Google": 100, "Apple": 100,
    "Microsoft": 100, "Amazon": 100, "Meta": 110, "NVIDIA": 100,
    "Intel": 100, "Qualcomm": 110, "Mozilla": 110, "Firefox": 100,
    "Chrome": 100, "Chromium": 110, "Safari": 100, "Brave": 110,
    "Vivaldi": 120, "Opera": 110, "Edge": 110, "Wayland": 110,
    "Hyprland": 120, "Fcitx": 110, "Fcitx5": 110, "Mozc": 110,
    "Mokz": 100, "Tailscale": 110, "WireGuard": 110, "OpenVPN": 110,
    "OpenSSH": 110, "OpenSSL": 110, "systemd": 110, "Flatpak": 110,
    "Homebrew": 110, "Pacman": 110, "PowerShell": 110, "VirtualBox": 110,
    "VMware": 110, "QEMU": 110, "FFmpeg": 110, "ImageMagick": 120,
    "Pandoc": 120, "LaTeX": 110, "Markdown": 110, "JSON": 100,
    "YAML": 100, "TOML": 110, "HTML": 100, "HTTP": 100, "HTTPS": 100,
    "WordPress": 100, "Stripe": 110, "PayPal": 110, "PayPay": 110,
    "Pixiv": 110, "Mercari": 110, "Skeb": 120, "Fanza": 120,
    "LibreOffice": 110, "OneDrive": 110, "OneNote": 110, "SharePoint": 120,
    "WhatsApp": 110, "TikTok": 100, "LinkedIn": 110, "Instagram": 100,
    "Facebook": 100, "Dropbox": 110, "Trello": 110, "Jira": 110,
    "Confluence": 120, "Linear": 120, "Bitbucket": 120, "SourceForge": 130,
    "Codeberg": 130, "Alacritty": 120, "WezTerm": 120, "Ghostty": 120,
    "Zellij": 120, "Starship": 120, "Ripgrep": 120, "tmux": 100,
    "rsync": 100, "chmod": 100, "chown": 110, "grep": 100, "curl": 100,
    "wget": 100, "sudo": 100, "cmake": 100, "make": 100, "nano": 100,
    "node": 100, "code": 100, "piano": 100, "potato": 100,
    "config": 100, "commit": 100, "deploy": 100, "debug": 100,
    "script": 100, "plugin": 100, "kernel": 100, "socket": 100,
    "buffer": 100, "thread": 100, "stream": 100, "parser": 100,
    "render": 100, "shader": 110, "widget": 110, "layout": 100,
    "stdout": 110, "stderr": 110, "stdin": 110, "README": 100,
    "Makefile": 100, "Dockerfile": 100, "localhost": 100, "hostname": 110,
    "username": 110, "endpoint": 110, "callback": 110, "frontend": 100,
    "backend": 100, "workflow": 100, "pipeline": 100, "artifact": 110,
    "benchmark": 100, "profiler": 110, "compiler": 100, "debugger": 100,
    "terminal": 100, "protocol": 100, "firmware": 100, "hardware": 100,
    "software": 100, "middleware": 110, "database": 100, "metadata": 100,
    "snapshot": 100, "rollback": 110, "checksum": 110, "wildcard": 110,
    "symlink": 110, "dotfiles": 120, "toolchain": 110, "codebase": 110,
    "monorepo": 120, "submodule": 120, "worktree": 120, "rebase": 110,
    "squash": 110, "bisect": 120, "reflog": 120, "upstream": 110,
    "refactor": 100, "linter": 110, "formatter": 110, "bundler": 110,
    "Samsung": 110, "Lenovo": 110, "ASUS": 110, "Acer": 120, "Dell": 110,
    "Canon": 110, "Casio": 110, "Epson": 110, "Ricoh": 110, "Korg": 120,
    "Kyocera": 120, "Panasonic": 110, "Xiaomi": 110, "Huawei": 110,
    "OPPO": 120, "OnePlus": 120, "Tesla": 110, "SpaceX": 110,
    "PlayStation": 100, "Xbox": 100, "Switch": 110, "KenLM": 110,
    "Marisa": 120, "Unicode": 110, "ASCII": 110, "POSIX": 110,
    "UTF-8": 110, "x86_64": 120, "aarch64": 120, "arm64": 120,
    "WinUI": 120, "DirectWrite": 120, "Cygwin": 120, "MinGW": 120,
    "MSYS2": 120, "WSL2": 110, "BIOS": 110, "UEFI": 110, "NVMe": 110,
    "PCIe": 110, "SATA": 110, "HDMI": 110, "DHCP": 110, "ICMP": 110,
    "SMTP": 110, "IMAP": 110, "CORS": 110, "CSRF": 110, "UUID": 110,
    "GUID": 110, "MIME": 110, "JPEG": 110, "WebP": 110, "AVIF": 120,
    "FLAC": 110, "GZIP": 110, "ZSTD": 110, "OAuth": 110, "OIDC": 120,
    "SAML": 120, "RBAC": 120, "CRUD": 110, "RAID": 110, "VLAN": 110,
    "eBPF": 120, "DPDK": 120, "SELinux": 120, "AppArmor": 120,
}


@dataclass
class Candidate:
    key: str
    canonical: str
    sources: Set[str] = field(default_factory=set)
    en50k_rank: int = 999999
    mozc_cost: int = 999999
    curated_prio: int = 999999
    jawiki_seen: bool = False
    is_tldr: bool = False
    force_case_sensitive: bool = False


def ensure_cached(cache_dir: Path, allow_download: bool) -> Dict[str, Path]:
    cache_dir.mkdir(parents=True, exist_ok=True)
    mozc_dir = cache_dir / "mozc"
    mozc_dir.mkdir(parents=True, exist_ok=True)

    paths = {
        "jawiki": cache_dir / "jawiki-latest-all-titles-in-ns0.gz",
        "en50k": cache_dir / "en_50k.txt",
        "tldr": cache_dir / "tldr-pages.en.zip",
        "mozc_dir": mozc_dir,
    }

    def fetch(url: str, dst: Path) -> None:
        if dst.exists() and dst.stat().st_size > 0:
            return
        if not allow_download:
            raise FileNotFoundError(f"Missing cached file {dst} (re-run with --download)")
        print(f"  Downloading {url} -> {dst}")
        urllib.request.urlretrieve(url, dst)

    fetch(JAWIKI_URL, paths["jawiki"])
    fetch(EN50K_URL, paths["en50k"])
    fetch(TLDR_URL, paths["tldr"])
    for i in range(10):
        fetch(MOZC_BASE_URL.format(i), mozc_dir / f"dictionary{i:02d}.txt")

    return paths


def is_mixed_or_camel(s: str) -> bool:
    has_upper = any("A" <= c <= "Z" for c in s)
    has_lower = any("a" <= c <= "z" for c in s)
    if not (has_upper and has_lower):
        return False
    # True CamelCase (upper after index 0) or leading lower + upper (iPhone, macOS, eBPF)
    if any("A" <= c <= "Z" for c in s[1:]):
        return True
    return False


def choose_better_canonical(cur: str, new: str, new_src: str) -> str:
    """Prefer curated > CamelCase/MixedCase > jawiki/mozc proper case > lowercase."""
    if new_src == "curated":
        return new
    if cur == new:
        return cur
    if is_mixed_or_camel(cur) and not is_mixed_or_camel(new):
        return cur
    if is_mixed_or_camel(new) and not is_mixed_or_camel(cur):
        return new
    # If existing is all-lowercase and new is TitleCase from jawiki/mozc, keep lowercase
    # for common English words (handled later), or accept TitleCase for jawiki-only.
    return cur


def load_mozc(mozc_dir: Path) -> Tuple[Dict[str, int], Dict[str, Tuple[str, int]]]:
    """Return (yomi_min_cost, ascii_entries: lower -> (best_surface, min_cost))."""
    yomi_min_cost: Dict[str, int] = {}
    ascii_entries: Dict[str, Tuple[str, int]] = {}
    ascii_re = re.compile(r"^[A-Za-z][A-Za-z0-9._+#-]{2,24}$")
    hira_re = re.compile(r"^[\u3041-\u3096ー]+$")

    for i in range(10):
        path = mozc_dir / f"dictionary{i:02d}.txt"
        with path.open("r", encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) < 5:
                    continue
                yomi, cost_s, surface = parts[0], parts[3], parts[4]
                try:
                    cost = int(cost_s)
                except ValueError:
                    continue
                if hira_re.match(yomi):
                    prev = yomi_min_cost.get(yomi)
                    if prev is None or cost < prev:
                        yomi_min_cost[yomi] = cost
                if ascii_re.match(surface):
                    low = surface.lower()
                    prev_a = ascii_entries.get(low)
                    if prev_a is None or cost < prev_a[1]:
                        ascii_entries[low] = (surface, cost)
    return yomi_min_cost, ascii_entries


def load_tldr(tldr_zip: Path) -> Set[str]:
    cmds: Set[str] = set()
    cmd_re = re.compile(r"^[a-z][a-z0-9._+-]{2,24}$")
    with zipfile.ZipFile(tldr_zip, "r") as zf:
        for name in zf.namelist():
            if not (name.startswith("common/") or name.startswith("linux/")):
                continue
            if not name.endswith(".md"):
                continue
            base = Path(name).stem.lower()
            if cmd_re.match(base):
                cmds.add(base)
    return cmds


def load_en50k(en50k_path: Path, max_words: int = 20000) -> Dict[str, int]:
    """Return lower_word -> 1-based rank for top `max_words` pure-alpha words."""
    words: Dict[str, int] = {}
    alpha_re = re.compile(r"^[a-z]{3,24}$")
    rank = 0
    with en50k_path.open("r", encoding="utf-8", errors="ignore") as f:
        for line in f:
            parts = line.strip().split()
            if not parts:
                continue
            w = parts[0].lower()
            if not alpha_re.match(w):
                continue
            if w in words:
                continue
            rank += 1
            words[w] = rank
            if rank >= max_words:
                break
    return words


def load_jawiki(jawiki_gz: Path) -> Dict[str, str]:
    """Extract clean ASCII titles from jawiki-latest-all-titles-in-ns0.gz.

    Returns lower_key -> canonical_title.
    """
    # Avoid underscores (multi-word titles) and overly noisy punctuation
    title_re = re.compile(r"^[A-Za-z][A-Za-z0-9.+-]{2,24}$")
    # Reject catalog/ID patterns like NGC1234, HD12345, A123, B001, etc.
    id_noise_re = re.compile(r"^[A-Za-z]{1,4}\d{2,}$")
    # Reject strings with >1 dot/dash/plus or ending in punctuation (except C++/C#)
    bad_punct_re = re.compile(r"[.+-]{2,}|^[A-Za-z]*[-.]$")

    titles: Dict[str, str] = {}
    with gzip.open(jawiki_gz, "rt", encoding="utf-8", errors="ignore") as f:
        for idx, line in enumerate(f):
            if idx == 0 and line.strip() == "page_title":
                continue
            t = line.strip()
            if not title_re.match(t):
                continue
            if id_noise_re.match(t):
                continue
            if bad_punct_re.search(t):
                continue
            # Reject strings with digits unless they look like known tech/model patterns
            digit_count = sum(1 for c in t if c.isdigit())
            alpha_count = sum(1 for c in t if c.isalpha())
            if digit_count > 0 and (alpha_count < 3 or digit_count > 3):
                continue
            # Reject all-caps titles of length >= 5 unless short/reasonable
            if t.isupper() and len(t) > 6:
                continue
            low = t.lower()
            prev = titles.get(low)
            if prev is None:
                titles[low] = t
            else:
                # Prefer CamelCase over ALLCAPS or plain TitleCase
                if is_mixed_or_camel(t) and not is_mixed_or_camel(prev):
                    titles[low] = t
    return titles


def align64(val: int) -> int:
    return (val + 63) & ~63


def build_en_dict(
    cache_dir: Path,
    tsv_out: Path,
    bin_out: Path,
    target_max_entries: int = 36000,
    allow_download: bool = False,
) -> Dict[str, int]:
    paths = ensure_cached(cache_dir, allow_download=allow_download)

    print("[1/5] Loading Mozc OSS dictionary (readings + ASCII entries)...")
    mozc_yomi, mozc_ascii = load_mozc(paths["mozc_dir"])
    print(f"      Mozc hiragana readings: {len(mozc_yomi):,}, ASCII entries: {len(mozc_ascii):,}")

    print("[2/5] Loading tldr-pages, en_50k, and jawiki titles...")
    tldr_cmds = load_tldr(paths["tldr"])
    en50k = load_en50k(paths["en50k"], max_words=20000)
    jawiki = load_jawiki(paths["jawiki"])
    print(f"      tldr CLI cmds: {len(tldr_cmds):,}, en_50k: {len(en50k):,}, jawiki ASCII: {len(jawiki):,}")

    print("[3/5] Merging candidates and applying strict sanitization & Tier rules...")
    cands: Dict[str, Candidate] = {}

    def get_or_create(key: str, canonical: str, src: str) -> Candidate:
        c = cands.get(key)
        if c is None:
            c = Candidate(key=key, canonical=canonical)
            cands[key] = c
        else:
            c.canonical = choose_better_canonical(c.canonical, canonical, src)
        c.sources.add(src)
        return c

    # 3a. Curated short case-sensitive acronyms (2-char & 3-char)
    for w in WHITELIST_2CHAR_CASE_SENSITIVE:
        c = get_or_create(w.lower(), w, "curated")
        c.curated_prio = 50
        c.force_case_sensitive = True

    for w in WHITELIST_3CHAR_CASE_SENSITIVE:
        c = get_or_create(w.lower(), w, "curated")
        c.curated_prio = 60
        c.force_case_sensitive = True

    # 3b. Curated tech proper nouns
    for w, prio in CURATED_TECH_PROPER_NOUNS.items():
        c = get_or_create(w.lower(), w, "curated")
        c.curated_prio = min(c.curated_prio, prio)
        c.canonical = w  # Always honor curated truecase

    # 3c. tldr CLI commands
    for cmd in tldr_cmds:
        if len(cmd) <= 2:
            continue
        c = get_or_create(cmd, cmd, "tldr")
        c.is_tldr = True

    # 3d. en_50k general English words
    for w, rank in en50k.items():
        if len(w) <= 2:
            continue
        c = get_or_create(w, w, "en50k")
        c.en50k_rank = rank

    # 3e. Mozc ASCII entries
    for low, (surf, mcost) in mozc_ascii.items():
        if len(low) <= 2:
            continue
        c = get_or_create(low, surf, "mozc")
        c.mozc_cost = mcost
        if "en50k" not in c.sources and "tldr" not in c.sources and "curated" not in c.sources:
            c.canonical = surf

    # 3f. jawiki titles
    for low, title in jawiki.items():
        if len(low) <= 2:
            continue
        if low in cands:
            c = cands[low]
            c.sources.add("jawiki")
            c.jawiki_seen = True
            # Upgrade canonical to CamelCase if jawiki has true CamelCase (e.g. ThinkPad)
            if "curated" not in c.sources and is_mixed_or_camel(title) and not is_mixed_or_camel(c.canonical):
                c.canonical = title
        else:
            c = get_or_create(low, title, "jawiki")
            c.jawiki_seen = True

    # -----------------------------------------------------------------------
    # Deterministic Sanitization & Tier Classification
    # -----------------------------------------------------------------------
    # Final tuple: (key, canonical, tier, flags, base_cost, priority_score, reason)
    accepted: List[Tuple[str, str, int, int, int, float, str]] = []

    for key, c in cands.items():
        klen = len(key)

        # ABSOLUTE RULE 1: <= 2 chars ONLY if explicitly in curated CASE_SENSITIVE_ONLY whitelist
        if klen <= 2:
            if not c.force_case_sensitive:
                continue
            flags = FLAG_CASE_SENSITIVE_ONLY | FLAG_CLI_OR_TECH_TERM
            if c.canonical != key:
                flags |= FLAG_HAS_UPPERCASE_CANONICAL
            accepted.append((key, c.canonical, TIER2_AMBIGUOUS_EN, flags, 7800, 10.0, "whitelist_2char"))
            continue

        # Explicit drop list (unless forced case-sensitive acronym like NAT)
        if key in EXPLICIT_DROP_LOWER and not c.force_case_sensitive:
            continue

        # Check core romaji collision
        romaji_full = is_core_romaji(key, allow_trailing_prefix=False)
        romaji_prefix = romaji_full or is_core_romaji(key, allow_trailing_prefix=True)
        mozc_yomi_hit = False
        if romaji_full:
            for hira in romaji_to_hiragana_all(key):
                if hira in mozc_yomi:
                    mozc_yomi_hit = True
                    break

        # RULE 2: 3-character entries
        if klen == 3:
            if c.force_case_sensitive:
                flags = FLAG_CASE_SENSITIVE_ONLY | FLAG_CLI_OR_TECH_TERM
                if c.canonical != key:
                    flags |= FLAG_HAS_UPPERCASE_CANONICAL
                accepted.append((key, c.canonical, TIER2_AMBIGUOUS_EN, flags, 7900, 15.0, "whitelist_3char_cs"))
                continue
            if key in CURATED_3CHAR_TIER2_CLI:
                flags = FLAG_CLI_OR_TECH_TERM | FLAG_ALLOW_SUFFIX_PARTICLE
                canon = key  # CLI commands are lowercase
                accepted.append((key, canon, TIER2_AMBIGUOUS_EN, flags, 8500, 40.0, "cli_3char_t2"))
                continue
            # All other 3-char entries (noise like 'rie', 'pia', 'nat', etc.) are DROPPED
            continue

        # RULE 3: >= 4-character entries
        # Drop jawiki-only entries that look like pure Japanese romaji or all-caps noise
        jawiki_only = c.sources == {"jawiki"}
        if jawiki_only:
            if romaji_prefix or mozc_yomi_hit:
                continue
            if c.canonical.isupper():
                continue
            # For jawiki-only, require length >= 5 or CamelCase to avoid obscure 4-letter noise (e.g. POTA)
            if klen == 4 and not is_mixed_or_camel(c.canonical):
                continue
            # Require at least one vowel or CamelCase/tech punctuation
            if not any(ch in "aeiouy" for ch in key) and not is_mixed_or_camel(c.canonical):
                continue

        # Drop obscure 4-letter non-curated all-uppercase acronyms that collide with romaji
        if klen == 4 and c.canonical.isupper() and "curated" not in c.sources and "en50k" not in c.sources:
            if romaji_prefix:
                continue

        # Determine canonical form:
        # If it's a common lowercase English word (en_50k or tldr) and NOT curated/CamelCase,
        # keep lowercase so "server" doesn't become "Server" just because of jawiki TitleCase.
        canon = c.canonical
        if "curated" not in c.sources:
            if ("en50k" in c.sources or "tldr" in c.sources) and not is_mixed_or_camel(canon):
                canon = key

        # Determine Tier & Flags
        is_tech = ("curated" in c.sources) or c.is_tldr or is_mixed_or_camel(canon)
        flags = FLAG_ALLOW_SUFFIX_PARTICLE
        if canon != key:
            flags |= FLAG_HAS_UPPERCASE_CANONICAL
        if is_tech:
            flags |= FLAG_CLI_OR_TECH_TERM

        if key in FORCED_TIER2_WORDS or romaji_prefix or mozc_yomi_hit:
            # Must NOT be in Tier 1!
            # Only keep in Tier 2 if it's genuinely useful (curated, tldr, en_50k top 12000, or Mozc high-freq)
            if not (
                "curated" in c.sources
                or c.is_tldr
                or c.en50k_rank <= 12000
                or (c.mozc_cost <= 7000 and not mozc_yomi_hit)
            ):
                continue
            # If it's a pure Japanese romaji word that only appeared in en_50k tail (>3000) and mozc_yomi, drop it
            if mozc_yomi_hit and "curated" not in c.sources and not c.is_tldr and c.en50k_rank > 3000:
                continue
            tier = TIER2_AMBIGUOUS_EN
            # Cost band for Tier 2: 7500 .. 10800
            if "curated" in c.sources:
                base_cost = 7800
                prio = 100.0 + c.curated_prio
            elif c.is_tldr:
                base_cost = 8200
                prio = 200.0
            elif c.en50k_rank <= 12000:
                base_cost = 8000 + int(2500 * (c.en50k_rank / 12000.0))
                prio = 300.0 + c.en50k_rank * 0.1
            else:
                base_cost = 9500
                prio = 2000.0 + c.mozc_cost * 0.1
            reason = "forced_t2" if key in FORCED_TIER2_WORDS else ("mozc_yomi_t2" if mozc_yomi_hit else "romaji_prefix_t2")
            accepted.append((key, canon, tier, flags, base_cost, prio, reason))
        else:
            # Safe for Tier 1 (>= 4 chars, contains illegal Japanese romaji sequence!)
            tier = TIER1_SAFE_EN
            # Cost band for Tier 1: 2000 .. 4400
            if "curated" in c.sources:
                base_cost = 2100 + min(400, c.curated_prio)
                prio = 50.0 + c.curated_prio
                reason = "curated_t1"
            elif c.is_tldr:
                base_cost = 2500
                prio = 150.0
                reason = "tldr_t1"
            elif c.en50k_rank <= 20000:
                base_cost = 2400 + int(1600 * (c.en50k_rank / 20000.0))
                prio = 200.0 + c.en50k_rank * 0.08
                reason = "en50k_t1"
            elif "mozc" in c.sources:
                base_cost = 3200 + min(1000, max(0, c.mozc_cost // 10))
                prio = 1800.0 + c.mozc_cost * 0.1
                reason = "mozc_t1"
            else:
                # jawiki proper noun
                base_cost = 3600 if is_mixed_or_camel(canon) else 4100
                prio = (2200.0 if is_mixed_or_camel(canon) else 5000.0) + klen * 10.0
                reason = "jawiki_camel_t1" if is_mixed_or_camel(canon) else "jawiki_t1"
            accepted.append((key, canon, tier, flags, base_cost, prio, reason))

    # Sort by priority and trim to target_max_entries (30k-40k target)
    accepted.sort(key=lambda x: (x[5], x[0]))
    if len(accepted) > target_max_entries:
        accepted = accepted[:target_max_entries]

    # Sort alphabetically by key for deterministic TSV output
    accepted.sort(key=lambda x: x[0])

    # -----------------------------------------------------------------------
    # Write human-inspectable curated TSV
    # -----------------------------------------------------------------------
    print(f"[4/5] Writing curated TSV ({len(accepted):,} entries) -> {tsv_out}")
    tsv_out.parent.mkdir(parents=True, exist_ok=True)
    with tsv_out.open("w", encoding="utf-8") as f:
        f.write("key\tcanonical\ttier\tflags\tbase_cost\treason\n")
        for key, canon, tier, flags, cost, _prio, reason in accepted:
            f.write(f"{key}\t{canon}\t{tier}\t0x{flags:02x}\t{cost}\t{reason}\n")

    # -----------------------------------------------------------------------
    # Build MARISA-Trie & 64B-aligned en_dict.bin
    # -----------------------------------------------------------------------
    print(f"[5/5] Building MARISA-Trie and packing binary -> {bin_out}")
    keys = [row[0] for row in accepted]
    trie_bytes, key_to_id = build_marisa_bytes(keys)
    entry_count = len(accepted)
    assert len(key_to_id) == entry_count

    # Order entries by MARISA key ID (0 .. entry_count - 1)
    by_id: List[Optional[Tuple[str, str, int, int, int]]] = [None] * entry_count
    tier1_count = 0
    tier2_count = 0
    cs_only_count = 0
    for key, canon, tier, flags, cost, _prio, _reason in accepted:
        kid = key_to_id[key]
        by_id[kid] = (key, canon, tier, flags, cost)
        if tier == TIER1_SAFE_EN:
            tier1_count += 1
        else:
            tier2_count += 1
        if flags & FLAG_CASE_SENSITIVE_ONLY:
            cs_only_count += 1

    # Build deduplicated NUL-terminated string pool (only for canonical != key)
    string_pool = bytearray()
    string_offsets: Dict[str, int] = {}
    entry_table = bytearray(entry_count * ENTRY_STRIDE)

    for kid, item in enumerate(by_id):
        assert item is not None
        key, canon, tier, flags, cost = item
        if canon == key:
            canon_off = CANONICAL_SAME_AS_KEY
        else:
            off = string_offsets.get(canon)
            if off is None:
                off = len(string_pool)
                string_offsets[canon] = off
                string_pool.extend(canon.encode("utf-8"))
                string_pool.append(0)
            canon_off = off
        struct.pack_into("<IBBh", entry_table, kid * ENTRY_STRIDE, canon_off, tier, flags, cost)

    # Calculate 64-byte aligned section offsets
    header_size = 64
    marisa_offset = align64(header_size)
    marisa_size = len(trie_bytes)
    entry_table_offset = align64(marisa_offset + marisa_size)
    entry_table_size = len(entry_table)
    string_pool_offset = align64(entry_table_offset + entry_table_size)
    string_pool_size = len(string_pool)
    total_size = align64(string_pool_offset + string_pool_size)

    header = struct.pack(
        "<8sIIQIIQQIIII",
        MAGIC,
        FORMAT_VERSION,
        entry_count,
        marisa_offset,
        marisa_size,
        ENTRY_STRIDE,
        entry_table_offset,
        string_pool_offset,
        string_pool_size,
        tier1_count,
        tier2_count,
        0,  # reserved
    )
    assert len(header) == 64

    bin_out.parent.mkdir(parents=True, exist_ok=True)
    with bin_out.open("wb") as f:
        f.write(header)
        f.write(b"\x00" * (marisa_offset - len(header)))
        f.write(trie_bytes)
        f.write(b"\x00" * (entry_table_offset - (marisa_offset + marisa_size)))
        f.write(entry_table)
        f.write(b"\x00" * (string_pool_offset - (entry_table_offset + entry_table_size)))
        f.write(string_pool)
        f.write(b"\x00" * (total_size - (string_pool_offset + string_pool_size)))

    stats = {
        "total_entries": entry_count,
        "tier1_count": tier1_count,
        "tier2_count": tier2_count,
        "case_sensitive_only_count": cs_only_count,
        "marisa_bytes": marisa_size,
        "entry_table_bytes": entry_table_size,
        "string_pool_bytes": string_pool_size,
        "total_bytes": total_size,
    }
    print(
        f"Done! Entries={entry_count:,} (Tier1={tier1_count:,}, Tier2={tier2_count:,}, "
        f"CASE_SENSITIVE_ONLY={cs_only_count:,}), "
        f"en_dict.bin={total_size / 1024:.1f} KB "
        f"(MARISA={marisa_size / 1024:.1f} KB, Table={entry_table_size / 1024:.1f} KB, "
        f"Strings={string_pool_size / 1024:.1f} KB)"
    )
    return stats


def main() -> int:
    parser = argparse.ArgumentParser(description="Build curated English dictionary (en_dict.bin)")
    default_dir = Path(__file__).resolve().parent
    parser.add_argument("--cache-dir", type=Path, default=default_dir / "cache")
    parser.add_argument("--tsv-out", type=Path, default=default_dir / "en_dict_curated.tsv")
    parser.add_argument("--bin-out", type=Path, default=default_dir / "en_dict.bin")
    parser.add_argument("--max-entries", type=int, default=35000)
    parser.add_argument("--download", action="store_true", help="Download missing source files")
    args = parser.parse_args()

    build_en_dict(
        cache_dir=args.cache_dir,
        tsv_out=args.tsv_out,
        bin_out=args.bin_out,
        target_max_entries=args.max_entries,
        allow_download=args.download,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
