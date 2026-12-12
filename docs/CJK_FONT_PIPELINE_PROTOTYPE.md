# Native Multi-Size CJK Font Pipeline Prototype (`.n4fp`)

This document specifies the runnable prototype for replacing the reader's 16px Unifont 1bpp bitmap (and its 1.5x nearest-neighbor upscale to 24px on `FontSize::Large`) with a native multi-size (**16px / 20px / 24px**) **1bpp + 2bpp (4-gray)** CJK font pipeline on ESP32-S3 (16 MiB Flash, 8 MiB PSRAM, 400x300 SSD2683 E-ink).

## Prototype Artifacts

| File | Role |
|---|---|
| `tools/prototype-cjk-font-pack.py` | Offline `.n4fp` v1 generator, E-ink gamma-tuned 2bpp/1bpp rasterizer, 8,500-glyph Flash benchmarker, and side-by-side PNG comparison renderer |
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

### Glyph Pixel Representation

- Row-major, byte-aligned rows (`row_stride = (width * bpp + 7) / 8`), MSB-first.
- Stored as **ink coverage** (`0 = background/transparent`, max = solid black):
  - **1bpp**: `0 = bg`, `1 = black ink`.
  - **2bpp**: `0 = bg`, `1 = light gray ink`, `2 = dark gray ink`, `3 = solid black ink`, quantized with E-ink optical gamma ($\gamma = 0.85$, thresholds `0.14 / 0.42 / 0.72` on 4x supersampled coverage).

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

### Measured 8,500-Glyph Footprint (`NotoSansSC-Regular.ttf`)

Benchmark set: 95 ASCII + 105 CJK punctuation/symbols + 8,300 CJK Unified Ideographs (`R = 6` contiguous ranges; per-face metadata = `102,112 B` / `99.7 KiB`).

| Face | Raw Bitmap | Raw Total | Byte-RLE Total | Zlib (64/chunk) | % of 2.93 MiB Tail |
|---|---:|---:|---:|---:|---:|
| 16px 1bpp | 234,165 B | 336,277 B | 343,931 B | 280,841 B | 9.1% |
| 16px 2bpp | 524,431 B | 626,543 B | 633,342 B | 503,207 B | 16.4% |
| 20px 1bpp | 454,029 B | 556,141 B | 562,909 B | 379,594 B | 12.4% |
| 20px 2bpp | 786,425 B | 888,537 B | 891,122 B | 650,147 B | 21.2% |
| 24px 1bpp | 546,900 B | 649,012 B | 654,941 B | 438,551 B | 14.3% |
| 24px 2bpp | 1,122,146 B | 1,224,258 B | 1,209,467 B | 788,546 B | 25.7% |

| Pack Configuration | Raw | Byte-RLE | Zlib64 | Fits 2.875 MiB `fonts`? |
|---|---:|---:|---:|---|
| 16 + 20 + 24px **1bpp only** (3 faces) | 1.47 MiB | 1.49 MiB | **1.05 MiB** (35.8%) | Yes |
| **16 + 20 + 24px 2bpp only (Recommended)** | **2.61 MiB** | 2.61 MiB | **1.85 MiB** (63.2%) | **Yes (both Raw & Zlib64!)** |
| All 6 faces (16/20/24px x 1bpp + 2bpp) | 4.08 MiB | 4.10 MiB | 2.90 MiB (99.0%) | Too tight |

**Recommendation**: Ship **16px + 20px + 24px 2bpp faces only** (`1.85 MiB` Zlib64, or `2.61 MiB` Raw if zero decompression latency is preferred) and derive 1bpp pixels on the fly via `Blit2BppThresholdedTo1BppFramebuffer()` (`ink >= 2`) during fast partial page turns. This saves **1.05 MiB** of Flash and leaves **>1.0 MiB** of headroom for future serif/bold weights or extended CJK characters.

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
# 1. Generate sample .n4fp pack, side-by-side PNG comparison, and 8,500-glyph benchmark
uv run tools/prototype-cjk-font-pack.py \
    --output build/sample_cjk.n4fp \
    --preview build/font_proto_preview.png \
    --benchmark-8500

# 2. Compile and run the standalone host C++17 test suite
clang++ -std=c++17 -O2 -Wall -Wextra -Werror \
    -Icomponents/note4_reader/include \
    components/note4_reader/note4_font_pack.cc \
    tools/test_font_pack_proto.cc \
    -o build/test_font_pack_proto
./build/test_font_pack_proto build/sample_cjk.n4fp
```
