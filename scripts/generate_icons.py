#!/usr/bin/env python3
"""Generate multi-size PNG and ICO assets from assets/icons/mokz-*.svg.

Uses only Python stdlib + Pillow (no external SVG rasterizer required).
Respects SVG default fill-rule="nonzero" so overlapping strokes in 藻 stay
solid while counter-wound inner holes stay punched out.
Applies ~4% transparent padding around the 64x64 viewBox without modifying
the source SVG files.
"""

from __future__ import annotations

import io
import re
import struct
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import List, Sequence, Tuple

from PIL import Image

REPO_ROOT = Path(__file__).resolve().parent.parent
ICONS_DIR = REPO_ROOT / "assets" / "icons"
PNG_DIR = ICONS_DIR / "png"

VARIANTS = ("kelp", "dark", "light", "mono")
PNG_SIZES = (16, 24, 32, 48, 64, 128, 256)
ICO_SIZES = (16, 24, 32, 48, 64, 256)
PADDING_RATIO = 0.04  # ~4% transparent margin on each side
MASTER_SIZE = 1024

TOKEN_RE = re.compile(r"[MLHVZmlhvz]|[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?")
NS = {"svg": "http://www.w3.org/2000/svg"}

Point = Tuple[float, float]


def parse_hex_color(value: str) -> Tuple[int, int, int]:
    s = value.strip().lstrip("#")
    if len(s) == 3:
        s = "".join(ch * 2 for ch in s)
    if len(s) != 6:
        raise ValueError(f"Unsupported color format: {value!r}")
    return (int(s[0:2], 16), int(s[2:4], 16), int(s[4:6], 16))


def parse_pct_or_float(value: str, fallback: float) -> float:
    if not value:
        return fallback
    s = value.strip()
    if s.endswith("%"):
        return float(s[:-1]) / 100.0
    return float(s)


def parse_svg_path_polygons(d: str) -> List[List[Point]]:
    tokens = TOKEN_RE.findall(d)
    idx = 0
    cmd = ""
    cx = cy = 0.0
    sx = sy = 0.0
    subpaths: List[List[Point]] = []
    cur: List[Point] = []

    def next_num() -> float:
        nonlocal idx
        v = float(tokens[idx])
        idx += 1
        return v

    def is_num_next() -> bool:
        return idx < len(tokens) and not tokens[idx].isalpha()

    while idx < len(tokens):
        if tokens[idx].isalpha():
            cmd = tokens[idx]
            idx += 1
        if cmd in ("M", "m"):
            x = next_num()
            y = next_num()
            if cmd == "m":
                x += cx
                y += cy
            if cur:
                subpaths.append(cur)
            cur = [(x, y)]
            cx, cy = x, y
            sx, sy = x, y
            cmd = "L" if cmd == "M" else "l"
            while is_num_next():
                x = next_num()
                y = next_num()
                if cmd == "l":
                    x += cx
                    y += cy
                cur.append((x, y))
                cx, cy = x, y
        elif cmd in ("L", "l"):
            while is_num_next():
                x = next_num()
                y = next_num()
                if cmd == "l":
                    x += cx
                    y += cy
                cur.append((x, y))
                cx, cy = x, y
        elif cmd in ("H", "h"):
            while is_num_next():
                x = next_num()
                if cmd == "h":
                    x += cx
                cur.append((x, cy))
                cx = x
        elif cmd in ("V", "v"):
            while is_num_next():
                y = next_num()
                if cmd == "v":
                    y += cy
                cur.append((cx, y))
                cy = y
        elif cmd in ("Z", "z"):
            if cur:
                cur.append((sx, sy))
                subpaths.append(cur)
                cur = []
            cx, cy = sx, sy
            cmd = ""
        else:
            raise ValueError(f"Unsupported SVG path command: {cmd!r}")

    if cur:
        subpaths.append(cur)
    return subpaths


def parse_svg(svg_path: Path) -> Tuple[float, float, List[List[Point]], float, float, float, float, List[Tuple[float, Tuple[int, int, int]]]]:
    tree = ET.parse(svg_path)
    root = tree.getroot()
    vb_parts = [float(p) for p in root.attrib["viewBox"].replace(",", " ").split()]
    if len(vb_parts) != 4:
        raise ValueError(f"Unexpected viewBox in {svg_path}: {root.attrib['viewBox']!r}")
    _, _, vb_w, vb_h = vb_parts

    grad = root.find(".//svg:linearGradient", NS)
    if grad is None:
        raise ValueError(f"Missing linearGradient in {svg_path}")
    x1 = parse_pct_or_float(grad.attrib.get("x1", "0%"), 0.0)
    y1 = parse_pct_or_float(grad.attrib.get("y1", "0%"), 0.0)
    x2 = parse_pct_or_float(grad.attrib.get("x2", "100%"), 1.0)
    y2 = parse_pct_or_float(grad.attrib.get("y2", "100%"), 1.0)
    stops: List[Tuple[float, Tuple[int, int, int]]] = []
    for st in grad.findall("svg:stop", NS):
        off = parse_pct_or_float(st.attrib.get("offset", "0%"), 0.0)
        col = parse_hex_color(st.attrib["stop-color"])
        stops.append((off, col))
    stops.sort(key=lambda item: item[0])

    path_el = root.find(".//svg:path", NS)
    if path_el is None or "d" not in path_el.attrib:
        raise ValueError(f"Missing path element in {svg_path}")
    subpaths = parse_svg_path_polygons(path_el.attrib["d"])
    return vb_w, vb_h, subpaths, x1, y1, x2, y2, stops


def rasterize_nonzero_mask(
    subpaths: Sequence[Sequence[Point]],
    vb_w: float,
    vb_h: float,
    size: int,
    padding_ratio: float,
) -> Image.Image:
    """Exact scanline nonzero winding rasterizer (no external deps)."""
    scale = (1.0 - 2.0 * padding_ratio) * size
    sx = scale / vb_w
    sy = scale / vb_h
    ox = padding_ratio * size
    oy = padding_ratio * size

    # Build oriented non-horizontal edges: (ymin, ymax, x0, y0, dx_per_y, direction)
    edges: List[Tuple[float, float, float, float, float, int]] = []
    for poly in subpaths:
        if len(poly) < 2:
            continue
        pts = [(ox + p[0] * sx, oy + p[1] * sy) for p in poly]
        if pts[0] != pts[-1]:
            pts.append(pts[0])
        for i in range(len(pts) - 1):
            x0, y0 = pts[i]
            x1, y1 = pts[i + 1]
            if y0 == y1:
                continue
            if y0 < y1:
                edges.append((y0, y1, x0, y0, (x1 - x0) / (y1 - y0), 1))
            else:
                edges.append((y1, y0, x1, y1, (x0 - x1) / (y0 - y1), -1))

    buf = bytearray(size * size)
    for py in range(size):
        y = py + 0.5
        crossings: List[Tuple[float, int]] = []
        for ymin, ymax, ex0, ey0, slope, direction in edges:
            if ymin <= y < ymax:
                crossings.append((ex0 + (y - ey0) * slope, direction))
        if not crossings:
            continue
        crossings.sort(key=lambda item: item[0])
        winding = 0
        row_off = py * size
        for i in range(len(crossings) - 1):
            x_cur, d = crossings[i]
            winding += d
            if winding != 0:
                x_next = crossings[i + 1][0]
                px_start = max(0, int(x_cur + 0.5))
                px_end = min(size, int(x_next + 0.5))
                if px_end > px_start:
                    buf[row_off + px_start : row_off + px_end] = b"\xff" * (px_end - px_start)

    return Image.frombytes("L", (size, size), bytes(buf))


def interpolate_gradient(
    t: float,
    stops: Sequence[Tuple[float, Tuple[int, int, int]]],
) -> Tuple[int, int, int]:
    if t <= stops[0][0]:
        return stops[0][1]
    if t >= stops[-1][0]:
        return stops[-1][1]
    for i in range(len(stops) - 1):
        t0, c0 = stops[i]
        t1, c1 = stops[i + 1]
        if t0 <= t <= t1:
            span = t1 - t0
            u = (t - t0) / span if span > 0 else 0.0
            return (
                int(round(c0[0] + (c1[0] - c0[0]) * u)),
                int(round(c0[1] + (c1[1] - c0[1]) * u)),
                int(round(c0[2] + (c1[2] - c0[2]) * u)),
            )
    return stops[-1][1]


def build_gradient_rgb(
    size: int,
    x1: float,
    y1: float,
    x2: float,
    y2: float,
    stops: Sequence[Tuple[float, Tuple[int, int, int]]],
    padding_ratio: float,
) -> Image.Image:
    # Evaluate linearGradient in the SVG object bounding box (with the same ~4% margin)
    box_min = padding_ratio * size
    box_span = (1.0 - 2.0 * padding_ratio) * size
    gx = x2 - x1
    gy = y2 - y1
    denom = gx * gx + gy * gy
    if denom <= 0.0:
        denom = 1.0

    # Precompute 1D LUT for speed and smooth gradient
    lut_len = 1024
    lut = [interpolate_gradient(i / (lut_len - 1), stops) for i in range(lut_len)]

    rgb = bytearray(size * size * 3)
    inv_span = 1.0 / box_span
    idx = 0
    for py in range(size):
        ny = (py + 0.5 - box_min) * inv_span - y1
        term_y = ny * gy
        for px in range(size):
            nx = (px + 0.5 - box_min) * inv_span - x1
            t = (nx * gx + term_y) / denom
            if t < 0.0:
                t = 0.0
            elif t > 1.0:
                t = 1.0
            r, g, b = lut[int(t * (lut_len - 1) + 0.5)]
            rgb[idx] = r
            rgb[idx + 1] = g
            rgb[idx + 2] = b
            idx += 3
    return Image.frombytes("RGB", (size, size), bytes(rgb))


def write_png_ico(ico_path: Path, images: Sequence[Image.Image]) -> None:
    """Write Windows Vista+ multi-size PNG-in-ICO deterministically."""
    blobs: List[Tuple[int, int, bytes]] = []
    for img in images:
        buf = io.BytesIO()
        img.save(buf, format="PNG", optimize=True)
        blobs.append((img.width, img.height, buf.getvalue()))

    header = struct.pack("<HHH", 0, 1, len(blobs))
    dir_entries = bytearray()
    offset = 6 + 16 * len(blobs)
    payload = bytearray()
    for w, h, data in blobs:
        bw = 0 if w >= 256 else w
        bh = 0 if h >= 256 else h
        dir_entries += struct.pack("<BBBBHHII", bw, bh, 0, 0, 1, 32, len(data), offset)
        payload += data
        offset += len(data)

    ico_path.write_bytes(header + bytes(dir_entries) + bytes(payload))


def main() -> None:
    PNG_DIR.mkdir(parents=True, exist_ok=True)
    cached_mask: Image.Image | None = None
    cached_key: Tuple[float, float, Tuple[Tuple[Point, ...], ...]] | None = None

    for variant in VARIANTS:
        svg_path = ICONS_DIR / f"mokz-{variant}.svg"
        vb_w, vb_h, subpaths, x1, y1, x2, y2, stops = parse_svg(svg_path)
        key = (vb_w, vb_h, tuple(tuple(p) for p in subpaths))
        if cached_mask is None or cached_key != key:
            cached_mask = rasterize_nonzero_mask(subpaths, vb_w, vb_h, MASTER_SIZE, PADDING_RATIO)
            cached_key = key

        grad = build_gradient_rgb(MASTER_SIZE, x1, y1, x2, y2, stops, PADDING_RATIO)
        master = Image.new("RGBA", (MASTER_SIZE, MASTER_SIZE), (0, 0, 0, 0))
        master = Image.composite(grad.convert("RGBA"), master, cached_mask)

        rendered: dict[int, Image.Image] = {}
        for sz in PNG_SIZES:
            img = master.resize((sz, sz), Image.Resampling.LANCZOS)
            rendered[sz] = img
            png_path = PNG_DIR / f"mokz-{variant}-{sz}.png"
            img.save(png_path, format="PNG", optimize=True)

        ico_path = ICONS_DIR / f"mokz-{variant}.ico"
        write_png_ico(ico_path, [rendered[sz] for sz in ICO_SIZES])
        print(f"Generated {ico_path.relative_to(REPO_ROOT)} and {len(PNG_SIZES)} PNGs")


if __name__ == "__main__":
    main()
