#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy>=1.26,<3"]
# ///
"""Deterministic EPD + HVS Forward Simulator (Digital Twin) for Zectrix Note4.

Models the optical and perceptual imaging chain of a monochrome electrophoretic
display (default: 4.2" 400x300 SSD2683 @ 119 PPI):

  1. Hardware drive level quantization (1bpp / 2bpp / 4bpp, 0=black .. max=white)
     mapped to CIE L*-uniform steady-state reflectances R_0 in [R_K, R_W].
  2. Convolution-modified Yule-Nielsen lateral optical scattering:
         R_hat(x) = (h_EPD(sigma_EPD) * R_0^(1 / n_YN))^(n_YN) + R_floor
     Because u -> u^(n_YN) is strictly convex for n_YN > 1, Jensen's inequality
     reproduces physical EPD optical dot-gain (dark encroachment > light
     compensation).
  3. CIE 1976 L*(R, R_W_eff) perceptual lightness mapping.
  4. Human Visual System (HVS) angular subtense and Master Resolution Inequality.
"""

from __future__ import annotations

import dataclasses
import math
from typing import Union

import numpy as np

ArrayLike = Union[np.ndarray, float, int]

_CIE_EPSILON = (6.0 / 29.0) ** 3  # 0.008856451679035631
_CIE_KAPPA = (29.0 / 3.0) ** 3    # 903.2962962962963


@dataclasses.dataclass(frozen=True)
class PanelParams:
    """Electro-optical and ergonomic parameters for an EPD panel & viewing setup."""

    ppi: float = 119.0              # 4.2" 400x300 SSD2683 native density
    viewing_dist_mm: float = 400.0  # Nominal handheld reading distance
    eta_face: float = 0.90          # CJK glyph face-to-em-square fill ratio
    rw: float = 0.44                # Steady-state paper white reflectance
    rk: float = 0.035               # Steady-state black ink reflectance
    r_floor: float = 0.012          # Front-plane specular / ambient glare floor
    sigma_epd: float = 0.35         # Lateral optical PSF sigma (native pixels)
    n_yn: float = 1.9               # Yule-Nielsen scattering exponent (> 1)
    delta_l_bulk: float = 0.8       # Bulk ghosting hysteresis (CIE L* units)
    delta_l_edge: float = 1.4       # Edge ghosting hysteresis (CIE L* units)

    def __post_init__(self) -> None:
        if self.ppi <= 0.0:
            raise ValueError(f"ppi must be > 0, got {self.ppi}")
        if self.viewing_dist_mm <= 0.0:
            raise ValueError(f"viewing_dist_mm must be > 0, got {self.viewing_dist_mm}")
        if not (0.0 < self.eta_face <= 1.0):
            raise ValueError(f"eta_face must be in (0, 1], got {self.eta_face}")
        if not (0.0 <= self.rk < self.rw <= 1.0):
            raise ValueError(f"Require 0 <= rk < rw <= 1, got rk={self.rk}, rw={self.rw}")
        if self.r_floor < 0.0:
            raise ValueError(f"r_floor must be >= 0, got {self.r_floor}")
        if self.sigma_epd < 0.0:
            raise ValueError(f"sigma_epd must be >= 0, got {self.sigma_epd}")
        if self.n_yn <= 0.0:
            raise ValueError(f"n_yn must be > 0, got {self.n_yn}")

    @property
    def rw_eff(self) -> float:
        """Effective white reflectance including front-plane glare floor."""
        return self.rw + self.r_floor

    @property
    def rk_eff(self) -> float:
        """Effective black reflectance including front-plane glare floor."""
        return self.rk + self.r_floor

    @property
    def macro_acr(self) -> float:
        """Macro Ambient Contrast Ratio (R_W + R_floor) / (R_K + R_floor)."""
        return self.rw_eff / self.rk_eff

    @property
    def lstar_white(self) -> float:
        """CIE L* of effective paper white (100.0)."""
        return float(cie_lstar(self.rw_eff, self.rw_eff))

    @property
    def lstar_black(self) -> float:
        """CIE L* of effective black ink relative to effective paper white."""
        return float(cie_lstar(self.rk_eff, self.rw_eff))

    @property
    def lstar_mid(self) -> float:
        """Perceptual lightness midpoint 0.5 * (L*_W + L*_K)."""
        return 0.5 * (self.lstar_white + self.lstar_black)


# Default Note4 SSD2683 operating profiles
NOTE4_QUALITY_2BPP = PanelParams(delta_l_bulk=0.8, delta_l_edge=1.4)
NOTE4_PARTIAL_1BPP = PanelParams(delta_l_bulk=2.4, delta_l_edge=3.2)


def cie_lstar(r: ArrayLike, rw_eff: float) -> np.ndarray | float:
    """Compute CIE 1976 L*(R, R_W_eff) with the standard piecewise linear toe.

    Returns a scalar float if `r` is a Python scalar, or a float64 ndarray if `r`
    is an ndarray.
    """
    if rw_eff <= 0.0:
        raise ValueError(f"rw_eff must be > 0, got {rw_eff}")
    is_scalar = np.ndim(r) == 0 and not isinstance(r, np.ndarray)
    arr = np.maximum(np.asarray(r, dtype=np.float64) / rw_eff, 0.0)
    out = np.where(
        arr > _CIE_EPSILON,
        116.0 * np.cbrt(arr) - 16.0,
        _CIE_KAPPA * arr,
    )
    return float(out) if is_scalar else out


def ssd2683_reflectance_lut(bpp: int, params: PanelParams = NOTE4_QUALITY_2BPP) -> np.ndarray:
    """Return steady-state reflectance LUT R_0[level] for SSD2683 drive levels.

    Convention: level 0 = black (R_K) .. level (2^bpp - 1) = white (R_W),
    uniformly spaced in CIE L* relative to R_W.
    """
    if bpp not in (1, 2, 4):
        raise ValueError(f"Unsupported bpp={bpp}; expected 1, 2, or 4")
    n_levels = 1 << bpp
    if n_levels == 2:
        return np.array([params.rk, params.rw], dtype=np.float64)

    l_k = float(cie_lstar(params.rk, params.rw))
    l_w = float(cie_lstar(params.rw, params.rw))  # 100.0
    l_levels = np.linspace(l_k, l_w, n_levels, dtype=np.float64)
    r_levels = np.where(
        l_levels > 8.0,
        params.rw * np.power((l_levels + 16.0) / 116.0, 3.0),
        params.rw * (l_levels / _CIE_KAPPA),
    )
    # Pin endpoints exactly to rk and rw to eliminate floating-point drift
    r_levels[0] = params.rk
    r_levels[-1] = params.rw
    return r_levels


def gaussian_kernel_1d(sigma: float, truncate: float = 4.0) -> np.ndarray:
    """Build a normalized 1D discrete Gaussian kernel for standard deviation `sigma`."""
    if sigma <= 0.0:
        return np.array([1.0], dtype=np.float64)
    radius = max(1, int(math.ceil(truncate * sigma)))
    x = np.arange(-radius, radius + 1, dtype=np.float64)
    k = np.exp(-0.5 * (x / sigma) ** 2)
    k /= k.sum()
    return k


def convolve_separable_2d(field: np.ndarray, kernel_1d: np.ndarray) -> np.ndarray:
    """Apply a 1D symmetric kernel separably along axes 0 and 1 with edge padding."""
    arr = np.asarray(field, dtype=np.float64)
    if arr.ndim != 2:
        raise ValueError(f"Expected 2D array, got shape {arr.shape}")
    k = np.asarray(kernel_1d, dtype=np.float64)
    if k.size <= 1:
        return arr.copy()
    radius = k.size // 2

    # Horizontal pass (axis 1)
    padded_x = np.pad(arr, ((0, 0), (radius, radius)), mode="edge")
    tmp = np.zeros_like(arr, dtype=np.float64)
    w = arr.shape[1]
    for i, weight in enumerate(k):
        tmp += weight * padded_x[:, i : i + w]

    # Vertical pass (axis 0)
    padded_y = np.pad(tmp, ((radius, radius), (0, 0)), mode="edge")
    out = np.zeros_like(arr, dtype=np.float64)
    h = arr.shape[0]
    for i, weight in enumerate(k):
        out += weight * padded_y[i : i + h, :]

    return out


def simulate_reflectance(
    grid_uint8: np.ndarray,
    bpp: int,
    params: PanelParams = NOTE4_QUALITY_2BPP,
) -> np.ndarray:
    """Simulate physical panel reflectance R_hat(x) from SSD2683 drive levels.

    Args:
        grid_uint8: 2D array of hardware pixel levels in [0, 2^bpp - 1], where
            0 = black ink and (2^bpp - 1) = paper white.
        bpp: Bit depth (1, 2, or 4).
        params: Panel electro-optical parameters.

    Returns:
        2D float64 array of simulated physical reflectances R_hat in
        [R_K + R_floor, R_W + R_floor].
    """
    grid = np.asarray(grid_uint8)
    if grid.ndim != 2:
        raise ValueError(f"grid_uint8 must be 2D, got shape {grid.shape}")
    lut = ssd2683_reflectance_lut(bpp, params)
    max_level = lut.size - 1
    clipped = np.clip(grid, 0, max_level).astype(np.intp)
    r0 = lut[clipped]

    if params.sigma_epd > 0.0:
        inv_n = 1.0 / params.n_yn
        r_pow = np.power(np.maximum(r0, 0.0), inv_n)
        kernel = gaussian_kernel_1d(params.sigma_epd)
        r_conv = convolve_separable_2d(r_pow, kernel)
        r_yn = np.power(np.maximum(r_conv, 0.0), params.n_yn)
    else:
        r_yn = r0

    return r_yn + params.r_floor


def visual_angle_arcmin(
    px_size: float,
    ppi: float,
    viewing_dist_mm: float,
    eta_face: float = 0.90,
) -> float:
    """Compute angular subtense (arcminutes) of a CJK glyph face at viewing_dist_mm."""
    if px_size <= 0.0 or ppi <= 0.0 or viewing_dist_mm <= 0.0 or eta_face <= 0.0:
        raise ValueError("px_size, ppi, viewing_dist_mm, and eta_face must be > 0")
    height_mm = px_size * eta_face * (25.4 / ppi)
    theta_rad = 2.0 * math.atan(height_mm / (2.0 * viewing_dist_mm))
    return math.degrees(theta_rad) * 60.0


def master_inequality_min_px(
    k: float,
    sigma_epd: float,
    eta_margin: float = 0.06,
    kappa_spread: float = 4.0,
) -> float:
    """Master Resolution Inequality lower bound N_min(K, sigma_EPD) in native pixels.

    Computes the minimum em-square pixel size required to resolve K parallel
    strokes separated by (K - 1) internal counters under lateral optical spread
    sigma_epd and side-bearing margin fraction eta_margin:

        N_min = (2*K - 1 + kappa_spread * sigma_epd) / (1 - 2 * eta_margin)
    """
    if k < 1.0:
        raise ValueError(f"k must be >= 1, got {k}")
    if sigma_epd < 0.0:
        raise ValueError(f"sigma_epd must be >= 0, got {sigma_epd}")
    if not (0.0 <= eta_margin < 0.5):
        raise ValueError(f"eta_margin must be in [0, 0.5), got {eta_margin}")
    if kappa_spread < 0.0:
        raise ValueError(f"kappa_spread must be >= 0, got {kappa_spread}")
    return (2.0 * k - 1.0 + kappa_spread * sigma_epd) / (1.0 - 2.0 * eta_margin)
