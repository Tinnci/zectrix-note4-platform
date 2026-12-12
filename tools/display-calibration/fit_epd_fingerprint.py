#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Fit the Hersch-Crete / Yule-Nielsen optical & electric-field dot-gain
fingerprint of an E-ink panel and compute recommended .n4fp rendering
parameters plus a 256-entry inverse Yule-Nielsen TRC lookup table.

Model:
    a_eff(m) = clip(0.5 + 2 * delta_elec / (m * pitch), 0, 1)
    R_bar(m)^(1 / n_yn) = (1 - a_eff(m)) * R_W^(1 / n_yn) + a_eff(m) * R_K^(1 / n_yn)

.n4fp recommendations from measured edge spread sigma_epd (in native pixels):
    tau_clean = clip(0.05 + 0.12 * sigma_epd, 0.06, 0.15)
    gamma     = 1.4 + 0.9 * sigma_epd

Usage:
    uv run tools/display-calibration/fit_epd_fingerprint.py \
        --reflectances 0.145,0.168,0.181,0.188,0.191 \
        --rw 0.42 --rk 0.035 --pitch 169.3 --sigma-epd 0.55 \
        --output build/note4_fingerprint.json
"""

from __future__ import annotations

import argparse
import json
import math
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Dict, List, Sequence, Tuple

DEFAULT_PERIODS_PX: Tuple[int, ...] = (1, 2, 4, 8, 16)
DEFAULT_PITCH_UM: float = 169.3  # ~150 PPI on Zectrix Note4 400x300 panel


@dataclass(frozen=True)
class EpdFingerprint:
    delta_elec_um: float
    n_yn: float
    rw: float
    rk: float
    pitch_um: float
    rmse: float
    sigma_epd: float
    tau_clean: float
    gamma: float
    trc_lut: List[int]

    def to_dict(self) -> Dict:
        data = asdict(self)
        data["n4fp_recommendations"] = {
            "tau_clean": self.tau_clean,
            "gamma": self.gamma,
            "sigma_epd": self.sigma_epd,
        }
        return data


def predict_hersch_crete_reflectance(
    m_px: float,
    delta_elec_um: float,
    n_yn: float,
    rw: float,
    rk: float,
    pitch_um: float = DEFAULT_PITCH_UM,
) -> float:
    """Predict macro reflectance R_bar(m) for a 50%-duty checkerboard of block size m_px."""
    if m_px <= 0 or pitch_um <= 0:
        raise ValueError("m_px and pitch_um must be positive")
    if n_yn <= 0:
        raise ValueError("n_yn must be positive")
    if not (0.0 < rk < rw <= 1.0):
        raise ValueError(f"Expected 0 < rk < rw <= 1, got rk={rk}, rw={rw}")

    a_eff = 0.5 + (2.0 * delta_elec_um) / (m_px * pitch_um)
    if a_eff < 0.0:
        a_eff = 0.0
    elif a_eff > 1.0:
        a_eff = 1.0

    inv_n = 1.0 / n_yn
    r_eff_inv = (1.0 - a_eff) * (rw ** inv_n) + a_eff * (rk ** inv_n)
    if r_eff_inv <= 0.0:
        return 0.0
    return r_eff_inv ** n_yn


def _estimate_delta_for_fixed_n(
    periods_px: Sequence[float],
    reflectances: Sequence[float],
    n_yn: float,
    rw: float,
    rk: float,
    pitch_um: float,
) -> float:
    """Closed-form linear least-squares estimate of delta_elec_um for fixed n_yn."""
    inv_n = 1.0 / n_yn
    rw_inv = rw ** inv_n
    rk_inv = rk ** inv_n
    denom = rw_inv - rk_inv
    if abs(denom) < 1e-12:
        return 0.0

    num = 0.0
    den = 0.0
    for m, r_meas in zip(periods_px, reflectances):
        r_clamped = max(rk, min(rw, r_meas))
        a_obs = (rw_inv - (r_clamped ** inv_n)) / denom
        x = 2.0 / (m * pitch_um)
        y = a_obs - 0.5
        num += x * y
        den += x * x
    return num / den if den > 1e-18 else 0.0


def fit_hersch_crete_yule_nielsen(
    reflectances: Sequence[float],
    rw: float,
    rk: float,
    periods_px: Sequence[float] = DEFAULT_PERIODS_PX,
    pitch_um: float = DEFAULT_PITCH_UM,
    max_iter: int = 200,
) -> Tuple[float, float, float]:
    """Solve for (delta_elec_um, n_yn, rmse) via multi-start Levenberg-Marquardt.

    Pure Python nonlinear least squares with zero third-party dependencies.
    """
    if len(reflectances) != len(periods_px):
        raise ValueError(
            f"Length mismatch: {len(reflectances)} reflectances vs {len(periods_px)} periods"
        )
    if len(reflectances) < 2:
        raise ValueError("At least 2 period measurements are required")
    if not (0.0 < rk < rw <= 1.0):
        raise ValueError(f"Expected 0 < rk < rw <= 1, got rk={rk}, rw={rw}")
    if pitch_um <= 0.0:
        raise ValueError("pitch_um must be positive")

    def residuals(delta: float, n_val: float) -> List[float]:
        return [
            predict_hersch_crete_reflectance(m, delta, n_val, rw, rk, pitch_um) - r_obs
            for m, r_obs in zip(periods_px, reflectances)
        ]

    def cost(delta: float, n_val: float) -> float:
        res = residuals(delta, n_val)
        return sum(r * r for r in res)

    # 1. Global coarse scan over n_yn using analytical delta_elec(n_yn)
    best_cost = float("inf")
    best_delta = 0.0
    best_n = 1.5
    n_candidates = [0.5 + 0.1 * i for i in range(116)]  # 0.5 .. 12.0
    for n_try in n_candidates:
        d_try = _estimate_delta_for_fixed_n(periods_px, reflectances, n_try, rw, rk, pitch_um)
        # Keep delta within physically plausible bounds for a_eff in (0, 1)
        d_bound = 0.24 * min(periods_px) * pitch_um
        d_try = max(-d_bound, min(d_bound, d_try))
        c = cost(d_try, n_try)
        if c < best_cost:
            best_cost = c
            best_delta = d_try
            best_n = n_try

    # 2. Levenberg-Marquardt refinement in 2D (delta_elec_um, n_yn)
    delta = best_delta
    n_yn = best_n
    lam = 1e-3
    eps_d = 1e-5
    eps_n = 1e-6
    cur_res = residuals(delta, n_yn)
    cur_cost = sum(r * r for r in cur_res)

    for _ in range(max_iter):
        # Central-difference Jacobian J (M x 2)
        res_dp = residuals(delta + eps_d, n_yn)
        res_dm = residuals(delta - eps_d, n_yn)
        n_step = min(eps_n, 0.25 * n_yn)
        res_np = residuals(delta, n_yn + n_step)
        res_nm = residuals(delta, max(1e-4, n_yn - n_step))
        n_span = (n_yn + n_step) - max(1e-4, n_yn - n_step)

        j00 = j01 = j11 = 0.0
        g0 = g1 = 0.0
        for i in range(len(periods_px)):
            jd = (res_dp[i] - res_dm[i]) / (2.0 * eps_d)
            jn = (res_np[i] - res_nm[i]) / n_span
            ri = cur_res[i]
            j00 += jd * jd
            j01 += jd * jn
            j11 += jn * jn
            g0 += jd * ri
            g1 += jn * ri

        # Solve (J^T J + lam * diag(J^T J)) * step = -J^T r
        a00 = j00 + lam * max(j00, 1e-12)
        a11 = j11 + lam * max(j11, 1e-12)
        a01 = j01
        det = a00 * a11 - a01 * a01
        if abs(det) < 1e-24:
            lam *= 10.0
            if lam > 1e12:
                break
            continue

        step_d = -(a11 * g0 - a01 * g1) / det
        step_n = -(-a01 * g0 + a00 * g1) / det

        cand_d = delta + step_d
        cand_n = max(0.2, min(50.0, n_yn + step_n))
        cand_res = residuals(cand_d, cand_n)
        cand_cost = sum(r * r for r in cand_res)

        if cand_cost < cur_cost:
            improvement = cur_cost - cand_cost
            delta, n_yn = cand_d, cand_n
            cur_res, cur_cost = cand_res, cand_cost
            lam = max(1e-12, lam * 0.3)
            if math.hypot(step_d, step_n) < 1e-11 and improvement < 1e-18:
                break
        else:
            lam *= 5.0
            if lam > 1e12:
                break

    rmse = math.sqrt(cur_cost / len(periods_px))
    return delta, n_yn, rmse


def recommend_n4fp_params(sigma_epd: float) -> Tuple[float, float]:
    """Compute recommended .n4fp rendering parameters from measured edge spread sigma_epd.

    tau_clean = clip(0.05 + 0.12 * sigma_epd, 0.06, 0.15)
    gamma     = 1.4 + 0.9 * sigma_epd
    """
    if sigma_epd < 0.0:
        raise ValueError("sigma_epd must be non-negative")
    tau_clean = max(0.06, min(0.15, 0.05 + 0.12 * sigma_epd))
    gamma = 1.4 + 0.9 * sigma_epd
    return tau_clean, gamma


def build_inverse_yn_trc(
    n_yn: float,
    rw: float = 0.42,
    rk: float = 0.035,
) -> List[int]:
    """Build a 256-entry inverse Yule-Nielsen dot-gain TRC lookup table.

    Maps desired normalized reflectance v/255 in [0, 1] to pre-brightened
    halftone drive level LUT[v] in [0, 255] such that Yule-Nielsen optical
    dot gain reproduces linear target reflectance R_K + (v/255) * (R_W - R_K).
    """
    if n_yn <= 0.0:
        raise ValueError("n_yn must be positive")
    if not (0.0 < rk < rw <= 1.0):
        raise ValueError(f"Expected 0 < rk < rw <= 1, got rk={rk}, rw={rw}")

    inv_n = 1.0 / n_yn
    rw_inv = rw ** inv_n
    rk_inv = rk ** inv_n
    denom = rw_inv - rk_inv

    lut: List[int] = []
    for v in range(256):
        t = v / 255.0
        r_target = rk + t * (rw - rk)
        w = ((r_target ** inv_n) - rk_inv) / denom
        w = max(0.0, min(1.0, w))
        lut.append(int(round(255.0 * w)))
    lut[0] = 0
    lut[255] = 255
    return lut


def fit_epd_fingerprint(
    reflectances: Sequence[float],
    rw: float,
    rk: float,
    sigma_epd: float = 0.5,
    periods_px: Sequence[float] = DEFAULT_PERIODS_PX,
    pitch_um: float = DEFAULT_PITCH_UM,
) -> EpdFingerprint:
    """Run full optical/dot-gain fit and compute .n4fp parameters and TRC LUT."""
    delta_elec_um, n_yn, rmse = fit_hersch_crete_yule_nielsen(
        reflectances=reflectances,
        rw=rw,
        rk=rk,
        periods_px=periods_px,
        pitch_um=pitch_um,
    )
    tau_clean, gamma = recommend_n4fp_params(sigma_epd)
    trc_lut = build_inverse_yn_trc(n_yn=n_yn, rw=rw, rk=rk)
    return EpdFingerprint(
        delta_elec_um=delta_elec_um,
        n_yn=n_yn,
        rw=rw,
        rk=rk,
        pitch_um=pitch_um,
        rmse=rmse,
        sigma_epd=sigma_epd,
        tau_clean=tau_clean,
        gamma=gamma,
        trc_lut=trc_lut,
    )


def _parse_float_list(raw: str) -> List[float]:
    return [float(tok.strip()) for tok in raw.split(",") if tok.strip()]


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Fit Hersch-Crete / Yule-Nielsen EPD fingerprint and compute .n4fp params + TRC LUT."
    )
    parser.add_argument(
        "--reflectances",
        type=str,
        required=True,
        help="Comma-separated macro reflectances R_bar(m) for periods m (default m=1,2,4,8,16).",
    )
    parser.add_argument(
        "--periods",
        type=str,
        default="1,2,4,8,16",
        help="Comma-separated checkerboard block sizes m in pixels (default: 1,2,4,8,16).",
    )
    parser.add_argument("--rw", type=float, required=True, help="Full-white macro reflectance R_W in (0, 1].")
    parser.add_argument("--rk", type=float, required=True, help="Full-black macro reflectance R_K in (0, R_W).")
    parser.add_argument(
        "--pitch",
        type=float,
        default=DEFAULT_PITCH_UM,
        help="Pixel pitch in micrometers (default: 169.3 um for ~150 PPI Note4).",
    )
    parser.add_argument(
        "--sigma-epd",
        type=float,
        default=0.5,
        help="Measured slanted-edge spread sigma_EPD in native pixels (default: 0.5).",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=None,
        help="Optional path to write JSON fingerprint report.",
    )
    args = parser.parse_args(argv)

    reflectances = _parse_float_list(args.reflectances)
    periods = _parse_float_list(args.periods)
    fp = fit_epd_fingerprint(
        reflectances=reflectances,
        rw=args.rw,
        rk=args.rk,
        sigma_epd=args.sigma_epd,
        periods_px=periods,
        pitch_um=args.pitch,
    )
    payload = json.dumps(fp.to_dict(), indent=2) + "\n"
    if args.output is not None:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(payload, encoding="utf-8")
    print(payload, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
