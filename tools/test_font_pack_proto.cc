// Standalone host C++17 test for the .n4fp font pack reader, PSRAM LRU cache,
// 2bpp->1bpp thresholding, and Present2Bpp()/Present1Bpp() framebuffer blitters.
//
// Compile & run (Windows clang++ or Linux/macOS g++/clang++):
//   clang++ -std=c++17 -O2 -Wall -Wextra -Icomponents/note4_reader/include
//       components/note4_reader/note4_font_pack.cc tools/test_font_pack_proto.cc
//       -o test_font_pack_proto
//   ./test_font_pack_proto path/to/sample_cjk.n4fp

#include "note4_font_pack.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

using namespace note4::reader;

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                          \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

#define EXPECT_EQ(a, b)                                                                   \
    do {                                                                                  \
        const auto _va = (a);                                                             \
        const auto _vb = (b);                                                             \
        if (!(_va == _vb)) {                                                              \
            std::fprintf(stderr, "[FAIL] %s:%d: %s != %s (%lld vs %lld)\n", __FILE__,     \
                         __LINE__, #a, #b, static_cast<long long>(_va),                   \
                         static_cast<long long>(_vb));                                    \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

std::vector<uint8_t> ReadFile(const char* path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return {};
    const auto sz = in.tellg();
    if (sz <= 0) return {};
    std::vector<uint8_t> buf(static_cast<std::size_t>(sz));
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(buf.data()), sz);
    return in ? buf : std::vector<uint8_t>{};
}

uint8_t ReadFb2BppPixel(const std::vector<uint8_t>& fb, int fb_width, int x, int y) {
    const int stride = fb_width / 4;
    const uint8_t byte = fb[static_cast<std::size_t>(y) * stride + (x >> 2)];
    return static_cast<uint8_t>((byte >> (6 - (x & 3) * 2)) & 0x3u);
}

uint8_t ReadFb1BppPixel(const std::vector<uint8_t>& fb, int fb_width, int x, int y) {
    const int stride = (fb_width + 7) / 8;
    const uint8_t byte = fb[static_cast<std::size_t>(y) * stride + (x >> 3)];
    return static_cast<uint8_t>((byte >> (7 - (x & 7))) & 0x1u);
}

void TestMalformedPacks(const std::vector<uint8_t>& valid_pack) {
    FontPack pack;
    EXPECT_TRUE(!pack.Open(nullptr, 0, true));
    EXPECT_TRUE(!pack.Open(valid_pack.data(), 16, true));

    // Corrupted magic
    auto bad_magic = valid_pack;
    bad_magic[0] = 'X';
    EXPECT_TRUE(!pack.Open(bad_magic.data(), bad_magic.size(), true));

    // Corrupted payload with CRC check enabled
    auto bad_crc = valid_pack;
    bad_crc.back() ^= 0x55;
    EXPECT_TRUE(!pack.Open(bad_crc.data(), bad_crc.size(), true));
}

void TestPackParsingAndMetrics(const FontPack& pack) {
    EXPECT_TRUE(pack.valid());
    EXPECT_EQ(pack.header().version, kFontPackVersion);
    EXPECT_EQ(pack.face_count(), 6u);
    EXPECT_TRUE(pack.VerifyCrc32());

    const uint8_t sizes[] = {16, 20, 24};
    for (uint8_t sz : sizes) {
        auto f1 = pack.FindFace(sz, 1);
        auto f2 = pack.FindFace(sz, 2);
        EXPECT_TRUE(f1.valid());
        EXPECT_TRUE(f2.valid());
        EXPECT_EQ(f1.info().pixel_size, sz);
        EXPECT_EQ(f1.info().bpp, 1);
        EXPECT_EQ(f2.info().pixel_size, sz);
        EXPECT_EQ(f2.info().bpp, 2);
        EXPECT_TRUE(f1.info().compression == FontCompression::Raw);
        EXPECT_TRUE(f2.info().compression == FontCompression::Rle);
    }

    auto face20_2 = pack.FindFace(20, 2);
    GlyphMetric m{};
    // Space: advance > 0, width == 0, height == 0
    EXPECT_TRUE(face20_2.LookupMetric(0x20, &m));
    EXPECT_EQ(m.width, 0);
    EXPECT_EQ(m.height, 0);
    EXPECT_TRUE(m.advance > 0);

    // Dense CJK glyphs: 鬱 (U+9B31), 餐 (U+9910), 警 (U+8B66), 风 (U+98CE)
    const uint32_t cjk_cps[] = {0x9B31, 0x9910, 0x8B66, 0x98CE, 0x6D77, 0xFF0C, 0x3002};
    for (uint32_t cp : cjk_cps) {
        EXPECT_TRUE(face20_2.LookupMetric(cp, &m));
        EXPECT_TRUE(m.width > 0 && m.height > 0);
        EXPECT_TRUE(m.advance >= 12);
    }

    // Missing glyph (emoji)
    EXPECT_TRUE(!face20_2.LookupMetric(0x1F600, &m));
}

void TestLruCacheHitsAndEviction(const FontPack& pack) {
    auto face24_2 = pack.FindFace(24, 2);
    auto face20_1 = pack.FindFace(20, 1);
    EXPECT_TRUE(face24_2.valid());
    EXPECT_TRUE(face20_1.valid());

    // 1. Standard 256 KiB PSRAM budget cache
    GlyphLruCache cache256(256 * 1024);
    EXPECT_TRUE(cache256.stats().max_entries >= 512);

    const CachedGlyph* g1 = cache256.Get(face24_2, 0x9B31);  // 鬱
    EXPECT_TRUE(g1 != nullptr);
    EXPECT_TRUE(g1->pixels != nullptr);
    EXPECT_EQ(g1->bpp, 2);
    EXPECT_EQ(cache256.stats().misses, 1u);
    EXPECT_EQ(cache256.stats().hits, 0u);

    const CachedGlyph* g2 = cache256.Get(face24_2, 0x9B31);  // cache hit
    EXPECT_TRUE(g2 == g1);
    EXPECT_EQ(cache256.stats().hits, 1u);
    EXPECT_EQ(cache256.stats().misses, 1u);

    // Snapshot decoded bytes to verify deterministic re-decode after eviction
    std::vector<uint8_t> ref_pixels(g1->pixels, g1->pixels + g1->pixel_bytes);

    // 2. Small capacity cache (~4 slots) to force LRU eviction
    GlyphLruCache tiny(4 * 320);
    const auto max_e = tiny.stats().max_entries;
    EXPECT_TRUE(max_e >= 2 && max_e <= 6);

    const uint32_t seq[] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 0x9B31, 0x9910, 0x8B66};
    for (uint32_t cp : seq) {
        const CachedGlyph* g = tiny.Get(face24_2, cp);
        EXPECT_TRUE(g != nullptr);
    }
    EXPECT_TRUE(tiny.stats().evictions >= 5u);
    EXPECT_EQ(tiny.stats().entries, max_e);

    // Most recent glyph (0x8B66) must still be a cache hit
    const uint32_t hits_before = tiny.stats().hits;
    EXPECT_TRUE(tiny.Get(face24_2, 0x8B66) != nullptr);
    EXPECT_EQ(tiny.stats().hits, hits_before + 1u);

    // Oldest glyph ('A') was evicted -> miss
    const uint32_t misses_before = tiny.stats().misses;
    EXPECT_TRUE(tiny.Get(face24_2, 'A') != nullptr);
    EXPECT_EQ(tiny.stats().misses, misses_before + 1u);

    // Re-decoding 0x9B31 must yield byte-identical pixels
    const CachedGlyph* g_re = tiny.Get(face24_2, 0x9B31);
    EXPECT_TRUE(g_re != nullptr);
    EXPECT_EQ(g_re->pixel_bytes, ref_pixels.size());
    EXPECT_EQ(std::memcmp(g_re->pixels, ref_pixels.data(), ref_pixels.size()), 0);

    // Multi-face keying: same codepoint in different faces must not collide
    const CachedGlyph* g_1bpp = cache256.Get(face20_1, 0x9B31);
    EXPECT_TRUE(g_1bpp != nullptr);
    EXPECT_EQ(g_1bpp->bpp, 1);
    EXPECT_TRUE(g_1bpp != g1);
}

void TestThresholdAndBlitters(const FontPack& pack) {
    constexpr int kW = 400;
    constexpr int kH = 300;
    auto face24_2 = pack.FindFace(24, 2);
    GlyphLruCache cache(64 * 1024);

    const CachedGlyph* glyph = cache.Get(face24_2, 0x9B31);  // 鬱 at 24px 2bpp
    EXPECT_TRUE(glyph != nullptr);

    // 1. Threshold2BppTo1Bpp
    uint8_t mask_1bpp[128]{};
    const std::size_t mask_bytes = Threshold2BppTo1Bpp(*glyph, mask_1bpp, sizeof(mask_1bpp), 2);
    EXPECT_TRUE(mask_bytes > 0);
    int mask_ink_count = 0;
    const std::size_t mask_stride = (glyph->width + 7u) / 8u;
    for (uint8_t y = 0; y < glyph->height; ++y) {
        for (uint8_t x = 0; x < glyph->width; ++x) {
            if (mask_1bpp[y * mask_stride + (x >> 3)] & (0x80u >> (x & 7))) {
                ++mask_ink_count;
            }
        }
    }
    EXPECT_TRUE(mask_ink_count > 30);

    // 2. Blit2BppThresholdedTo1BppFramebuffer (DisplayService::Present1Bpp: 1=white, 0=black)
    std::vector<uint8_t> fb1(static_cast<std::size_t>(kW * kH / 8), 0xFF);  // all white
    Blit2BppThresholdedTo1BppFramebuffer(*glyph, 20, 20, fb1.data(), kW, kH, 2, false);
    int fb1_black_count = 0;
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            if (ReadFb1BppPixel(fb1, kW, x, y) == 0) {
                ++fb1_black_count;
            }
        }
    }
    EXPECT_EQ(fb1_black_count, mask_ink_count);

    // 3. Blit2BppToFramebuffer (DisplayService::Present2Bpp: 0=black, 1=dark, 2=light, 3=white)
    std::vector<uint8_t> fb2(static_cast<std::size_t>(kW * kH / 4), 0xFF);  // all white (3)
    Blit2BppToFramebuffer(*glyph, 20, 20, fb2.data(), kW, kH, false);
    int tone_counts[4] = {0, 0, 0, 0};
    for (int y = 10; y < 60; ++y) {
        for (int x = 10; x < 60; ++x) {
            ++tone_counts[ReadFb2BppPixel(fb2, kW, x, y)];
        }
    }
    // Must contain solid black (0), dark gray (1), light gray (2), and white background (3)
    EXPECT_TRUE(tone_counts[0] > 0);
    EXPECT_TRUE(tone_counts[1] > 0);
    EXPECT_TRUE(tone_counts[2] > 0);
    EXPECT_TRUE(tone_counts[3] > 0);
    // Pixels with tone 0 or 1 (ink >= 2) must match thresholded 1bpp count!
    EXPECT_EQ(tone_counts[0] + tone_counts[1], mask_ink_count);

    // 4. Inverted 2bpp blit on black background (0x00)
    std::vector<uint8_t> fb2_inv(static_cast<std::size_t>(kW * kH / 4), 0x00);
    Blit2BppToFramebuffer(*glyph, 20, 20, fb2_inv.data(), kW, kH, true);
    int inv_white = 0;
    for (int y = 10; y < 60; ++y) {
        for (int x = 10; x < 60; ++x) {
            if (ReadFb2BppPixel(fb2_inv, kW, x, y) == 3) ++inv_white;
        }
    }
    EXPECT_EQ(inv_white, tone_counts[0]);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <sample_cjk.n4fp>\n", argv[0]);
        return 2;
    }
    const auto data = ReadFile(argv[1]);
    if (data.empty()) {
        std::fprintf(stderr, "Failed to read font pack: %s\n", argv[1]);
        return 2;
    }

    TestMalformedPacks(data);

    FontPack pack;
    EXPECT_TRUE(pack.Open(data.data(), data.size(), true));
    if (pack.valid()) {
        TestPackParsingAndMetrics(pack);
        TestLruCacheHitsAndEviction(pack);
        TestThresholdAndBlitters(pack);
    }

    if (g_failures == 0) {
        std::printf("ALL TESTS PASSED (%zu bytes loaded, %u faces verified)\n",
                    data.size(), pack.face_count());
        return 0;
    }
    std::fprintf(stderr, "%d test failure(s)\n", g_failures);
    return 1;
}
