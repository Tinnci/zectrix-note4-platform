#!/usr/bin/env python3
# /// script
# dependencies = ["pillow>=10.0,<12", "numpy>=1.26,<3"]
# ///
"""Prototype native multi-size (16/20/24px) 1bpp + 2bpp (4-gray) CJK font pack
generator (.n4fp) and Flash footprint benchmarker for Zectrix Note4 (ESP32-S3,
400x300 SSD2683 E-ink).

Usage:
    uv run tools/prototype-cjk-font-pack.py \
        --output build/sample_cjk.n4fp \
        --preview build/font_proto_preview.png \
        --benchmark-8500
"""

from __future__ import annotations

import argparse
import dataclasses
import math
import os
import struct
import sys
import zlib
from pathlib import Path
from typing import Iterable, Sequence

import numpy as np
from PIL import Image, ImageDraw, ImageFont

# ---------------------------------------------------------------------------
# .n4fp v1 binary format constants
# ---------------------------------------------------------------------------
N4FP_MAGIC = b"N4FP"
N4FP_VERSION = 1

COMP_RAW = 0
COMP_RLE = 1
COMP_ZLIB_CHUNK = 2

HEADER_FMT = "<4sHHIII3I"  # 32 bytes
FACE_FMT = "<BBBBbbBBIIIIIIIII"  # 40 bytes (8x1 + 8x4 = 40)
# Wait: count the I's in FACE_FMT:
# B(pixel_size) B(bpp) B(compression) B(flags)
# b(ascent) b(descent) B(line_height) B(chunk_glyphs)
# I(range_count) I(glyph_count) I(ranges_offset) I(metrics_offset)
# I(bitmap_offset) I(bitmap_size) I(chunk_count) I(reserved)
FACE_FMT = "<BBBBbbBB8I"  # 8 + 32 = 40 bytes
RANGE_FMT = "<III"  # 12 bytes: first_cp, count, first_glyph_index
METRIC_FMT = "<IHBBbbBB"  # 12 bytes: data_offset, data_size, w, h, x_off, y_off, adv, reserved
CHUNK_FMT = "<II"  # 8 bytes: offset, compressed_size

assert struct.calcsize(HEADER_FMT) == 32
assert struct.calcsize(FACE_FMT) == 40
assert struct.calcsize(RANGE_FMT) == 12
assert struct.calcsize(METRIC_FMT) == 12
assert struct.calcsize(CHUNK_FMT) == 8

FLASH_UNUSED_TAIL_BYTES = 0x1000000 - 0xD12000  # 3,072,000 bytes (2.93 MiB)
FLASH_ALIGNED_FONT_PART_BYTES = 0x1000000 - 0xD20000  # 3,014,656 bytes (2.875 MiB)

SAMPLE_PASSAGE = (
    "风从海上来，吹过墨水屏。"
    "鬱鬱葱葱，餐风露宿，警钟长鸣。"
    "天地玄黄，宇宙洪荒，日月盈昃，辰宿列张。"
    "电子书排版测试：16px / 20px / 24px，1bpp 与 2bpp 四阶灰度对比！"
    "「繁體與簡體」— 龍龜齉，书香致远…"
)

CANDIDATE_FONTS = [
    r"C:\Windows\Fonts\NotoSansSC-Regular.ttf",
    r"C:\Windows\Fonts\msyh.ttc",
    r"C:\Windows\Fonts\simhei.ttf",
    r"C:\Windows\Fonts\simsun.ttc",
    r"C:\Windows\Fonts\NotoSerifSC-VF.ttf",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/System/Library/Fonts/PingFang.ttc",
]


def discover_cjk_font(explicit: str | None) -> Path | None:
    if explicit:
        p = Path(explicit)
        if p.is_file():
            return p
        raise FileNotFoundError(f"Specified font not found: {explicit}")
    for candidate in CANDIDATE_FONTS:
        p = Path(candidate)
        if p.is_file():
            return p
    return None


# ---------------------------------------------------------------------------
# Byte-RLE codec (PackBits-style, identical to C++17 decoder)
# ---------------------------------------------------------------------------
def rle_encode(data: bytes) -> bytes:
    """Encode bytes using simple PackBits-style RLE.

    Control byte c:
      0..127   : copy next (c + 1) literal bytes
      128..255 : repeat next single byte ((c - 128) + 2) times (2..129)
    """
    n = len(data)
    if n == 0:
        return b""
    out = bytearray()
    i = 0
    while i < n:
        # Check for a repeat run of length >= 3 (or >= 2 if at end)
        run_len = 1
        while i + run_len < n and data[i + run_len] == data[i] and run_len < 129:
            run_len += 1
        if run_len >= 3:
            out.append(128 + (run_len - 2))
            out.append(data[i])
            i += run_len
        else:
            lit_start = i
            lit_len = 0
            while i < n and lit_len < 128:
                # Peek for a repeat run of >= 3
                r = 1
                while i + r < n and data[i + r] == data[i] and r < 3:
                    r += 1
                if r >= 3 and lit_len > 0:
                    break
                i += 1
                lit_len += 1
            out.append(lit_len - 1)
            out.extend(data[lit_start : lit_start + lit_len])
    return bytes(out)


def rle_decode(encoded: bytes, expected_len: int) -> bytes:
    out = bytearray()
    i = 0
    n = len(encoded)
    while i < n and len(out) < expected_len:
        ctrl = encoded[i]
        i += 1
        if ctrl < 128:
            count = ctrl + 1
            out.extend(encoded[i : i + count])
            i += count
        else:
            count = (ctrl - 128) + 2
            val = encoded[i]
            i += 1
            out.extend(bytes([val]) * count)
    return bytes(out)


# ---------------------------------------------------------------------------
# E-ink gamma-tuned rasterizer (1bpp and 2bpp 4-gray)
# ---------------------------------------------------------------------------
@dataclasses.dataclass
class RasterGlyph:
    codepoint: int
    width: int
    height: int
    x_offset: int
    y_offset: int
    advance: int
    raw_bitmap: bytes  # row-aligned MSB-first ink values


def pack_1bpp_rows(mask: np.ndarray) -> bytes:
    """Pack 2D bool/uint8 mask (H, W) into row-aligned MSB-first 1bpp bytes."""
    h, w = mask.shape
    if h == 0 or w == 0:
        return b""
    stride = (w + 7) // 8
    out = bytearray(h * stride)
    for y in range(h):
        row = mask[y]
        row_off = y * stride
        for x in range(w):
            if row[x]:
                out[row_off + (x >> 3)] |= 0x80 >> (x & 7)
    return bytes(out)


def pack_2bpp_rows(levels: np.ndarray) -> bytes:
    """Pack 2D uint8 ink levels (0..3) into row-aligned MSB-first 2bpp bytes.
    0 = transparent/white, 1 = light gray, 2 = dark gray, 3 = black ink.
    """
    h, w = levels.shape
    if h == 0 or w == 0:
        return b""
    stride = (w * 2 + 7) // 8
    out = bytearray(h * stride)
    for y in range(h):
        row = levels[y]
        row_off = y * stride
        for x in range(w):
            lv = int(row[x]) & 0x3
            if lv:
                out[row_off + (x >> 2)] |= lv << (6 - (x & 3) * 2)
    return bytes(out)


def quantize_eink_2bpp(coverage: np.ndarray, gamma: float = 0.85) -> np.ndarray:
    """Map continuous ink coverage [0.0, 1.0] to 2bpp E-ink ink levels {0, 1, 2, 3}.

    E-ink panels have ~15:1 contrast and slight optical dot gain on dark strokes;
    a gentle gamma (< 1.0 boosts mid-tone coverage slightly so thin CJK strokes
    don't break into pale gray) plus tuned thresholds yields crisp 4-gray text:
      - level 0 (white/bg):   c_g < 0.14
      - level 1 (light gray): 0.14 <= c_g < 0.42
      - level 2 (dark gray):  0.42 <= c_g < 0.72
      - level 3 (solid ink):  c_g >= 0.72
    """
    c = np.clip(coverage, 0.0, 1.0)
    cg = np.power(c, gamma, where=c > 0, out=np.zeros_like(c))
    levels = np.zeros(cg.shape, dtype=np.uint8)
    levels[cg >= 0.14] = 1
    levels[cg >= 0.42] = 2
    levels[cg >= 0.72] = 3
    return levels


def synthetic_glyph(cp: int, pixel_size: int, bpp: int) -> RasterGlyph:
    """Deterministic fallback glyph if no system CJK font is available."""
    is_wide = cp >= 0x2000
    adv = pixel_size if is_wide else max(1, pixel_size // 2)
    if cp == 0x20:
        return RasterGlyph(cp, 0, 0, 0, 0, adv, b"")
    w = max(1, adv - 2)
    h = max(1, pixel_size - 2)
    grid = np.zeros((h, w), dtype=np.float32)
    # Deterministic border + hash strokes
    grid[0, :] = 0.9
    grid[-1, :] = 0.9
    grid[:, 0] = 0.9
    grid[:, -1] = 0.9
    seed = (cp * 2654435761) & 0xFFFFFFFF
    for row in range(2, h - 2, 2):
        bits = (seed >> ((row * 3) % 24)) & 0xFF
        for col in range(2, w - 2):
            if (bits >> (col % 8)) & 1:
                grid[row, col] = 0.85
            elif (bits >> ((col + 1) % 8)) & 1:
                grid[row, col] = 0.45
    if bpp == 1:
        raw = pack_1bpp_rows(grid >= 0.5)
    else:
        raw = pack_2bpp_rows(quantize_eink_2bpp(grid))
    return RasterGlyph(cp, w, h, 1, 1, adv, raw)


class FontRasterizer:
    def __init__(self, font_path: Path | None, pixel_size: int, supersample: int = 4):
        self.font_path = font_path
        self.pixel_size = pixel_size
        self.supersample = supersample
        self.line_height = pixel_size + 4
        self.ascent = pixel_size - 1
        self.descent = self.line_height - self.ascent
        if font_path is not None:
            self.font_1x = ImageFont.truetype(str(font_path), pixel_size)
            self.font_ss = ImageFont.truetype(str(font_path), pixel_size * supersample)
        else:
            self.font_1x = None
            self.font_ss = None

    def rasterize(self, cp: int, bpp: int) -> RasterGlyph:
        if self.font_ss is None or self.font_1x is None:
            return synthetic_glyph(cp, self.pixel_size, bpp)

        ch = chr(cp)
        adv = max(1, int(round(self.font_1x.getlength(ch))))
        if cp == 0x20 or cp == 0x3000:
            return RasterGlyph(cp, 0, 0, 0, 0, adv, b"")

        # Canvas generously padded to capture any overhang / side bearings
        ss = self.supersample
        pad_x = 4
        canvas_w = max(adv, self.pixel_size) + pad_x * 2
        canvas_h = self.line_height + 4
        baseline = self.ascent + 2

        img = Image.new("L", (canvas_w * ss, canvas_h * ss), 0)
        draw = ImageDraw.Draw(img)
        draw.text((pad_x * ss, baseline * ss), ch, font=self.font_ss, fill=255, anchor="ls")
        down = img.resize((canvas_w, canvas_h), Image.Resampling.BOX)
        cov = np.asarray(down, dtype=np.float32) / 255.0

        if bpp == 1:
            pixels = (cov >= 0.5).astype(np.uint8)
        else:
            pixels = quantize_eink_2bpp(cov)

        nz = np.argwhere(pixels > 0)
        if nz.size == 0:
            return RasterGlyph(cp, 0, 0, 0, 0, adv, b"")

        top, left = int(nz[:, 0].min()), int(nz[:, 1].min())
        bottom, right = int(nz[:, 0].max()) + 1, int(nz[:, 1].max()) + 1
        cropped = pixels[top:bottom, left:right]
        h, w = cropped.shape
        x_off = max(-128, min(127, left - pad_x))
        y_off = max(-128, min(127, top - 2))

        raw = pack_1bpp_rows(cropped > 0) if bpp == 1 else pack_2bpp_rows(cropped)
        return RasterGlyph(cp, w, h, x_off, y_off, min(255, adv), raw)


# ---------------------------------------------------------------------------
# .n4fp binary pack builder
# ---------------------------------------------------------------------------
@dataclasses.dataclass
class FaceSpec:
    pixel_size: int
    bpp: int
    compression: int  # COMP_RAW, COMP_RLE, COMP_ZLIB_CHUNK
    chunk_glyphs: int = 64
    flags: int = 0


def build_ranges(sorted_cps: Sequence[int]) -> list[tuple[int, int, int]]:
    """Group sorted codepoints into contiguous (first_cp, count, first_glyph_index) ranges."""
    if not sorted_cps:
        return []
    ranges: list[tuple[int, int, int]] = []
    start = sorted_cps[0]
    count = 1
    glyph_idx = 0
    for cp in sorted_cps[1:]:
        if cp == start + count:
            count += 1
        else:
            ranges.append((start, count, glyph_idx))
            glyph_idx += count
            start = cp
            count = 1
    ranges.append((start, count, glyph_idx))
    return ranges


def encode_face_payload(
    glyphs: Sequence[RasterGlyph],
    compression: int,
    chunk_glyphs: int,
) -> tuple[bytes, bytes, int]:
    """Return (metrics_bytes, bitmap_payload_bytes, chunk_count)."""
    metrics_buf = bytearray()
    if compression == COMP_RAW:
        payload = bytearray()
        for g in glyphs:
            off = len(payload)
            payload.extend(g.raw_bitmap)
            metrics_buf.extend(
                struct.pack(
                    METRIC_FMT,
                    off,
                    len(g.raw_bitmap),
                    g.width,
                    g.height,
                    g.x_offset,
                    g.y_offset,
                    g.advance,
                    0,
                )
            )
        return bytes(metrics_buf), bytes(payload), 0

    if compression == COMP_RLE:
        payload = bytearray()
        for g in glyphs:
            enc = rle_encode(g.raw_bitmap)
            off = len(payload)
            payload.extend(enc)
            metrics_buf.extend(
                struct.pack(
                    METRIC_FMT,
                    off,
                    len(enc),
                    g.width,
                    g.height,
                    g.x_offset,
                    g.y_offset,
                    g.advance,
                    0,
                )
            )
        return bytes(metrics_buf), bytes(payload), 0

    if compression == COMP_ZLIB_CHUNK:
        cg = max(1, chunk_glyphs)
        chunk_count = (len(glyphs) + cg - 1) // cg
        chunk_blobs: list[bytes] = []
        for ci in range(chunk_count):
            chunk_raw = bytearray()
            for g in glyphs[ci * cg : (ci + 1) * cg]:
                in_chunk_off = len(chunk_raw)
                chunk_raw.extend(g.raw_bitmap)
                metrics_buf.extend(
                    struct.pack(
                        METRIC_FMT,
                        in_chunk_off,
                        len(g.raw_bitmap),
                        g.width,
                        g.height,
                        g.x_offset,
                        g.y_offset,
                        g.advance,
                        0,
                    )
                )
            chunk_blobs.append(zlib.compress(bytes(chunk_raw), level=9))

        table_size = chunk_count * struct.calcsize(CHUNK_FMT)
        chunk_table = bytearray()
        stream = bytearray()
        for blob in chunk_blobs:
            chunk_table.extend(struct.pack(CHUNK_FMT, table_size + len(stream), len(blob)))
            stream.extend(blob)
        return bytes(metrics_buf), bytes(chunk_table + stream), chunk_count

    raise ValueError(f"Unsupported compression mode: {compression}")


def build_n4fp(
    faces: Sequence[tuple[FaceSpec, FontRasterizer, list[RasterGlyph]]],
) -> bytes:
    header_size = struct.calcsize(HEADER_FMT)
    face_entry_size = struct.calcsize(FACE_FMT)
    cursor = header_size + len(faces) * face_entry_size

    face_entries = bytearray()
    body = bytearray()

    for spec, rast, glyphs in faces:
        # Ensure sorted by codepoint
        glyphs_sorted = sorted(glyphs, key=lambda g: g.codepoint)
        cps = [g.codepoint for g in glyphs_sorted]
        ranges = build_ranges(cps)
        ranges_bytes = b"".join(struct.pack(RANGE_FMT, f, c, idx) for f, c, idx in ranges)
        metrics_bytes, bitmap_bytes, chunk_count = encode_face_payload(
            glyphs_sorted, spec.compression, spec.chunk_glyphs
        )

        # 4-byte align each section
        def align4(buf: bytearray) -> None:
            rem = len(buf) & 3
            if rem:
                buf.extend(b"\x00" * (4 - rem))

        align4(body)
        ranges_offset = cursor + len(body)
        body.extend(ranges_bytes)

        align4(body)
        metrics_offset = cursor + len(body)
        body.extend(metrics_bytes)

        align4(body)
        bitmap_offset = cursor + len(body)
        body.extend(bitmap_bytes)

        face_entries.extend(
            struct.pack(
                FACE_FMT,
                spec.pixel_size,
                spec.bpp,
                spec.compression,
                spec.flags,
                rast.ascent,
                rast.descent,
                rast.line_height,
                spec.chunk_glyphs if spec.compression == COMP_ZLIB_CHUNK else 0,
                len(ranges),
                len(glyphs_sorted),
                ranges_offset,
                metrics_offset,
                bitmap_offset,
                len(bitmap_bytes),
                chunk_count,
                0,
            )
        )

    payload_after_header = bytes(face_entries) + bytes(body)
    total_size = header_size + len(payload_after_header)
    crc = zlib.crc32(payload_after_header) & 0xFFFFFFFF
    header = struct.pack(
        HEADER_FMT,
        N4FP_MAGIC,
        N4FP_VERSION,
        0,
        total_size,
        len(faces),
        crc,
        0,
        0,
        0,
    )
    return header + payload_after_header


# ---------------------------------------------------------------------------
# Codepoint sets
# ---------------------------------------------------------------------------
def sample_codepoints() -> list[int]:
    cps = set(range(0x20, 0x7F))
    for ch in SAMPLE_PASSAGE:
        if ord(ch) >= 0x20:
            cps.add(ord(ch))
    # Common CJK punctuation
    for cp in [
        0x3000, 0x3001, 0x3002, 0x3008, 0x3009, 0x300A, 0x300B,
        0x300C, 0x300D, 0x300E, 0x300F, 0x3010, 0x3011,
        0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2026,
        0xFF01, 0xFF08, 0xFF09, 0xFF0C, 0xFF1A, 0xFF1B, 0xFF1F,
    ]:
        cps.add(cp)
    cps.add(0xFFFD)  # replacement character
    return sorted(cps)


def benchmark_8500_codepoints() -> list[int]:
    """Build an 8,500-glyph set: ASCII (95) + CJK punctuation (~105) + 8,300 CJK Unified Ideographs."""
    cps = set(range(0x20, 0x7F))
    cps.update(range(0x2000, 0x2030))
    cps.update(range(0x3000, 0x3040))
    cps.update(range(0xFF01, 0xFF20))
    cps.add(0xFFFD)
    needed = 8500 - len(cps)
    # Use contiguous CJK Unified Ideographs starting at U+4E00 (standard BMP CJK block)
    cps.update(range(0x4E00, 0x4E00 + needed))
    return sorted(cps)


# ---------------------------------------------------------------------------
# Side-by-side PNG comparison renderer
# ---------------------------------------------------------------------------
def unpack_glyph_to_gray(g: RasterGlyph, bpp: int) -> np.ndarray:
    """Return 2D uint8 grayscale image (255=white, 0=black) for visualization."""
    if g.width == 0 or g.height == 0:
        return np.full((1, 1), 255, dtype=np.uint8)
    out = np.full((g.height, g.width), 255, dtype=np.uint8)
    if bpp == 1:
        stride = (g.width + 7) // 8
        for y in range(g.height):
            row_off = y * stride
            for x in range(g.width):
                if g.raw_bitmap[row_off + (x >> 3)] & (0x80 >> (x & 7)):
                    out[y, x] = 0
    else:
        # 2bpp ink: 0=white(255), 1=light gray(170), 2=dark gray(85), 3=black(0)
        lut = (255, 170, 85, 0)
        stride = (g.width * 2 + 7) // 8
        for y in range(g.height):
            row_off = y * stride
            for x in range(g.width):
                ink = (g.raw_bitmap[row_off + (x >> 2)] >> (6 - (x & 3) * 2)) & 0x3
                out[y, x] = lut[ink]
    return out


def render_preview_png(
    font_path: Path | None,
    preview_path: Path,
    glyph_maps: dict[tuple[int, int], tuple[FontRasterizer, dict[int, RasterGlyph]]],
) -> None:
    line_text = "风从海上来 鬱餐警 墨水屏排版 20/24px"
    zoom_chars = "鬱餐警风海"

    canvas_w = 720
    canvas_h = 460
    img = Image.new("L", (canvas_w, canvas_h), 255)
    draw = ImageDraw.Draw(img)
    label_font = ImageFont.load_default()

    def blit_line(y_top: int, size: int, bpp: int, scale_nn: float = 1.0) -> None:
        _, gmap = glyph_maps[(size, bpp)]
        pen_x = 18
        for ch in line_text:
            g = gmap.get(ord(ch))
            if g is None:
                continue
            if g.width > 0 and g.height > 0:
                arr = unpack_glyph_to_gray(g, bpp)
                patch = Image.fromarray(arr)
                if scale_nn != 1.0:
                    nw = max(1, int(round(g.width * scale_nn)))
                    nh = max(1, int(round(g.height * scale_nn)))
                    patch = patch.resize((nw, nh), Image.Resampling.NEAREST)
                    px = pen_x + int(round(g.x_offset * scale_nn))
                    py = y_top + int(round(g.y_offset * scale_nn))
                else:
                    px = pen_x + g.x_offset
                    py = y_top + g.y_offset
                # Alpha-composite non-white pixels onto white canvas
                patch_arr = np.asarray(patch)
                dst = np.asarray(img)
                h, w = patch_arr.shape
                y0, x0 = max(0, py), max(0, px)
                y1, x1 = min(canvas_h, py + h), min(canvas_w, px + w)
                if y1 > y0 and x1 > x0:
                    sub = patch_arr[y0 - py : y1 - py, x0 - px : x1 - px]
                    region = dst[y0:y1, x0:x1].copy()
                    region = np.minimum(region, sub)
                    img.paste(Image.fromarray(region), (x0, y0))
            pen_x += int(round(g.advance * scale_nn))

    rows = [
        ("1. Unifont-style 16px 1bpp -> 24px NN (current Large)", 16, 1, 1.5),
        ("2. Native 20px 1bpp (Fast partial turns)", 20, 1, 1.0),
        ("3. Native 24px 1bpp (Fast partial turns)", 24, 1, 1.0),
        ("4. Native 20px 2bpp 4-gray (Present2Bpp Quality)", 20, 2, 1.0),
        ("5. Native 24px 2bpp 4-gray (Present2Bpp Quality)", 24, 2, 1.0),
    ]

    font_label = font_path.name if font_path else "synthetic-fallback"
    draw.text((16, 8), f"Note4 CJK Font Pipeline Comparison (source: {font_label})", fill=0, font=label_font)
    draw.line([(16, 24), (canvas_w - 16, 24)], fill=160, width=1)

    y = 32
    for title, sz, bpp, scale in rows:
        draw.text((18, y), title, fill=80, font=label_font)
        blit_line(y + 14, sz, bpp, scale)
        y += 50

    # 4x zoomed dense-character comparison strip at bottom
    draw.line([(16, y + 4), (canvas_w - 16, y + 4)], fill=160, width=1)
    draw.text((18, y + 10), "4x Zoom on Dense Glyphs: [16px NN->24px] vs [24px 1bpp] vs [24px 2bpp 4-gray]", fill=0, font=label_font)
    zy = y + 28
    modes = [(16, 1, 1.5, "16->24 NN"), (24, 1, 1.0, "24px 1bpp"), (24, 2, 1.0, "24px 2bpp")]
    col_x = 18
    for sz, bpp, scale, tag in modes:
        draw.text((col_x, zy), tag, fill=80, font=label_font)
        _, gmap = glyph_maps[(sz, bpp)]
        gx = col_x
        for ch in zoom_chars[:2]:  # Show 鬱 and 餐 at 4x zoom
            g = gmap.get(ord(ch))
            if g and g.width > 0 and g.height > 0:
                arr = unpack_glyph_to_gray(g, bpp)
                patch = Image.fromarray(arr)
                if scale != 1.0:
                    patch = patch.resize(
                        (int(round(g.width * scale)), int(round(g.height * scale))),
                        Image.Resampling.NEAREST,
                    )
                zoomed = patch.resize((patch.width * 4, patch.height * 4), Image.Resampling.NEAREST)
                img.paste(zoomed, (gx, zy + 16))
                draw.rectangle([gx, zy + 16, gx + zoomed.width - 1, zy + 16 + zoomed.height - 1], outline=200)
                gx += zoomed.width + 10
        col_x += 235

    preview_path.parent.mkdir(parents=True, exist_ok=True)
    img.save(preview_path)


# ---------------------------------------------------------------------------
# Benchmark 8,500 glyphs across 16/20/24px x 1bpp/2bpp
# ---------------------------------------------------------------------------
def run_benchmark_8500(font_path: Path | None) -> None:
    cps = benchmark_8500_codepoints()
    ranges = build_ranges(cps)
    meta_bytes = (
        struct.calcsize(FACE_FMT)
        + len(ranges) * struct.calcsize(RANGE_FMT)
        + len(cps) * struct.calcsize(METRIC_FMT)
    )
    print(f"\n=== 8,500-Glyph Flash Footprint Benchmark (font: {font_path.name if font_path else 'synthetic'}) ===")
    print(f"Codepoints: {len(cps)} | Contiguous ranges: {len(ranges)} | Per-face metadata: {meta_bytes:,} B ({meta_bytes/1024:.1f} KiB)")
    print(f"{'Face':<12} {'Raw Bitmap':>12} {'Raw Total':>12} {'RLE Total':>12} {'Zlib64 Total':>13} {'% of 2.93MiB':>13}")
    print("-" * 78)

    totals_raw = {}
    totals_rle = {}
    totals_zlib = {}

    for size in (16, 20, 24):
        rast = FontRasterizer(font_path, size, supersample=2)
        for bpp in (1, 2):
            glyphs = [rast.rasterize(cp, bpp) for cp in cps]
            raw_bm = sum(len(g.raw_bitmap) for g in glyphs)
            _, rle_payload, _ = encode_face_payload(glyphs, COMP_RLE, 0)
            _, zlib_payload, _ = encode_face_payload(glyphs, COMP_ZLIB_CHUNK, 64)
            raw_total = meta_bytes + raw_bm
            rle_total = meta_bytes + len(rle_payload)
            zlib_total = meta_bytes + len(zlib_payload)
            key = (size, bpp)
            totals_raw[key] = raw_total
            totals_rle[key] = rle_total
            totals_zlib[key] = zlib_total
            pct = zlib_total * 100.0 / FLASH_UNUSED_TAIL_BYTES
            print(
                f"{size}px {bpp}bpp   "
                f"{raw_bm:>10,} B "
                f"{raw_total:>10,} B "
                f"{rle_total:>10,} B "
                f"{zlib_total:>11,} B "
                f"{pct:>11.1f}%"
            )

    print("-" * 78)
    # Combo summaries
    combos = [
        ("16+20+24px 1bpp only (3 faces)", [(16, 1), (20, 1), (24, 1)]),
        ("16+20+24px 2bpp only (3 faces, threshold->1bpp)", [(16, 2), (20, 2), (24, 2)]),
        ("All 6 faces (16/20/24px x 1bpp+2bpp)", [(16, 1), (16, 2), (20, 1), (20, 2), (24, 1), (24, 2)]),
    ]
    for label, keys in combos:
        r = sum(totals_raw[k] for k in keys) + 32
        l = sum(totals_rle[k] for k in keys) + 32
        z = sum(totals_zlib[k] for k in keys) + 32
        print(
            f"{label:<48} | Raw: {r/1024/1024:.2f} MiB | RLE: {l/1024/1024:.2f} MiB | "
            f"Zlib64: {z/1024/1024:.2f} MiB ({z*100.0/FLASH_UNUSED_TAIL_BYTES:.1f}% of 2.93 MiB tail)"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate .n4fp CJK font pack prototype & benchmark Flash budgets.")
    parser.add_argument("--font", type=str, default=None, help="Path to CJK TTF/TTC/OTF font file.")
    parser.add_argument("--output", type=Path, default=Path("sample_cjk.n4fp"), help="Output sample .n4fp path.")
    parser.add_argument("--preview", type=Path, default=None, help="Optional side-by-side comparison PNG path.")
    parser.add_argument("--benchmark-8500", action="store_true", help="Run 8,500-glyph Flash footprint benchmark.")
    args = parser.parse_args()

    font_path = discover_cjk_font(args.font)
    print(f"Using font: {font_path if font_path else 'synthetic fallback'}")

    cps = sample_codepoints()
    specs = [
        FaceSpec(16, 1, COMP_RAW),
        FaceSpec(16, 2, COMP_RLE),
        FaceSpec(20, 1, COMP_RAW),
        FaceSpec(20, 2, COMP_RLE),
        FaceSpec(24, 1, COMP_RAW),
        FaceSpec(24, 2, COMP_RLE),
    ]

    faces_data = []
    glyph_maps: dict[tuple[int, int], tuple[FontRasterizer, dict[int, RasterGlyph]]] = {}
    for spec in specs:
        rast = FontRasterizer(font_path, spec.pixel_size, supersample=4)
        glyphs = [rast.rasterize(cp, spec.bpp) for cp in cps]
        faces_data.append((spec, rast, glyphs))
        glyph_maps[(spec.pixel_size, spec.bpp)] = (rast, {g.codepoint: g for g in glyphs})

    pack_bytes = build_n4fp(faces_data)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(pack_bytes)
    print(f"Wrote sample .n4fp: {args.output} ({len(pack_bytes):,} bytes, {len(specs)} faces, {len(cps)} glyphs/face)")

    if args.preview:
        render_preview_png(font_path, args.preview, glyph_maps)
        print(f"Wrote preview PNG:  {args.preview}")

    if args.benchmark_8500:
        run_benchmark_8500(font_path)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
