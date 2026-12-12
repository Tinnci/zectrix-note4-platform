#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["pillow>=10.0,<12", "numpy>=1.26,<3", "freetype-py>=2.4,<3"]
# ///
"""Automated Four-Gate CJK E-Ink Evaluation Bench for Zectrix Note4.

Evaluates CJK font rendering presets over the 400-character stratified corpus
(`cjk_eval_corpus.json`) through the deterministic SSD2683 EPD + HVS Digital
Twin (`epd_digital_twin.py`) against Four Orthogonal Gates:

  Gate 1 (Topological Integrity):
      Broken-stroke rate (Delta beta_0 > 0), closed-hole rate (Delta beta_1 < 0),
      and parallel stem-width coefficient of variation (sigma_w / w_bar).
  Gate 2 (Electro-Optical Modulation):
      Macro ACR and skeleton-aligned valley-peak ray casting (median/p10
      Michelson contrast C_M, Delta L*_gap, and Hard Counter-Merge Fault rate).
  Gate 3 (Angular & Temporal Hysteresis):
      Visual angle theta_char vs. Survival (22') and Sustained Reading (32')
      floors plus bulk/edge ghosting hysteresis budgets.
  Gate 4 (Semantic Disambiguation):
      Zero-dependency Minimal-Pair Confusable Separability Margin (normalized
      L2 CIE L* distance & NCC dissimilarity) with optional --ocr-hook.

Usage:
    uv run tools/display-calibration/eval_cjk_gates.py
    uv run tools/display-calibration/eval_cjk_gates.py --json-out build/scorecard.json
"""

from __future__ import annotations

import argparse
import dataclasses
import importlib.util
import json
import math
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Sequence

import numpy as np
from PIL import Image

_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

import epd_digital_twin as twin  # noqa: E402

# Gate 3 thresholds
SURVIVAL_ARCMIN = 22.0
SUSTAINED_ARCMIN = 32.0
GHOST_BULK_SUSTAINED_MAX = 1.5
GHOST_EDGE_SUSTAINED_MAX = 2.0
GHOST_BULK_SURVIVAL_MAX = 3.0
GHOST_EDGE_SURVIVAL_MAX = 4.0

# Gate 2 & Gate 4 thresholds
MERGE_FAULT_DL_GAP_MIN = 10.0
PAIR_CONFUSABLE_DL2_MIN = 8.0
PAIR_CONFUSABLE_NCC_DIST_MIN = 0.05

DEFAULT_CORPUS_PATH = _THIS_DIR / "cjk_eval_corpus.json"
DEFAULT_REF_PX = 128
PAD_PX = 4


def _load_font_pack_module() -> Any:
    """Dynamically import tools/prototype-cjk-font-pack.py."""
    mod_path = _THIS_DIR.parent / "prototype-cjk-font-pack.py"
    if not mod_path.is_file():
        raise FileNotFoundError(f"Expected font pack tool at {mod_path}")
    spec = importlib.util.spec_from_file_location("prototype_cjk_font_pack", mod_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Failed to create module spec for {mod_path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules["prototype_cjk_font_pack"] = module
    spec.loader.exec_module(module)
    return module


_FONT_PACK: Any | None = None


def get_font_pack() -> Any:
    global _FONT_PACK
    if _FONT_PACK is None:
        _FONT_PACK = _load_font_pack_module()
    return _FONT_PACK


# ---------------------------------------------------------------------------
# Corpus loading
# ---------------------------------------------------------------------------
def load_corpus(path: Path = DEFAULT_CORPUS_PATH) -> dict[str, Any]:
    with path.open("r", encoding="utf-8") as f:
        data = json.load(f)
    return data


def corpus_all_chars(corpus: dict[str, Any]) -> list[str]:
    chars: list[str] = []
    for stratum in ("k_ladder", "minimal_pairs", "diagonals_hooks", "enclosed_counters"):
        chars.extend(corpus["strata"][stratum])
    return chars


# ---------------------------------------------------------------------------
# Bitmap unpacking & preset rasterization
# ---------------------------------------------------------------------------
def unpack_glyph_ink(raw_bitmap: bytes, width: int, height: int, bpp: int) -> np.ndarray:
    """Unpack .n4fp row-aligned MSB-first bitmap into (H, W) uint8 ink levels.

    Returns ink in [0, 2^bpp - 1] where 0 = white paper, max = black ink.
    """
    if width == 0 or height == 0 or not raw_bitmap:
        return np.zeros((max(0, height), max(0, width)), dtype=np.uint8)
    if bpp == 1:
        stride = (width + 7) // 8
        buf = np.frombuffer(raw_bitmap, dtype=np.uint8).reshape((height, stride))
        bits = np.unpackbits(buf, axis=1)[:, :width]
        return bits.astype(np.uint8)
    if bpp == 2:
        stride = (width * 2 + 7) // 8
        buf = np.frombuffer(raw_bitmap, dtype=np.uint8).reshape((height, stride))
        out = np.zeros((height, width), dtype=np.uint8)
        for x in range(width):
            byte_idx = x >> 2
            shift = 6 - (x & 3) * 2
            out[:, x] = (buf[:, byte_idx] >> shift) & 0x3
        return out
    raise ValueError(f"Unsupported bpp={bpp}")


@dataclasses.dataclass(frozen=True)
class RenderPreset:
    """Configuration for one Note4 CJK rendering mode under evaluation."""

    name: str
    raster_px: int
    display_px: int
    bpp: int
    naive_linear: bool = False
    nn_upscale_to: int | None = None
    panel_params: twin.PanelParams = twin.NOTE4_QUALITY_2BPP
    tau_clean: float | None = None
    gamma: float | None = None


def default_note4_presets() -> list[RenderPreset]:
    """The 5 head-to-head Note4 rendering modes."""
    return [
        RenderPreset(
            name="16->24 NN (legacy Large)",
            raster_px=16,
            display_px=24,
            bpp=1,
            naive_linear=False,
            nn_upscale_to=24,
            panel_params=twin.NOTE4_PARTIAL_1BPP,
        ),
        RenderPreset(
            name="16px 1bpp (mono autohint)",
            raster_px=16,
            display_px=16,
            bpp=1,
            naive_linear=False,
            nn_upscale_to=None,
            panel_params=twin.NOTE4_PARTIAL_1BPP,
        ),
        RenderPreset(
            name="20px 2bpp (af_cjk + deadzone-Gamma + L*)",
            raster_px=20,
            display_px=20,
            bpp=2,
            naive_linear=False,
            nn_upscale_to=None,
            panel_params=twin.NOTE4_QUALITY_2BPP,
        ),
        RenderPreset(
            name="24px naive 2bpp (linear unhinted)",
            raster_px=24,
            display_px=24,
            bpp=2,
            naive_linear=True,
            nn_upscale_to=None,
            panel_params=twin.NOTE4_QUALITY_2BPP,
        ),
        RenderPreset(
            name="24px 2bpp (af_cjk + deadzone-Gamma + L*)",
            raster_px=24,
            display_px=24,
            bpp=2,
            naive_linear=False,
            nn_upscale_to=None,
            panel_params=twin.NOTE4_QUALITY_2BPP,
        ),
    ]


@dataclasses.dataclass
class SimulatedGlyph:
    """Simulated EPD reflectance/L* output for one rendered character."""

    char: str
    r_hat: np.ndarray        # Padded 2D reflectance map (float64)
    lstar: np.ndarray        # Padded 2D CIE L* map (float64)
    ink_mask: np.ndarray     # Thresholded foreground mask (L* < L*_mid)
    bbox: tuple[int, int, int, int]  # (top, left, bottom, right) inside padded map
    x_offset: int
    y_offset: int
    display_px: int


def _nn_upscale_2d(arr: np.ndarray, scale: float) -> np.ndarray:
    h, w = arr.shape
    if h == 0 or w == 0:
        return arr.copy()
    out_h = max(1, int(round(h * scale)))
    out_w = max(1, int(round(w * scale)))
    y_idx = np.clip((np.arange(out_h) * h) // out_h, 0, h - 1)
    x_idx = np.clip((np.arange(out_w) * w) // out_w, 0, w - 1)
    return arr[np.ix_(y_idx, x_idx)]


def rasterize_and_simulate(
    rasterizer: Any,
    ch: str,
    preset: RenderPreset,
    pad: int = PAD_PX,
) -> SimulatedGlyph:
    """Rasterize `ch` with `preset` and run it through the EPD Digital Twin."""
    glyph = rasterizer.rasterize(ord(ch), preset.bpp, naive_linear=preset.naive_linear)
    ink = unpack_glyph_ink(glyph.raw_bitmap, glyph.width, glyph.height, preset.bpp)
    x_off = glyph.x_offset
    y_off = glyph.y_offset

    if preset.nn_upscale_to is not None and preset.nn_upscale_to != preset.raster_px:
        scale = preset.nn_upscale_to / float(preset.raster_px)
        ink = _nn_upscale_2d(ink, scale)
        x_off = int(round(x_off * scale))
        y_off = int(round(y_off * scale))

    max_level = (1 << preset.bpp) - 1
    if ink.size == 0:
        hw_padded = np.full((pad * 2 + 1, pad * 2 + 1), max_level, dtype=np.uint8)
    else:
        hw_tight = (max_level - ink).astype(np.uint8)
        hw_padded = np.pad(hw_tight, pad_width=pad, mode="constant", constant_values=max_level)

    r_hat = twin.simulate_reflectance(hw_padded, preset.bpp, preset.panel_params)
    lstar = np.asarray(twin.cie_lstar(r_hat, preset.panel_params.rw_eff), dtype=np.float64)
    ink_mask = lstar < preset.panel_params.lstar_mid

    nz = np.argwhere(ink_mask)
    if nz.size == 0:
        bbox = (pad, pad, max(pad + 1, hw_padded.shape[0] - pad), max(pad + 1, hw_padded.shape[1] - pad))
    else:
        bbox = (
            int(nz[:, 0].min()),
            int(nz[:, 1].min()),
            int(nz[:, 0].max()) + 1,
            int(nz[:, 1].max()) + 1,
        )

    return SimulatedGlyph(
        char=ch,
        r_hat=r_hat,
        lstar=lstar,
        ink_mask=ink_mask,
        bbox=bbox,
        x_offset=x_off,
        y_offset=y_off,
        display_px=preset.display_px,
    )


# ---------------------------------------------------------------------------
# Gate 1: Topological Integrity (Betti numbers + stem-width CV)
# ---------------------------------------------------------------------------
def _count_components_runlength(binary_mask: np.ndarray, connectivity: int) -> int:
    """Count connected components of True pixels via horizontal run-length Union-Find.

    Supports 4-connectivity and 8-connectivity.
    """
    mask = np.asarray(binary_mask, dtype=bool)
    if mask.ndim != 2:
        raise ValueError(f"Expected 2D mask, got shape {mask.shape}")
    h, w = mask.shape
    if h == 0 or w == 0 or not np.any(mask):
        return 0

    parent: list[int] = []

    def find(x: int) -> int:
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def union(a: int, b: int) -> None:
        ra, rb = find(a), find(b)
        if ra != rb:
            parent[rb] = ra

    prev_runs: list[tuple[int, int, int]] = []  # (start_col, end_col_excl, label)
    diag = 1 if connectivity == 8 else 0

    for y in range(h):
        row = mask[y]
        if not np.any(row):
            prev_runs = []
            continue
        # Find run start/end edges using vectorized diff
        padded = np.empty(w + 2, dtype=np.int8)
        padded[0] = 0
        padded[1:-1] = row
        padded[-1] = 0
        diff = np.diff(padded)
        starts = np.flatnonzero(diff == 1)
        ends = np.flatnonzero(diff == -1)

        curr_runs: list[tuple[int, int, int]] = []
        p_idx = 0
        n_prev = len(prev_runs)

        for s_raw, e_raw in zip(starts.tolist(), ends.tolist()):
            lbl = len(parent)
            parent.append(lbl)
            # Advance prev_runs pointer past runs strictly left of (s_raw - diag)
            while p_idx < n_prev and prev_runs[p_idx][1] <= s_raw - diag:
                p_idx += 1
            j = p_idx
            while j < n_prev and prev_runs[j][0] < e_raw + diag:
                union(lbl, prev_runs[j][2])
                j += 1
            curr_runs.append((s_raw, e_raw, lbl))

        prev_runs = curr_runs

    roots = {find(i) for i in range(len(parent))}
    return len(roots)


def compute_betti_numbers(foreground_mask: np.ndarray) -> tuple[int, int]:
    """Compute digital Betti numbers (beta_0, beta_1) using the Jordan-consistent
    (8-foreground, 4-background) connectivity pair.

    - beta_0: number of 8-connected foreground (ink) components.
    - beta_1: number of 4-connected enclosed background (white) holes.
    """
    fg = np.asarray(foreground_mask, dtype=bool)
    if fg.ndim != 2:
        raise ValueError(f"Expected 2D mask, got shape {fg.shape}")
    beta_0 = _count_components_runlength(fg, connectivity=8)

    # Pad with 1px background frame so exterior background is guaranteed 1 component
    bg_padded = np.ones((fg.shape[0] + 2, fg.shape[1] + 2), dtype=bool)
    bg_padded[1:-1, 1:-1] = ~fg
    bg_components = _count_components_runlength(bg_padded, connectivity=4)
    beta_1 = max(0, bg_components - 1)
    return beta_0, beta_1


def compute_stem_width_cv(foreground_mask: np.ndarray) -> float:
    """Compute parallel stem-width coefficient of variation (sigma_w / w_bar)
    across horizontal and vertical stroke cross-sections."""
    fg = np.asarray(foreground_mask, dtype=bool)
    nz = np.argwhere(fg)
    if nz.size == 0:
        return 0.0
    top, left = int(nz[:, 0].min()), int(nz[:, 1].min())
    bottom, right = int(nz[:, 0].max()) + 1, int(nz[:, 1].max()) + 1
    crop = fg[top:bottom, left:right]
    h, w = crop.shape
    max_stem_x = max(2, int(math.floor(0.35 * w)))
    max_stem_y = max(2, int(math.floor(0.35 * h)))

    widths: list[int] = []

    # Horizontal runs (cross-sections of vertical stems)
    for y in range(h):
        row = crop[y]
        if not np.any(row):
            continue
        padded = np.concatenate(([0], row.astype(np.int8), [0]))
        diff = np.diff(padded)
        starts = np.flatnonzero(diff == 1)
        ends = np.flatnonzero(diff == -1)
        for length in (ends - starts).tolist():
            if length <= max_stem_x:
                widths.append(length)

    # Vertical runs (cross-sections of horizontal stems)
    for x in range(w):
        col = crop[:, x]
        if not np.any(col):
            continue
        padded = np.concatenate(([0], col.astype(np.int8), [0]))
        diff = np.diff(padded)
        starts = np.flatnonzero(diff == 1)
        ends = np.flatnonzero(diff == -1)
        for length in (ends - starts).tolist():
            if length <= max_stem_y:
                widths.append(length)

    if len(widths) < 2:
        return 0.0
    arr = np.asarray(widths, dtype=np.float64)
    mean_w = float(arr.mean())
    if mean_w <= 1e-12:
        return 0.0
    return float(arr.std(ddof=0) / mean_w)


# ---------------------------------------------------------------------------
# Gate 2: Skeleton-Aligned Valley-Peak Ray Casting
# ---------------------------------------------------------------------------
@dataclasses.dataclass(frozen=True)
class RayProbe:
    """Normalized internal counter probe extracted from the 128x128 reference."""

    axis: str        # "h" (horizontal scanline) or "v" (vertical scanline)
    v_norm: float    # Normalized scanline coordinate along perpendicular axis [0, 1]
    u_stroke1: float # Normalized midpoint of left/top flanking stroke
    u_valley: float  # Normalized midpoint of internal white counter
    u_stroke2: float # Normalized midpoint of right/bottom flanking stroke


@dataclasses.dataclass
class ReferenceGlyph:
    char: str
    mask: np.ndarray
    beta0: int
    beta1: int
    probes: list[RayProbe]


def extract_ray_probes(ref_mask: np.ndarray, num_scanlines: int = 16, min_counter_px: int = 2) -> list[RayProbe]:
    """Locate internal stroke->counter->stroke triples on a tight-cropped reference mask."""
    h, w = ref_mask.shape
    if h < 4 or w < 4:
        return []
    probes: list[RayProbe] = []

    def _scan_1d(line: np.ndarray, axis: str, v_norm: float) -> None:
        n = line.size
        padded = np.concatenate(([0], line.astype(np.int8), [0]))
        diff = np.diff(padded)
        starts = np.flatnonzero(diff == 1)
        ends = np.flatnonzero(diff == -1)
        if starts.size < 2:
            return
        for i in range(starts.size - 1):
            s1, e1 = int(starts[i]), int(ends[i])
            s2, e2 = int(starts[i + 1]), int(ends[i + 1])
            gap = s2 - e1
            if gap < min_counter_px:
                continue
            u1 = (0.5 * (s1 + e1)) / n
            u_val = (0.5 * (e1 + s2)) / n
            u2 = (0.5 * (s2 + e2)) / n
            probes.append(RayProbe(axis=axis, v_norm=v_norm, u_stroke1=u1, u_valley=u_val, u_stroke2=u2))

    ys = np.linspace(0.08 * h, 0.92 * h, num_scanlines)
    for y_f in ys:
        yi = int(np.clip(round(y_f), 0, h - 1))
        _scan_1d(ref_mask[yi, :], "h", (yi + 0.5) / h)

    xs = np.linspace(0.08 * w, 0.92 * w, num_scanlines)
    for x_f in xs:
        xi = int(np.clip(round(x_f), 0, w - 1))
        _scan_1d(ref_mask[:, xi], "v", (xi + 0.5) / w)

    return probes


def sample_bilinear(field: np.ndarray, y: float, x: float) -> float:
    """Bilinearly sample a 2D float array at pixel-center coordinates (y, x)."""
    h, w = field.shape
    yc = float(np.clip(y, 0.0, h - 1.0))
    xc = float(np.clip(x, 0.0, w - 1.0))
    y0 = int(math.floor(yc))
    x0 = int(math.floor(xc))
    y1 = min(y0 + 1, h - 1)
    x1 = min(x0 + 1, w - 1)
    wy = yc - y0
    wx = xc - x0
    v00 = field[y0, x0]
    v01 = field[y0, x1]
    v10 = field[y1, x0]
    v11 = field[y1, x1]
    return float(
        (1.0 - wy) * ((1.0 - wx) * v00 + wx * v01)
        + wy * ((1.0 - wx) * v10 + wx * v11)
    )


def evaluate_ray_probes(
    sim: SimulatedGlyph,
    probes: Sequence[RayProbe],
    params: twin.PanelParams,
) -> tuple[list[float], list[float], int]:
    """Evaluate Michelson contrast C_M, Delta L*_gap, and merge faults on `sim`."""
    top, left, bottom, right = sim.bbox
    bh = max(1, bottom - top)
    bw = max(1, right - left)

    cms: list[float] = []
    dl_gaps: list[float] = []
    merge_faults = 0

    for p in probes:
        if p.axis == "h":
            y = top + p.v_norm * bh - 0.5
            x1 = left + p.u_stroke1 * bw - 0.5
            xv = left + p.u_valley * bw - 0.5
            x2 = left + p.u_stroke2 * bw - 0.5
            r_s1 = sample_bilinear(sim.r_hat, y, x1)
            r_val = sample_bilinear(sim.r_hat, y, xv)
            r_s2 = sample_bilinear(sim.r_hat, y, x2)
        else:
            x = left + p.v_norm * bw - 0.5
            y1 = top + p.u_stroke1 * bh - 0.5
            yv = top + p.u_valley * bh - 0.5
            y2 = top + p.u_stroke2 * bh - 0.5
            r_s1 = sample_bilinear(sim.r_hat, y1, x)
            r_val = sample_bilinear(sim.r_hat, yv, x)
            r_s2 = sample_bilinear(sim.r_hat, y2, x)

        r_stroke = 0.5 * (r_s1 + r_s2)
        denom = r_val + r_stroke
        cm = max(0.0, (r_val - r_stroke) / denom) if denom > 1e-12 else 0.0

        l_val = float(twin.cie_lstar(r_val, params.rw_eff))
        l_stroke = float(twin.cie_lstar(r_stroke, params.rw_eff))
        dl_gap = l_val - l_stroke

        cms.append(cm)
        dl_gaps.append(dl_gap)
        if l_val < params.lstar_mid or dl_gap < MERGE_FAULT_DL_GAP_MIN:
            merge_faults += 1

    return cms, dl_gaps, merge_faults


def build_reference_glyphs(
    font_path: Path | None,
    chars: Sequence[str],
    ref_px: int = DEFAULT_REF_PX,
) -> dict[str, ReferenceGlyph]:
    """Rasterize high-res (128x128) ground-truth reference masks and probes."""
    fp = get_font_pack()
    rast = fp.FontRasterizer(font_path, ref_px, supersample=1, engine="freetype")
    refs: dict[str, ReferenceGlyph] = {}

    for ch in chars:
        cp = ord(ch)
        if rast.ft_face is not None:
            flags = fp.FT_LOAD_RENDER | fp.FT_LOAD_NO_HINTING
            rast.ft_face.load_char(ch, flags)
            cov = fp._unpack_ft_gray_bitmap(rast.ft_face.glyph.bitmap)
            mask = cov >= 0.5
        else:
            g = rast.rasterize(cp, bpp=1, naive_linear=False)
            mask = unpack_glyph_ink(g.raw_bitmap, g.width, g.height, 1) > 0

        nz = np.argwhere(mask)
        if nz.size > 0:
            top, left = int(nz[:, 0].min()), int(nz[:, 1].min())
            bottom, right = int(nz[:, 0].max()) + 1, int(nz[:, 1].max()) + 1
            crop = mask[top:bottom, left:right]
        else:
            crop = np.zeros((1, 1), dtype=bool)

        b0, b1 = compute_betti_numbers(crop)
        probes = extract_ray_probes(crop)
        refs[ch] = ReferenceGlyph(char=ch, mask=crop, beta0=b0, beta1=b1, probes=probes)

    return refs


# ---------------------------------------------------------------------------
# Gate 4: Minimal-Pair Confusable Separability Margin
# ---------------------------------------------------------------------------
def compute_pair_separability(
    sim_a: SimulatedGlyph,
    sim_b: SimulatedGlyph,
    params: twin.PanelParams,
) -> tuple[float, float]:
    """Compute (normalized L2 CIE L* distance, 1 - NCC) between two simulated glyphs."""
    # Place both padded L* maps on a common em-aligned canvas
    xa0, ya0 = sim_a.x_offset - PAD_PX, sim_a.y_offset - PAD_PX
    xb0, yb0 = sim_b.x_offset - PAD_PX, sim_b.y_offset - PAD_PX
    ha, wa = sim_a.lstar.shape
    hb, wb = sim_b.lstar.shape

    min_x = min(xa0, xb0)
    min_y = min(ya0, yb0)
    max_x = max(xa0 + wa, xb0 + wb)
    max_y = max(ya0 + ha, yb0 + hb)

    ch = max(1, max_y - min_y)
    cw = max(1, max_x - min_x)

    l_white = params.lstar_white
    canvas_a = np.full((ch, cw), l_white, dtype=np.float64)
    canvas_b = np.full((ch, cw), l_white, dtype=np.float64)

    canvas_a[ya0 - min_y : ya0 - min_y + ha, xa0 - min_x : xa0 - min_x + wa] = sim_a.lstar
    canvas_b[yb0 - min_y : yb0 - min_y + hb, xb0 - min_x : xb0 - min_x + wb] = sim_b.lstar

    union_ink = (canvas_a < params.lstar_mid) | (canvas_b < params.lstar_mid)
    nz = np.argwhere(union_ink)
    if nz.size > 0:
        r0 = max(0, int(nz[:, 0].min()) - 1)
        c0 = max(0, int(nz[:, 1].min()) - 1)
        r1 = min(ch, int(nz[:, 0].max()) + 2)
        c1 = min(cw, int(nz[:, 1].max()) + 2)
        roi_a = canvas_a[r0:r1, c0:c1]
        roi_b = canvas_b[r0:r1, c0:c1]
    else:
        roi_a = canvas_a
        roi_b = canvas_b

    diff = roi_a - roi_b
    dl2 = float(np.sqrt(np.mean(diff * diff)))

    ink_a = np.maximum(0.0, l_white - roi_a)
    ink_b = np.maximum(0.0, l_white - roi_b)
    denom = float(np.linalg.norm(ink_a) * np.linalg.norm(ink_b))
    ncc = float(np.sum(ink_a * ink_b) / denom) if denom > 1e-12 else 1.0
    ncc_dist = max(0.0, 1.0 - ncc)
    return dl2, ncc_dist


def run_optional_ocr_hook(
    ocr_hook: str,
    sim_glyphs: dict[str, SimulatedGlyph],
    params: twin.PanelParams,
) -> dict[str, Any]:
    """Export simulated glyphs as PNGs and invoke an external context-free OCR command."""
    with tempfile.TemporaryDirectory(prefix="cjk_ocr_hook_") as tmp:
        tmp_path = Path(tmp)
        manifest: list[dict[str, str]] = []
        for idx, (ch, sg) in enumerate(sim_glyphs.items()):
            img_arr = np.clip(np.rint((sg.lstar / params.lstar_white) * 255.0), 0, 255).astype(np.uint8)
            fname = f"glyph_{idx:04d}.png"
            Image.fromarray(img_arr, mode="L").save(tmp_path / fname)
            manifest.append({"char": ch, "file": fname})
        manifest_path = tmp_path / "manifest.json"
        manifest_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
        proc = subprocess.run(
            f"{ocr_hook} {manifest_path}",
            shell=True,
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            return {"status": "error", "returncode": proc.returncode, "stderr": proc.stderr.strip()}
        try:
            return {"status": "ok", "result": json.loads(proc.stdout)}
        except json.JSONDecodeError:
            return {"status": "ok", "raw_stdout": proc.stdout.strip()}


# ---------------------------------------------------------------------------
# Full Four-Gate Evaluation
# ---------------------------------------------------------------------------
def evaluate_preset(
    preset: RenderPreset,
    corpus: dict[str, Any],
    refs: dict[str, ReferenceGlyph],
    font_path: Path | None,
    ocr_hook: str | None = None,
) -> dict[str, Any]:
    """Run all Four Orthogonal Gates for a single RenderPreset."""
    fp = get_font_pack()
    qcfg = fp.QuantizeConfig.resolve(
        tau_clean=preset.tau_clean,
        gamma=preset.gamma,
        rw=preset.panel_params.rw,
        rk=preset.panel_params.rk,
    )
    rast = fp.FontRasterizer(font_path, preset.raster_px, supersample=4, engine="freetype", qcfg=qcfg)

    all_chars = corpus_all_chars(corpus)
    sim_glyphs: dict[str, SimulatedGlyph] = {}

    # Gate 1 accumulators
    broken_glyphs = 0
    total_delta_b0_pos = 0
    closed_hole_glyphs = 0
    total_ref_holes = 0
    total_closed_holes = 0
    stem_cvs: list[float] = []

    # Gate 2 accumulators
    all_cms: list[float] = []
    all_dl_gaps: list[float] = []
    total_probes = 0
    total_merge_faults = 0

    for ch in all_chars:
        sg = rasterize_and_simulate(rast, ch, preset)
        sim_glyphs[ch] = sg
        ref = refs[ch]

        # Gate 1
        sim_b0, sim_b1 = compute_betti_numbers(sg.ink_mask)
        if sim_b0 > ref.beta0:
            broken_glyphs += 1
            total_delta_b0_pos += sim_b0 - ref.beta0
        if ref.beta1 > 0:
            total_ref_holes += ref.beta1
            if sim_b1 < ref.beta1:
                closed_hole_glyphs += 1
                total_closed_holes += ref.beta1 - sim_b1
        stem_cvs.append(compute_stem_width_cv(sg.ink_mask))

        # Gate 2
        cms, dl_gaps, faults = evaluate_ray_probes(sg, ref.probes, preset.panel_params)
        all_cms.extend(cms)
        all_dl_gaps.extend(dl_gaps)
        total_probes += len(cms)
        total_merge_faults += faults

    n_chars = len(all_chars)
    broken_stroke_rate = broken_glyphs / max(1, n_chars)
    closed_hole_rate = total_closed_holes / max(1, total_ref_holes)
    closed_hole_glyph_rate = closed_hole_glyphs / max(1, n_chars)
    mean_stem_cv = float(np.mean(stem_cvs)) if stem_cvs else 0.0

    cm_arr = np.asarray(all_cms, dtype=np.float64) if all_cms else np.array([0.0])
    dl_arr = np.asarray(all_dl_gaps, dtype=np.float64) if all_dl_gaps else np.array([0.0])
    median_cm = float(np.median(cm_arr))
    p10_cm = float(np.percentile(cm_arr, 10))
    median_dl_gap = float(np.median(dl_arr))
    p10_dl_gap = float(np.percentile(dl_arr, 10))
    merge_fault_rate = total_merge_faults / max(1, total_probes)

    # Gate 3: Angular & Temporal Hysteresis
    p = preset.panel_params
    theta = twin.visual_angle_arcmin(preset.display_px, p.ppi, p.viewing_dist_mm, p.eta_face)
    if theta >= SUSTAINED_ARCMIN:
        angular_status = "SUSTAINED"
    elif theta >= SURVIVAL_ARCMIN:
        angular_status = "SURVIVAL"
    else:
        angular_status = "FAIL"

    if p.delta_l_bulk <= GHOST_BULK_SUSTAINED_MAX and p.delta_l_edge <= GHOST_EDGE_SUSTAINED_MAX:
        ghost_status = "PASS"
    elif p.delta_l_bulk <= GHOST_BULK_SURVIVAL_MAX and p.delta_l_edge <= GHOST_EDGE_SURVIVAL_MAX:
        ghost_status = "WARN"
    else:
        ghost_status = "FAIL"

    # Gate 4: Minimal-Pair Confusable Separability
    pairs = corpus["pairs"]
    pair_dl2s: list[float] = []
    pair_ncc_dists: list[float] = []
    confusable_pairs: list[dict[str, Any]] = []

    for ch_a, ch_b in pairs:
        dl2, ncc_d = compute_pair_separability(sim_glyphs[ch_a], sim_glyphs[ch_b], p)
        pair_dl2s.append(dl2)
        pair_ncc_dists.append(ncc_d)
        if dl2 < PAIR_CONFUSABLE_DL2_MIN or ncc_d < PAIR_CONFUSABLE_NCC_DIST_MIN:
            confusable_pairs.append({
                "pair": f"{ch_a}/{ch_b}",
                "dl2": round(dl2, 2),
                "ncc_dist": round(ncc_d, 4),
            })

    mean_pair_dl2 = float(np.mean(pair_dl2s)) if pair_dl2s else 0.0
    min_pair_dl2 = float(np.min(pair_dl2s)) if pair_dl2s else 0.0
    p10_pair_dl2 = float(np.percentile(pair_dl2s, 10)) if pair_dl2s else 0.0
    mean_ncc_dist = float(np.mean(pair_ncc_dists)) if pair_ncc_dists else 0.0
    confusable_error_rate = len(confusable_pairs) / max(1, len(pairs))

    gate4_out: dict[str, Any] = {
        "pair_count": len(pairs),
        "mean_dl2": round(mean_pair_dl2, 2),
        "p10_dl2": round(p10_pair_dl2, 2),
        "min_dl2": round(min_pair_dl2, 2),
        "mean_ncc_dist": round(mean_ncc_dist, 4),
        "confusable_error_rate": round(confusable_error_rate, 4),
        "confusable_pairs": confusable_pairs,
    }
    if ocr_hook:
        gate4_out["ocr_hook"] = run_optional_ocr_hook(ocr_hook, sim_glyphs, p)

    return {
        "preset": preset.name,
        "raster_px": preset.raster_px,
        "display_px": preset.display_px,
        "bpp": preset.bpp,
        "engine": rast.active_engine,
        "gate1_topology": {
            "broken_stroke_rate": round(broken_stroke_rate, 4),
            "mean_extra_components": round(total_delta_b0_pos / max(1, n_chars), 4),
            "closed_hole_rate": round(closed_hole_rate, 4),
            "closed_hole_glyph_rate": round(closed_hole_glyph_rate, 4),
            "stem_width_cv": round(mean_stem_cv, 4),
        },
        "gate2_optics": {
            "macro_acr": round(p.macro_acr, 2),
            "probe_count": total_probes,
            "median_cm": round(median_cm, 4),
            "p10_cm": round(p10_cm, 4),
            "median_dl_gap": round(median_dl_gap, 2),
            "p10_dl_gap": round(p10_dl_gap, 2),
            "merge_fault_rate": round(merge_fault_rate, 4),
        },
        "gate3_ergonomics": {
            "theta_arcmin": round(theta, 2),
            "angular_status": angular_status,
            "delta_l_bulk": p.delta_l_bulk,
            "delta_l_edge": p.delta_l_edge,
            "ghost_status": ghost_status,
        },
        "gate4_semantics": gate4_out,
    }


def format_markdown_scorecard(results: Sequence[dict[str, Any]]) -> str:
    """Format Four-Gate evaluation results as a Markdown scorecard table."""
    lines = [
        "| Mode | G1 Broken% | G1 ClosedHole% | G1 StemCV | G2 ACR | G2 Med C_M (p10) | G2 Med dL* (p10) | G2 MergeFault% | G3 Angle (Tier) | G3 Ghost B/E | G4 Pair dL2 (min) | G4 Confuse% |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- | ---: | ---: |",
    ]
    for r in results:
        g1 = r["gate1_topology"]
        g2 = r["gate2_optics"]
        g3 = r["gate3_ergonomics"]
        g4 = r["gate4_semantics"]
        lines.append(
            f"| {r['preset']} "
            f"| {g1['broken_stroke_rate'] * 100:.1f}% "
            f"| {g1['closed_hole_rate'] * 100:.1f}% "
            f"| {g1['stem_width_cv']:.3f} "
            f"| {g2['macro_acr']:.2f}:1 "
            f"| {g2['median_cm']:.3f} ({g2['p10_cm']:.3f}) "
            f"| {g2['median_dl_gap']:.1f} ({g2['p10_dl_gap']:.1f}) "
            f"| {g2['merge_fault_rate'] * 100:.1f}% "
            f"| {g3['theta_arcmin']:.1f}' ({g3['angular_status']}) "
            f"| {g3['delta_l_bulk']:.1f}/{g3['delta_l_edge']:.1f} ({g3['ghost_status']}) "
            f"| {g4['mean_dl2']:.1f} ({g4['min_dl2']:.1f}) "
            f"| {g4['confusable_error_rate'] * 100:.1f}% |"
        )
    return "\n".join(lines)


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Four-Gate CJK E-Ink Evaluation Bench for Zectrix Note4")
    parser.add_argument("--font", type=str, default=None, help="Path to CJK TTF/TTC font (auto-discovered if omitted)")
    parser.add_argument("--corpus", type=Path, default=DEFAULT_CORPUS_PATH, help="Path to cjk_eval_corpus.json")
    parser.add_argument("--json-out", type=Path, default=None, help="Optional path to write full JSON scorecard")
    parser.add_argument("--md-out", type=Path, default=None, help="Optional path to write Markdown scorecard")
    parser.add_argument("--ocr-hook", type=str, default=None, help="Optional external OCR hook command")
    args = parser.parse_args(argv)

    fp = get_font_pack()
    font_path = fp.discover_cjk_font(args.font)
    corpus = load_corpus(args.corpus)
    all_chars = corpus_all_chars(corpus)

    print(
        f"Zectrix Note4 Four-Gate CJK E-Ink Evaluation Bench\n"
        f"  Font   : {font_path if font_path else 'synthetic fallback'}\n"
        f"  Corpus : {len(all_chars)} unique chars ({len(corpus['pairs'])} minimal pairs)\n"
        f"  Panel  : 4.2\" 400x300 SSD2683 @ {twin.NOTE4_QUALITY_2BPP.ppi:.0f} PPI, "
        f"sigma_epd={twin.NOTE4_QUALITY_2BPP.sigma_epd}, n_yn={twin.NOTE4_QUALITY_2BPP.n_yn}\n",
        file=sys.stderr,
    )

    refs = build_reference_glyphs(font_path, all_chars, ref_px=DEFAULT_REF_PX)
    presets = default_note4_presets()
    results = [evaluate_preset(p, corpus, refs, font_path, ocr_hook=args.ocr_hook) for p in presets]

    md_table = format_markdown_scorecard(results)
    print(md_table)

    if args.md_out:
        args.md_out.parent.mkdir(parents=True, exist_ok=True)
        args.md_out.write_text(md_table + "\n", encoding="utf-8")
    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "font": str(font_path) if font_path else "synthetic",
            "corpus": str(args.corpus),
            "char_count": len(all_chars),
            "pair_count": len(corpus["pairs"]),
            "results": results,
        }
        args.json_out.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
