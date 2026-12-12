# Native Multi-Size CJK Font Pipeline Prototype (`.n4fp`)

This document specifies the runnable prototype for replacing the reader's 16px Unifont 1bpp bitmap (and its 1.5x nearest-neighbor upscale to 24px on `FontSize::Large`) with a native multi-size (**16px / 20px / 24px**) **1bpp + 2bpp (4-gray)** CJK font pipeline on ESP32-S3 (16 MiB Flash, 8 MiB PSRAM, 400x300 SSD2683 E-ink).

## Prototype Artifacts

| File | Role |
|---|---|
| `tools/prototype-cjk-font-pack.py` | Offline `.n4fp` v1 generator, FreeType `af_cjk` auto-hinted + 3-tier Nyquist rasterizer, $\Gamma_{\gamma,\tau}$ + CIE $L^*$ 2bpp quantizer, 8,500-glyph Flash benchmarker, and 4-mode PNG comparison renderer |
| `components/note4_reader/include/note4_font_pack.h` | Zero-heap mmap-friendly `.n4fp` parser, fixed-capacity PSRAM LRU glyph cache, 2bpp-to-1bpp thresholding, and EPD 1bpp/2bpp framebuffer blitters |
| `components/note4_reader/note4_font_pack.cc` | C++17 implementation (zero ESP-IDF header dependencies; compiles identically on host and ESP32-S3) |
| `tools/test_font_pack_proto.cc` | Standalone host C++17 test suite verifying header/CRC32 validation, metric lookup, LRU hits/evictions, 2bpp-to-1bpp thresholding, and EPD blitter polarity |

---

## 1. `.n4fp` v1 Binary Format

All multi-byte fields are **little-endian**. Sections are 4-byte aligned so the entire partition can be memory-mapped directly with `esp_partition_mmap()` with **zero heap allocations** at open time.

### File Layout

```text
[FileHeader: 32 B]
[FaceEntry[0 .. face_count-1]: 40 B each]
  For each face (4-byte aligned):
    [CodepointRange[0 .. range_count-1]: 12 B each]  (sorted by first_cp)
    [GlyphMetric[0 .. glyph_count-1]: 12 B each]     (indexed by range)
    [Bitmap Payload]                                 (Raw / RLE / ZlibChunk)
```

### Structs

- **`FileHeader` (32 B)**:
  `magic[4] = "N4FP"`, `version = 1`, `flags = 0`, `total_size (u32)`, `face_count (u32)`, `crc32 (u32, IEEE 802.3 over bytes [32..total_size))`, `reserved[3] (u32)`.
- **`FaceEntry` (40 B)**:
  `pixel_size (u8)`, `bpp (u8: 1 or 2)`, `compression (u8: 0=Raw, 1=Rle, 2=ZlibChunk)`, `flags (u8)`, `ascent (i8)`, `descent (i8)`, `line_height (u8)`, `chunk_glyphs (u8)`, `range_count (u32)`, `glyph_count (u32)`, `ranges_offset (u32)`, `metrics_offset (u32)`, `bitmap_offset (u32)`, `bitmap_size (u32)`, `chunk_count (u32)`, `reserved (u32)`.
- **`CodepointRange` (12 B)**:
  `first_cp (u32)`, `count (u32)`, `first_glyph_index (u32)`. Lookup is $O(\log R)$ binary search ($R \approx 6$ for 8,500 BMP CJK + ASCII + punctuation).
- **`GlyphMetric` (12 B)**:
  `data_offset (u32)`, `data_size (u16)`, `width (u8)`, `height (u8)`, `x_offset (i8)`, `y_offset (i8, from line-box top)`, `advance (u8)`, `reserved (u8)`.
- **`ChunkEntry` (8 B, `ZlibChunk` only, at `bitmap_offset`)**:
  `offset (u32, relative to bitmap_offset)`, `compressed_size (u32)`. On ESP32-S3, `ChunkDecompressFn` hooks directly into ESP-IDF ROM `tinfl_decompress_mem_to_mem` (zero extra flash code).

### Glyph Pixel Representation & E-Ink Rendering Pipeline

- Row-major, byte-aligned rows (`row_stride = (width * bpp + 7) / 8`), MSB-first.
- Stored as **ink coverage** (`0 = background/transparent`, max = solid black):
  - **1bpp**: `0 = bg`, `1 = black ink`.
  - **2bpp**: `0 = bg`, `1 = light gray ink`, `2 = dark gray ink`, `3 = solid black ink` (stored as `ink = 3 - q` where $q \in \{0=\text{black}, 1=\text{dark}, 2=\text{light}, 3=\text{white}\}$ is the SSD2683 hardware level).

#### FreeType `af_cjk` Auto-Hinting & 3-Tier Nyquist Routing

Dense CJK ideographs with $K$ parallel strokes and margin ratio $\eta$ hit the vertical Nyquist collapse boundary at:
$$N_{\min} = \left\lceil \frac{2K - 1}{1 - 2\eta} \right\rceil$$

To preserve 1px white counter-spaces without grayscale mud on low-DPI E-Ink panels, `tools/prototype-cjk-font-pack.py` routes rasterization across three tiers (via `freetype-py` / FreeType 2, with automatic Pillow fallback if FreeType is unavailable):

1. **16px (`FontSize::Small`) — Crisp 1bpp (`FT_LOAD_TARGET_MONO | FT_LOAD_FORCE_AUTOHINT`)**:
   Near $N_{\min}$, 2bpp anti-aliasing blurs adjacent strokes into gray fog. FreeType monochrome auto-hinting with drop-out control locks stems to single-pixel rows/columns with zero grayscale haze.
2. **20px (`FontSize::Medium`) & 24px (`FontSize::Large`) 2bpp — `af_cjk` Grid-Fit (`FT_LOAD_FORCE_AUTOHINT`)**:
   FreeType's `af_cjk` auto-hinter aligns orthogonal horizontal and vertical strokes to integer pixel gridlines $\Delta\mathbb{Z}$ while keeping clean 1px counter-space gaps, reserving anti-aliased gray transitions for diagonals and curves.
3. **20px & 24px 1bpp faces** (when generated for fast-path / compatibility):
   Rasterized with `FT_LOAD_TARGET_MONO | FT_LOAD_FORCE_AUTOHINT`.

#### Inverse-Scattering Deadzone Gamma ($\Gamma_{\gamma,\tau}$) + CIE $L^*$ 2bpp Quantization

On 8-bit normalized FreeType coverage $\alpha \in [0, 1]$ for 20px/24px 2bpp faces:

1. **Inverse-Scattering Deadzone Gamma ($\Gamma_{\gamma,\tau}$)**:
   $$\tilde{\alpha}(\alpha) = \begin{cases} 0, & \alpha < \tau_{\text{clean}} \\ 1 - \left(\dfrac{1 - \alpha}{1 - \tau_{\text{clean}}}\right)^{\gamma}, & \alpha \ge \tau_{\text{clean}} \end{cases}$$
   - Default parameters: $\tau_{\text{clean}} = 0.10$ (clears counter-space haze below 10% coverage), $\gamma = 1.7$ (darkens mid-tone stroke edges to compensate for E-Ink lateral optical scattering).
   - Optional PSF coupling (`--sigma-epd` $\sigma$): $\tau_{\text{clean}} = \operatorname{clip}(0.05 + 0.12\sigma,\, 0.06,\, 0.15)$ and $\gamma = 1.4 + 0.9\sigma$.
2. **Target Reflectance & CIE $L^*$ Quantization**:
   $$R_{\text{aim}} = (1 - \tilde{\alpha})\, R_W + \tilde{\alpha}\, R_K, \qquad L^*(R) = 116\left(\frac{R}{R_W}\right)^{1/3} - 16$$
   With default E-Ink reflectances $R_W = 0.44$ (paper white) and $R_K = 0.035$ (black ink), the 4 $L^*$-spaced SSD2683 steady-state levels are:
   - `q = 0` (black): $L^*_0 = 33.9$ ($R = 0.0350$) $\to$ `.n4fp` ink `3`
   - `q = 1` (dark gray): $L^*_1 = 55.9$ ($R = 0.1049$) $\to$ `.n4fp` ink `2`
   - `q = 2` (light gray): $L^*_2 = 78.0$ ($R = 0.2339$) $\to$ `.n4fp` ink `1`
   - `q = 3` (white): $L^*_3 = 100.0$ ($R = 0.4400$) $\to$ `.n4fp` ink `0`

   Each pixel selects $q = \arg\min_{k \in \{0,1,2,3\}} |L^*(R_{\text{aim}}) - L^*_k|$ and packs `ink = 3 - q` into `.n4fp`.

---

## 2. Flash & PSRAM Budgets (Measured on 8,500 Glyphs)

### Flash Partition Headroom (`partitions.csv`)

In the current 16 MiB Flash table (`partitions.csv`), `books` ends at `0x912000 + 0x400000 = 0xD12000`, leaving:
- **Total unused tail**: `0x1000000 - 0xD12000 = 0x2EE000` = **3,072,000 B (2.93 MiB)**.
- **Proposed 64 KiB MMU-aligned `fonts` partition** (for `esp_partition_mmap`):
  ```csv
  fonts,     data, 0x40,    0xD20000, 0x2E0000,
  ```
  Size = `0x2E0000` = **3,014,656 B (2.875 MiB)**.

### Measured 8,500-Glyph Footprint (`NotoSansSC-Regular.ttf`, FreeType `af_cjk`, $\tau_{\text{clean}}=0.10, \gamma=1.70$)

Benchmark set: 95 ASCII + 105 CJK punctuation/symbols + 8,300 CJK Unified Ideographs (`R = 6` contiguous ranges; per-face metadata = `102,112 B` / `99.7 KiB`).

| Face | Raw Bitmap | Raw Total | Byte-RLE Total | Zlib (64/chunk) | % of 2.93 MiB Tail |
|---|---:|---:|---:|---:|---:|
| 16px 1bpp (`mono autohint`) | 237,012 B | 339,124 B | 346,572 B | 286,032 B | 9.3% |
| 16px 2bpp (`mono` compat) | 472,559 B | 574,671 B | 580,355 B | 303,173 B | 9.9% |
| 20px 1bpp (`mono autohint`) | 452,685 B | 554,797 B | 561,548 B | 378,140 B | 12.3% |
| 20px 2bpp (`af_cjk + L*`) | 771,285 B | 873,397 B | 872,209 B | 599,746 B | 19.5% |
| 24px 1bpp (`mono autohint`) | 546,122 B | 648,234 B | 653,769 B | 426,294 B | 13.9% |
| 24px 2bpp (`af_cjk + L*`) | 1,096,911 B | 1,199,023 B | 1,181,376 B | 733,633 B | 23.9% |

| Pack Configuration | Raw | Byte-RLE | Zlib64 | Fits 2.875 MiB `fonts`? |
|---|---:|---:|---:|---|
| 16 + 20 + 24px **1bpp only** (3 faces) | 1.47 MiB | 1.49 MiB | **1.04 MiB** (35.5%) | Yes |
| **3-Tier Nyquist: 16px 1bpp + 20/24px 2bpp (Recommended)** | **2.30 MiB** | 2.29 MiB | **1.54 MiB** (52.7%) | **Yes (both Raw & Zlib64!)** |
| 16 + 20 + 24px 2bpp only (3 faces) | 2.52 MiB | 2.51 MiB | **1.56 MiB** (53.3%) | Yes |
| All 6 faces (16/20/24px x 1bpp + 2bpp) | 4.00 MiB | 4.00 MiB | 2.60 MiB (88.8%) | Tight (Zlib64 only) |

**Recommendation**: Ship the **3-Tier Nyquist Pack** (**16px 1bpp + 20px 2bpp + 24px 2bpp**, `1.54 MiB` Zlib64 or `2.30 MiB` Raw). Grid-fitted `af_cjk` stems plus the $\tau_{\text{clean}} = 0.10$ deadzone eliminate counter-space haze, cutting Zlib64 footprint from `1.85 MiB` down to `1.54 MiB` (**52.7%** of the 2.93 MiB Flash tail, leaving **>1.3 MiB** headroom). For 20px/24px fast partial page turns, derive 1bpp pixels on the fly via `Blit2BppThresholdedTo1BppFramebuffer()` (`ink >= 2`).

### PSRAM Budget (8 MiB Available)

- **`GlyphLruCache` (256 KiB - 512 KiB in PSRAM)**:
  - Fixed-slot pool (`256 B` pixel slot + `Slot` metadata + open-addressing hash table, zero fragmentation, zero reallocation).
  - At **256 KiB**: holds **~850 decoded glyphs** (~1.3x a full 640-glyph page, or 3-5 pages of Chinese prose under Zipf character reuse).
  - At **512 KiB**: holds **~1,700 decoded glyphs** (~95%+ hit rate during normal reading).
- **2bpp Framebuffer (PSRAM)**: `30,000 B` (29.3 KiB) for 400x300 or 300x400 logical canvas.

---

## 3. `FontSize::Medium` (20px) Integration Plan

1. **`components/note4_reader/include/note4_reader.h`**:
   - Extend `enum class FontSize : uint8_t { Small, Medium, Large };` (mapping `Small -> 16px`, `Medium -> 20px`, `Large -> 24px`).
   - Update `FontHeight(FontSize)` in `note4_reader_font.cc` to return `16 / 20 / 24` and query native `GlyphMetric::advance` from the mmapped `FontPack` (falling back to existing Unifont `reader_font.bin` when the `fonts` partition is absent or a codepoint is missing).
2. **`components/ui/reader_ui.cc` & `note4_strings.inc`**:
   - Cycle font size option in Reading Options: `Small (16px) -> Medium (20px) -> Large (24px)`.
   - Persist `FontSize` enum value in bookmarks/settings with backward-compatible handling of existing `0/1` values.

---

## 4. `DisplayService::Present2Bpp()` & Hybrid Refresh Wiring

Verified pixel polarity from `components/note4_epd/note4_epd.cc` (`WriteGrayPass`, lines 561-570) and `note4_epd_calibration.cc`:

- **2bpp (`DisplayService::Present2Bpp`, 30,000 B, MSB-first, 4 px/byte)**:
  `0 = black`, `1 = dark gray`, `2 = light gray`, `3 = white`.
  `Blit2BppToFramebuffer()` maps glyph ink `0 -> skip`, `1 -> 2`, `2 -> 1`, `3 -> 0` (using `std::min` blend on white paper so overlapping anti-aliased edges never erase darker strokes).
- **1bpp (`DisplayService::Present1Bpp`, 15,000 B, MSB-first, 8 px/byte)**:
  `0 = black`, `1 = white`.
  `Blit2BppThresholdedTo1BppFramebuffer()` maps `ink >= 2` to `0` (black) in a single pass with zero intermediate buffer.

### Hybrid Reading Refresh Strategy

- **Fast page turns** (`DisplayIntent::Fast` / `Auto`): Render directly from cached 2bpp glyphs via `Blit2BppThresholdedTo1BppFramebuffer()` into the 15 KiB 1bpp framebuffer for sub-second partial refreshes.
- **Quality / periodic clean refresh** (`DisplayIntent::Quality`, e.g., on chapter open, manual refresh, or when ghosting debt triggers a full clean): Render via `Blit2BppToFramebuffer()` into a 30 KiB 2bpp framebuffer and call `DisplayService::Present2Bpp(DisplayIntent::Quality, fb_2bpp, 30000)` for crisp 4-gray anti-aliased typography.

---

## 5. Running the Prototype

```bash
# 1. Generate sample .n4fp pack, 4-mode PNG comparison (with 4x zoom on 鬱/餐/警/書),
#    and 8,500-glyph benchmark using FreeType af_cjk + Gamma_{gamma,tau} + CIE L*
uv run tools/prototype-cjk-font-pack.py \
    --output build/sample_cjk.n4fp \
    --preview build/font_proto_preview.png \
    --engine freetype \
    --tau-clean 0.10 --gamma 1.7 --rw 0.44 --rk 0.035 \
    --benchmark-8500

# Optional: couple tau_clean and gamma from E-Ink PSF sigma (--sigma-epd), or use Pillow fallback
uv run tools/prototype-cjk-font-pack.py \
    --output build/sample_cjk.n4fp \
    --sigma-epd 0.35 --engine pillow

# 2. Compile and run the standalone host C++17 test suite (with ASan/UBSan)
g++ -std=c++17 -O2 -Wall -Wextra -Werror -fno-exceptions -fsanitize=address,undefined \
    -Icomponents/note4_reader/include \
    components/note4_reader/note4_font_pack.cc \
    tools/test_font_pack_proto.cc \
    -o build/test_font_pack_proto
./build/test_font_pack_proto build/sample_cjk.n4fp
```
