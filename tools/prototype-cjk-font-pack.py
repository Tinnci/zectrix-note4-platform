#!/usr/bin/env python3
# /// script
# dependencies = ["pillow>=10.0,<12", "numpy>=1.26,<3", "freetype-py>=2.4,<3"]
# ///
"""Prototype native multi-size (16/20/24px) 1bpp + 2bpp (4-gray) CJK font pack
generator (.n4fp) and Flash footprint benchmarker for Zectrix Note4 (ESP32-S3,
400x300 SSD2683 E-ink).

Implements the low-resolution monochrome E-Ink CJK rendering model:
  1. FreeType af_cjk auto-hinting + 3-tier Nyquist routing:
     - 16px (Small, near Nyquist collapse boundary): crisp 1bpp via
       FT_LOAD_TARGET_MONO | FT_LOAD_FORCE_AUTOHINT (drop-out control, zero fog).
     - 20px (Medium) & 24px (Large) 2bpp: FT_LOAD_FORCE_AUTOHINT (af_cjk grid-fit).
  2. Inverse-Scattering Deadzone Gamma (Gamma_{gamma,tau}) + CIE L* 2bpp
     quantization against 4 L*-spaced SSD2683 steady-state reflectances.

Usage:
    uv run tools/prototype-cjk-font-pack.py \
        --output build/sample_cjk.n4fp \
        --preview build/font_proto_preview.png \
        --benchmark-8500
"""

from __future__ import annotations

import argparse
import ctypes
import ctypes.util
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

try:
    import freetype  # type: ignore[import-untyped]

    HAS_FREETYPE_PY = True
except Exception:
    freetype = None  # type: ignore[assignment]
    HAS_FREETYPE_PY = False

FT_LOAD_NO_HINTING = 0x2
FT_LOAD_RENDER = 0x4
FT_LOAD_FORCE_AUTOHINT = 0x20
FT_LOAD_TARGET_MONO = (2 & 15) << 16  # FT_RENDER_MODE_MONO == 2


class _FT_Vector(ctypes.Structure):
    _fields_ = [("x", ctypes.c_long), ("y", ctypes.c_long)]


class _FT_BBox(ctypes.Structure):
    _fields_ = [
        ("xMin", ctypes.c_long),
        ("yMin", ctypes.c_long),
        ("xMax", ctypes.c_long),
        ("yMax", ctypes.c_long),
    ]


class _FT_Generic(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p), ("finalizer", ctypes.c_void_p)]


class _FT_Glyph_Metrics(ctypes.Structure):
    _fields_ = [
        ("width", ctypes.c_long),
        ("height", ctypes.c_long),
        ("horiBearingX", ctypes.c_long),
        ("horiBearingY", ctypes.c_long),
        ("horiAdvance", ctypes.c_long),
        ("vertBearingX", ctypes.c_long),
        ("vertBearingY", ctypes.c_long),
        ("vertAdvance", ctypes.c_long),
    ]


class _FT_Bitmap(ctypes.Structure):
    _fields_ = [
        ("rows", ctypes.c_int),
        ("width", ctypes.c_int),
        ("pitch", ctypes.c_int),
        ("buffer", ctypes.POINTER(ctypes.c_ubyte)),
        ("num_grays", ctypes.c_short),
        ("pixel_mode", ctypes.c_ubyte),
        ("palette_mode", ctypes.c_char),
        ("palette", ctypes.c_void_p),
    ]


class _FT_GlyphSlotRec(ctypes.Structure):
    _fields_ = [
        ("library", ctypes.c_void_p),
        ("face", ctypes.c_void_p),
        ("next", ctypes.c_void_p),
        ("glyph_index", ctypes.c_uint),
        ("generic", _FT_Generic),
        ("metrics", _FT_Glyph_Metrics),
        ("linearHoriAdvance", ctypes.c_long),
        ("linearVertAdvance", ctypes.c_long),
        ("advance", _FT_Vector),
        ("format", ctypes.c_uint),
        ("bitmap", _FT_Bitmap),
        ("bitmap_left", ctypes.c_int),
        ("bitmap_top", ctypes.c_int),
    ]


class _FT_FaceRec(ctypes.Structure):
    _fields_ = [
        ("num_faces", ctypes.c_long),
        ("face_index", ctypes.c_long),
        ("face_flags", ctypes.c_long),
        ("style_flags", ctypes.c_long),
        ("num_glyphs", ctypes.c_long),
        ("family_name", ctypes.c_char_p),
        ("style_name", ctypes.c_char_p),
        ("num_fixed_sizes", ctypes.c_int),
        ("available_sizes", ctypes.c_void_p),
        ("num_charmaps", ctypes.c_int),
        ("charmaps", ctypes.c_void_p),
        ("generic", _FT_Generic),
        ("bbox", _FT_BBox),
        ("units_per_EM", ctypes.c_ushort),
        ("ascender", ctypes.c_short),
        ("descender", ctypes.c_short),
        ("height", ctypes.c_short),
        ("max_advance_width", ctypes.c_short),
        ("max_advance_height", ctypes.c_short),
        ("underline_position", ctypes.c_short),
        ("underline_thickness", ctypes.c_short),
        ("glyph", ctypes.POINTER(_FT_GlyphSlotRec)),
    ]


class _CtypesBitmapView:
    def __init__(self, bm: _FT_Bitmap):
        self.rows = int(bm.rows)
        self.width = int(bm.width)
        self.pitch = int(bm.pitch)
        if self.rows > 0 and self.width > 0 and bm.buffer:
            nbytes = self.rows * abs(self.pitch)
            self.buffer = ctypes.string_at(bm.buffer, nbytes)
        else:
            self.buffer = b""


class _CtypesGlyphView:
    def __init__(self, slot: _FT_GlyphSlotRec):
        self.advance = slot.advance
        self.bitmap_left = int(slot.bitmap_left)
        self.bitmap_top = int(slot.bitmap_top)
        self.bitmap = _CtypesBitmapView(slot.bitmap)


class _CtypesFreeTypeFace:
    """Minimal ctypes FreeType2 wrapper used when freetype-py fails to import
    (e.g. system freetype.dll built without optional FTC_* cache symbols)."""

    _lib: ctypes.CDLL | None = None
    _library_handle: ctypes.c_void_p | None = None

    @classmethod
    def _ensure_lib(cls) -> tuple[ctypes.CDLL, ctypes.c_void_p]:
        if cls._lib is not None and cls._library_handle is not None:
            return cls._lib, cls._library_handle
        lib_path = ctypes.util.find_library("freetype")
        if not lib_path:
            raise OSError("libfreetype shared library not found")
        lib = ctypes.CDLL(lib_path)
        lib.FT_Init_FreeType.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
        lib.FT_Init_FreeType.restype = ctypes.c_int
        lib.FT_New_Face.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.c_long,
            ctypes.POINTER(ctypes.POINTER(_FT_FaceRec)),
        ]
        lib.FT_New_Face.restype = ctypes.c_int
        lib.FT_Set_Pixel_Sizes.argtypes = [
            ctypes.POINTER(_FT_FaceRec),
            ctypes.c_uint,
            ctypes.c_uint,
        ]
        lib.FT_Set_Pixel_Sizes.restype = ctypes.c_int
        lib.FT_Load_Char.argtypes = [
            ctypes.POINTER(_FT_FaceRec),
            ctypes.c_ulong,
            ctypes.c_int32,
        ]
        lib.FT_Load_Char.restype = ctypes.c_int
        lib.FT_Done_Face.argtypes = [ctypes.POINTER(_FT_FaceRec)]
        lib.FT_Done_Face.restype = ctypes.c_int
        handle = ctypes.c_void_p()
        err = lib.FT_Init_FreeType(ctypes.byref(handle))
        if err != 0:
            raise RuntimeError(f"FT_Init_FreeType failed with error {err}")
        cls._lib = lib
        cls._library_handle = handle
        return lib, handle

    def __init__(self, font_path: str):
        lib, handle = self._ensure_lib()
        self._lib_ref = lib
        self._face = ctypes.POINTER(_FT_FaceRec)()
        err = lib.FT_New_Face(handle, os.fsencode(font_path), 0, ctypes.byref(self._face))
        if err != 0:
            raise RuntimeError(f"FT_New_Face({font_path}) failed with error {err}")

    def set_pixel_sizes(self, width: int, height: int) -> None:
        err = self._lib_ref.FT_Set_Pixel_Sizes(self._face, width, height)
        if err != 0:
            raise RuntimeError(f"FT_Set_Pixel_Sizes({width}, {height}) failed with error {err}")

    def load_char(self, ch: str, flags: int) -> None:
        err = self._lib_ref.FT_Load_Char(self._face, ord(ch), flags)
        if err != 0:
            raise RuntimeError(f"FT_Load_Char(U+{ord(ch):04X}) failed with error {err}")

    @property
    def glyph(self) -> _CtypesGlyphView:
        return _CtypesGlyphView(self._face.contents.glyph.contents)

    def __del__(self) -> None:
        face = getattr(self, "_face", None)
        lib = getattr(self, "_lib_ref", None)
        if face and lib:
            try:
                lib.FT_Done_Face(face)
            except Exception:
                pass
            self._face = None


_WARNED_FT_FALLBACK = False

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
    "「繁體與簡體」— 龍龜齉，書香致遠，书香致远…"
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
# E-ink Inverse-Scattering Deadzone Gamma + CIE L* 2bpp quantizer & rasterizer
# ---------------------------------------------------------------------------
@dataclasses.dataclass(frozen=True)
class QuantizeConfig:
    tau_clean: float = 0.10
    gamma: float = 1.7
    rw: float = 0.44
    rk: float = 0.035
    sigma_epd: float | None = None

    @classmethod
    def resolve(
        cls,
        tau_clean: float | None = None,
        gamma: float | None = None,
        sigma_epd: float | None = None,
        rw: float = 0.44,
        rk: float = 0.035,
    ) -> "QuantizeConfig":
        if sigma_epd is not None:
            coupled_tau = float(np.clip(0.05 + 0.12 * sigma_epd, 0.06, 0.15))
            coupled_gamma = float(1.4 + 0.9 * sigma_epd)
            eff_tau = coupled_tau if tau_clean is None else tau_clean
            eff_gamma = coupled_gamma if gamma is None else gamma
        else:
            eff_tau = 0.10 if tau_clean is None else tau_clean
            eff_gamma = 1.7 if gamma is None else gamma

        if not (0.0 <= eff_tau < 1.0):
            raise ValueError(f"tau_clean must be in [0, 1), got {eff_tau}")
        if eff_gamma <= 0.0:
            raise ValueError(f"gamma must be > 0, got {eff_gamma}")
        if rw <= rk or rk < 0.0:
            raise ValueError(f"Require 0 <= rk < rw, got rk={rk}, rw={rw}")
        return cls(
            tau_clean=eff_tau,
            gamma=eff_gamma,
            rw=rw,
            rk=rk,
            sigma_epd=sigma_epd,
        )


def cie_lstar(reflectance: np.ndarray | float, rw: float = 0.44) -> np.ndarray:
    """Compute CIE L*(R) = 116 * (R / R_W)^(1/3) - 16 relative to paper white R_W."""
    ratio = np.maximum(np.asarray(reflectance, dtype=np.float64) / rw, 0.0)
    return 116.0 * np.cbrt(ratio) - 16.0


def ssd2683_lstar_levels(rw: float = 0.44, rk: float = 0.035) -> tuple[np.ndarray, np.ndarray]:
    """Return (lstar_levels, reflectance_levels) for SSD2683 2bpp hardware states
    {0=black, 1=dark, 2=light, 3=white} spaced uniformly in CIE L*."""
    l_k = float(cie_lstar(rk, rw))
    l_w = float(cie_lstar(rw, rw))  # 100.0
    l_levels = np.linspace(l_k, l_w, 4, dtype=np.float64)
    r_levels = rw * np.power((l_levels + 16.0) / 116.0, 3.0)
    return l_levels, r_levels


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
    0 = transparent/white (SSD2683 level 3),
    1 = light gray        (SSD2683 level 2),
    2 = dark gray         (SSD2683 level 1),
    3 = black ink         (SSD2683 level 0).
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


def quantize_eink_2bpp(
    coverage: np.ndarray,
    cfg: QuantizeConfig | None = None,
) -> np.ndarray:
    """Inverse-Scattering Deadzone Gamma (Gamma_{gamma,tau}) + CIE L* 2bpp quantization.

    1. Deadzone + darkening curve on normalized coverage alpha in [0, 1]:
       - alpha < tau_clean  => alpha_tilde = 0 (clears counter-space haze)
       - alpha >= tau_clean => alpha_tilde = 1 - ((1 - alpha) / (1 - tau_clean))^gamma
    2. Target reflectance:
       R_aim = (1 - alpha_tilde) * R_W + alpha_tilde * R_K
    3. Nearest CIE L*(R) quantization against 4 L*-spaced SSD2683 hardware levels
       q in {0=black, 1=dark, 2=light, 3=white}, stored in .n4fp as ink = 3 - q.
    """
    if cfg is None:
        cfg = QuantizeConfig()
    alpha = np.clip(np.asarray(coverage, dtype=np.float64), 0.0, 1.0)

    alpha_tilde = np.zeros_like(alpha)
    active = alpha >= cfg.tau_clean
    if np.any(active):
        norm = np.clip((1.0 - alpha[active]) / (1.0 - cfg.tau_clean), 0.0, 1.0)
        alpha_tilde[active] = 1.0 - np.power(norm, cfg.gamma)

    r_aim = (1.0 - alpha_tilde) * cfg.rw + alpha_tilde * cfg.rk
    l_aim = cie_lstar(r_aim, cfg.rw)
    l_hw, _ = ssd2683_lstar_levels(cfg.rw, cfg.rk)

    hw_level = np.argmin(np.abs(l_aim[..., None] - l_hw), axis=-1).astype(np.uint8)
    # .n4fp stores ink = 3 - hw_level so Blit2BppToFramebuffer recovers hw_level.
    return (3 - hw_level).astype(np.uint8)


def quantize_naive_linear_2bpp(coverage: np.ndarray) -> np.ndarray:
    """Naive uniform linear 2bpp quantization (no deadzone-gamma, no CIE L*) for comparison."""
    c = np.clip(np.asarray(coverage, dtype=np.float64), 0.0, 1.0)
    return np.rint(c * 3.0).astype(np.uint8)


def synthetic_glyph(
    cp: int,
    pixel_size: int,
    bpp: int,
    qcfg: QuantizeConfig | None = None,
) -> RasterGlyph:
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
    elif pixel_size <= 16:
        raw = pack_2bpp_rows(np.where(grid >= 0.5, 3, 0).astype(np.uint8))
    else:
        raw = pack_2bpp_rows(quantize_eink_2bpp(grid, qcfg))
    return RasterGlyph(cp, w, h, 1, 1, adv, raw)


def _unpack_ft_mono_bitmap(bm: object) -> np.ndarray:
    """Unpack a FreeType FT_PIXEL_MODE_MONO bitmap into a (rows, width) uint8 {0, 1} array."""
    rows = int(bm.rows)  # type: ignore[attr-defined]
    width = int(bm.width)  # type: ignore[attr-defined]
    pitch = int(bm.pitch)  # type: ignore[attr-defined]
    buf = bm.buffer  # type: ignore[attr-defined]
    if rows == 0 or width == 0:
        return np.zeros((0, 0), dtype=np.uint8)
    abs_pitch = abs(pitch)
    raw = np.frombuffer(bytes(buf), dtype=np.uint8).reshape((rows, abs_pitch))
    if pitch < 0:
        raw = raw[::-1]
    bits = np.unpackbits(raw, axis=1)[:, :width]
    return bits.astype(np.uint8)


def _unpack_ft_gray_bitmap(bm: object) -> np.ndarray:
    """Unpack a FreeType 8-bit grayscale bitmap into a (rows, width) float32 [0, 1] array."""
    rows = int(bm.rows)  # type: ignore[attr-defined]
    width = int(bm.width)  # type: ignore[attr-defined]
    pitch = int(bm.pitch)  # type: ignore[attr-defined]
    buf = bm.buffer  # type: ignore[attr-defined]
    if rows == 0 or width == 0:
        return np.zeros((0, 0), dtype=np.float32)
    abs_pitch = abs(pitch)
    raw = np.frombuffer(bytes(buf), dtype=np.uint8).reshape((rows, abs_pitch))
    if pitch < 0:
        raw = raw[::-1]
    return raw[:, :width].astype(np.float32) / 255.0


class FontRasterizer:
    def __init__(
        self,
        font_path: Path | None,
        pixel_size: int,
        supersample: int = 4,
        engine: str = "freetype",
        qcfg: QuantizeConfig | None = None,
    ):
        self.font_path = font_path
        self.pixel_size = pixel_size
        self.supersample = supersample
        self.qcfg = qcfg if qcfg is not None else QuantizeConfig()
        self.line_height = pixel_size + 4
        self.ascent = pixel_size - 1
        self.descent = self.line_height - self.ascent

        self.ft_face = None
        self.font_1x = None
        self.font_ss = None
        self.active_engine = "synthetic"

        if font_path is not None:
            global _WARNED_FT_FALLBACK
            want_ft = engine == "freetype"
            if want_ft:
                ft_err: Exception | None = None
                if HAS_FREETYPE_PY:
                    try:
                        face = freetype.Face(str(font_path))
                        face.set_pixel_sizes(0, pixel_size)
                        self.ft_face = face
                        self.active_engine = "freetype"
                    except Exception as exc:
                        ft_err = exc
                if self.ft_face is None:
                    try:
                        cface = _CtypesFreeTypeFace(str(font_path))
                        cface.set_pixel_sizes(0, pixel_size)
                        self.ft_face = cface
                        self.active_engine = "freetype"
                    except Exception as exc:
                        ft_err = exc
                if self.ft_face is None and not _WARNED_FT_FALLBACK:
                    _WARNED_FT_FALLBACK = True
                    print(
                        f"Warning: FreeType unavailable ({ft_err}); falling back to Pillow rasterizer.",
                        file=sys.stderr,
                    )

            if self.ft_face is None:
                self.font_1x = ImageFont.truetype(str(font_path), pixel_size)
                self.font_ss = ImageFont.truetype(str(font_path), pixel_size * supersample)
                self.active_engine = "pillow"

    def _crop_and_pack(
        self,
        cp: int,
        pixels: np.ndarray,
        base_x_off: int,
        base_y_off: int,
        adv: int,
        bpp: int,
    ) -> RasterGlyph:
        nz = np.argwhere(pixels > 0)
        if nz.size == 0:
            return RasterGlyph(cp, 0, 0, 0, 0, min(255, adv), b"")
        top, left = int(nz[:, 0].min()), int(nz[:, 1].min())
        bottom, right = int(nz[:, 0].max()) + 1, int(nz[:, 1].max()) + 1
        cropped = pixels[top:bottom, left:right]
        h, w = cropped.shape
        x_off = max(-128, min(127, base_x_off + left))
        y_off = max(-128, min(127, base_y_off + top))
        raw = pack_1bpp_rows(cropped > 0) if bpp == 1 else pack_2bpp_rows(cropped)
        return RasterGlyph(cp, w, h, x_off, y_off, min(255, adv), raw)

    def _rasterize_freetype(self, cp: int, bpp: int, naive_linear: bool = False) -> RasterGlyph:
        assert self.ft_face is not None
        # 3-Tier Nyquist Routing:
        # - 16px (Small, near Nyquist collapse boundary) or any 1bpp face:
        #   FT_LOAD_TARGET_MONO | FT_LOAD_FORCE_AUTOHINT (drop-out control, zero fog).
        # - 20px (Medium) & 24px (Large) 2bpp:
        #   FT_LOAD_FORCE_AUTOHINT (FreeType af_cjk grid-fitting).
        use_mono = (bpp == 1) or (self.pixel_size <= 16 and not naive_linear)
        if naive_linear:
            flags = FT_LOAD_RENDER | FT_LOAD_NO_HINTING
        elif use_mono:
            flags = FT_LOAD_RENDER | FT_LOAD_TARGET_MONO | FT_LOAD_FORCE_AUTOHINT
        else:
            flags = FT_LOAD_RENDER | FT_LOAD_FORCE_AUTOHINT

        self.ft_face.load_char(chr(cp), flags)
        slot = self.ft_face.glyph
        adv = max(1, int(round(slot.advance.x / 64.0)))
        if cp == 0x20 or cp == 0x3000:
            return RasterGlyph(cp, 0, 0, 0, 0, min(255, adv), b"")

        bm = slot.bitmap
        if bm.rows == 0 or bm.width == 0:
            return RasterGlyph(cp, 0, 0, 0, 0, min(255, adv), b"")

        base_x_off = int(slot.bitmap_left)
        base_y_off = self.ascent - int(slot.bitmap_top)

        if use_mono:
            mask = _unpack_ft_mono_bitmap(bm)
            pixels = mask if bpp == 1 else (mask * 3).astype(np.uint8)
        else:
            cov = _unpack_ft_gray_bitmap(bm)
            if naive_linear:
                pixels = quantize_naive_linear_2bpp(cov)
            else:
                pixels = quantize_eink_2bpp(cov, self.qcfg)

        return self._crop_and_pack(cp, pixels, base_x_off, base_y_off, adv, bpp)

    def _rasterize_pillow(self, cp: int, bpp: int, naive_linear: bool = False) -> RasterGlyph:
        assert self.font_ss is not None and self.font_1x is not None
        ch = chr(cp)
        adv = max(1, int(round(self.font_1x.getlength(ch))))
        if cp == 0x20 or cp == 0x3000:
            return RasterGlyph(cp, 0, 0, 0, 0, min(255, adv), b"")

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

        use_mono = (bpp == 1) or (self.pixel_size <= 16 and not naive_linear)
        if use_mono:
            mask = (cov >= 0.5).astype(np.uint8)
            pixels = mask if bpp == 1 else (mask * 3).astype(np.uint8)
        elif naive_linear:
            pixels = quantize_naive_linear_2bpp(cov)
        else:
            pixels = quantize_eink_2bpp(cov, self.qcfg)

        return self._crop_and_pack(cp, pixels, -pad_x, -2, adv, bpp)

    def rasterize(self, cp: int, bpp: int, naive_linear: bool = False) -> RasterGlyph:
        if self.ft_face is not None:
            return self._rasterize_freetype(cp, bpp, naive_linear=naive_linear)
        if self.font_ss is not None and self.font_1x is not None:
            return self._rasterize_pillow(cp, bpp, naive_linear=naive_linear)
        return synthetic_glyph(cp, self.pixel_size, bpp, self.qcfg)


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
    naive_24_map: dict[int, RasterGlyph],
    qcfg: QuantizeConfig,
    active_engine: str,
) -> None:
    line_text = "风从海上来 鬱餐警書 墨水屏排版 16/20/24px"
    zoom_chars = "鬱餐警書"

    canvas_w = 780
    canvas_h = 800
    img = Image.new("L", (canvas_w, canvas_h), 255)
    draw = ImageDraw.Draw(img)
    label_font = ImageFont.load_default()

    def blit_line(
        y_top: int,
        gmap: dict[int, RasterGlyph],
        bpp: int,
        scale_nn: float = 1.0,
    ) -> None:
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
        ("1. 16px->24px NN (1bpp mono autohint baseline)", glyph_maps[(16, 1)][1], 1, 1.5),
        ("2. 20px 2bpp (af_cjk + deadzone-Gamma + L*)", glyph_maps[(20, 2)][1], 2, 1.0),
        ("3. 24px 1bpp (mono autohint)", glyph_maps[(24, 1)][1], 1, 1.0),
        ("4. 24px naive 2bpp (linear, unhinted)", naive_24_map, 2, 1.0),
        ("5. 24px af_cjk + deadzone-Gamma + L* 2bpp", glyph_maps[(24, 2)][1], 2, 1.0),
    ]

    font_label = font_path.name if font_path else "synthetic-fallback"
    draw.text(
        (16, 8),
        (
            f"Note4 E-Ink CJK Comparison | font={font_label} | engine={active_engine} | "
            f"tau={qcfg.tau_clean:.3f} gamma={qcfg.gamma:.2f} Rw={qcfg.rw:.2f} Rk={qcfg.rk:.3f}"
        ),
        fill=0,
        font=label_font,
    )
    draw.line([(16, 24), (canvas_w - 16, 24)], fill=160, width=1)

    y = 32
    for title, gmap, bpp, scale in rows:
        draw.text((18, y), title, fill=80, font=label_font)
        blit_line(y + 14, gmap, bpp, scale)
        y += 50

    # 4x zoomed dense-character comparison grid: 4 modes x 4 glyphs (鬱, 餐, 警, 書)
    draw.line([(16, y + 6), (canvas_w - 16, y + 6)], fill=160, width=1)
    draw.text(
        (18, y + 12),
        "4x Zoom on Dense CJK Glyphs (U+9B31, U+9910, U+8B66, U+66F8):",
        fill=0,
        font=label_font,
    )

    zoom_modes = [
        ("16px->24px NN", glyph_maps[(16, 1)][1], 1, 1.5),
        ("24px 1bpp\n(mono autohint)", glyph_maps[(24, 1)][1], 1, 1.0),
        ("24px naive 2bpp\n(linear)", naive_24_map, 2, 1.0),
        ("24px af_cjk +\ndeadzone-Gamma\n+ L* 2bpp", glyph_maps[(24, 2)][1], 2, 1.0),
    ]

    col_starts = [210 + i * 136 for i in range(len(zoom_chars))]
    zy = y + 32
    for idx, ch in enumerate(zoom_chars):
        draw.text((col_starts[idx], zy), f"U+{ord(ch):04X}", fill=80, font=label_font)
    zy += 16

    for tag, gmap, bpp, scale in zoom_modes:
        draw.multiline_text((18, zy + 24), tag, fill=40, font=label_font, spacing=4)
        for idx, ch in enumerate(zoom_chars):
            g = gmap.get(ord(ch))
            gx = col_starts[idx]
            if g and g.width > 0 and g.height > 0:
                arr = unpack_glyph_to_gray(g, bpp)
                patch = Image.fromarray(arr)
                if scale != 1.0:
                    patch = patch.resize(
                        (max(1, int(round(g.width * scale))), max(1, int(round(g.height * scale)))),
                        Image.Resampling.NEAREST,
                    )
                zoomed = patch.resize((patch.width * 4, patch.height * 4), Image.Resampling.NEAREST)
                img.paste(zoomed, (gx, zy))
                draw.rectangle(
                    [gx, zy, gx + zoomed.width - 1, zy + zoomed.height - 1],
                    outline=190,
                )
        zy += 116

    preview_path.parent.mkdir(parents=True, exist_ok=True)
    img.save(preview_path)


# ---------------------------------------------------------------------------
# Benchmark 8,500 glyphs across 16/20/24px x 1bpp/2bpp
# ---------------------------------------------------------------------------
def run_benchmark_8500(
    font_path: Path | None,
    engine: str,
    qcfg: QuantizeConfig,
) -> None:
    cps = benchmark_8500_codepoints()
    ranges = build_ranges(cps)
    meta_bytes = (
        struct.calcsize(FACE_FMT)
        + len(ranges) * struct.calcsize(RANGE_FMT)
        + len(cps) * struct.calcsize(METRIC_FMT)
    )
    probe_rast = FontRasterizer(font_path, 16, supersample=2, engine=engine, qcfg=qcfg)
    active_engine = probe_rast.active_engine
    print(
        f"\n=== 8,500-Glyph Flash Footprint Benchmark "
        f"(font: {font_path.name if font_path else 'synthetic'}, engine: {active_engine}, "
        f"tau={qcfg.tau_clean:.3f}, gamma={qcfg.gamma:.2f}) ==="
    )
    print(
        f"Codepoints: {len(cps)} | Contiguous ranges: {len(ranges)} | "
        f"Per-face metadata: {meta_bytes:,} B ({meta_bytes/1024:.1f} KiB)"
    )
    print(
        f"{'Face':<12} {'Raw Bitmap':>12} {'Raw Total':>12} "
        f"{'RLE Total':>12} {'Zlib64 Total':>13} {'% of 2.93MiB':>13}"
    )
    print("-" * 78)

    totals_raw = {}
    totals_rle = {}
    totals_zlib = {}

    for size in (16, 20, 24):
        rast = FontRasterizer(font_path, size, supersample=2, engine=engine, qcfg=qcfg)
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
        ("3-Tier Nyquist: 16px 1bpp + 20/24px 2bpp (3f)", [(16, 1), (20, 2), (24, 2)]),
        ("16+20+24px 2bpp only (3 faces)", [(16, 2), (20, 2), (24, 2)]),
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
    parser = argparse.ArgumentParser(
        description="Generate .n4fp CJK font pack prototype & benchmark Flash budgets."
    )
    parser.add_argument("--font", type=str, default=None, help="Path to CJK TTF/TTC/OTF font file.")
    parser.add_argument("--output", type=Path, default=Path("sample_cjk.n4fp"), help="Output sample .n4fp path.")
    parser.add_argument("--preview", type=Path, default=None, help="Optional side-by-side comparison PNG path.")
    parser.add_argument("--benchmark-8500", action="store_true", help="Run 8,500-glyph Flash footprint benchmark.")
    parser.add_argument(
        "--engine",
        choices=["freetype", "pillow"],
        default="freetype",
        help="Rasterization engine: freetype (af_cjk auto-hinter, default) or pillow fallback.",
    )
    parser.add_argument(
        "--tau-clean",
        type=float,
        default=None,
        help="Counter-space haze deadzone threshold tau_clean in [0, 1) (default: 0.10, or coupled from --sigma-epd).",
    )
    parser.add_argument(
        "--gamma",
        type=float,
        default=None,
        help="Inverse-scattering darkening gamma > 0 (default: 1.7, or coupled from --sigma-epd).",
    )
    parser.add_argument(
        "--sigma-epd",
        type=float,
        default=None,
        help="Optional E-Ink PSF sigma (px) coupling tau_clean=clip(0.05+0.12*sigma,0.06,0.15) and gamma=1.4+0.9*sigma.",
    )
    parser.add_argument(
        "--rw",
        type=float,
        default=0.44,
        help="E-Ink paper white reflectance R_W (default: 0.44).",
    )
    parser.add_argument(
        "--rk",
        type=float,
        default=0.035,
        help="E-Ink black ink reflectance R_K (default: 0.035).",
    )
    args = parser.parse_args()

    qcfg = QuantizeConfig.resolve(
        tau_clean=args.tau_clean,
        gamma=args.gamma,
        sigma_epd=args.sigma_epd,
        rw=args.rw,
        rk=args.rk,
    )
    font_path = discover_cjk_font(args.font)
    l_hw, r_hw = ssd2683_lstar_levels(qcfg.rw, qcfg.rk)
    print(f"Using font:   {font_path if font_path else 'synthetic fallback'}")
    print(
        f"Quantization: tau_clean={qcfg.tau_clean:.3f}, gamma={qcfg.gamma:.3f}, "
        f"R_W={qcfg.rw:.3f}, R_K={qcfg.rk:.3f}"
        + (f" (sigma_epd={qcfg.sigma_epd:.3f})" if qcfg.sigma_epd is not None else "")
    )
    print(
        "SSD2683 L*:   "
        + ", ".join(f"L{i}={l_hw[i]:.1f} (R={r_hw[i]:.4f})" for i in range(4))
    )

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
    active_engine = "synthetic"
    for spec in specs:
        rast = FontRasterizer(
            font_path,
            spec.pixel_size,
            supersample=4,
            engine=args.engine,
            qcfg=qcfg,
        )
        active_engine = rast.active_engine
        glyphs = [rast.rasterize(cp, spec.bpp) for cp in cps]
        faces_data.append((spec, rast, glyphs))
        glyph_maps[(spec.pixel_size, spec.bpp)] = (rast, {g.codepoint: g for g in glyphs})
    print(f"Engine:       {active_engine}")

    pack_bytes = build_n4fp(faces_data)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(pack_bytes)
    print(f"Wrote sample .n4fp: {args.output} ({len(pack_bytes):,} bytes, {len(specs)} faces, {len(cps)} glyphs/face)")

    if args.preview:
        rast_24 = glyph_maps[(24, 2)][0]
        naive_24_map = {cp: rast_24.rasterize(cp, 2, naive_linear=True) for cp in cps}
        render_preview_png(font_path, args.preview, glyph_maps, naive_24_map, qcfg, active_engine)
        print(f"Wrote preview PNG:  {args.preview}")

    if args.benchmark_8500:
        run_benchmark_8500(font_path, args.engine, qcfg)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
