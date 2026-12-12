#include "reader_internal.h"

#include <algorithm>
#include <cstring>
#include <new>

namespace note4::reader {
namespace {
using detail::Token;
bool SmallKana(uint32_t cp) {
    constexpr uint32_t chars[] = {
        0x3005, 0x3041, 0x3043, 0x3045, 0x3047, 0x3049, 0x3063, 0x3083, 0x3085, 0x3087,
        0x308e, 0x3095, 0x3096, 0x309d, 0x309e, 0x30a1, 0x30a3, 0x30a5, 0x30a7, 0x30a9,
        0x30c3, 0x30e3, 0x30e5, 0x30e7, 0x30ee, 0x30f5, 0x30f6, 0x30fc, 0x30fd, 0x30fe,
    };
    for (auto c : chars) if (c == cp) return true;
    return false;
}
bool Opening(uint32_t cp) {
    constexpr uint32_t chars[] = {'(', '[', '{', 0x2018, 0x201c, 0x3008, 0x300a,
        0x300c, 0x300e, 0x3010, 0x3014, 0x3016, 0x3018, 0x301d, 0xff08, 0xff3b, 0xff5b};
    for (auto c : chars) if (c == cp) return true;
    return false;
}
bool Closing(uint32_t cp) {
    if (SmallKana(cp)) return true;
    constexpr uint32_t chars[] = {')', ']', '}', ',', '.', ':', ';', '!', '?',
        0x00b7, 0x2014, 0x2019, 0x201d, 0x2026, 0x3001, 0x3002, 0x3009, 0x300b, 0x300d,
        0x300f, 0x3011, 0x3015, 0x3017, 0x3019, 0x301e, 0x301f, 0x30fb, 0xff01, 0xff09,
        0xff0c, 0xff0e, 0xff1a, 0xff1b, 0xff1f, 0xff3d, 0xff5d};
    for (auto c : chars) if (c == cp) return true;
    return false;
}
bool FullwidthOpening(uint32_t cp) {
    constexpr uint32_t chars[] = {0x2018, 0x201c, 0x3008, 0x300a, 0x300c, 0x300e,
        0x3010, 0x3014, 0x3016, 0x3018, 0x301d, 0xff08, 0xff3b, 0xff5b};
    for (auto c : chars) if (c == cp) return true;
    return false;
}
bool FullwidthClosing(uint32_t cp) {
    constexpr uint32_t chars[] = {0x2019, 0x201d, 0x3001, 0x3002, 0x3009, 0x300b,
        0x300d, 0x300f, 0x3011, 0x3015, 0x3017, 0x3019, 0x301e, 0x301f, 0xff01, 0xff09,
        0xff0c, 0xff0e, 0xff1a, 0xff1b, 0xff1f, 0xff3d, 0xff5d};
    for (auto c : chars) if (c == cp) return true;
    return false;
}
bool IsAsciiAlnum(uint32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}
bool IsCjkBody(uint32_t cp) {
    return IsCjk(cp) && !FullwidthOpening(cp) && !FullwidthClosing(cp) &&
        cp != 0x3000 && cp != 0x30fb;
}
bool BreakBetween(uint32_t left, uint32_t right) {
    if (Opening(left) || Closing(right) || left == 0xa0 || right == 0xa0) return false;
    return left == ' ' || right == ' ' || left == '-' || left == 0x2014 ||
        IsCjk(left) || IsCjk(right);
}
int PairSpacing(const Token& left, const Token& right, FontSize font) {
    const int em = FontHeight(font);
    const int left_w = GlyphWidth(left.codepoint, font, left.style);
    const int right_w = GlyphWidth(right.codepoint, font, right.style);
    if (left_w >= em && right_w >= em) {
        const bool left_close = FullwidthClosing(left.codepoint);
        const bool left_open = FullwidthOpening(left.codepoint);
        const bool right_close = FullwidthClosing(right.codepoint);
        const bool right_open = FullwidthOpening(right.codepoint);
        if ((left_close && (right_close || right_open)) || (left_open && right_open))
            return -(em / 2);
    }
    if ((IsCjkBody(left.codepoint) && IsAsciiAlnum(right.codepoint)) ||
        (IsAsciiAlnum(left.codepoint) && IsCjkBody(right.codepoint)))
        return em / 5;
    return 0;
}
bool IsJustifyGap(const Token& left, const Token& right, int pair) {
    if (pair < 0) return false;
    if (left.codepoint == ' ') return true;
    if (right.codepoint == ' ') return false;
    return BreakBetween(left.codepoint, right.codepoint) &&
        (IsCjk(left.codepoint) || IsCjk(right.codepoint));
}

std::size_t PreviousScalar(const uint8_t* bytes, std::size_t size, uint32_t* cp) {
    std::size_t first = size - 1;
    while (first && (bytes[first] & 0xc0) == 0x80 && size - first < 4) --first;
    const auto lead = bytes[first];
    const unsigned length = lead < 0x80 ? 1 : lead >= 0xc2 && lead <= 0xdf ? 2 :
        lead >= 0xe0 && lead <= 0xef ? 3 : lead >= 0xf0 && lead <= 0xf4 ? 4 : 0;
    *cp = lead & (length == 1 ? 127 : length == 2 ? 31 : length == 3 ? 15 : 7);
    if (length != size - first) { *cp = 0xfffd; return size - 1; }
    for (std::size_t i = first + 1; i < size; ++i) {
        if ((bytes[i] & 0xc0) != 0x80) { *cp = 0xfffd; return size - 1; }
        *cp = (*cp << 6) | (bytes[i] & 63);
    }
    if ((length > 1 && *cp < (length == 2 ? 0x80U : length == 3 ? 0x800U : 0x10000U)) ||
        *cp > 0x10ffff || (*cp >= 0xd800 && *cp <= 0xdfff)) *cp = 0xfffd;
    return first;
}
}  // namespace

const char* ResultName(Result result) {
    switch (result) {
        case Result::Ok: return "Ready";
        case Result::Pending: return "Loading...";
        case Result::End: return "End of book";
        case Result::Invalid: return "Invalid book data";
        case Result::Unsupported: return "Unsupported book format";
        case Result::TooLarge: return "Book structure too large";
        case Result::IoError: return "Book read failed";
        case Result::NoMemory: return "Not enough memory";
    }
    return "Reader error";
}

bool MemorySource::Read(uint32_t offset, void* output, std::size_t size) {
    if (offset > size_ || size > size_ - offset || (size && (!data_ || !output))) return false;
    if (size) std::memcpy(output, data_ + offset, size);
    return true;
}

struct Engine::Impl {
    detail::Book book;
    detail::Decoder decoder;
    Page page;
    Page work;
    std::array<Token, 64> line{};
    std::array<Position, 64> history{};
    std::size_t history_size = 0;
    std::size_t line_size = 0;
    // Page geometry is configurable so portrait screens can paginate natively.
    int page_width = Page::kWidth;
    int page_height = Page::kHeight;
    int line_width = 0;
    int line_height = 0;
    int indent = 0;
    int y = 0;
    uint16_t chapter = 0;
    Position anchor{};
    Position previous_target{};
    enum class Job : uint8_t { Seek, Next, PreviousCached, PreviousScan };
    Job job = Job::Seek;
    bool active = false;
    bool opened = false;
    bool opening = false;
    bool visible = false;
    bool stream_live = false;
    bool chapter_end = false;
    bool seeking = false;
    bool text_context_pending = false;
    bool paragraph_start_pending = false;
    bool paragraph_cjk_indent = false;
    uint32_t text_cursor = 0;

    Result TextContext() {
        if (text_cursor) {
            std::array<uint8_t, 4> bytes{};
            const auto size = std::min<uint32_t>(text_cursor, bytes.size());
            if (!book.source->Read(text_cursor - size, bytes.data(), size)) return Result::IoError;
            uint32_t cp = 0;
            text_cursor = text_cursor - size + PreviousScalar(bytes.data(), size, &cp);
            const bool ignored = cp == ' ' || cp == 0x3000 || (cp < 0x20 && cp != '\r' && cp != '\n') ||
                cp == 0x7f || cp == 0xfeff || cp == 0xad || cp == 0x200b;
            if (ignored && text_cursor) return Result::Pending;
        }
        text_context_pending = false;
        // Replay just the preceding visible scalar or paragraph break to
        // recover indentation and CRLF state without reading the book prefix.
        return book.Start(0, text_cursor);
    }

    void ResetPage(Position start, FontSize font, bool keep_line) {
        work.count = 0;
        work.start = work.next = start;
        work.font = font;
        work.end = false;
        work.progress_per_mille = 0;
        y = 0;
        if (!keep_line) {
            line_size = 0;
            line_width = line_height = indent = 0;
            paragraph_start_pending = false;
            paragraph_cjk_indent = false;
        } else {
            LayoutLine();
        }
    }

    Result Start(Position position, FontSize font, Job kind, bool forward = false) {
        job = kind;
        anchor = position;
        seeking = !forward;
        active = false;
        text_context_pending = false;
        if (!forward) {
            stream_live = false;
            if (book.format == Format::Text && position.offset) {
                text_cursor = position.offset;
                if (text_cursor < book.source->Size()) {
                    std::array<uint8_t, 4> bytes{};
                    const uint32_t begin = text_cursor - std::min<uint32_t>(text_cursor, 3);
                    const auto size = text_cursor - begin + 1;
                    if (!book.source->Read(begin, bytes.data(), size)) return Result::IoError;
                    if ((bytes[size - 1] & 0xc0) == 0x80) {
                        std::size_t i = size - 1;
                        while (i && (bytes[i] & 0xc0) == 0x80) --i;
                        if (bytes[i] >= 0xc2 && bytes[i] <= 0xf4) text_cursor = begin + i;
                    }
                }
                text_context_pending = true;
            } else {
                const auto result = book.Start(position.chapter);
                if (result != Result::Ok) return result;
            }
            chapter = position.chapter;
            decoder.Reset(chapter, book.format);
            chapter_end = false;
        }
        ResetPage(position, font, forward);
        active = stream_live = true;
        return Result::Pending;
    }

    bool PageFull() const { return y + FontHeight(work.font) > page_height; }

    bool LineHasCjk() const {
        for (std::size_t i = 0; i < line_size; ++i)
            if (IsCjk(line[i].codepoint)) return true;
        return false;
    }

    void MeasureLine() {
        while (line_size && line[0].codepoint == ' ') {
            std::move(line.begin() + 1, line.begin() + line_size, line.begin());
            --line_size;
        }
        const bool should_indent = line_size && line[0].paragraph &&
            (paragraph_cjk_indent || LineHasCjk());
        indent = should_indent ? 2 * FontHeight(work.font) : 0;
        line_width = indent;
        line_height = 0;
        for (std::size_t i = 0; i < line_size; ++i) {
            if (i > 0) line_width += PairSpacing(line[i - 1], line[i], work.font);
            line_width += GlyphWidth(line[i].codepoint, work.font, line[i].style);
            line_height = std::max(line_height, GlyphHeight(line[i].codepoint, work.font, line[i].style));
        }
    }

    void Flush(std::size_t count, bool justify = false) {
        std::size_t printed = count;
        while (printed && line[printed - 1].codepoint == ' ') --printed;
        int extra_base = 0;
        int extra_rem = 0;
        if (justify && printed > 1) {
            int natural = indent;
            int gaps = 0;
            for (std::size_t i = 0; i < printed; ++i) {
                if (i > 0) {
                    const int pair = PairSpacing(line[i - 1], line[i], work.font);
                    natural += pair;
                    if (IsJustifyGap(line[i - 1], line[i], pair)) ++gaps;
                }
                natural += GlyphWidth(line[i].codepoint, work.font, line[i].style);
            }
            const int slack = page_width - natural;
            const int max_extra = FontHeight(work.font) / 2;
            if (slack > 0 && gaps > 0 && slack <= gaps * max_extra) {
                extra_base = slack / gaps;
                extra_rem = slack % gaps;
            }
        }
        int x = indent;
        int gap_index = 0;
        for (std::size_t i = 0; i < printed; ++i) {
            if (i > 0) {
                const int pair = PairSpacing(line[i - 1], line[i], work.font);
                x += pair;
                if ((extra_base || extra_rem) && IsJustifyGap(line[i - 1], line[i], pair)) {
                    x += extra_base + (gap_index < extra_rem ? 1 : 0);
                    ++gap_index;
                }
            }
            const auto cp = line[i].codepoint;
            if (work.count < work.glyphs.size())
                work.glyphs[work.count++] = {cp, static_cast<uint16_t>(x), static_cast<uint16_t>(y), line[i].style};
            x += GlyphWidth(cp, work.font, line[i].style);
        }
        // Use the spare body height for a wider CJK gap while retaining seven large-font rows.
        if (printed) y += FontHeight(work.font) + (work.font == FontSize::Large ? 8 : 4);
        std::move(line.begin() + count, line.begin() + line_size, line.begin());
        line_size -= count;
        paragraph_cjk_indent = false;
        MeasureLine();
    }

    bool Add(const Token& token) {
        work.next = token.after;
        if (token.codepoint == '\n') {
            paragraph_start_pending = false;
            if (line_size) Flush(line_size, false);
            else paragraph_cjk_indent = false;
            return PageFull();
        }
        if (!line_size) {
            if (token.codepoint == 0x3000 && (token.paragraph || paragraph_start_pending)) {
                paragraph_start_pending = true;
                paragraph_cjk_indent = true;
                return false;
            }
            if (token.codepoint == ' ') {
                if (token.paragraph) paragraph_start_pending = true;
                return false;
            }
        }
        Token item = token;
        if (!line_size && paragraph_start_pending) {
            item.paragraph = true;
            paragraph_start_pending = false;
        }
        if (line_size == line.size()) Flush(line_size - 1, true);
        if (!line_size) {
            indent = (item.paragraph && (paragraph_cjk_indent || IsCjk(item.codepoint)))
                ? 2 * FontHeight(work.font) : 0;
            line_width = indent;
            line_height = 0;
        } else if (line[0].paragraph && !indent && IsCjk(item.codepoint)) {
            indent = 2 * FontHeight(work.font);
            line_width += indent;
        }
        if (line_size > 0) line_width += PairSpacing(line[line_size - 1], item, work.font);
        line[line_size++] = item;
        line_width += GlyphWidth(item.codepoint, work.font, item.style);
        line_height = std::max(line_height, GlyphHeight(item.codepoint, work.font, item.style));
        return LayoutLine();
    }

    bool LayoutLine() {
        // A decorated bottom line moves intact to the next page. Its buffered
        // tokens retain styles even when the stream has already closed a tag.
        if (y + line_height > page_height) {
            work.next = line[0].start;
            return true;
        }
        if (line_width <= page_width) return false;
        std::size_t split = 0;
        std::size_t fit_end = 1;
        int prefix_width = indent;
        int trimmed_width = indent;
        for (std::size_t i = 1; i < line_size; ++i) {
            const int prev_w = GlyphWidth(line[i - 1].codepoint, work.font, line[i - 1].style);
            const int pair = i > 1 ? PairSpacing(line[i - 2], line[i - 1], work.font) : 0;
            prefix_width += pair + prev_w;
            if (line[i - 1].codepoint != ' ') trimmed_width = prefix_width;
            if (trimmed_width > page_width) break;
            fit_end = i;
            if (BreakBetween(line[i - 1].codepoint, line[i].codepoint)) split = i;
        }
        // An overlong Latin word must still advance by complete Unicode scalars.
        if (!split) split = fit_end;
        Flush(split, true);
        if (PageFull() || y + line_height > page_height) {
            if (line_size) work.next = line[0].start;
            return true;
        }
        return false;
    }

    void Progress() {
        uint64_t consumed = work.next.offset;
        for (uint16_t i = 0; i < work.next.chapter; ++i) consumed += book.sections[i].entry.size;
        work.progress_per_mille = work.end || !book.total ? 1000 :
            static_cast<uint16_t>(std::min<uint64_t>(999, consumed * 1000 / book.total));
    }

    Result Complete() {
        Progress();
        if (job == Job::PreviousScan && work.next < previous_target && !work.end) {
            const auto next = work.next;
            const auto font = work.font;
            ResetPage(next, font, true);
            return Result::Pending;
        }
        if (job == Job::Next && !work.count && visible && work.end) {
            page.end = true;
            page.next = work.next;
            page.progress_per_mille = 1000;
        } else {
            if (job == Job::Next && visible) {
                if (history_size == history.size()) {
                    std::move(history.begin() + 1, history.end(), history.begin());
                    --history_size;
                }
                history[history_size++] = page.start;
            } else if (job == Job::PreviousCached && history_size) --history_size;
            page = work;
        }
        active = false;
        visible = true;
        return Result::Ok;
    }
};

Engine::Engine() : impl_(new (std::nothrow) Impl) {}
Engine::~Engine() = default;

Result Engine::Open(Source& source, Format format) {
    Close();
    if (!impl_) return Result::NoMemory;
    if (format != Format::Text && format != Format::Epub) return Result::Invalid;
    const auto result = impl_->book.Open(source, format);
    impl_->opened = result == Result::Ok;
    impl_->opening = result == Result::Pending;
    return result;
}

void Engine::Close() {
    if (!impl_) return;
    impl_->active = impl_->visible = impl_->opened = impl_->stream_live = false;
    impl_->opening = false;
    impl_->history_size = 0;
    impl_->book.source = nullptr;
}

Result Engine::Seek(Position position, FontSize font) {
    if (!impl_) return Result::NoMemory;
    if (!ValidPosition(position) || (font != FontSize::Small && font != FontSize::Large)) return Result::Invalid;
    impl_->history_size = 0;
    return impl_->Start(position, font, Impl::Job::Seek);
}

Result Engine::SetPageSize(int width, int height) {
    if (!impl_) return Result::NoMemory;
    if (width < Page::kMinWidth || width > Page::kMaxWidth ||
        height < Page::kMinHeight || height > Page::kMaxHeight) return Result::Invalid;
    if (impl_->active) return Result::Invalid;
    if (width == impl_->page_width && height == impl_->page_height) return Result::Ok;
    impl_->page_width = width;
    impl_->page_height = height;
    // Anchors are source offsets, so the current page start survives a new layout.
    if (!impl_->visible) return Result::Ok;
    return Seek(impl_->page.start, impl_->page.font);
}

Result Engine::Next() {
    if (!impl_ || !impl_->visible || impl_->active) return Result::Invalid;
    if (impl_->page.end) return Result::End;
    return impl_->Start(impl_->page.next, impl_->page.font, Impl::Job::Next, impl_->stream_live);
}

Result Engine::Previous() {
    if (!impl_ || !impl_->visible || impl_->active) return Result::Invalid;
    auto& state = *impl_;
    if (state.page.start == Position{}) return Result::End;
    if (state.history_size)
        return state.Start(state.history[state.history_size - 1], state.page.font, Impl::Job::PreviousCached);
    state.previous_target = state.page.start;
    const uint16_t chapter = state.page.start.offset ? state.page.start.chapter : 0;
    return state.Start({0, chapter}, state.page.font, Impl::Job::PreviousScan);
}

Result Engine::SetFont(FontSize font) {
    if (!impl_ || !impl_->visible) return Result::Invalid;
    return Seek(impl_->page.start, font);
}

Result Engine::Poll(std::size_t byte_budget) {
    if (!impl_) return Result::NoMemory;
    auto& state = *impl_;
    if (state.opening) {
        const auto result = state.book.PollOpen(byte_budget);
        if (result != Result::Pending) {
            state.opening = false;
            state.opened = result == Result::Ok;
        }
        return result;
    }
    if (!state.active) return Result::Ok;
    while (byte_budget--) {
        if (state.text_context_pending) {
            const auto context = state.TextContext();
            if (context == Result::Pending || context == Result::Ok) continue;
            Cancel();
            return context;
        }
        if (state.chapter_end) {
            if (state.chapter + 1 >= state.book.count) return state.Complete();
            ++state.chapter;
            const auto started = state.book.Start(state.chapter);
            if (started != Result::Ok) { Cancel(); return started; }
            state.decoder.Reset(state.chapter, state.book.format);
            state.chapter_end = false;
            state.seeking = false;
        }
        Token token;
        bool emitted = false;
        const auto result = state.decoder.Step(state.book.stream, &token, &emitted);
        if (result == Result::End) {
            state.chapter_end = true;
            if (state.line_size) state.Flush(state.line_size);
            state.work.end = state.chapter + 1 == state.book.count;
            state.work.next = state.work.end ? Position{state.book.sections[state.chapter].entry.size, state.chapter} :
                Position{0, static_cast<uint16_t>(state.chapter + 1)};
            if (state.work.count || state.work.end) {
                const auto complete = state.Complete();
                if (complete != Result::Pending) return complete;
            }
        } else if (result != Result::Ok) {
            if (result == Result::Pending) return result;
            Cancel();
            return result;
        } else if (emitted) {
            if (state.seeking) {
                if (!(state.anchor < token.after)) {
                    if (token.codepoint == 0x3000 &&
                        (token.paragraph || state.paragraph_start_pending)) {
                        state.paragraph_start_pending = true;
                        state.paragraph_cjk_indent = true;
                    } else if (token.codepoint != ' ') {
                        state.paragraph_start_pending = false;
                        state.paragraph_cjk_indent = false;
                    }
                    continue;
                }
                state.seeking = false;
                if (token.start < state.work.start) state.work.start = token.start;
            }
            if (state.Add(token)) {
                const auto complete = state.Complete();
                if (complete != Result::Pending) return complete;
            }
        }
    }
    return Result::Pending;
}

void Engine::Cancel() { if (impl_) impl_->opening = impl_->active = impl_->stream_live = false; }
bool Engine::busy() const { return impl_ && (impl_->opening || impl_->active); }
bool Engine::has_page() const { return impl_ && impl_->visible; }
const Page& Engine::page() const {
    static const Page empty;
    return impl_ ? impl_->page : empty;
}
uint16_t Engine::chapters() const { return impl_ && impl_->opened ? impl_->book.count : 0; }
bool Engine::ValidPosition(Position position) const {
    return impl_ && impl_->opened && position.chapter < impl_->book.count &&
        position.offset <= impl_->book.sections[position.chapter].entry.size;
}

}  // namespace note4::reader
