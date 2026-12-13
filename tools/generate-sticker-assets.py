#!/usr/bin/env python3
"""Generate crisp 1bpp Muji/Swiss 68px clock digits and 48x48 + 16x16 weather icons.

Pure-Python supersampled signed-distance-field (SDF) generator with zero external
dependencies so outputs are 100% deterministic across macOS, Linux, WSL, and Windows.

Usage:
    python3 tools/generate-sticker-assets.py [--preview]
"""

from __future__ import annotations

import argparse
import math
from pathlib import Path
from typing import Callable, Iterable, Sequence

ROOT = Path(__file__).resolve().parent.parent
CLOCK_HEADER = ROOT / "components/ui/font/sticker_clock_digits.h"
ICONS_HEADER = ROOT / "components/ui/font/weather_icons_48.h"

CLOCK_HEIGHT = 68
SUPERSAMPLE = 4


# ---------------------------------------------------------------------------
# 2D Signed Distance Field Primitives
# ---------------------------------------------------------------------------

def sd_circle(px: float, py: float, cx: float, cy: float, r: float) -> float:
    return math.hypot(px - cx, py - cy) - r


def sd_ring(px: float, py: float, cx: float, cy: float, r: float, half_w: float) -> float:
    return abs(math.hypot(px - cx, py - cy) - r) - half_w


def sd_box(px: float, py: float, cx: float, cy: float, hx: float, hy: float, r: float = 0.0) -> float:
    dx = abs(px - cx) - (hx - r)
    dy = abs(py - cy) - (hy - r)
    return math.hypot(max(dx, 0.0), max(dy, 0.0)) + min(max(dx, dy), 0.0) - r


def sd_segment(px: float, py: float, x0: float, y0: float, x1: float, y1: float) -> float:
    vx = x1 - x0
    vy = y1 - y0
    wx = px - x0
    wy = py - y0
    denom = vx * vx + vy * vy
    if denom <= 1e-12:
        return math.hypot(wx, wy)
    t = max(0.0, min(1.0, (wx * vx + wy * vy) / denom))
    return math.hypot(wx - t * vx, wy - t * vy)


def sd_capsule(px: float, py: float, x0: float, y0: float, x1: float, y1: float, half_w: float) -> float:
    return sd_segment(px, py, x0, y0, x1, y1) - half_w


def sd_polyline_samples(points: Sequence[tuple[float, float]]) -> list[tuple[float, float, float, float]]:
    return [(points[i][0], points[i][1], points[i + 1][0], points[i + 1][1]) for i in range(len(points) - 1)]


def sample_cubic(
    p0: tuple[float, float],
    p1: tuple[float, float],
    p2: tuple[float, float],
    p3: tuple[float, float],
    steps: int = 36,
) -> list[tuple[float, float]]:
    pts = []
    for i in range(steps + 1):
        t = i / steps
        mt = 1.0 - t
        x = (
            mt * mt * mt * p0[0]
            + 3.0 * mt * mt * t * p1[0]
            + 3.0 * mt * t * t * p2[0]
            + t * t * t * p3[0]
        )
        y = (
            mt * mt * mt * p0[1]
            + 3.0 * mt * mt * t * p1[1]
            + 3.0 * mt * t * t * p2[1]
            + t * t * t * p3[1]
        )
        pts.append((x, y))
    return pts


def sample_ellipse_arc(
    cx: float,
    cy: float,
    rx: float,
    ry: float,
    deg0: float,
    deg1: float,
    exp: float = 2.0,
    steps: int = 40,
) -> list[tuple[float, float]]:
    """Sample a superellipse arc from deg0 to deg1 (0=right, 90=down in screen coords)."""
    pts = []
    power = 2.0 / exp
    for i in range(steps + 1):
        a = math.radians(deg0 + (deg1 - deg0) * (i / steps))
        ca = math.cos(a)
        sa = math.sin(a)
        x = cx + rx * math.copysign(abs(ca) ** power, ca)
        y = cy + ry * math.copysign(abs(sa) ** power, sa)
        pts.append((x, y))
    return pts


def sd_segments(px: float, py: float, segs: Sequence[tuple[float, float, float, float]]) -> float:
    best = 1e9
    for x0, y0, x1, y1 in segs:
        d = sd_segment(px, py, x0, y0, x1, y1)
        if d < best:
            best = d
    return best


def sd_polygon(px: float, py: float, poly: Sequence[tuple[float, float]]) -> float:
    """Exact signed distance to a simple polygon (negative inside, positive outside)."""
    n = len(poly)
    best_sq = 1e18
    inside = False
    j = n - 1
    for i in range(n):
        xi, yi = poly[i]
        xj, yj = poly[j]
        # Edge distance
        ex = xj - xi
        ey = yj - yi
        wx = px - xi
        wy = py - yi
        denom = ex * ex + ey * ey
        t = 0.0 if denom <= 1e-12 else max(0.0, min(1.0, (wx * ex + wy * ey) / denom))
        dx = wx - ex * t
        dy = wy - ey * t
        d2 = dx * dx + dy * dy
        if d2 < best_sq:
            best_sq = d2
        # Winding / crossing test
        if ((yi > py) != (yj > py)) and (px < (xj - xi) * (py - yi) / (yj - yi) + xi):
            inside = not inside
        j = i
    dist = math.sqrt(best_sq)
    return -dist if inside else dist


def rasterize_sdf(width: int, height: int, sdf: Callable[[float, float], float], ss: int = SUPERSAMPLE) -> list[int]:
    """Rasterize an SDF into a flat 0/1 pixel grid (1 = black ink) using ss x ss supersampling."""
    pixels = [0] * (width * height)
    inv_ss = 1.0 / ss
    half_inv = 0.5 * inv_ss
    threshold = (ss * ss) / 2.0
    for y in range(height):
        row_off = y * width
        for x in range(width):
            # Quick coarse reject using center pixel distance
            dc = sdf(x + 0.5, y + 0.5)
            if dc < -1.0:
                pixels[row_off + x] = 1
                continue
            if dc > 1.0:
                continue
            hits = 0
            for sy in range(ss):
                py = y + sy * inv_ss + half_inv
                for sx in range(ss):
                    px = x + sx * inv_ss + half_inv
                    if sdf(px, py) <= 0.0:
                        hits += 1
            if hits >= threshold:
                pixels[row_off + x] = 1
    return pixels


def pack_msb(pixels: Sequence[int], width: int, height: int) -> bytes:
    stride = (width + 7) // 8
    out = bytearray(stride * height)
    for y in range(height):
        row_off = y * width
        byte_off = y * stride
        for x in range(width):
            if pixels[row_off + x]:
                out[byte_off + (x >> 3)] |= 0x80 >> (x & 7)
    return bytes(out)


def render_ascii(pixels: Sequence[int], width: int, height: int) -> str:
    lines = []
    for y in range(height):
        row = pixels[y * width : (y + 1) * width]
        lines.append("".join("#" if p else "." for p in row))
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# 68px Muji / Swiss Geometric Clock Numerals ('0'..'9', ':')
# ---------------------------------------------------------------------------

def build_clock_glyphs() -> list[tuple[str, int, bytes, list[int]]]:
    """Build 11 clean, bold, geometric sans-serif 68px numerals + colon."""
    # Stroke half-width (~8.0px total stroke on 68px cap height -> crisp Swiss Medium/SemiBold)
    r = 4.0

    # Pre-sampled geometric strokes for each glyph
    # Height = 68, visual cap top = 4.0, baseline = 64.0 (overshoot curves ~2.5..65.5)

    # '0': Balanced Swiss superellipse (n=2.6)
    zero_w = 44
    zero_segs = sd_polyline_samples(
        sample_ellipse_arc(22.0, 34.0, 16.5, 27.0, 0.0, 360.0, exp=2.6, steps=72)
    )

    def sdf_0(x: float, y: float) -> float:
        return sd_segments(x, y, zero_segs) - r

    # '1': Swiss modernist stem + clean angled top flag (no heavy bottom serif)
    one_w = 28
    one_flag = [(14.5, 4.0), (22.5, 4.0), (22.5, 11.4), (7.5, 20.6), (4.5, 14.4)]

    def sdf_1(x: float, y: float) -> float:
        stem = sd_box(x, y, 18.5, 34.0, 4.0, 30.0, 0.4)
        flag = sd_polygon(x, y, one_flag)
        return max(min(stem, flag), 4.0 - y)

    # '2': Clean open arch + crisp diagonal sweep + flat baseline bar
    two_w = 44
    two_arch = sd_polyline_samples(
        sample_cubic((7.2, 20.5), (7.5, 3.6), (36.8, 2.8), (37.0, 19.8), 36)
        + sample_cubic((37.0, 19.8), (37.2, 32.0), (24.5, 41.0), (7.5, 60.0), 36)[1:]
    )

    def sdf_2(x: float, y: float) -> float:
        curve = sd_segments(x, y, two_arch) - r
        base = sd_box(x, y, 22.4, 60.0, 16.6, 4.0, 0.4)
        return max(min(curve, base), y - 64.0)

    # '3': Optically balanced upper & lower bowls with open Swiss apertures
    three_w = 44
    three_top = sd_polyline_samples(
        sample_cubic((8.0, 16.0), (10.5, 3.2), (35.5, 3.0), (35.8, 18.0), 34)
        + sample_cubic((35.8, 18.0), (36.0, 28.5), (28.5, 32.0), (18.5, 32.2), 24)[1:]
    )
    three_bot = sd_polyline_samples(
        sample_cubic((18.5, 32.2), (30.5, 32.2), (37.8, 37.0), (37.8, 47.8), 28)
        + sample_cubic((37.8, 47.8), (37.8, 63.0), (10.2, 63.4), (6.8, 50.0), 34)[1:]
    )

    def sdf_3(x: float, y: float) -> float:
        return min(sd_segments(x, y, three_top), sd_segments(x, y, three_bot)) - r

    # '4': Crisp geometric closed counter with clean right stem & horizontal crossbar
    four_w = 46
    four_diag = sd_polyline_samples([(30.5, 8.2), (6.5, 45.8)])

    def sdf_4(x: float, y: float) -> float:
        stem = sd_box(x, y, 31.0, 34.0, 4.0, 30.0, 0.4)
        bar = sd_box(x, y, 23.2, 46.8, 18.8, 3.8, 0.4)
        diag = sd_segments(x, y, four_diag) - 3.8
        # Trim diagonal cleanly at top & bar
        diag = max(diag, 4.0 - y, y - 50.6)
        return min(stem, bar, diag)

    # '5': Crisp flat top bar + vertical drop + generous open lower bowl
    five_w = 44
    five_bowl = sd_polyline_samples(
        sample_cubic((10.5, 32.5), (17.5, 25.5), (37.5, 27.5), (37.8, 45.2), 34)
        + sample_cubic((37.8, 45.2), (38.0, 62.5), (10.5, 63.5), (6.8, 50.2), 34)[1:]
    )

    def sdf_5(x: float, y: float) -> float:
        top = sd_box(x, y, 23.0, 8.0, 14.0, 4.0, 0.4)
        drop = sd_capsule(x, y, 11.4, 8.0, 10.2, 32.5, 3.85)
        bowl = sd_segments(x, y, five_bowl) - r
        return max(min(top, drop, bowl), 4.0 - y)

    # '6': Graceful upper spine into balanced superellipse lower bowl
    six_w = 44
    six_spine = sd_polyline_samples(
        sample_cubic((35.5, 15.0), (32.5, 2.8), (10.5, 3.2), (7.5, 29.0), 36)
        + sample_cubic((7.5, 29.0), (6.2, 40.0), (6.8, 48.0), (7.5, 46.0), 10)[1:]
    )
    six_bowl = sd_polyline_samples(
        sample_ellipse_arc(22.4, 45.0, 15.2, 16.5, 0.0, 360.0, exp=2.4, steps=60)
    )

    def sdf_6(x: float, y: float) -> float:
        return min(sd_segments(x, y, six_spine), sd_segments(x, y, six_bowl)) - r

    # '7': Crisp horizontal top bar + poised slight-sweep diagonal down to flat baseline
    seven_w = 44
    seven_leg = sd_polyline_samples(
        sample_cubic((37.0, 9.5), (29.5, 25.5), (21.5, 43.0), (15.5, 65.5), 36)
    )

    def sdf_7(x: float, y: float) -> float:
        top = sd_box(x, y, 22.0, 8.0, 16.5, 4.0, 0.4)
        leg = sd_segments(x, y, seven_leg) - 4.0
        # Flat crisp bottom cap at y=64
        leg = max(leg, y - 64.0, 4.0 - y)
        return min(top, leg)

    # '8': Optically stacked superellipse rings (upper ~89% width of lower)
    eight_w = 44
    eight_top = sd_polyline_samples(
        sample_ellipse_arc(22.0, 19.6, 13.8, 12.8, 0.0, 360.0, exp=2.4, steps=56)
    )
    eight_bot = sd_polyline_samples(
        sample_ellipse_arc(22.0, 46.8, 15.6, 14.5, 0.0, 360.0, exp=2.4, steps=56)
    )

    def sdf_8(x: float, y: float) -> float:
        return min(sd_segments(x, y, eight_top) - 3.85, sd_segments(x, y, eight_bot) - 4.0)

    # '9': Optically balanced inverse of '6'
    nine_w = 44
    nine_bowl = sd_polyline_samples(
        sample_ellipse_arc(21.6, 23.0, 15.2, 16.5, 0.0, 360.0, exp=2.4, steps=60)
    )
    nine_spine = sd_polyline_samples(
        sample_cubic((36.5, 22.0), (37.2, 34.0), (36.8, 41.0), (36.5, 38.5), 10)
        + sample_cubic((36.5, 38.5), (33.5, 64.8), (11.5, 65.2), (8.5, 53.0), 36)[1:]
    )

    def sdf_9(x: float, y: float) -> float:
        return min(sd_segments(x, y, nine_bowl), sd_segments(x, y, nine_spine)) - r

    # ':': Two crisp geometric circular dots optically balanced vertically
    colon_w = 16

    def sdf_colon(x: float, y: float) -> float:
        return min(sd_circle(x, y, 8.0, 22.0, 4.5), sd_circle(x, y, 8.0, 46.0, 4.5))

    specs: list[tuple[str, int, Callable[[float, float], float]]] = [
        ("0", zero_w, sdf_0),
        ("1", one_w, sdf_1),
        ("2", two_w, sdf_2),
        ("3", three_w, sdf_3),
        ("4", four_w, sdf_4),
        ("5", five_w, sdf_5),
        ("6", six_w, sdf_6),
        ("7", seven_w, sdf_7),
        ("8", eight_w, sdf_8),
        ("9", nine_w, sdf_9),
        (":", colon_w, sdf_colon),
    ]

    result = []
    for label, width, sdf in specs:
        pixels = rasterize_sdf(width, CLOCK_HEIGHT, sdf)
        result.append((label, width, pack_msb(pixels, width, CLOCK_HEIGHT), pixels))
    return result


# ---------------------------------------------------------------------------
# 48x48 Minimalist Monochrome Weather Line Icons
# ---------------------------------------------------------------------------

def sd_cloud_fill(x: float, y: float, ox: float = 0.0, oy: float = 0.0, s: float = 1.0) -> float:
    """Smooth minimalist cloud silhouette (negative inside, positive outside)."""
    lx = (x - ox) / s
    ly = (y - oy) / s
    # Flat-bottom pill base + left shoulder + main dome + right puff
    base = sd_box(lx, ly, 24.0, 26.5, 15.0, 4.5, 4.5)
    left_puff = sd_circle(lx, ly, 14.5, 23.0, 7.2)
    main_dome = sd_circle(lx, ly, 24.0, 17.5, 9.8)
    right_puff = sd_circle(lx, ly, 33.5, 24.0, 6.2)
    return min(base, left_puff, main_dome, right_puff) * s


def build_weather_icons_48() -> list[tuple[str, bytes, list[int]]]:
    sw = 1.45  # ~2.9px clean crisp monochrome line weight

    # 0. Sun: minimalist central ring + 8 clean radial rays
    def sdf_sun(x: float, y: float) -> float:
        d = sd_ring(x, y, 24.0, 24.0, 8.5, sw)
        for i in range(8):
            a = math.radians(i * 45.0)
            ca, sa = math.cos(a), math.sin(a)
            ray = sd_capsule(x, y, 24.0 + ca * 13.5, 24.0 + sa * 13.5,
                             24.0 + ca * 19.5, 24.0 + sa * 19.5, sw * 0.92)
            d = min(d, ray)
        return d

    # 1. PartlyCloudy: crisp sun peeking top-left behind clean cloud outline
    def sdf_partly_cloudy(x: float, y: float) -> float:
        cloud_d = sd_cloud_fill(x, y, ox=6.0, oy=9.0, s=0.82)
        cloud_outline = abs(cloud_d) - sw
        # Sun center at (15.5, 16.5), radius 5.8
        sun_ring = sd_ring(x, y, 15.5, 16.5, 5.8, sw * 0.9)
        sun_rays = 1e9
        for deg in (180, 225, 270, 315):
            a = math.radians(deg)
            ca, sa = math.cos(a), math.sin(a)
            ray = sd_capsule(x, y, 15.5 + ca * 9.6, 16.5 + sa * 9.6,
                             15.5 + ca * 13.0, 16.5 + sa * 13.0, sw * 0.85)
            sun_rays = min(sun_rays, ray)
        sun = min(sun_ring, sun_rays)
        # Mask sun cleanly where cloud foreground overlaps (+2.4px white halo)
        sun_masked = max(sun, -(cloud_d - 2.4))
        return min(cloud_outline, sun_masked)

    # 2. CloudFog: clean cloud outline + 2 calm horizontal fog/mist bars below
    def sdf_cloud_fog(x: float, y: float) -> float:
        cloud_d = sd_cloud_fill(x, y, ox=0.0, oy=-1.5, s=0.96)
        cloud_outline = abs(cloud_d) - sw
        fog1 = sd_capsule(x, y, 10.0, 36.0, 38.0, 36.0, sw * 0.92)
        fog2 = sd_capsule(x, y, 14.0, 42.0, 34.0, 42.0, sw * 0.92)
        return min(cloud_outline, fog1, fog2)

    # 3. Rain: clean cloud outline + 3 slanted raindrop strokes
    def sdf_rain(x: float, y: float) -> float:
        cloud_d = sd_cloud_fill(x, y, ox=0.0, oy=-3.5, s=0.94)
        cloud_outline = abs(cloud_d) - sw
        drops = min(
            sd_capsule(x, y, 15.5, 32.5, 12.2, 41.5, sw * 0.95),
            sd_capsule(x, y, 24.5, 33.5, 21.2, 43.0, sw * 0.95),
            sd_capsule(x, y, 33.5, 32.5, 30.2, 41.5, sw * 0.95),
        )
        return min(cloud_outline, drops)

    # 4. Storm: clean cloud outline + bold solid lightning bolt cutting cleanly through base
    bolt_poly = [
        (24.8, 22.0),
        (16.5, 34.2),
        (22.5, 34.2),
        (18.5, 45.8),
        (30.8, 30.8),
        (24.4, 30.8),
        (28.4, 22.0),
    ]

    def sdf_storm(x: float, y: float) -> float:
        cloud_d = sd_cloud_fill(x, y, ox=0.0, oy=-4.5, s=0.94)
        cloud_outline = abs(cloud_d) - sw
        bolt = sd_polygon(x, y, bolt_poly)
        # Cut a clean 2.2px white halo around the lightning bolt where it crosses cloud bottom
        cloud_cut = max(cloud_outline, -(bolt - 2.2))
        # Flanking subtle rain ticks for unmistakable storm silhouette
        ticks = min(
            sd_capsule(x, y, 13.0, 33.0, 10.8, 38.5, sw * 0.85),
            sd_capsule(x, y, 36.2, 33.0, 34.0, 38.5, sw * 0.85),
        )
        return min(cloud_cut, bolt, ticks)

    # 5. Snow: crisp Nordic/Muji 6-arm geometric snowflake
    def sdf_snow(x: float, y: float) -> float:
        d = sd_ring(x, y, 24.0, 24.0, 3.2, sw * 0.85)
        for i in range(6):
            a = math.radians(i * 60.0 - 90.0)
            ca, sa = math.cos(a), math.sin(a)
            arm = sd_capsule(x, y, 24.0 + ca * 3.0, 24.0 + sa * 3.0,
                             24.0 + ca * 19.0, 24.0 + sa * 19.0, sw * 0.88)
            d = min(d, arm)
            # Crisp chevron branches at r = 12.2
            bx = 24.0 + ca * 12.2
            by = 24.0 + sa * 12.2
            for sign in (-1.0, 1.0):
                ba = a + sign * math.radians(48.0)
                branch = sd_capsule(x, y, bx, by,
                                    bx + math.cos(ba) * 5.8, by + math.sin(ba) * 5.8, sw * 0.82)
                d = min(d, branch)
        return d

    specs = [
        ("Sun", sdf_sun),
        ("PartlyCloudy", sdf_partly_cloudy),
        ("CloudFog", sdf_cloud_fog),
        ("Rain", sdf_rain),
        ("Storm", sdf_storm),
        ("Snow", sdf_snow),
    ]
    out = []
    for name, sdf in specs:
        pixels = rasterize_sdf(48, 48, sdf)
        out.append((name, pack_msb(pixels, 48, 48), pixels))
    return out


# ---------------------------------------------------------------------------
# 16x16 Hand-Tuned Pixel-Sharp Mini Weather Icons (Card 0 Pill)
# ---------------------------------------------------------------------------

MINI_ICONS_16: list[tuple[str, list[str]]] = [
    (
        "Sun",
        [
            ".......#........",
            ".......#........",
            "..#.........#...",
            "...#..###..#....",
            ".....#...#......",
            "....#.....#.....",
            "....#.....#.....",
            ".##.#.....#.##..",
            "....#.....#.....",
            "....#.....#.....",
            ".....#...#......",
            "...#..###..#....",
            "..#.........#...",
            ".......#........",
            ".......#........",
            "................",
        ],
    ),
    (
        "PartlyCloudy",
        [
            "....#...........",
            ".#..#..#........",
            "...###..........",
            "..#...#.........",
            "##.....#........",
            "..#...####......",
            "...#.#....#.....",
            "....#......##...",
            "....#........#..",
            "...#..........#.",
            "...#..........#.",
            "....##########..",
            "................",
            "................",
            "................",
            "................",
        ],
    ),
    (
        "CloudFog",
        [
            "................",
            "......####......",
            ".....#....#.....",
            "...##......##...",
            "..#..........#..",
            ".#............#.",
            ".#............#.",
            "..############..",
            "................",
            "..############..",
            "................",
            "....########....",
            "................",
            "................",
            "................",
            "................",
        ],
    ),
    (
        "Rain",
        [
            "......####......",
            ".....#....#.....",
            "...##......##...",
            "..#..........#..",
            ".#............#.",
            ".#............#.",
            "..############..",
            "................",
            "....#...#...#...",
            "...#...#...#....",
            "...#...#...#....",
            "..#...#...#.....",
            "................",
            "................",
            "................",
            "................",
        ],
    ),
    (
        "Storm",
        [
            "......####......",
            ".....#....#.....",
            "...##......##...",
            "..#..........#..",
            ".#............#.",
            ".#.....##.....#.",
            "..####.##.####..",
            "......###.......",
            ".....####.......",
            "....######......",
            ".......###......",
            "......###.......",
            ".....##.........",
            "....#...........",
            "................",
            "................",
        ],
    ),
    (
        "Snow",
        [
            ".......#........",
            ".....#.#.#......",
            ".......#........",
            "..#....#....#...",
            "..##...#...##...",
            "....#..#..#.....",
            ".....#####......",
            ".#############..",
            ".....#####......",
            "....#..#..#.....",
            "..##...#...##...",
            "..#....#....#...",
            ".......#........",
            ".....#.#.#......",
            ".......#........",
            "................",
        ],
    ),
]


def build_weather_icons_16() -> list[tuple[str, bytes, list[int]]]:
    out = []
    for name, rows in MINI_ICONS_16:
        assert len(rows) == 16, name
        pixels: list[int] = []
        for row in rows:
            assert len(row) == 16, (name, row)
            pixels.extend(1 if ch == "#" else 0 for ch in row)
        out.append((name, pack_msb(pixels, 16, 16), pixels))
    return out


# ---------------------------------------------------------------------------
# Header Emitters
# ---------------------------------------------------------------------------

def format_byte_rows(data: bytes, indent: str = "    ", per_line: int = 16) -> list[str]:
    return [
        indent + ", ".join(f"0x{b:02x}" for b in data[i : i + per_line]) + ","
        for i in range(0, len(data), per_line)
    ]


def write_clock_header(glyphs: Sequence[tuple[str, int, bytes, list[int]]]) -> int:
    blob = bytearray()
    meta = []
    for label, width, packed, _ in glyphs:
        stride = (width + 7) // 8
        assert len(packed) == stride * CLOCK_HEIGHT
        meta.append((len(blob), width, stride, label))
        blob.extend(packed)

    lines = [
        "// Generated by tools/generate-sticker-assets.py.",
        "// Crisp 68px geometric sans-serif 1bpp clock numerals ('0'..'9', ':'), MSB-first.",
        "#pragma once",
        "",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        "namespace note4::ui {",
        "",
        f"constexpr int kStickerClockHeight = {CLOCK_HEIGHT};",
        "constexpr int kStickerClockGap = 7;",
        f"constexpr std::size_t kStickerClockGlyphCount = {len(glyphs)};  // '0'..'9', ':' (index 10)",
        "",
        "struct StickerClockGlyph {",
        "    uint16_t offset;",
        "    uint8_t width;",
        "    uint8_t stride;",
        "};",
        "",
        "inline constexpr StickerClockGlyph kStickerClockGlyphs[kStickerClockGlyphCount] = {",
    ]
    for offset, width, stride, label in meta:
        lines.append(f"    {{{offset}, {width}, {stride}}},  // '{label}'")
    lines.extend([
        "};",
        "",
        f"inline constexpr uint8_t kStickerClockBitmapData[{len(blob)}] = {{",
    ])
    lines.extend(format_byte_rows(bytes(blob), "    ", 16))
    lines.extend([
        "};",
        "",
        "inline constexpr const StickerClockGlyph* StickerClockGlyphFor(char ch) {",
        "    if (ch >= '0' && ch <= '9') return &kStickerClockGlyphs[static_cast<std::size_t>(ch - '0')];",
        "    if (ch == ':') return &kStickerClockGlyphs[10];",
        "    return nullptr;",
        "}",
        "",
        "}  // namespace note4::ui",
        "",
    ])
    CLOCK_HEADER.write_text("\n".join(lines), encoding="utf-8", newline="\n")
    return len(blob) + len(meta) * 4


def write_icons_header(
    icons48: Sequence[tuple[str, bytes, list[int]]],
    icons16: Sequence[tuple[str, bytes, list[int]]],
) -> int:
    lines = [
        "// Generated by tools/generate-sticker-assets.py.",
        "// 6 crisp 48x48 minimalist monochrome line icons (288 B each = 1,728 B)",
        "// and 6 pixel-tuned 16x16 mini weather icons (32 B each = 192 B), MSB-first.",
        "#pragma once",
        "",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        "namespace note4::ui {",
        "",
        "enum class WeatherIcon : uint8_t {",
        "    Sun = 0,",
        "    PartlyCloudy = 1,",
        "    CloudFog = 2,",
        "    Rain = 3,",
        "    Storm = 4,",
        "    Snow = 5,",
        "};",
        "",
        "constexpr std::size_t kWeatherIconCount = 6;",
        "constexpr int kWeatherIcon48Size = 48;",
        "constexpr std::size_t kWeatherIcon48Stride = 6;",
        "constexpr std::size_t kWeatherIcon48Bytes = 288;",
        "",
        "constexpr int kWeatherIcon16Size = 16;",
        "constexpr std::size_t kWeatherIcon16Stride = 2;",
        "constexpr std::size_t kWeatherIcon16Bytes = 32;",
        "",
        "inline constexpr WeatherIcon WeatherIconForWmo(uint8_t wmo) {",
        "    if (wmo == 0) return WeatherIcon::Sun;",
        "    if (wmo == 1 || wmo == 2) return WeatherIcon::PartlyCloudy;",
        "    if (wmo == 3 || wmo == 45 || wmo == 48) return WeatherIcon::CloudFog;",
        "    if (wmo == 95 || wmo == 96 || wmo == 99) return WeatherIcon::Storm;",
        "    if ((wmo >= 71 && wmo <= 77) || wmo == 85 || wmo == 86) return WeatherIcon::Snow;",
        "    if ((wmo >= 51 && wmo <= 67) || (wmo >= 80 && wmo <= 82)) return WeatherIcon::Rain;",
        "    return WeatherIcon::CloudFog;",
        "}",
        "",
        "inline constexpr uint8_t kWeatherIcons48[kWeatherIconCount][kWeatherIcon48Bytes] = {",
    ]
    for name, packed, _ in icons48:
        assert len(packed) == 288
        lines.append(f"    {{  // {name}")
        lines.extend(format_byte_rows(packed, "        ", 16))
        lines.append("    },")
    lines.extend([
        "};",
        "",
        "inline constexpr uint8_t kWeatherIcons16[kWeatherIconCount][kWeatherIcon16Bytes] = {",
    ])
    for name, packed, _ in icons16:
        assert len(packed) == 32
        lines.append(f"    {{  // {name}")
        lines.extend(format_byte_rows(packed, "        ", 16))
        lines.append("    },")
    lines.extend([
        "};",
        "",
        "}  // namespace note4::ui",
        "",
    ])
    ICONS_HEADER.write_text("\n".join(lines), encoding="utf-8", newline="\n")
    return len(icons48) * 288 + len(icons16) * 32


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--preview", action="store_true", help="Print ASCII preview of generated bitmaps")
    args = parser.parse_args()

    clock_glyphs = build_clock_glyphs()
    icons48 = build_weather_icons_48()
    icons16 = build_weather_icons_16()

    clock_bytes = write_clock_header(clock_glyphs)
    icon_bytes = write_icons_header(icons48, icons16)
    total_bytes = clock_bytes + icon_bytes

    print(
        f"Generated sticker assets: clock_digits={clock_bytes} B, "
        f"weather_icons_48+16={icon_bytes} B, total_rodata={total_bytes} B "
        f"({total_bytes / 1024.0:.2f} KiB)"
    )

    if args.preview:
        for label, width, _, pixels in clock_glyphs:
            print(f"\n=== Digit '{label}' ({width}x{CLOCK_HEIGHT}) ===")
            print(render_ascii(pixels, width, CLOCK_HEIGHT))
        for name, _, pixels in icons48:
            print(f"\n=== Weather48 {name} ===")
            print(render_ascii(pixels, 48, 48))
        for name, _, pixels in icons16:
            print(f"\n=== Weather16 {name} ===")
            print(render_ascii(pixels, 16, 16))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
