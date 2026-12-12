#include "note4_locale.h"
#include "ui_engine.h"
#include "note4_font_pack.h"
#include "note4_reader_controller.h"
#include "unicode_text.h"
#include "focus_indicator.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>

using note4::i18n::Tr;
using note4::i18n::Text;

using namespace note4::reader;
using note4::ui::DrawGlyph;
using note4::ui::DrawUtf8Line;

namespace {
const char* ReaderMessage(Result result) {
    switch (result) {
        case Result::Ok: return Tr(Text::ReaderReady);
        case Result::Pending: return Tr(Text::ReaderLoading);
        case Result::End: return Tr(Text::ReaderEnd);
        case Result::Invalid: return Tr(Text::ReaderInvalid);
        case Result::Unsupported: return Tr(Text::ReaderUnsupported);
        case Result::TooLarge: return Tr(Text::ReaderTooLarge);
        case Result::IoError: return Tr(Text::ReaderIoError);
        case Result::NoMemory: return Tr(Text::ReaderNoMemory);
    }
    return Tr(Text::ReaderError);
}

bool FetchPackGlyph(const FontFaceView& face, uint32_t cp,
                    CachedGlyph* out, uint8_t* scratch, std::size_t scratch_cap) {
    if (!face.valid() || !out) return false;
    if (auto* cache = ActiveFontCache()) {
        if (const auto* cached = cache->Get(face, cp)) {
            *out = *cached;
            return true;
        }
        return false;
    }
    GlyphMetric metric{};
    uint32_t glyph_idx = 0;
    if (!face.LookupMetric(cp, &metric, &glyph_idx)) return false;
    const int decoded = face.DecodeGlyph(metric, glyph_idx, scratch, scratch_cap);
    if (decoded < 0) return false;
    out->pixels = decoded > 0 ? scratch : nullptr;
    out->pixel_bytes = static_cast<uint16_t>(decoded);
    out->width = metric.width;
    out->height = metric.height;
    out->x_offset = metric.x_offset;
    out->y_offset = metric.y_offset;
    out->advance = metric.advance;
    out->bpp = face.info().bpp;
    out->row_stride = static_cast<uint8_t>(
        metric.width == 0 ? 0 : (face.info().bpp == 2 ? (metric.width + 3) / 4 : (metric.width + 7) / 8));
    return true;
}

void DrawPackGlyph1Bpp(Canvas& canvas, const CachedGlyph& glyph, int pen_x, int pen_y) {
    if (glyph.width == 0 || glyph.height == 0 || !glyph.pixels) return;
    const int dst_x0 = pen_x + glyph.x_offset;
    const int dst_y0 = pen_y + glyph.y_offset;
    const auto clip = canvas.clip();
    const bool inside_clip =
        dst_x0 >= clip.x && dst_y0 >= clip.y &&
        dst_x0 + glyph.width <= clip.x + clip.width &&
        dst_y0 + glyph.height <= clip.y + clip.height;
    // Landscape canvas (400px wide) has exact byte-aligned rows matching the blitters.
    if (!canvas.portrait() && inside_clip) {
        if (glyph.bpp == 1) {
            Blit1BppToFramebuffer(glyph, pen_x, pen_y, canvas.data(),
                                  canvas.width(), canvas.height(), false);
            return;
        }
        if (glyph.bpp == 2) {
            Blit2BppThresholdedTo1BppFramebuffer(glyph, pen_x, pen_y, canvas.data(),
                                                 canvas.width(), canvas.height(), 2, false);
            return;
        }
    }
    for (int gy = 0; gy < glyph.height; ++gy) {
        const uint8_t* src_row =
            glyph.pixels + static_cast<std::size_t>(gy) * glyph.row_stride;
        for (int gx = 0; gx < glyph.width; ++gx) {
            bool ink = false;
            if (glyph.bpp == 1) {
                ink = (src_row[gx >> 3] & (0x80u >> (gx & 7))) != 0;
            } else if (glyph.bpp == 2) {
                const uint8_t level = (src_row[gx >> 2] >> (6 - (gx & 3) * 2)) & 0x3u;
                ink = level >= 2;
            }
            if (ink) canvas.Pixel(dst_x0 + gx, dst_y0 + gy, true);
        }
    }
}

void ExpandCanvas1BppTo2Bpp(const Canvas& canvas, uint8_t* dst_2bpp) {
    const int width = canvas.width();
    const int height = canvas.height();
    const int dst_stride = width / 4;
    std::memset(dst_2bpp, 0xFF, note4::display::DisplayService::kFrameBytes2Bpp);
    const uint8_t* src = canvas.data();
    for (int y = 0; y < height; ++y) {
        uint8_t* dst_row = dst_2bpp + static_cast<std::size_t>(y) * dst_stride;
        for (int x = 0; x < width; ++x) {
            const std::size_t bit = static_cast<std::size_t>(y) * width + x;
            const bool white = (src[bit >> 3] & (0x80u >> (bit & 7))) != 0;
            if (!white) {
                const unsigned shift = static_cast<unsigned>(6 - (x & 3) * 2);
                dst_row[x >> 2] = static_cast<uint8_t>(dst_row[x >> 2] & ~(0x3u << shift));
            }
        }
    }
}

const char* ReaderFooter(const note4::app::ReaderController& reader) {
    const auto& engine = reader.engine();
    if (reader.busy()) return Tr(Text::NavLoading);
    if (reader.result() != Result::Ok) return Tr(Text::NavLibraryBack);
    if (reader.save_result() != Result::Ok) return Tr(Text::NavUnsaved);
    if (reader.remote_available()) return Tr(Text::NavPhonePosition);
    if (engine.has_page() && engine.page().end) return Tr(Text::NavEndOfBook);
    return Tr(Text::NavRead);
}
}  // namespace

esp_err_t UiEngine::ShowReader(const note4::app::ReaderController& reader, bool full_refresh) {
    using note4::app::ReaderScene;
    const auto& engine = reader.engine();

    if (reader.scene() == ReaderScene::Library) {
        auto page = EnterPage(note4::ui::PageSpec().Title(Tr(Text::BookLibrary)).QuietTitle().Footer(Tr(Text::NavOpenBack)));
        const bool portrait = page.portrait();
        const int width = page.width(), height = page.height();
        const int dy = page.dy();  // centers short messages
        const auto& library = reader.library();
        if (!library.count()) {
            WrapText(16, 104 + dy, reader.result() == Result::Ok ? Tr(Text::LibraryEmpty) : Tr(Text::BookStorageUnavailable),
                     width - 32, 18, 2, true);
            WrapText(16, 150 + dy, Tr(Text::AddBooks), width - 32, 18, 2, true);
            WrapText(16, 196 + dy + (portrait ? 18 : 0), Tr(Text::NavRetryLibrary), width - 32, 18, 2, true);
        } else {
            const std::size_t rows = portrait ? 9 : 6;
            const auto first = reader.selected() / rows * rows;
            for (std::size_t row = 0; row < rows && first + row < library.count(); ++row) {
                const int y = 52 + row * 32;
                const auto book = library.Get(first + row);
                const bool selected = first + row == reader.selected();
                note4::ui::DrawFocusRail(canvas_, {16, y, width - 32, 28}, selected);
                canvas_.UiText(28, y + 5, book.id.data(), width - 56,
                               note4::ui::FocusTextFace(selected));
            }
            char count[64];
            std::snprintf(count, sizeof(count), Tr(Text::BookCount),
                static_cast<unsigned>(reader.selected() + 1), static_cast<unsigned>(library.count()),
                library.truncated() ? Tr(Text::First32Books) : "");
            if (reader.notice() == note4::app::ReaderNotice::None) canvas_.TextFitted(16, height - (portrait ? 60 : 52), count, width - 32);
        }
        const char* notice = nullptr;
        using Notice = note4::app::ReaderNotice;
        switch (reader.notice()) {
            case Notice::None: break;
            case Notice::RecentUnavailable: notice = Tr(Text::RecentMissing); break;
            case Notice::RecentChanged: notice = Tr(Text::RecentChanged); break;
            case Notice::HistoryUnavailable: notice = Tr(Text::ReadingHistoryUnavailable); break;
        }
        if (notice) WrapText(16, height - (portrait ? 78 : 52), notice, width - 32, 18, portrait ? 2 : 1);
        return page.Commit(full_refresh);
    } else if (reader.scene() == ReaderScene::Options) {
        auto page = EnterPage(note4::ui::PageSpec().Title(Tr(Text::ReadingOptions)).QuietTitle().Footer(Tr(Text::NavReadingOptions)));
        const bool portrait = page.portrait();
        const int width = page.width(), height = page.height();
        DrawUtf8Line(canvas_, 16, 54, reader.book().id.data(), width - 32);
        const char* font_option = Tr(Text::FontLargeToSmall);
        if (engine.page().font == FontSize::Small) font_option = Tr(Text::FontSmallToMedium);
        else if (engine.page().font == FontSize::Medium) font_option = Tr(Text::FontMediumToLarge);
        const char* options[] = {
            font_option,
            reader.remote_available() ? Tr(Text::UsePhonePosition) : Tr(Text::NoPhonePosition),
            Tr(Text::ReadFromStart), Tr(Text::SaveReturn),
        };
        for (std::size_t i = 0; i < std::size(options); ++i) {
            const int y = 84 + i * (portrait ? 48 : 40);
            const bool active = reader.option() == i;
            note4::ui::DrawFocusRail(canvas_, {16, y, width - 32, 32}, active);
            canvas_.UiText(28, y + 7, options[i], width - 56, note4::ui::FocusTextFace(active));
        }
        canvas_.TextFitted(16, height - (portrait ? 60 : 52), reader.save_result() == Result::Ok ? Tr(Text::ProgressAutoSaved) : Tr(Text::ProgressSaveFailed), width - 32);
        return page.Commit(full_refresh);
    } else {
        if (full_refresh && reader_2bpp_enabled_ && engine.has_page() &&
            reader.result() == Result::Ok) {
            const auto* pack = ActiveFontPack();
            const auto px = static_cast<uint8_t>(FontHeight(engine.page().font));
            if (pack && pack->FindFace(px, 2).valid()) {
                return ShowReaderPage2Bpp(reader);
            }
        }
        const char* footer = ReaderFooter(reader);
        char progress[16]{};
        if (engine.has_page() && (reader.result() == Result::Ok || reader.result() == Result::Pending)) {
            const auto value = engine.page().progress_per_mille;
            std::snprintf(progress, sizeof(progress), "%u.%u%%", value / 10, value % 10);
        }
        auto spec = note4::ui::PageSpec().Title(reader.book().id.data()).QuietTitle().CompactTitle().Footer(footer).Badge(progress);
        if (progress[0]) spec.Progress(engine.page().progress_per_mille);
        auto page = EnterPage(spec);
        const int width = page.width();
        const int dy = page.dy();
        if (engine.has_page() && (reader.result() == Result::Ok || reader.result() == Result::Pending)) {
            const auto& read_page = engine.page();
            const auto* pack = ActiveFontPack();
            const auto px = static_cast<uint8_t>(FontHeight(read_page.font));
            FontFaceView pack_face{};
            if (pack) {
                // Fast 1bpp page turns prefer native 1bpp faces when available, else
                // threshold native 2bpp faces directly (eliminating 1.5x NN distortion).
                pack_face = pack->FindFace(px, 1);
                if (!pack_face.valid()) pack_face = pack->FindFace(px, 2);
            }
            uint8_t scratch[GlyphLruCache::kMaxGlyphBitmapBytes];
            for (std::size_t i = 0; i < read_page.count; ++i) {
                const auto& g = read_page.glyphs[i];
                CachedGlyph cached{};
                if (pack_face.valid() &&
                    FetchPackGlyph(pack_face, g.codepoint, &cached, scratch, sizeof(scratch))) {
                    DrawPackGlyph1Bpp(canvas_, cached, 8 + g.x, 48 + g.y);
                } else {
                    DrawGlyph(canvas_, 8 + g.x, 48 + g.y,
                              g.codepoint, read_page.font, false, g.style);
                }
            }
            if (!read_page.count) canvas_.TextCentered(128 + dy, Tr(Text::BookNoText));
        } else {
            WrapText(16, 120 + dy, ReaderMessage(reader.result()), width - 32, 18, 2, true);
            WrapText(16, 168 + dy, Tr(Text::HoldLibrary), width - 32, 18, 2, true);
        }
        return page.Commit(full_refresh);
    }
}

esp_err_t UiEngine::ShowReaderPage2Bpp(const note4::app::ReaderController& reader) {
    using note4::app::ReaderScene;
    if (display_ == nullptr) return ESP_ERR_INVALID_STATE;
    if (reader.scene() != ReaderScene::Reading) return ShowReader(reader, true);

    const auto& engine = reader.engine();
    const char* footer = ReaderFooter(reader);
    char progress[16]{};
    if (engine.has_page() && (reader.result() == Result::Ok || reader.result() == Result::Pending)) {
        const auto value = engine.page().progress_per_mille;
        std::snprintf(progress, sizeof(progress), "%u.%u%%", value / 10, value % 10);
    }
    auto spec = note4::ui::PageSpec().Title(reader.book().id.data()).QuietTitle().CompactTitle().Footer(footer).Badge(progress);
    if (progress[0]) spec.Progress(engine.page().progress_per_mille);
    auto page = EnterPage(spec);
    const int width = page.width();
    const int height = page.height();
    const int dy = page.dy();

    if (!gray2_frame_) {
        gray2_frame_.reset(new (std::nothrow) uint8_t[note4::display::DisplayService::kFrameBytes2Bpp]);
    }
    if (!gray2_frame_) return ESP_ERR_NO_MEM;

    const auto* pack = ActiveFontPack();
    FontFaceView face_2bpp{};
    FontFaceView face_1bpp{};
    uint8_t scratch[GlyphLruCache::kMaxGlyphBitmapBytes];

    if (engine.has_page() && (reader.result() == Result::Ok || reader.result() == Result::Pending)) {
        const auto& read_page = engine.page();
        const auto px = static_cast<uint8_t>(FontHeight(read_page.font));
        if (pack) {
            face_2bpp = pack->FindFace(px, 2);
            face_1bpp = pack->FindFace(px, 1);
        }
        // First pass: draw any glyphs not present in the 2bpp face onto the 1bpp canvas.
        for (std::size_t i = 0; i < read_page.count; ++i) {
            const auto& g = read_page.glyphs[i];
            GlyphMetric metric{};
            if (face_2bpp.valid() && face_2bpp.LookupMetric(g.codepoint, &metric)) {
                continue;
            }
            CachedGlyph cached{};
            if (face_1bpp.valid() &&
                FetchPackGlyph(face_1bpp, g.codepoint, &cached, scratch, sizeof(scratch))) {
                DrawPackGlyph1Bpp(canvas_, cached, 8 + g.x, 48 + g.y);
            } else {
                DrawGlyph(canvas_, 8 + g.x, 48 + g.y,
                          g.codepoint, read_page.font, false, g.style);
            }
        }
        if (!read_page.count) canvas_.TextCentered(128 + dy, Tr(Text::BookNoText));
    } else {
        WrapText(16, 120 + dy, ReaderMessage(reader.result()), width - 32, 18, 2, true);
        WrapText(16, 168 + dy, Tr(Text::HoldLibrary), width - 32, 18, 2, true);
    }

    // Compose status bar onto canvas_ before expanding chrome + fallback glyphs to 2bpp.
    ComposeViewportsForGray();

    ExpandCanvas1BppTo2Bpp(canvas_, gray2_frame_.get());

    // Second pass: blit native 2bpp 4-gray glyphs directly onto the 2bpp framebuffer.
    if (face_2bpp.valid() && engine.has_page() &&
        (reader.result() == Result::Ok || reader.result() == Result::Pending)) {
        const auto& read_page = engine.page();
        for (std::size_t i = 0; i < read_page.count; ++i) {
            const auto& g = read_page.glyphs[i];
            CachedGlyph cached{};
            if (FetchPackGlyph(face_2bpp, g.codepoint, &cached, scratch, sizeof(scratch))) {
                Blit2BppToFramebuffer(cached, 8 + g.x, 48 + g.y,
                                      gray2_frame_.get(), width, height, false);
            }
        }
    }

    const esp_err_t result = display_->Present2Bpp(
        note4::display::DisplayIntent::Quality, gray2_frame_.get(),
        note4::display::DisplayService::kFrameBytes2Bpp);
    viewports_.Complete(result == ESP_OK);
    return result;
}
