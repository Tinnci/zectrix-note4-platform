#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Generate 400x300 hardware optical and ghosting calibration targets for the
Zectrix Note4 SSD2683 E-ink panel.

Outputs native 8-bit grayscale PNGs alongside packed Note4 1bpp (15,000 B,
MSB-first, 0=black, 1=white) and 2bpp (30,000 B, MSB-first 4px/byte,
0=black..3=white) binary framebuffers:

1. Hersch-Crete variable-period checkerboards (m in {1, 2, 4, 8, 16} px,
   exact 50% duty cycle) plus full-white (R_W) and full-black (R_K) patches.
2. ISO 12233 5.7-degree slanted-edge MTF target (slope 1:10) paired with a
   Phase-Sweep CJK target (phi=0 grid-locked vs phi=0.5 half-pixel offset).
3. IEC 62679-3-1 Bulk vs. Edge Ghosting target pair:
   - Frame A: high-contrast checkerboard + bulk bars + dense CJK text block.
   - Frame B: uniform mid-gray (2bpp) and uniform white (1bpp/2bpp) fields.

Usage:
    uv run tools/display-calibration/generate_epd_targets.py --output-dir build/epd-cal
"""

from __future__ import annotations

import argparse
import json
import math
import struct
import zlib
from pathlib import Path
from typing import Dict, List, Sequence, Tuple

PANEL_WIDTH = 400
PANEL_HEIGHT = 300
FRAME_1BPP_BYTES = (PANEL_WIDTH * PANEL_HEIGHT) // 8   # 15,000
FRAME_2BPP_BYTES = (PANEL_WIDTH * PANEL_HEIGHT) // 4   # 30,000
FRAME_4BPP_BYTES = (PANEL_WIDTH * PANEL_HEIGHT) // 2   # 60,000

HERSCH_CRETE_PERIODS = (1, 2, 4, 8, 16)


# ---------------------------------------------------------------------------
# Minimal dependency-free PNG encoder / decoder (grayscale & RGB/RGBA input)
# ---------------------------------------------------------------------------

def _png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(chunk_type + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def write_png_gray(path: Path | str, width: int, height: int, pixels: bytes | bytearray) -> None:
    """Write an 8-bit grayscale PNG file from row-major pixel bytes."""
    if len(pixels) != width * height:
        raise ValueError(f"Expected {width * height} pixels, got {len(pixels)}")
    raw_rows = bytearray()
    for y in range(height):
        raw_rows.append(0)  # Filter type 0 (None)
        start = y * width
        raw_rows.extend(pixels[start : start + width])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    idat = zlib.compress(bytes(raw_rows), level=6)
    png_bytes = (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", idat)
        + _png_chunk(b"IEND", b"")
    )
    Path(path).write_bytes(png_bytes)


def _paeth_predictor(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def read_png_gray(path: Path | str) -> Tuple[int, int, bytearray]:
    """Read an 8-bit non-interlaced PNG file and return (width, height, gray_bytes)."""
    data = Path(path).read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"Not a PNG file: {path}")

    pos = 8
    width = height = bit_depth = color_type = interlace = 0
    idat_chunks: List[bytes] = []
    while pos < len(data):
        length = struct.unpack(">I", data[pos : pos + 4])[0]
        ctype = data[pos + 4 : pos + 8]
        chunk_data = data[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, _comp, _filt, interlace = struct.unpack(
                ">IIBBBBB", chunk_data
            )
        elif ctype == b"IDAT":
            idat_chunks.append(chunk_data)
        elif ctype == b"IEND":
            break

    if bit_depth != 8 or interlace != 0:
        raise ValueError(
            f"Unsupported PNG format (bit_depth={bit_depth}, interlace={interlace})"
        )
    channels_map = {0: 1, 2: 3, 4: 2, 6: 4}
    if color_type not in channels_map:
        raise ValueError(f"Unsupported PNG color_type={color_type}")
    bpp = channels_map[color_type]
    stride = width * bpp
    raw = zlib.decompress(b"".join(idat_chunks))

    recon = bytearray(height * stride)
    src = 0
    for y in range(height):
        flt = raw[src]
        src += 1
        row_out = y * stride
        prev_out = (y - 1) * stride
        for i in range(stride):
            x = raw[src + i]
            a = recon[row_out + i - bpp] if i >= bpp else 0
            b = recon[prev_out + i] if y > 0 else 0
            c = recon[prev_out + i - bpp] if (y > 0 and i >= bpp) else 0
            if flt == 0:
                val = x
            elif flt == 1:
                val = (x + a) & 0xFF
            elif flt == 2:
                val = (x + b) & 0xFF
            elif flt == 3:
                val = (x + ((a + b) >> 1)) & 0xFF
            elif flt == 4:
                val = (x + _paeth_predictor(a, b, c)) & 0xFF
            else:
                raise ValueError(f"Unsupported PNG filter type {flt}")
            recon[row_out + i] = val
        src += stride

    if color_type == 0:
        return width, height, recon

    gray = bytearray(width * height)
    if color_type == 4:  # Gray + Alpha
        for idx in range(width * height):
            gray[idx] = recon[idx * 2]
    else:  # RGB (2) or RGBA (6)
        for idx in range(width * height):
            base = idx * bpp
            r, g, b = recon[base], recon[base + 1], recon[base + 2]
            gray[idx] = (77 * r + 150 * g + 29 * b + 128) >> 8
    return width, height, gray


# ---------------------------------------------------------------------------
# Note4 SSD2683 framebuffer packing / unpacking (see docs/EPD_API.md)
# ---------------------------------------------------------------------------

def pack_1bpp(
    pixels: bytes | bytearray,
    width: int = PANEL_WIDTH,
    height: int = PANEL_HEIGHT,
    threshold: int = 128,
) -> bytes:
    """Pack grayscale pixels into Note4 1bpp format (MSB first, 0=black, 1=white)."""
    if len(pixels) != width * height:
        raise ValueError(f"Expected {width * height} pixels, got {len(pixels)}")
    row_bytes = (width + 7) // 8
    out = bytearray(row_bytes * height)
    for y in range(height):
        row_in = y * width
        row_out = y * row_bytes
        for bx in range(row_bytes):
            byte_val = 0
            x0 = bx * 8
            for bit in range(8):
                x = x0 + bit
                if x < width and pixels[row_in + x] >= threshold:
                    byte_val |= 0x80 >> bit
            out[row_out + bx] = byte_val
    return bytes(out)


def unpack_1bpp(
    data: bytes | bytearray,
    width: int = PANEL_WIDTH,
    height: int = PANEL_HEIGHT,
) -> bytearray:
    """Unpack Note4 1bpp buffer back to 0/255 grayscale pixels."""
    row_bytes = (width + 7) // 8
    if len(data) != row_bytes * height:
        raise ValueError(f"Expected {row_bytes * height} bytes, got {len(data)}")
    out = bytearray(width * height)
    for y in range(height):
        row_in = y * row_bytes
        row_out = y * width
        for x in range(width):
            byte_val = data[row_in + (x >> 3)]
            bit = (byte_val >> (7 - (x & 7))) & 1
            out[row_out + x] = 255 if bit else 0
    return out


def pack_2bpp(
    pixels: bytes | bytearray,
    width: int = PANEL_WIDTH,
    height: int = PANEL_HEIGHT,
) -> bytes:
    """Pack grayscale pixels into Note4 2bpp format (4 MSB-first pixels/byte, 0=black..3=white)."""
    if len(pixels) != width * height:
        raise ValueError(f"Expected {width * height} pixels, got {len(pixels)}")
    row_bytes = (width + 3) // 4
    out = bytearray(row_bytes * height)
    for y in range(height):
        row_in = y * width
        row_out = y * row_bytes
        for bx in range(row_bytes):
            byte_val = 0
            x0 = bx * 4
            for sub in range(4):
                x = x0 + sub
                if x < width:
                    level = (pixels[row_in + x] * 3 + 127) // 255
                else:
                    level = 3
                byte_val |= (level & 0x03) << (6 - 2 * sub)
            out[row_out + bx] = byte_val
    return bytes(out)


def unpack_2bpp(
    data: bytes | bytearray,
    width: int = PANEL_WIDTH,
    height: int = PANEL_HEIGHT,
) -> bytearray:
    """Unpack Note4 2bpp buffer back to 0/85/170/255 grayscale pixels."""
    row_bytes = (width + 3) // 4
    if len(data) != row_bytes * height:
        raise ValueError(f"Expected {row_bytes * height} bytes, got {len(data)}")
    lut = (0, 85, 170, 255)
    out = bytearray(width * height)
    for y in range(height):
        row_in = y * row_bytes
        row_out = y * width
        for x in range(width):
            byte_val = data[row_in + (x >> 2)]
            shift = 6 - 2 * (x & 3)
            out[row_out + x] = lut[(byte_val >> shift) & 0x03]
    return out


def pack_4bpp(
    pixels: bytes | bytearray,
    width: int = PANEL_WIDTH,
    height: int = PANEL_HEIGHT,
) -> bytes:
    """Pack grayscale pixels into Note4 4bpp format (high nibble=left, 0=black..15=white)."""
    if len(pixels) != width * height:
        raise ValueError(f"Expected {width * height} pixels, got {len(pixels)}")
    row_bytes = (width + 1) // 2
    out = bytearray(row_bytes * height)
    for y in range(height):
        row_in = y * width
        row_out = y * row_bytes
        for bx in range(row_bytes):
            x0 = bx * 2
            hi = (pixels[row_in + x0] * 15 + 127) // 255
            lo = (pixels[row_in + x0 + 1] * 15 + 127) // 255 if (x0 + 1) < width else 15
            out[row_out + bx] = ((hi & 0x0F) << 4) | (lo & 0x0F)
    return bytes(out)


def unpack_4bpp(
    data: bytes | bytearray,
    width: int = PANEL_WIDTH,
    height: int = PANEL_HEIGHT,
) -> bytearray:
    """Unpack Note4 4bpp buffer back to 0..255 grayscale pixels."""
    row_bytes = (width + 1) // 2
    if len(data) != row_bytes * height:
        raise ValueError(f"Expected {row_bytes * height} bytes, got {len(data)}")
    out = bytearray(width * height)
    for y in range(height):
        row_in = y * row_bytes
        row_out = y * width
        for x in range(width):
            byte_val = data[row_in + (x >> 1)]
            nibble = (byte_val >> 4) if (x & 1) == 0 else (byte_val & 0x0F)
            out[row_out + x] = nibble * 17
    return out


# ---------------------------------------------------------------------------
# Analytical dense CJK stroke glyphs for deterministic subpixel phase sweeps
# ---------------------------------------------------------------------------
# Each glyph is defined on a 16x16 logical pixel grid as a list of
# (x0, y0, x1, y1, thickness) stroke segments in native pixel units.
# High-density ideographs (國, 墨, 永, 書, 畫, 繁, 田, 讀-like structural strokes)
# stress horizontal, vertical, enclosed-counter, and diagonal legibility.

CJK_STROKE_GLYPHS: Dict[str, List[Tuple[float, float, float, float, float]]] = {
    # 國 (enclosure + 戈/口 inner structure)
    "國": [
        (1.0, 1.0, 14.0, 1.0, 1.0), (1.0, 14.0, 14.0, 14.0, 1.0),
        (1.0, 1.0, 1.0, 14.0, 1.0), (14.0, 1.0, 14.0, 14.0, 1.0),
        (3.0, 4.0, 12.0, 4.0, 1.0), (3.0, 6.0, 7.0, 6.0, 1.0),
        (3.0, 9.0, 7.0, 9.0, 1.0), (3.0, 6.0, 3.0, 9.0, 1.0),
        (7.0, 6.0, 7.0, 9.0, 1.0), (3.0, 12.0, 8.0, 11.0, 1.0),
        (9.0, 2.0, 12.0, 12.0, 1.0), (12.0, 6.0, 9.0, 11.0, 1.0),
    ],
    # 墨 (黑 over 土 — dense horizontal bars + dots)
    "墨": [
        (3.0, 1.0, 12.0, 1.0, 1.0), (3.0, 5.0, 12.0, 5.0, 1.0),
        (3.0, 1.0, 3.0, 5.0, 1.0), (12.0, 1.0, 12.0, 5.0, 1.0),
        (7.5, 1.0, 7.5, 9.0, 1.0), (4.0, 3.0, 11.0, 3.0, 1.0),
        (2.0, 7.0, 13.0, 7.0, 1.0), (1.0, 9.0, 14.0, 9.0, 1.0),
        (2.0, 10.5, 2.0, 11.5, 1.0), (6.0, 10.5, 6.0, 11.5, 1.0),
        (9.5, 10.5, 9.5, 11.5, 1.0), (13.0, 10.5, 13.0, 11.5, 1.0),
        (4.0, 12.5, 11.0, 12.5, 1.0), (7.5, 11.5, 7.5, 14.5, 1.0),
        (1.0, 14.5, 14.0, 14.5, 1.0),
    ],
    # 書 (dense parallel horizontals + central spine + 日)
    "書": [
        (3.0, 2.0, 12.0, 2.0, 1.0), (1.0, 4.0, 14.0, 4.0, 1.0),
        (3.0, 6.0, 12.0, 6.0, 1.0), (2.0, 8.0, 13.0, 8.0, 1.0),
        (1.0, 10.0, 14.0, 10.0, 1.0), (7.5, 1.0, 7.5, 10.0, 1.0),
        (12.0, 2.0, 12.0, 6.0, 1.0),
        (3.0, 11.5, 12.0, 11.5, 1.0), (3.0, 13.0, 12.0, 13.0, 1.0),
        (3.0, 14.5, 12.0, 14.5, 1.0), (3.0, 11.5, 3.0, 14.5, 1.0),
        (12.0, 11.5, 12.0, 14.5, 1.0),
    ],
    # 畫 (聿 + 田 + 凵 — dense grid + parallels)
    "畫": [
        (3.0, 1.5, 12.0, 1.5, 1.0), (1.0, 3.5, 14.0, 3.5, 1.0),
        (3.0, 5.5, 12.0, 5.5, 1.0), (7.5, 0.5, 7.5, 13.0, 1.0),
        (3.0, 7.5, 12.0, 7.5, 1.0), (3.0, 10.0, 12.0, 10.0, 1.0),
        (3.0, 12.5, 12.0, 12.5, 1.0), (3.0, 7.5, 3.0, 12.5, 1.0),
        (12.0, 7.5, 12.0, 12.5, 1.0),
        (1.0, 10.0, 1.0, 14.5, 1.0), (14.0, 10.0, 14.0, 14.5, 1.0),
        (1.0, 14.5, 14.0, 14.5, 1.0),
    ],
    # 永 (Eight Principles of Yong — dot, horizontal, vertical, hook, diagonals)
    "永": [
        (6.0, 1.0, 8.5, 2.5, 1.0), (4.0, 4.0, 8.0, 4.0, 1.0),
        (8.0, 4.0, 8.0, 14.0, 1.0), (6.0, 13.5, 8.0, 14.5, 1.0),
        (2.0, 7.0, 6.0, 7.0, 1.0), (6.0, 7.0, 2.0, 13.0, 1.0),
        (13.0, 5.0, 9.0, 8.0, 1.0), (8.0, 7.5, 14.0, 13.5, 1.0),
    ],
    # 繁 (dense upper/lower multi-stroke structure)
    "繁": [
        (2.0, 2.0, 7.0, 2.0, 1.0), (2.0, 5.0, 7.0, 5.0, 1.0),
        (2.0, 2.0, 2.0, 7.0, 1.0), (7.0, 2.0, 7.0, 7.0, 1.0),
        (4.5, 2.0, 4.5, 7.0, 1.0),
        (9.0, 2.0, 14.0, 2.0, 1.0), (10.0, 2.0, 14.0, 7.0, 1.0),
        (13.0, 2.0, 9.0, 7.0, 1.0),
        (3.0, 9.0, 12.0, 9.0, 1.0), (2.0, 11.5, 13.0, 11.5, 1.0),
        (7.5, 8.0, 7.5, 14.5, 1.0), (4.0, 12.5, 2.0, 14.5, 1.0),
        (11.0, 12.5, 13.5, 14.5, 1.0),
    ],
    # 讀 (speech radical + dense right side)
    "讀": [
        (2.0, 2.0, 4.0, 2.0, 1.0), (1.0, 4.5, 5.0, 4.5, 1.0),
        (1.5, 7.0, 4.5, 7.0, 1.0), (1.5, 9.5, 4.5, 9.5, 1.0),
        (1.5, 11.5, 4.5, 11.5, 1.0), (1.5, 14.0, 4.5, 14.0, 1.0),
        (1.5, 11.5, 1.5, 14.0, 1.0), (4.5, 11.5, 4.5, 14.0, 1.0),
        (7.0, 2.0, 14.0, 2.0, 1.0), (10.5, 1.0, 10.5, 4.5, 1.0),
        (7.0, 4.5, 14.0, 4.5, 1.0), (7.0, 7.0, 14.0, 7.0, 1.0),
        (7.0, 9.5, 14.0, 9.5, 1.0), (7.0, 12.0, 14.0, 12.0, 1.0),
        (7.0, 7.0, 7.0, 12.0, 1.0), (14.0, 7.0, 14.0, 12.0, 1.0),
        (9.0, 12.5, 7.0, 14.5, 1.0), (12.0, 12.5, 14.0, 14.5, 1.0),
    ],
    # 體 (bone radical + dense 豐)
    "體": [
        (1.0, 1.5, 5.0, 1.5, 1.0), (1.0, 1.5, 1.0, 14.5, 1.0),
        (5.0, 1.5, 5.0, 14.5, 1.0), (1.0, 5.5, 5.0, 5.5, 1.0),
        (1.0, 9.0, 5.0, 9.0, 1.0), (1.0, 12.0, 5.0, 12.0, 1.0),
        (7.0, 2.5, 14.0, 2.5, 1.0), (7.0, 5.0, 14.0, 5.0, 1.0),
        (7.0, 7.5, 14.0, 7.5, 1.0), (9.0, 1.0, 9.0, 7.5, 1.0),
        (12.0, 1.0, 12.0, 7.5, 1.0),
        (7.0, 10.0, 14.0, 10.0, 1.0), (8.0, 12.0, 13.0, 12.0, 1.0),
        (7.0, 14.5, 14.0, 14.5, 1.0), (8.0, 10.0, 8.0, 12.0, 1.0),
        (13.0, 10.0, 13.0, 12.0, 1.0),
    ],
}

CJK_GLYPH_ORDER = tuple(CJK_STROKE_GLYPHS.keys())


def _dist_point_to_segment(
    px: float, py: float, x0: float, y0: float, x1: float, y1: float
) -> float:
    dx = x1 - x0
    dy = y1 - y0
    seg_len_sq = dx * dx + dy * dy
    if seg_len_sq <= 1e-12:
        return math.hypot(px - x0, py - y0)
    t = ((px - x0) * dx + (py - y0) * dy) / seg_len_sq
    if t < 0.0:
        t = 0.0
    elif t > 1.0:
        t = 1.0
    proj_x = x0 + t * dx
    proj_y = y0 + t * dy
    return math.hypot(px - proj_x, py - proj_y)


def rasterize_cjk_glyph(
    glyph_name: str,
    cell_size: int = 16,
    phase: Tuple[float, float] = (0.0, 0.0),
    oversample: int = 4,
) -> List[List[int]]:
    """Rasterize a dense CJK glyph into a cell_size x cell_size 8-bit grayscale grid.

    Subpixel phase (phi_x, phi_y) shifts stroke centers in native pixel units before
    oversampled box-filtering down to native pixels:
      - phase=(0.0, 0.0): grid-locked strokes (crisp full-contrast pixels).
      - phase=(0.5, 0.5): half-pixel shifted strokes (straddling adjacent pixels).
    """
    strokes = CJK_STROKE_GLYPHS[glyph_name]
    scale = cell_size / 16.0
    phi_x, phi_y = phase
    inv_os = 1.0 / oversample
    denom = oversample * oversample

    # Pre-scale strokes into native pixel coordinates with phase shift.
    # For grid-locked phase=(0, 0), integer stroke coordinates sit on pixel centers
    # (coord + 0.5) so a thickness=1.0 stroke covers exactly [coord, coord+1).
    scaled = [
        (
            x0 * scale + 0.5 + phi_x,
            y0 * scale + 0.5 + phi_y,
            x1 * scale + 0.5 + phi_x,
            y1 * scale + 0.5 + phi_y,
            0.5 * thick * scale,
        )
        for (x0, y0, x1, y1, thick) in strokes
    ]

    grid = [[255] * cell_size for _ in range(cell_size)]
    for py in range(cell_size):
        for px in range(cell_size):
            hits = 0
            for sy in range(oversample):
                cy = py + (sy + 0.5) * inv_os
                for sx in range(oversample):
                    cx = px + (sx + 0.5) * inv_os
                    for x0, y0, x1, y1, half_w in scaled:
                        # Quick AABB reject
                        if (
                            cx < min(x0, x1) - half_w
                            or cx > max(x0, x1) + half_w
                            or cy < min(y0, y1) - half_w
                            or cy > max(y0, y1) + half_w
                        ):
                            continue
                        if _dist_point_to_segment(cx, cy, x0, y0, x1, y1) <= half_w:
                            hits += 1
                            break
            if hits:
                cov = hits / denom
                grid[py][px] = max(0, min(255, int(round(255.0 * (1.0 - cov)))))
    return grid


def _blit_grid(
    canvas: bytearray,
    width: int,
    height: int,
    grid: Sequence[Sequence[int]],
    x0: int,
    y0: int,
) -> None:
    gh = len(grid)
    gw = len(grid[0]) if gh else 0
    for gy in range(gh):
        dy = y0 + gy
        if dy < 0 or dy >= height:
            continue
        row_off = dy * width
        row_src = grid[gy]
        for gx in range(gw):
            dx = x0 + gx
            if 0 <= dx < width:
                val = row_src[gx]
                if val < canvas[row_off + dx]:
                    canvas[row_off + dx] = val


def _fill_rect(
    canvas: bytearray,
    width: int,
    height: int,
    x0: int,
    y0: int,
    w: int,
    h: int,
    value: int,
) -> None:
    x1 = min(width, x0 + w)
    y1 = min(height, y0 + h)
    xs = max(0, x0)
    ys = max(0, y0)
    for y in range(ys, y1):
        off = y * width
        for x in range(xs, x1):
            canvas[off + x] = value


# ---------------------------------------------------------------------------
# Target 1: Hersch-Crete Variable-Period Checkerboards (400x300)
# ---------------------------------------------------------------------------

def generate_hersch_crete_target() -> Tuple[bytearray, Dict]:
    """Generate 400x300 Hersch-Crete variable-period checkerboard target.

    Contains 64x128 patches (divisible by 2*16 = 32 for exact 50% duty cycle)
    for R_W (full white), R_K (full black), m in {1, 2, 4, 8, 16} checkerboards,
    and a 1px horizontal line grating reference patch.
    """
    canvas = bytearray([255] * (PANEL_WIDTH * PANEL_HEIGHT))

    patch_w = 64
    patch_h = 128
    col_x = (24, 120, 216, 312)  # 24 + 4*64 + 3*32 + 24 = 400
    row_y = (12, 160)            # 12 + 2*128 + 20 + 12 = 300

    slots = [
        ("white", col_x[0], row_y[0], None),
        ("black", col_x[1], row_y[0], None),
        ("m1", col_x[2], row_y[0], 1),
        ("m2", col_x[3], row_y[0], 2),
        ("m4", col_x[0], row_y[1], 4),
        ("m8", col_x[1], row_y[1], 8),
        ("m16", col_x[2], row_y[1], 16),
        ("h1_grating", col_x[3], row_y[1], None),
    ]

    patches_meta: Dict[str, Dict] = {}
    for name, x0, y0, period in slots:
        if name == "white":
            _fill_rect(canvas, PANEL_WIDTH, PANEL_HEIGHT, x0, y0, patch_w, patch_h, 255)
        elif name == "black":
            _fill_rect(canvas, PANEL_WIDTH, PANEL_HEIGHT, x0, y0, patch_w, patch_h, 0)
        elif period is not None:
            for dy in range(patch_h):
                row_off = (y0 + dy) * PANEL_WIDTH + x0
                by = dy // period
                for dx in range(patch_w):
                    is_white = ((dx // period) + by) & 1
                    canvas[row_off + dx] = 255 if is_white else 0
        elif name == "h1_grating":
            for dy in range(patch_h):
                val = 255 if (dy & 1) else 0
                row_off = (y0 + dy) * PANEL_WIDTH + x0
                for dx in range(patch_w):
                    canvas[row_off + dx] = val

        patches_meta[name] = {
            "x": x0,
            "y": y0,
            "width": patch_w,
            "height": patch_h,
            "period_px": period,
        }

    meta = {
        "target": "hersch_crete_checkerboards",
        "width": PANEL_WIDTH,
        "height": PANEL_HEIGHT,
        "periods_px": list(HERSCH_CRETE_PERIODS),
        "patches": patches_meta,
    }
    return canvas, meta


# ---------------------------------------------------------------------------
# Target 2: ISO 12233 5.7-deg Slanted-Edge MTF + Phase-Sweep CJK (400x300)
# ---------------------------------------------------------------------------

def generate_mtf_phase_sweep_target() -> Tuple[bytearray, Dict]:
    """Generate 400x300 ISO 12233 1:10 slanted-edge MTF + Phase-Sweep CJK target.

    Left half (x in [0, 200)): dark tilted quad with exact 1:10 slanted edges
    (atan(0.1) ~= 5.7106 degrees) for horizontal & vertical ESF/LSF/MTF.
    Right half (x in [200, 400)): identical dense CJK glyph block rendered at
    phi=(0.0, 0.0) (top) vs phi=(0.5, 0.5) (bottom).
    """
    canvas = bytearray([255] * (PANEL_WIDTH * PANEL_HEIGHT))

    # Left half: ISO 12233 slanted-edge tilted rectangle (slope = 1:10)
    cx, cy = 100.0, 150.0
    half_u, half_v = 55.0, 95.0
    slope = 0.1  # 1:10 => atan(0.1) = 5.710593 degrees
    for y in range(PANEL_HEIGHT):
        row_off = y * PANEL_WIDTH
        dy = y - cy
        for x in range(200):
            dx = x - cx
            u = dx - slope * dy
            v = dy + slope * dx
            if abs(u) <= half_u and abs(v) <= half_v:
                canvas[row_off + x] = 0

    # Vertical separator between MTF and CJK regions
    _fill_rect(canvas, PANEL_WIDTH, PANEL_HEIGHT, 199, 0, 2, PANEL_HEIGHT, 170)

    # Pre-rasterize dense CJK glyphs at phi=0 and phi=0.5
    cell = 18
    step = 20
    cols = 8
    rows = 5
    glyphs_phi0 = [
        rasterize_cjk_glyph(g, cell_size=cell, phase=(0.0, 0.0), oversample=4)
        for g in CJK_GLYPH_ORDER
    ]
    glyphs_phi05 = [
        rasterize_cjk_glyph(g, cell_size=cell, phase=(0.5, 0.5), oversample=4)
        for g in CJK_GLYPH_ORDER
    ]

    # Top-right: phi = 0.0 (grid-locked)
    x_start = 216
    y_top = 24
    for r in range(rows):
        for c in range(cols):
            idx = (r * cols + c) % len(glyphs_phi0)
            _blit_grid(canvas, PANEL_WIDTH, PANEL_HEIGHT, glyphs_phi0[idx], x_start + c * step, y_top + r * step)

    # Horizontal divider between phi=0 and phi=0.5
    _fill_rect(canvas, PANEL_WIDTH, PANEL_HEIGHT, 204, 149, 192, 2, 170)

    # Bottom-right: phi = 0.5 (half-pixel offset)
    y_bot = 174
    for r in range(rows):
        for c in range(cols):
            idx = (r * cols + c) % len(glyphs_phi05)
            _blit_grid(canvas, PANEL_WIDTH, PANEL_HEIGHT, glyphs_phi05[idx], x_start + c * step, y_bot + r * step)

    meta = {
        "target": "iso12233_mtf_and_cjk_phase_sweep",
        "width": PANEL_WIDTH,
        "height": PANEL_HEIGHT,
        "slanted_edge": {
            "center": [cx, cy],
            "slope": slope,
            "angle_deg": round(math.degrees(math.atan(slope)), 4),
            "roi": {"x": 0, "y": 0, "width": 200, "height": PANEL_HEIGHT},
        },
        "cjk_phase_sweep": {
            "glyphs": list(CJK_GLYPH_ORDER),
            "cell_px": cell,
            "step_px": step,
            "phi_0_roi": {"x": x_start, "y": y_top, "width": cols * step, "height": rows * step},
            "phi_0_5_roi": {"x": x_start, "y": y_bot, "width": cols * step, "height": rows * step},
        },
    }
    return canvas, meta


# ---------------------------------------------------------------------------
# Target 3: IEC 62679-3-1 Bulk vs. Edge Ghosting Target Pair (400x300)
# ---------------------------------------------------------------------------

def generate_ghosting_pair(
    midgray_level: int = 170,
) -> Tuple[bytearray, bytearray, bytearray, Dict]:
    """Generate IEC 62679-3-1 Bulk vs. Edge Ghosting target pair.

    Returns (frame_a, frame_b_midgray, frame_b_white, metadata):
      - frame_a: high-contrast m=16 checkerboard + solid black/white bulk stress
        bars (left) + dense CJK text block (right).
      - frame_b_midgray: uniform mid-gray evaluation field (default 170 = 2bpp level 2).
      - frame_b_white: uniform white evaluation field (255).
    """
    frame_a = bytearray([255] * (PANEL_WIDTH * PANEL_HEIGHT))

    # Top-left: high-contrast m=16 checkerboard (160x128 => 10x8 blocks)
    cb_x, cb_y, cb_w, cb_h, cb_m = 16, 16, 160, 128, 16
    for dy in range(cb_h):
        row_off = (cb_y + dy) * PANEL_WIDTH + cb_x
        by = dy // cb_m
        for dx in range(cb_w):
            is_white = ((dx // cb_m) + by) & 1
            frame_a[row_off + dx] = 255 if is_white else 0

    # Bottom-left: bulk solid black vs solid white stress bars (160x128 split)
    bulk_x, bulk_y, bulk_w, bulk_h = 16, 156, 160, 128
    _fill_rect(frame_a, PANEL_WIDTH, PANEL_HEIGHT, bulk_x, bulk_y, bulk_w, bulk_h // 2, 0)
    _fill_rect(frame_a, PANEL_WIDTH, PANEL_HEIGHT, bulk_x, bulk_y + bulk_h // 2, bulk_w, bulk_h // 2, 255)

    # Right half: dense CJK text block for high edge-density ghosting (Delta L*_edge)
    cell = 16
    step = 18
    cols = 10
    rows = 14
    txt_x, txt_y = 204, 24
    glyphs = [
        rasterize_cjk_glyph(g, cell_size=cell, phase=(0.0, 0.0), oversample=4)
        for g in CJK_GLYPH_ORDER
    ]
    for r in range(rows):
        for c in range(cols):
            idx = (r * cols + c) % len(glyphs)
            _blit_grid(frame_a, PANEL_WIDTH, PANEL_HEIGHT, glyphs[idx], txt_x + c * step, txt_y + r * step)

    frame_b_midgray = bytearray([midgray_level] * (PANEL_WIDTH * PANEL_HEIGHT))
    frame_b_white = bytearray([255] * (PANEL_WIDTH * PANEL_HEIGHT))

    meta = {
        "target": "iec_62679_3_1_ghosting_pair",
        "width": PANEL_WIDTH,
        "height": PANEL_HEIGHT,
        "frame_a_regions": {
            "checkerboard_m16": {"x": cb_x, "y": cb_y, "width": cb_w, "height": cb_h, "period_px": cb_m},
            "bulk_black": {"x": bulk_x, "y": bulk_y, "width": bulk_w, "height": bulk_h // 2},
            "bulk_white": {"x": bulk_x, "y": bulk_y + bulk_h // 2, "width": bulk_w, "height": bulk_h // 2},
            "dense_cjk_edge_block": {"x": txt_x, "y": txt_y, "width": cols * step, "height": rows * step},
        },
        "frame_b_midgray_level": midgray_level,
        "frame_b_white_level": 255,
    }
    return frame_a, frame_b_midgray, frame_b_white, meta


# ---------------------------------------------------------------------------
# Export all targets to disk
# ---------------------------------------------------------------------------

def export_all_targets(output_dir: Path | str, midgray_level: int = 170) -> Dict:
    """Generate and write all PNG + 1bpp/2bpp .bin calibration targets."""
    out = Path(output_dir)
    out.mkdir(parents=True, exist_ok=True)

    hc_img, hc_meta = generate_hersch_crete_target()
    mtf_img, mtf_meta = generate_mtf_phase_sweep_target()
    gh_a, gh_b_mid, gh_b_white, gh_meta = generate_ghosting_pair(midgray_level=midgray_level)

    exports = [
        ("hersch_crete", hc_img, True, True),
        ("mtf_phase_sweep", mtf_img, True, True),
        ("ghosting_frame_a", gh_a, True, True),
        ("ghosting_frame_b_midgray", gh_b_mid, False, True),
        ("ghosting_frame_b_white", gh_b_white, True, True),
    ]

    files_written: Dict[str, Dict[str, str]] = {}
    for stem, pixels, write_1bpp, write_2bpp in exports:
        entry: Dict[str, str] = {}
        png_path = out / f"{stem}.png"
        write_png_gray(png_path, PANEL_WIDTH, PANEL_HEIGHT, pixels)
        entry["png"] = png_path.name
        if write_1bpp:
            bin1_path = out / f"{stem}_1bpp.bin"
            bin1_path.write_bytes(pack_1bpp(pixels, PANEL_WIDTH, PANEL_HEIGHT))
            entry["bin_1bpp"] = bin1_path.name
        if write_2bpp:
            bin2_path = out / f"{stem}_2bpp.bin"
            bin2_path.write_bytes(pack_2bpp(pixels, PANEL_WIDTH, PANEL_HEIGHT))
            entry["bin_2bpp"] = bin2_path.name
        files_written[stem] = entry

    manifest = {
        "panel": {"width": PANEL_WIDTH, "height": PANEL_HEIGHT},
        "files": files_written,
        "targets": {
            "hersch_crete": hc_meta,
            "mtf_phase_sweep": mtf_meta,
            "ghosting": gh_meta,
        },
    }
    (out / "targets_manifest.json").write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    return manifest


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate 400x300 EPD optical & ghosting calibration targets (.png + 1bpp/2bpp .bin)."
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=Path("build/epd-calibration-targets"),
        help="Directory to write generated PNG, .bin, and manifest files.",
    )
    parser.add_argument(
        "--midgray-level",
        type=int,
        default=170,
        choices=(85, 170),
        help="8-bit grayscale value for IEC 62679-3-1 Frame B mid-gray field (85=2bpp lvl1, 170=2bpp lvl2).",
    )
    args = parser.parse_args(argv)
    manifest = export_all_targets(args.output_dir, midgray_level=args.midgray_level)
    print(f"Generated {len(manifest['files'])} EPD calibration targets in {args.output_dir}")
    for stem, paths in manifest["files"].items():
        print(f"  - {stem}: {', '.join(paths.values())}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
