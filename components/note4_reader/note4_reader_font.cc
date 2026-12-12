#include "note4_reader.h"
#include "note4_font_pack.h"
#include "note4_typography.h"

extern "C" const uint8_t note4_reader_font_data[];

namespace note4::reader {
namespace {
struct Range { uint32_t first, last; };
constexpr Range kRanges[] = {
    {0x20, 0x2ff}, {0x2000, 0x206f}, {0x3000, 0x30ff}, {0x31f0, 0x31ff},
    {0x3400, 0x9fff}, {0xac00, 0xd7a3}, {0xff00, 0xffef}, {0xfffd, 0xfffd},
};
constexpr std::size_t GlyphCount() {
    std::size_t count = 0;
    for (const auto& range : kRanges) count += range.last - range.first + 1;
    return count;
}
constexpr auto kGlyphCount = GlyphCount();
constexpr auto kWidthBytes = (kGlyphCount + 7) / 8;
constexpr auto kTileOffset = kWidthBytes + kGlyphCount * 8;

std::size_t GlyphIndex(uint32_t codepoint) {
    std::size_t index = 0;
    for (const auto& range : kRanges) {
        if (codepoint >= range.first && codepoint <= range.last)
            return index + codepoint - range.first;
        index += range.last - range.first + 1;
    }
    return index - 1;
}

uint8_t Width(std::size_t index) {
    return note4_reader_font_data[index / 8] & (1 << (index % 8)) ? 16 : 8;
}

const FontPack* g_active_font_pack = nullptr;
GlyphLruCache* g_active_font_cache = nullptr;
}  // namespace

void SetFontPack(const FontPack* pack, GlyphLruCache* cache) {
    if (pack && pack->valid()) {
        g_active_font_pack = pack;
        g_active_font_cache = cache;
    } else {
        g_active_font_pack = nullptr;
        g_active_font_cache = nullptr;
    }
}

const FontPack* ActiveFontPack() { return g_active_font_pack; }
GlyphLruCache* ActiveFontCache() { return g_active_font_cache; }

BitmapGlyph GlyphBitmap(uint32_t codepoint) {
    const auto index = GlyphIndex(codepoint);
    const auto* ids = note4_reader_font_data + kWidthBytes + index * 8;
    BitmapGlyph glyph;
    glyph.width = Width(index);
    for (std::size_t tile = 0; tile < glyph.tiles.size(); ++tile) {
        const auto id = static_cast<uint16_t>(ids[tile * 2]) | static_cast<uint16_t>(ids[tile * 2 + 1]) << 8;
        glyph.tiles[tile] = note4_reader_font_data + kTileOffset + id * 8;
    }
    return glyph;
}

int FontHeight(FontSize size) {
    switch (size) {
        case FontSize::Small: return 16;
        case FontSize::Medium: return 20;
        case FontSize::Large: return 24;
    }
    return 16;
}
int FontLeading(FontSize size) {
    switch (size) {
        case FontSize::Small: return 4;
        case FontSize::Medium: return 6;
        case FontSize::Large: return 8;
    }
    return 4;
}
int GlyphWidth(uint32_t codepoint, FontSize size, TextStyle style) {
    const int height = FontHeight(size);
    const auto base = text::MeasureGlyph(codepoint, Width(GlyphIndex(codepoint)), height, style);
    if (g_active_font_pack) {
        const auto px = static_cast<uint8_t>(height);
        FontFaceView face = g_active_font_pack->FindFace(px, 2);
        if (!face.valid()) face = g_active_font_pack->FindFace(px, 1);
        GlyphMetric metric{};
        if (face.valid() && face.LookupMetric(codepoint, &metric) && metric.advance > 0) {
            return static_cast<int>(metric.advance) + base.weight + base.slant;
        }
    }
    return base.advance;
}
int GlyphHeight(uint32_t codepoint, FontSize size, TextStyle style) {
    return text::MeasureGlyph(codepoint, Width(GlyphIndex(codepoint)), FontHeight(size), style).height;
}
bool IsCjk(uint32_t cp) { return text::IsCjk(cp); }
}  // namespace note4::reader
