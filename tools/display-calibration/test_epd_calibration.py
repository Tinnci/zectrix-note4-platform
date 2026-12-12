#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Automated verification suite for the Zectrix Note4 EPD optical/ghosting
calibration tools under tools/display-calibration/.

Run with either:
    uv run tools/display-calibration/test_epd_calibration.py
    python3 -m unittest tools/display-calibration/test_epd_calibration.py
"""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

_THIS_DIR = str(Path(__file__).resolve().parent)
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import dither_epd_image as dither_mod  # noqa: E402
import fit_epd_fingerprint as fit_mod  # noqa: E402
import generate_epd_targets as gen_mod  # noqa: E402


class TestTargetGenerationAndPacking(unittest.TestCase):
    def test_hersch_crete_exact_geometry_and_duty_cycle(self) -> None:
        pixels, meta = gen_mod.generate_hersch_crete_target()
        self.assertEqual(len(pixels), gen_mod.PANEL_WIDTH * gen_mod.PANEL_HEIGHT)
        self.assertEqual(meta["width"], 400)
        self.assertEqual(meta["height"], 300)

        patches = meta["patches"]
        # White and black reference patches
        for name, expected in (("white", 255), ("black", 0)):
            p = patches[name]
            vals = [
                pixels[(p["y"] + dy) * 400 + (p["x"] + dx)]
                for dy in range(p["height"])
                for dx in range(p["width"])
            ]
            self.assertTrue(all(v == expected for v in vals), f"{name} patch not uniform")

        # Checkerboards m in {1, 2, 4, 8, 16}: exact 50% duty cycle and exact period
        for m in gen_mod.HERSCH_CRETE_PERIODS:
            p = patches[f"m{m}"]
            black_count = 0
            white_count = 0
            for dy in range(p["height"]):
                for dx in range(p["width"]):
                    val = pixels[(p["y"] + dy) * 400 + (p["x"] + dx)]
                    expected = 255 if (((dx // m) + (dy // m)) & 1) else 0
                    self.assertEqual(val, expected)
                    if val == 0:
                        black_count += 1
                    else:
                        white_count += 1
            self.assertEqual(black_count, white_count, f"m={m} duty cycle != 50%")

    def test_mtf_slanted_edge_and_cjk_phase_sweep(self) -> None:
        pixels, meta = gen_mod.generate_mtf_phase_sweep_target()
        self.assertEqual(len(pixels), 400 * 300)
        self.assertAlmostEqual(meta["slanted_edge"]["slope"], 0.1, places=6)
        self.assertAlmostEqual(meta["slanted_edge"]["angle_deg"], 5.7106, places=3)

        # Verify left edge of slanted quad advances by +1 px in x every +10 rows in y
        edge_xs = []
        for y in range(100, 200, 10):
            row = pixels[y * 400 : y * 400 + 180]
            first_black = next(x for x, v in enumerate(row) if v == 0)
            edge_xs.append(first_black)
        deltas = [edge_xs[i + 1] - edge_xs[i] for i in range(len(edge_xs) - 1)]
        self.assertTrue(all(d == 1 for d in deltas), f"Expected 1:10 slope, got deltas={deltas}")

        # Verify phi=0 and phi=0.5 CJK regions both contain ink and differ measurably
        r0 = meta["cjk_phase_sweep"]["phi_0_roi"]
        r5 = meta["cjk_phase_sweep"]["phi_0_5_roi"]
        vals_0 = [
            pixels[(r0["y"] + dy) * 400 + (r0["x"] + dx)]
            for dy in range(r0["height"])
            for dx in range(r0["width"])
        ]
        vals_5 = [
            pixels[(r5["y"] + dy) * 400 + (r5["x"] + dx)]
            for dy in range(r5["height"])
            for dx in range(r5["width"])
        ]
        self.assertGreater(sum(1 for v in vals_0 if v < 255), 500)
        self.assertGreater(sum(1 for v in vals_5 if v < 255), 500)
        self.assertNotEqual(vals_0, vals_5)
        # Half-pixel phase shift produces more intermediate antialiased coverage pixels
        mid_0 = sum(1 for v in vals_0 if 0 < v < 255)
        mid_5 = sum(1 for v in vals_5 if 0 < v < 255)
        self.assertGreater(mid_5, mid_0)

    def test_ghosting_pair_and_binary_packing_roundtrip(self) -> None:
        frame_a, frame_b_mid, frame_b_white, meta = gen_mod.generate_ghosting_pair(midgray_level=170)
        self.assertEqual(len(frame_a), 400 * 300)
        self.assertTrue(all(v == 170 for v in frame_b_mid))
        self.assertTrue(all(v == 255 for v in frame_b_white))

        # 1bpp exact byte size and roundtrip (0=black, 1=white, MSB first)
        packed_1 = gen_mod.pack_1bpp(frame_a, 400, 300)
        self.assertEqual(len(packed_1), gen_mod.FRAME_1BPP_BYTES)
        unpacked_1 = gen_mod.unpack_1bpp(packed_1, 400, 300)
        expected_1 = bytearray(255 if v >= 128 else 0 for v in frame_a)
        self.assertEqual(unpacked_1, expected_1)

        # 2bpp exact byte size and roundtrip (4 MSB-first pixels/byte)
        packed_2 = gen_mod.pack_2bpp(frame_b_mid, 400, 300)
        self.assertEqual(len(packed_2), gen_mod.FRAME_2BPP_BYTES)
        # Level 2 (0b10) repeated 4 times = 0b10101010 = 0xAA
        self.assertTrue(all(b == 0xAA for b in packed_2))
        self.assertEqual(gen_mod.unpack_2bpp(packed_2, 400, 300), frame_b_mid)

        # 4bpp exact byte size and roundtrip
        packed_4 = gen_mod.pack_4bpp(frame_a, 400, 300)
        self.assertEqual(len(packed_4), gen_mod.FRAME_4BPP_BYTES)
        unpacked_4 = gen_mod.unpack_4bpp(packed_4, 400, 300)
        expected_4 = bytearray(((v * 15 + 127) // 255) * 17 for v in frame_a)
        self.assertEqual(unpacked_4, expected_4)

    def test_export_all_targets_and_png_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            manifest = gen_mod.export_all_targets(tmp)
            out = Path(tmp)
            self.assertTrue((out / "targets_manifest.json").is_file())
            for stem, files in manifest["files"].items():
                w, h, px = gen_mod.read_png_gray(out / files["png"])
                self.assertEqual((w, h), (400, 300), f"{stem} PNG size mismatch")
                self.assertEqual(len(px), 400 * 300)
                if "bin_1bpp" in files:
                    self.assertEqual((out / files["bin_1bpp"]).stat().st_size, 15_000)
                if "bin_2bpp" in files:
                    self.assertEqual((out / files["bin_2bpp"]).stat().st_size, 30_000)


class TestFingerprintSolverAndTrc(unittest.TestCase):
    def test_recover_delta_elec_and_n_yn_from_synthetic_data(self) -> None:
        cases = [
            (8.5, 1.75, 0.42, 0.035),
            (15.0, 2.40, 0.45, 0.040),
            (0.0, 1.30, 0.40, 0.030),
            (22.5, 3.20, 0.48, 0.025),
            (-4.0, 1.55, 0.42, 0.035),
        ]
        for delta_true, n_true, rw, rk in cases:
            synth_r = [
                fit_mod.predict_hersch_crete_reflectance(
                    m_px=m,
                    delta_elec_um=delta_true,
                    n_yn=n_true,
                    rw=rw,
                    rk=rk,
                    pitch_um=fit_mod.DEFAULT_PITCH_UM,
                )
                for m in fit_mod.DEFAULT_PERIODS_PX
            ]
            delta_fit, n_fit, rmse = fit_mod.fit_hersch_crete_yule_nielsen(
                reflectances=synth_r,
                rw=rw,
                rk=rk,
                periods_px=fit_mod.DEFAULT_PERIODS_PX,
                pitch_um=fit_mod.DEFAULT_PITCH_UM,
            )
            self.assertLess(
                abs(delta_fit - delta_true),
                1e-3,
                f"delta_elec recovery error too large for {(delta_true, n_true)}: got {delta_fit}",
            )
            self.assertLess(
                abs(n_fit - n_true),
                1e-3,
                f"n_yn recovery error too large for {(delta_true, n_true)}: got {n_fit}",
            )
            self.assertLess(rmse, 1e-6)

    def test_n4fp_tau_clean_and_gamma_bounds(self) -> None:
        # Low sigma_epd clips tau_clean at 0.06
        tau0, gamma0 = fit_mod.recommend_n4fp_params(0.0)
        self.assertAlmostEqual(tau0, 0.06, places=9)
        self.assertAlmostEqual(gamma0, 1.4, places=9)

        # Mid sigma_epd in linear region
        tau_mid, gamma_mid = fit_mod.recommend_n4fp_params(0.5)
        self.assertAlmostEqual(tau_mid, 0.11, places=9)
        self.assertAlmostEqual(gamma_mid, 1.85, places=9)

        # High sigma_epd clips tau_clean at 0.15
        tau_hi, gamma_hi = fit_mod.recommend_n4fp_params(2.0)
        self.assertAlmostEqual(tau_hi, 0.15, places=9)
        self.assertAlmostEqual(gamma_hi, 3.2, places=9)

    def test_inverse_yn_trc_monotonicity_and_prebrightening(self) -> None:
        # Identity when n_yn == 1.0
        lut_id = fit_mod.build_inverse_yn_trc(n_yn=1.0, rw=0.42, rk=0.035)
        self.assertEqual(lut_id, list(range(256)))

        # Monotonic and pre-brightening for n_yn > 1.0
        for n_yn in (1.4, 2.0, 3.5):
            lut = fit_mod.build_inverse_yn_trc(n_yn=n_yn, rw=0.42, rk=0.035)
            self.assertEqual(len(lut), 256)
            self.assertEqual(lut[0], 0)
            self.assertEqual(lut[255], 255)
            for i in range(255):
                self.assertLessEqual(lut[i], lut[i + 1], f"Non-monotonic LUT at {i} for n={n_yn}")
            for v in range(256):
                self.assertGreaterEqual(lut[v], v, f"Expected pre-brightening at v={v} for n={n_yn}")
            self.assertGreater(lut[128], 128)


class TestDitherAndTextMaskProtection(unittest.TestCase):
    def test_strict_zero_bleed_text_mask_2bpp_and_4bpp(self) -> None:
        width, height = 64, 48
        # Build a semantic text mask covering a 20x16 interior block
        mask = bytearray(width * height)
        masked_indices = []
        for y in range(16, 32):
            for x in range(22, 42):
                idx = y * width + x
                mask[idx] = 255
                masked_indices.append(idx)

        # Two radically different unmasked backgrounds (gradient vs high-error noisy field),
        # but identical raw text pixels inside the masked region.
        img_a = bytearray(width * height)
        img_b = bytearray(width * height)
        for y in range(height):
            for x in range(width):
                idx = y * width + x
                img_a[idx] = int((x * 255) // (width - 1))
                img_b[idx] = 43 if ((x + y) & 1) else 211  # maximally off-palette for 2bpp/4bpp

        # Write crisp multi-tone CJK-like text pattern inside the masked block
        text_pattern = (0, 0, 85, 170, 255)
        for i, idx in enumerate(masked_indices):
            val = text_pattern[i % len(text_pattern)]
            img_a[idx] = val
            img_b[idx] = val

        for bpp in (2, 4):
            valid_palette = {0, 85, 170, 255} if bpp == 2 else {k * 17 for k in range(16)}
            out_a = dither_mod.dither_epd_image(
                img_a, width, height, bpp=bpp, n_yn=2.4, text_mask=mask
            )
            out_b = dither_mod.dither_epd_image(
                img_b, width, height, bpp=bpp, n_yn=2.4, text_mask=mask
            )

            # All output pixels belong strictly to the target EPD palette
            self.assertTrue(set(out_a).issubset(valid_palette))
            self.assertTrue(set(out_b).issubset(valid_palette))

            # Every masked text pixel must bypass TRC + dithering and suffer ZERO error bleed
            for idx in masked_indices:
                expected = dither_mod.quantize_level(img_a[idx], bpp)
                self.assertEqual(
                    out_a[idx],
                    expected,
                    f"bpp={bpp} masked pixel {idx} distorted (got {out_a[idx]}, expected {expected})",
                )
                self.assertEqual(
                    out_a[idx],
                    out_b[idx],
                    f"bpp={bpp} background bleed into masked pixel {idx}",
                )

            # Unmasked background must differ between img_a and img_b
            self.assertNotEqual(out_a, out_b)

    def test_unmasked_trc_prebrightening_and_mean_preservation(self) -> None:
        width, height = 64, 64
        # Uniform mid-gray input (128) with n_yn=2.0 should pre-brighten above 128
        raw = bytearray([128] * (width * height))
        lut = fit_mod.build_inverse_yn_trc(n_yn=2.0, rw=0.42, rk=0.035)
        target_level = lut[128]
        self.assertGreater(target_level, 145)

        out = dither_mod.dither_epd_image(raw, width, height, bpp=2, trc_lut=lut)
        mean_out = sum(out) / len(out)
        self.assertAlmostEqual(mean_out, target_level, delta=4.0)

    def test_cli_end_to_end_pipeline(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # 1. Fit synthetic fingerprint via CLI
            synth = [
                fit_mod.predict_hersch_crete_reflectance(m, 10.0, 1.9, 0.42, 0.035)
                for m in fit_mod.DEFAULT_PERIODS_PX
            ]
            fp_path = root / "fp.json"
            rc_fit = fit_mod.main(
                [
                    "--reflectances",
                    ",".join(f"{r:.8f}" for r in synth),
                    "--rw",
                    "0.42",
                    "--rk",
                    "0.035",
                    "--sigma-epd",
                    "0.6",
                    "--output",
                    str(fp_path),
                ]
            )
            self.assertEqual(rc_fit, 0)
            fp_data = json.loads(fp_path.read_text(encoding="utf-8"))
            self.assertLess(abs(fp_data["delta_elec_um"] - 10.0), 1e-3)
            self.assertLess(abs(fp_data["n_yn"] - 1.9), 1e-3)

            # 2. Generate targets via CLI
            targets_dir = root / "targets"
            rc_gen = gen_mod.main(["--output-dir", str(targets_dir)])
            self.assertEqual(rc_gen, 0)

            # 3. Dither a generated PNG using the fitted fingerprint JSON via CLI
            out_png = root / "dithered.png"
            out_bin = root / "dithered_2bpp.bin"
            rc_dither = dither_mod.main(
                [
                    "--input",
                    str(targets_dir / "mtf_phase_sweep.png"),
                    "--output",
                    str(out_png),
                    "--bpp",
                    "2",
                    "--fingerprint",
                    str(fp_path),
                    "--bin-output",
                    str(out_bin),
                ]
            )
            self.assertEqual(rc_dither, 0)
            self.assertTrue(out_png.is_file())
            self.assertEqual(out_bin.stat().st_size, gen_mod.FRAME_2BPP_BYTES)


if __name__ == "__main__":
    unittest.main()
