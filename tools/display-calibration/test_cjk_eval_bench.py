#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["pillow>=10.0,<12", "numpy>=1.26,<3", "freetype-py>=2.4,<3"]
# ///
"""Automated unit test suite for the Four-Gate CJK E-Ink Evaluation Bench.

Run with:
    uv run tools/display-calibration/test_cjk_eval_bench.py -v
"""

from __future__ import annotations

import ctypes
import ctypes.util
import os
import sys
import unittest
from pathlib import Path

import numpy as np

_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

import epd_digital_twin as twin  # noqa: E402
import eval_cjk_gates as bench  # noqa: E402


def _ft_char_indices(font_path: Path, chars: list[str]) -> dict[str, int]:
    """Return FreeType glyph indices for `chars` in `font_path` via ctypes."""
    lib_path = ctypes.util.find_library("freetype")
    if not lib_path:
        return {}
    lib = ctypes.CDLL(lib_path)
    lib.FT_Init_FreeType.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
    lib.FT_Init_FreeType.restype = ctypes.c_int
    lib.FT_New_Face.argtypes = [
        ctypes.c_void_p,
        ctypes.c_char_p,
        ctypes.c_long,
        ctypes.POINTER(ctypes.c_void_p),
    ]
    lib.FT_New_Face.restype = ctypes.c_int
    lib.FT_Get_Char_Index.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
    lib.FT_Get_Char_Index.restype = ctypes.c_uint
    lib.FT_Done_Face.argtypes = [ctypes.c_void_p]
    lib.FT_Done_Face.restype = ctypes.c_int
    lib.FT_Done_FreeType.argtypes = [ctypes.c_void_p]
    lib.FT_Done_FreeType.restype = ctypes.c_int

    handle = ctypes.c_void_p()
    if lib.FT_Init_FreeType(ctypes.byref(handle)) != 0:
        return {}
    face = ctypes.c_void_p()
    try:
        if lib.FT_New_Face(handle, os.fsencode(str(font_path)), 0, ctypes.byref(face)) != 0:
            return {}
        return {ch: int(lib.FT_Get_Char_Index(face, ord(ch))) for ch in chars}
    finally:
        if face:
            lib.FT_Done_Face(face)
        if handle:
            lib.FT_Done_FreeType(handle)


class TestCorpusIntegrity(unittest.TestCase):
    def test_400_unique_cjk_chars_and_valid_pairs(self) -> None:
        corpus = bench.load_corpus()
        self.assertEqual(corpus["total_chars"], 400)

        expected_strata = ("k_ladder", "minimal_pairs", "diagonals_hooks", "enclosed_counters")
        all_chars: list[str] = []
        for name in expected_strata:
            chars = corpus["strata"][name]
            self.assertEqual(len(chars), 100, f"Stratum {name} must have 100 chars")
            self.assertEqual(len(set(chars)), 100, f"Stratum {name} has internal duplicates")
            for ch in chars:
                self.assertEqual(len(ch), 1, f"Invalid char entry {ch!r} in {name}")
                # Ensure CJK Unified Ideographs or Radicals/Kangxi/Supplement
                cp = ord(ch)
                self.assertTrue(
                    (0x2E80 <= cp <= 0x9FFF) or (0xF900 <= cp <= 0xFAFF) or (0x20000 <= cp <= 0x2CEAF),
                    f"Char {ch!r} (U+{cp:04X}) in {name} is not CJK",
                )
            all_chars.extend(chars)

        self.assertEqual(len(all_chars), 400)
        self.assertEqual(len(set(all_chars)), 400, "Duplicate characters across strata")

        # k_ladder_tiers must partition k_ladder cleanly
        tier_chars = [c for t in corpus["k_ladder_tiers"].values() for c in t]
        self.assertEqual(len(tier_chars), 100)
        self.assertEqual(set(tier_chars), set(corpus["strata"]["k_ladder"]))

        # Minimal pairs validation
        pairs = corpus["pairs"]
        self.assertGreaterEqual(len(pairs), 50)
        mp_set = set(corpus["strata"]["minimal_pairs"])
        covered: set[str] = set()
        seen_pairs: set[tuple[str, str]] = set()
        for pair in pairs:
            self.assertEqual(len(pair), 2)
            a, b = pair
            self.assertNotEqual(a, b)
            self.assertIn(a, mp_set)
            self.assertIn(b, mp_set)
            key = (min(a, b), max(a, b))
            self.assertNotIn(key, seen_pairs, f"Duplicate pair {pair}")
            seen_pairs.add(key)
            covered.add(a)
            covered.add(b)
        self.assertEqual(covered, mp_set, "Not all minimal_pairs chars are covered in pairs")

    def test_all_400_glyphs_present_in_system_cjk_font(self) -> None:
        fp = bench.get_font_pack()
        font_path = fp.discover_cjk_font(None)
        if font_path is None:
            self.skipTest("No system CJK font installed")
        corpus = bench.load_corpus()
        all_chars = bench.corpus_all_chars(corpus)
        indices = _ft_char_indices(font_path, all_chars)
        if not indices:
            self.skipTest("libfreetype not available for glyph index check")
        missing = [ch for ch, idx in indices.items() if idx == 0]
        self.assertEqual(missing, [], f"Missing glyphs in {font_path}: {missing}")


class TestEpdDigitalTwin(unittest.TestCase):
    def test_yule_nielsen_concavity_jensen_inequality(self) -> None:
        # 50%-duty 1px checkerboard (0=black, 1=white in 1bpp)
        h, w = 32, 32
        yy, xx = np.indices((h, w))
        checker = ((yy + xx) & 1).astype(np.uint8)

        params_yn = twin.PanelParams(sigma_epd=0.6, n_yn=1.9, r_floor=0.012)
        params_lin = twin.PanelParams(sigma_epd=0.6, n_yn=1.0, r_floor=0.012)

        r_yn = twin.simulate_reflectance(checker, bpp=1, params=params_yn)
        r_lin = twin.simulate_reflectance(checker, bpp=1, params=params_lin)

        # Interior region away from borders
        interior_yn = r_yn[4:-4, 4:-4] - params_yn.r_floor
        interior_lin = r_lin[4:-4, 4:-4] - params_lin.r_floor
        expected_linear_mean = 0.5 * (params_yn.rw + params_yn.rk)

        # Linear (n_yn=1) preserves mean reflectance
        self.assertAlmostEqual(float(interior_lin.mean()), expected_linear_mean, places=5)
        # Yule-Nielsen (n_yn > 1): Jensen's inequality -> dark encroachment > light compensation
        self.assertLess(
            float(interior_yn.mean()),
            expected_linear_mean - 0.01,
            "Yule-Nielsen concavity must darken mixed neighborhoods below linear average",
        )

    def test_uniform_fields_and_lut_endpoints(self) -> None:
        p = twin.NOTE4_QUALITY_2BPP
        for bpp in (1, 2, 4):
            max_lv = (1 << bpp) - 1
            lut = twin.ssd2683_reflectance_lut(bpp, p)
            self.assertEqual(lut.size, 1 << bpp)
            self.assertAlmostEqual(float(lut[0]), p.rk, places=9)
            self.assertAlmostEqual(float(lut[-1]), p.rw, places=9)
            self.assertTrue(np.all(np.diff(lut) > 0.0))

            black_grid = np.zeros((16, 16), dtype=np.uint8)
            white_grid = np.full((16, 16), max_lv, dtype=np.uint8)
            r_k = twin.simulate_reflectance(black_grid, bpp=bpp, params=p)
            r_w = twin.simulate_reflectance(white_grid, bpp=bpp, params=p)
            self.assertAlmostEqual(float(r_k.mean()), p.rk_eff, places=9)
            self.assertAlmostEqual(float(r_w.mean()), p.rw_eff, places=9)

    def test_ergonomic_angle_and_master_inequality(self) -> None:
        p = twin.NOTE4_QUALITY_2BPP
        theta_16 = twin.visual_angle_arcmin(16, p.ppi, p.viewing_dist_mm, p.eta_face)
        theta_20 = twin.visual_angle_arcmin(20, p.ppi, p.viewing_dist_mm, p.eta_face)
        theta_24 = twin.visual_angle_arcmin(24, p.ppi, p.viewing_dist_mm, p.eta_face)

        # 16px clears Survival (22') but misses Sustained Reading (32')
        self.assertGreater(theta_16, bench.SURVIVAL_ARCMIN)
        self.assertLess(theta_16, bench.SUSTAINED_ARCMIN)
        # 20px and 24px clear Sustained Reading (32')
        self.assertGreater(theta_20, bench.SUSTAINED_ARCMIN)
        self.assertGreater(theta_24, theta_20)

        # Master resolution inequality monotonicity
        n6 = twin.master_inequality_min_px(6, p.sigma_epd)
        n8 = twin.master_inequality_min_px(8, p.sigma_epd)
        n10 = twin.master_inequality_min_px(10, p.sigma_epd)
        self.assertLess(n6, 16.0)
        self.assertLess(n8, 20.0)
        self.assertLess(n10, 24.0)


class TestTopologyAndRayCast(unittest.TestCase):
    def test_betti_numbers_synthetic_shapes(self) -> None:
        # 口: 1 foreground component, 1 enclosed hole
        kou = np.zeros((11, 11), dtype=bool)
        kou[1:10, 1] = True
        kou[1:10, 9] = True
        kou[1, 1:10] = True
        kou[9, 1:10] = True
        self.assertEqual(bench.compute_betti_numbers(kou), (1, 1))

        # 日: 1 foreground component, 2 enclosed holes
        ri = kou.copy()
        ri[5, 1:10] = True
        self.assertEqual(bench.compute_betti_numbers(ri), (1, 2))

        # 目: 1 foreground component, 3 enclosed holes
        mu = np.zeros((13, 11), dtype=bool)
        mu[1:12, 1] = True
        mu[1:12, 9] = True
        mu[1, 1:10] = True
        mu[4, 1:10] = True
        mu[8, 1:10] = True
        mu[11, 1:10] = True
        self.assertEqual(bench.compute_betti_numbers(mu), (1, 3))

        # 回: 2 foreground components, 2 enclosed holes
        hui = np.zeros((13, 13), dtype=bool)
        hui[1:12, 1] = hui[1:12, 11] = hui[1, 1:12] = hui[11, 1:12] = True
        hui[4:9, 4] = hui[4:9, 8] = hui[4, 4:9] = hui[8, 4:9] = True
        self.assertEqual(bench.compute_betti_numbers(hui), (2, 2))

        # Broken bar: 2 foreground components, 0 holes
        broken = np.zeros((9, 11), dtype=bool)
        broken[4, 1:4] = True
        broken[4, 7:10] = True
        self.assertEqual(bench.compute_betti_numbers(broken), (2, 0))

        # Diagonal touching pixels: 8-connected -> 1 foreground component, 0 holes
        diag = np.zeros((5, 5), dtype=bool)
        diag[1, 1] = True
        diag[2, 2] = True
        self.assertEqual(bench.compute_betti_numbers(diag), (1, 0))

    def test_stem_width_cv_uniform_vs_jittered(self) -> None:
        # Uniform 1px vertical bars -> CV == 0
        uniform = np.zeros((16, 16), dtype=bool)
        uniform[2:14, 3] = True
        uniform[2:14, 7] = True
        uniform[2:14, 11] = True
        self.assertAlmostEqual(bench.compute_stem_width_cv(uniform), 0.0, places=9)

        # NN-style alternating 1px and 2px vertical bars -> CV > 0.25
        jittered = np.zeros((16, 16), dtype=bool)
        jittered[2:14, 2] = True
        jittered[2:14, 6:8] = True
        jittered[2:14, 11] = True
        jittered[2:14, 14:16] = True
        self.assertGreater(bench.compute_stem_width_cv(jittered), 0.25)

    def test_ray_cast_counter_merge_detection(self) -> None:
        # Reference: 3 horizontal bars (like 三) on 64x64
        ref = np.zeros((64, 64), dtype=bool)
        ref[4:12, 4:60] = True
        ref[28:36, 4:60] = True
        ref[52:60, 4:60] = True
        nz = np.argwhere(ref)
        ref_crop = ref[nz[:, 0].min() : nz[:, 0].max() + 1, nz[:, 1].min() : nz[:, 1].max() + 1]
        probes = bench.extract_ray_probes(ref_crop)
        self.assertGreater(len(probes), 0)

        p = twin.NOTE4_QUALITY_2BPP

        # Cleanly resolved low-res 3-bar glyph (hw: 0=black, 1=white)
        clean_hw = np.ones((24, 24), dtype=np.uint8)
        clean_hw[4:6, 4:20] = 0
        clean_hw[11:13, 4:20] = 0
        clean_hw[18:20, 4:20] = 0
        r_clean = twin.simulate_reflectance(clean_hw, bpp=1, params=p)
        l_clean = np.asarray(twin.cie_lstar(r_clean, p.rw_eff))
        sim_clean = bench.SimulatedGlyph(
            char="三",
            r_hat=r_clean,
            lstar=l_clean,
            ink_mask=l_clean < p.lstar_mid,
            bbox=(4, 4, 20, 20),
            x_offset=0,
            y_offset=0,
            display_px=24,
        )
        cms_c, dls_c, faults_c = bench.evaluate_ray_probes(sim_clean, probes, p)
        self.assertEqual(faults_c, 0)
        self.assertGreater(float(np.median(cms_c)), 0.6)
        self.assertGreater(float(np.median(dls_c)), 40.0)

        # Collapsed/merged low-res glyph (solid black block -> counters merged)
        merged_hw = np.ones((24, 24), dtype=np.uint8)
        merged_hw[4:20, 4:20] = 0
        r_merged = twin.simulate_reflectance(merged_hw, bpp=1, params=p)
        l_merged = np.asarray(twin.cie_lstar(r_merged, p.rw_eff))
        sim_merged = bench.SimulatedGlyph(
            char="三",
            r_hat=r_merged,
            lstar=l_merged,
            ink_mask=l_merged < p.lstar_mid,
            bbox=(4, 4, 20, 20),
            x_offset=0,
            y_offset=0,
            display_px=24,
        )
        cms_m, dls_m, faults_m = bench.evaluate_ray_probes(sim_merged, probes, p)
        self.assertEqual(faults_m, len(probes))
        self.assertLess(float(np.median(cms_m)), 0.05)


class TestEndToEndFourGateEval(unittest.TestCase):
    def test_end_to_end_gates_1_to_4_on_mini_corpus(self) -> None:
        fp = bench.get_font_pack()
        font_path = fp.discover_cjk_font(None)
        full_corpus = bench.load_corpus()

        # Mini stratified slice (20 chars + 4 pairs) for fast unit test execution
        mini_corpus = {
            "strata": {
                "k_ladder": full_corpus["strata"]["k_ladder"][:5],
                "minimal_pairs": full_corpus["strata"]["minimal_pairs"][:8],
                "diagonals_hooks": full_corpus["strata"]["diagonals_hooks"][:4],
                "enclosed_counters": full_corpus["strata"]["enclosed_counters"][:3],
            },
            "pairs": full_corpus["pairs"][:4],
        }
        chars = bench.corpus_all_chars(mini_corpus)
        refs = bench.build_reference_glyphs(font_path, chars, ref_px=64)

        presets = bench.default_note4_presets()
        # Compare legacy 16->24 NN vs native 24px 2bpp af_cjk
        res_nn = bench.evaluate_preset(presets[0], mini_corpus, refs, font_path)
        res_24 = bench.evaluate_preset(presets[4], mini_corpus, refs, font_path)

        for res in (res_nn, res_24):
            self.assertIn("gate1_topology", res)
            self.assertIn("gate2_optics", res)
            self.assertIn("gate3_ergonomics", res)
            self.assertIn("gate4_semantics", res)
            self.assertGreater(res["gate2_optics"]["probe_count"], 0)
            self.assertEqual(res["gate4_semantics"]["pair_count"], 4)

        # Native 24px 2bpp must beat legacy 16->24 NN on ghosting & stem CV
        self.assertEqual(res_24["gate3_ergonomics"]["ghost_status"], "PASS")
        self.assertEqual(res_nn["gate3_ergonomics"]["ghost_status"], "WARN")
        self.assertLessEqual(
            res_24["gate1_topology"]["closed_hole_rate"],
            res_nn["gate1_topology"]["closed_hole_rate"],
        )

        md = bench.format_markdown_scorecard([res_nn, res_24])
        self.assertIn("16->24 NN (legacy Large)", md)
        self.assertIn("24px 2bpp (af_cjk + deadzone-Gamma + L*)", md)


if __name__ == "__main__":
    unittest.main()
