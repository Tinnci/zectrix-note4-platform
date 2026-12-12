#pragma once

#include "note4/sdk/text_style.h"

namespace note4::text {
using sdk::TextStyle;
using sdk::HasStyle;

constexpr bool IsCjk(uint32_t cp) {
    return (cp >= 0x2e80 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7ff) ||
        (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xff00 && cp <= 0xffef) ||
        (cp >= 0x20000 && cp <= 0x323af);
}

constexpr bool IsDenseGlyph(uint32_t cp, int source_width) {
    return source_width >= 16 || IsCjk(cp);
}

struct GlyphMetrics {
    int width;
    int height;
    int advance;
    int weight;
    int slant;
    bool underline;
    bool dense;
    bool bold_bar;
    bool emphasis_dot;
};

// All extents are device pixels. Keycap padding belongs to a complete run.
constexpr GlyphMetrics MeasureGlyph(uint32_t cp, int source_width, int height, TextStyle style) {
    const bool space = cp == ' ' || cp == 0xa0 || (cp >= 0x2000 && cp <= 0x200a) || cp == 0x3000;
    const bool dense = IsDenseGlyph(cp, source_width);
    const bool bold = !space && HasStyle(style, TextStyle::Bold);
    const bool italic = !space && HasStyle(style, TextStyle::Italic);
    // At >=20px dense glyphs have enough headroom for a 1px horizontal emboldening;
    // below 20px, use a 2px bottom accent bar so 16px counters stay open.
    const int weight = !bold ? 0 : (!dense ? height / 16 : (height >= 20 ? 1 : 0));
    const int slant = !dense && italic ? height / 8 : 0;
    const bool bold_bar = dense && bold && height < 20;
    // Dense/CJK italic uses centered emphasis dots rather than collapsing into underline.
    const bool emphasis_dot = dense && italic;
    const bool underline = HasStyle(style, TextStyle::Underline);
    const int extra_height = (bold_bar || emphasis_dot) ? 3 : (underline ? 2 : 0);
    const int width = source_width * height / 16;
    return {width, height + extra_height, width + weight + slant,
            weight, slant, underline, dense, bold_bar, emphasis_dot};
}

constexpr bool InkAt(int x, int y, TextStyle style, bool dense = false) {
    // Screen-anchored 75% Bayer ink is stable across clipped redraws.
    // Dense/CJK 1bpp glyphs skip dithering so 1px strokes are not punched with holes.
    constexpr uint8_t bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6},
                                    {3, 11, 1, 9}, {15, 7, 13, 5}};
    return dense || !HasStyle(style, TextStyle::Dim) || bayer[y & 3][x & 3] < 12;
}
}  // namespace note4::text
