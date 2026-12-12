#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Image-domain Inverse Yule-Nielsen TRC pre-brightening and 45-degree
anisotropic multi-tone error diffusion / blue-noise dithering for 4-gray (2bpp)
and 16-gray (4bpp) EPD images, with strict 1-bit semantic --text-mask protection.

Masked text pixels (mask != 0) bypass TRC pre-brightening, blue-noise threshold
perturbation, and error diffusion completely (strict zero-bleed protection).

Usage:
    uv run tools/display-calibration/dither_epd_image.py \
        --input input.png --output dithered.png --bpp 2 \
        --n-yn 1.8 --rw 0.42 --rk 0.035 \
        --text-mask text_mask.png --bin-output dithered_2bpp.bin
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Optional, Sequence, Tuple

_THIS_DIR = str(Path(__file__).resolve().parent)
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

from fit_epd_fingerprint import build_inverse_yn_trc  # noqa: E402
from generate_epd_targets import (  # noqa: E402
    pack_2bpp,
    pack_4bpp,
    read_png_gray,
    write_png_gray,
)

# 45-degree anisotropic error-diffusion weights:
# Diagonal weights (5/16 + 5/16 = 10/16) dominate orthogonal weights (3/16 + 3/16 = 6/16),
# pushing residual quantization energy onto the visually less sensitive +-45 deg axes.
_ANISO_45_KERNEL: Tuple[Tuple[int, int, float], ...] = (
    (1, 0, 3.0 / 16.0),   # forward-right (along scan direction)
    (-1, 1, 5.0 / 16.0),  # down-back (45 deg diagonal)
    (0, 1, 3.0 / 16.0),   # down (orthogonal)
    (1, 1, 5.0 / 16.0),   # down-forward (45 deg diagonal)
)

# Plastic-constant R2 quasirandom constants for deterministic 45-deg blue-noise perturbation
_R2_A1 = 0.7548776662466927
_R2_A2 = 0.5698402909980532


def _blue_noise_offset(x: int, y: int) -> float:
    """Deterministic zero-mean [-0.5, 0.5] 45-deg rotated R2 blue-noise threshold jitter."""
    u = x + y
    v = x - y
    val = (0.5 + _R2_A1 * u + _R2_A2 * v) % 1.0
    return val - 0.5


def quantize_level(value: float, bpp: int) -> int:
    """Quantize a scalar in [0, 255] to the nearest native 2bpp or 4bpp grayscale value."""
    if bpp == 2:
        max_lvl = 3
        step = 85
    elif bpp == 4:
        max_lvl = 15
        step = 17
    else:
        raise ValueError(f"Unsupported bpp={bpp}; expected 2 or 4")

    clamped = 0.0 if value < 0.0 else (255.0 if value > 255.0 else value)
    lvl = int(round((clamped * max_lvl) / 255.0))
    if lvl < 0:
        lvl = 0
    elif lvl > max_lvl:
        lvl = max_lvl
    return lvl * step


def dither_epd_image(
    pixels: bytes | bytearray,
    width: int,
    height: int,
    bpp: int = 2,
    trc_lut: Optional[Sequence[int]] = None,
    n_yn: float = 1.6,
    rw: float = 0.42,
    rk: float = 0.035,
    text_mask: Optional[bytes | bytearray] = None,
    blue_noise_strength: float = 0.15,
) -> bytearray:
    """Apply inverse Yule-Nielsen TRC pre-brightening and 45-deg anisotropic
    multi-tone error diffusion with strict zero-bleed text-mask protection.

    Args:
        pixels: Row-major 8-bit grayscale image bytes (length width * height).
        width: Image width in pixels.
        height: Image height in pixels.
        bpp: Target bit depth (2 for 4-gray, 4 for 16-gray).
        trc_lut: Optional explicit 256-entry inverse Yule-Nielsen LUT. If None,
            built from (n_yn, rw, rk).
        n_yn: Yule-Nielsen n-factor (used when trc_lut is None).
        rw: Full-white reflectance R_W (used when trc_lut is None).
        rk: Full-black reflectance R_K (used when trc_lut is None).
        text_mask: Optional 1-bit semantic mask (length width * height; nonzero =
            protected text pixel). Protected pixels bypass TRC and dithering
            completely and neither receive nor emit quantization error.
        blue_noise_strength: Fraction of one quantization step used for
            45-deg blue-noise threshold modulation (default 0.15).

    Returns:
        Row-major bytearray of quantized 8-bit grayscale values in the native
        2bpp ({0, 85, 170, 255}) or 4bpp ({0, 17, ..., 255}) palette.
    """
    n_px = width * height
    if len(pixels) != n_px:
        raise ValueError(f"Expected {n_px} pixels, got {len(pixels)}")
    if bpp not in (2, 4):
        raise ValueError(f"Unsupported bpp={bpp}; expected 2 or 4")
    if text_mask is not None and len(text_mask) != n_px:
        raise ValueError(f"Expected {n_px} text_mask bytes, got {len(text_mask)}")

    if trc_lut is None:
        lut = build_inverse_yn_trc(n_yn=n_yn, rw=rw, rk=rk)
    else:
        if len(trc_lut) != 256:
            raise ValueError(f"Expected 256-entry trc_lut, got {len(trc_lut)}")
        lut = list(trc_lut)

    q_step = 85.0 if bpp == 2 else 17.0
    bn_amp = max(0.0, float(blue_noise_strength)) * q_step

    # Working buffer: unmasked pixels receive inverse Yule-Nielsen TRC pre-brightening;
    # masked text pixels keep their exact raw input value untouched.
    buf = [0.0] * n_px
    is_masked = [False] * n_px
    if text_mask is not None:
        for i in range(n_px):
            if text_mask[i] != 0:
                is_masked[i] = True
                buf[i] = float(pixels[i])
            else:
                buf[i] = float(lut[pixels[i]])
    else:
        for i in range(n_px):
            buf[i] = float(lut[pixels[i]])

    out = bytearray(n_px)

    # Serpentine 45-degree anisotropic error diffusion
    for y in range(height):
        row_off = y * width
        if (y & 1) == 0:
            x_range = range(0, width, 1)
            scan_dir = 1
        else:
            x_range = range(width - 1, -1, -1)
            scan_dir = -1

        for x in x_range:
            idx = row_off + x
            if is_masked[idx]:
                # Strict zero-bleed text protection: direct quantization of raw pixel,
                # no TRC distortion, no blue-noise perturbation, no error diffusion.
                out[idx] = quantize_level(pixels[idx], bpp)
                continue

            cur = buf[idx]
            jitter = bn_amp * _blue_noise_offset(x, y) if bn_amp > 0.0 else 0.0
            quant = quantize_level(cur + jitter, bpp)
            out[idx] = quant
            err = cur - quant
            if err == 0.0:
                continue

            # Collect unmasked in-bounds neighbors and renormalize weights so
            # zero error ever bleeds into protected text pixels.
            targets = []
            w_sum = 0.0
            for dx_rel, dy_rel, weight in _ANISO_45_KERNEL:
                nx = x + dx_rel * scan_dir
                ny = y + dy_rel
                if 0 <= nx < width and 0 <= ny < height:
                    n_idx = ny * width + nx
                    if not is_masked[n_idx]:
                        targets.append((n_idx, weight))
                        w_sum += weight

            if w_sum > 0.0:
                inv_w = err / w_sum
                for n_idx, weight in targets:
                    buf[n_idx] += weight * inv_w

    return out


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Apply inverse Yule-Nielsen TRC + 45-deg EPD dithering with text-mask protection."
    )
    parser.add_argument("--input", type=Path, required=True, help="Input PNG image path.")
    parser.add_argument("--output", type=Path, required=True, help="Output dithered PNG path.")
    parser.add_argument("--bpp", type=int, default=2, choices=(2, 4), help="Target bit depth (2=4-gray, 4=16-gray).")
    parser.add_argument("--text-mask", type=Path, default=None, help="Optional 1-bit text mask PNG (nonzero=protected text).")
    parser.add_argument(
        "--invert-mask",
        action="store_true",
        help="Invert mask polarity (treat dark pixels <128 in --text-mask as protected text).",
    )
    parser.add_argument("--fingerprint", type=Path, default=None, help="Optional JSON output from fit_epd_fingerprint.py.")
    parser.add_argument("--n-yn", type=float, default=1.6, help="Yule-Nielsen n-factor (ignored if --fingerprint is set).")
    parser.add_argument("--rw", type=float, default=0.42, help="Full-white reflectance R_W (ignored if --fingerprint is set).")
    parser.add_argument("--rk", type=float, default=0.035, help="Full-black reflectance R_K (ignored if --fingerprint is set).")
    parser.add_argument(
        "--blue-noise-strength",
        type=float,
        default=0.15,
        help="Blue-noise threshold modulation fraction of one quantization step (default: 0.15).",
    )
    parser.add_argument("--bin-output", type=Path, default=None, help="Optional packed 2bpp/4bpp .bin output path.")
    args = parser.parse_args(argv)

    width, height, pixels = read_png_gray(args.input)

    mask_bytes: Optional[bytearray] = None
    if args.text_mask is not None:
        mw, mh, raw_mask = read_png_gray(args.text_mask)
        if (mw, mh) != (width, height):
            raise SystemExit(
                f"Text mask dimensions ({mw}x{mh}) do not match input ({width}x{height})"
            )
        if args.invert_mask:
            mask_bytes = bytearray(255 if v < 128 else 0 for v in raw_mask)
        else:
            mask_bytes = bytearray(255 if v >= 128 else 0 for v in raw_mask)

    trc_lut = None
    if args.fingerprint is not None:
        fp = json.loads(args.fingerprint.read_text(encoding="utf-8"))
        trc_lut = fp["trc_lut"]

    dithered = dither_epd_image(
        pixels=pixels,
        width=width,
        height=height,
        bpp=args.bpp,
        trc_lut=trc_lut,
        n_yn=args.n_yn,
        rw=args.rw,
        rk=args.rk,
        text_mask=mask_bytes,
        blue_noise_strength=args.blue_noise_strength,
    )

    args.output.parent.mkdir(parents=True, exist_ok=True)
    write_png_gray(args.output, width, height, dithered)

    if args.bin_output is not None:
        args.bin_output.parent.mkdir(parents=True, exist_ok=True)
        packed = pack_2bpp(dithered, width, height) if args.bpp == 2 else pack_4bpp(dithered, width, height)
        args.bin_output.write_bytes(packed)

    print(f"Wrote {width}x{height} {args.bpp}bpp dithered EPD image to {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
