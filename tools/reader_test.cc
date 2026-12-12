#include "note4_reader.h"
#include "note4_font_pack.h"
#include "note4_reader_bookmarks.h"
#include "note4_reader_controller.h"
#include "reader_internal.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace note4::reader;

void TestReaderPlatform(const char* directory);

namespace {
class Bytes final : public Source {
public:
    explicit Bytes(const std::string& text) : bytes(text.begin(), text.end()) {}
    std::vector<uint8_t> bytes;
    std::size_t largest_read = 0;
    uint64_t total_read = 0;
    bool fail = false;
    uint32_t Size() const override { return bytes.size(); }
    bool Read(uint32_t offset, void* output, std::size_t size) override {
        largest_read = std::max(largest_read, size);
        total_read += size;
        if (fail || offset > bytes.size() || size > bytes.size() - offset) return false;
        std::memcpy(output, bytes.data() + offset, size);
        return true;
    }
};

Result Finish(Engine& engine, std::size_t budget = 4096) {
    for (unsigned i = 0; i < 100000; ++i) {
        const auto result = engine.Poll(budget);
        if (result != Result::Pending) return result;
    }
    assert(false && "Reader failed to make progress");
    return Result::Invalid;
}

Result OpenReady(Engine& engine, Source& source, Format format) {
    const auto result = engine.Open(source, format);
    return result == Result::Pending ? Finish(engine, 37) : result;
}

std::u32string Text(const Page& page) {
    std::u32string text;
    for (std::size_t i = 0; i < page.count; ++i) {
        const auto& glyph = page.glyphs[i];
        assert(glyph.x + GlyphWidth(glyph.codepoint, page.font, glyph.style) <= Page::kWidth);
        assert(glyph.y + GlyphHeight(glyph.codepoint, page.font, glyph.style) <= Page::kHeight);
        text += glyph.codepoint;
    }
    return text;
}

std::string ReadFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    assert(file.good());
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void TextTests() {
    std::string book = "\xef\xbb\xbf第一段。你好，世界！This is an English paragraph.\r\n";
    for (int i = 0; i < 900; ++i) book += "第二段含中文标点（不能拆错）。 English words stay together.\n";
    Bytes source(book);
    Engine engine;
    assert(engine.Open(source, Format::Text) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    assert(engine.Poll(1) == Result::Pending);
    assert(Finish(engine, 7) == Result::Ok);
    const auto first = Text(engine.page());
    assert(first.find(U"第一段。你好，世界！") == 0);
    assert(engine.page().glyphs[0].x == 32);
    assert(engine.page().start == Position{});
    assert(engine.page().progress_per_mille < 1000);
    const Position second = engine.page().next;
    assert(engine.Next() == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    const auto second_text = Text(engine.page());
    assert(engine.page().start == second);
    assert(engine.Previous() == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    assert(Text(engine.page()) == first);
    assert(engine.Next() == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    assert(Text(engine.page()) == second_text);
    assert(engine.SetFont(FontSize::Large) == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    assert(engine.page().start == second);
    const auto large = Text(engine.page());
    assert(large.size() < second_text.size());
    assert(large.substr(0, 15) == second_text.substr(0, 15));
    assert(engine.Previous() == Result::Pending);
    assert(Finish(engine, 13) == Result::Ok);
    assert(engine.page().start < second);

    assert(engine.Seek({static_cast<uint32_t>(book.size() - 1000), 0}, FontSize::Small) == Result::Pending);
    assert(engine.Poll(64) == Result::Pending);
    engine.Cancel();
    assert(!engine.busy());
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    source.fail = true;
    assert(Finish(engine) == Result::IoError);
    source.fail = false;
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    assert(source.largest_read <= 1045);

    Bytes invalid(std::string("\xff\xe2") + "A\xc0\xaf\xf0\x9f");
    assert(engine.Open(invalid, Format::Text) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    assert(Finish(engine, 1) == Result::Ok);
    assert(Text(engine.page()) == U"\ufffd\ufffdA\ufffd\ufffd\ufffd");
    assert(engine.page().end && engine.Next() == Result::End);

    Bytes word(std::string(4000, 'w'));
    assert(engine.Open(word, Format::Text) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    std::size_t letters = 0;
    do {
        assert(Finish(engine) == Result::Ok);
        letters += Text(engine.page()).size();
    } while (engine.Next() == Result::Pending);
    assert(letters == 4000);
    assert(engine.page().progress_per_mille == 1000);

    Bytes empty("");
    assert(engine.Open(empty, Format::Text) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    assert(engine.page().count == 0 && engine.page().end);

    std::string long_text(2 * 1024 * 1024, 'w');
    long_text += "\r\n \t\xef\xbb\xbf中文段落。 After two megabytes.\n";
    Bytes long_source(long_text);
    const auto anchor = static_cast<uint32_t>(long_text.find("中文"));
    assert(engine.Open(long_source, Format::Text) == Result::Ok);
    assert(engine.Seek({anchor, 0}, FontSize::Small) == Result::Pending);
    assert(Finish(engine, 1) == Result::Ok);
    assert(Text(engine.page()).find(U"中文段落。") == 0);
    assert(engine.page().glyphs[0].x == 32);
    assert(long_source.total_read < 4096);
    const auto read_bytes = long_source.total_read;
    assert(engine.Seek({anchor + 1, 0}, FontSize::Large) == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    assert(engine.page().start.offset == anchor && engine.page().glyphs[0].x == 48);
    assert(long_source.total_read - read_bytes < 4096);
    std::printf("MEASURE: 2 MiB TXT resume source reads=%llu bytes.\n", static_cast<unsigned long long>(read_bytes));
}

std::u32string EpubTest(const std::string& path) {
    Bytes source(ReadFile(path));
    Engine engine;
    assert(OpenReady(engine, source, Format::Epub) == Result::Ok);
    assert(engine.chapters() == 2);
    assert(!engine.ValidPosition({0, 2}));
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    assert(Finish(engine, 3) == Result::Ok);
    const auto first = Text(engine.page());
    assert(first.find(U"第一章。你好，世界！English") == 0);
    assert(first.find(U"& entities 中文.") != std::u32string::npos);
    const auto second_start = engine.page().next;
    assert(engine.Next() == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    const auto second = Text(engine.page());
    assert(engine.Seek(second_start, FontSize::Small) == Result::Pending);
    assert(Finish(engine, 1) == Result::Ok);
    assert(Text(engine.page()) == second);
    assert(engine.Previous() == Result::Pending);
    assert(Finish(engine) == Result::Ok);
    assert(Text(engine.page()) == first);
    std::u32string complete;
    unsigned pages = 0;
    do {
        assert(Finish(engine) == Result::Ok);
        complete += Text(engine.page());
        assert(++pages < 400);
    } while (engine.Next() == Result::Pending);
    assert(complete.find(U"HIDDEN") == std::u32string::npos);
    assert(complete.find(U"SECOND CHAPTER") != std::u32string::npos);
    assert(complete.find(U"日本語と한국어。最后一页。") != std::u32string::npos);
    assert(source.largest_read <= 1045);
    assert(engine.page().end && engine.page().progress_per_mille == 1000);
    return complete;
}

std::vector<detail::Token> DecodeXhtml(const std::string& xhtml) {
    Bytes source(xhtml);
    detail::Stream stream;
    detail::Entry entry;
    entry.size = entry.compressed = source.Size();
    assert(stream.Open(source, entry, false) == Result::Ok);
    detail::Decoder decoder;
    decoder.Reset(0, Format::Epub);
    std::vector<detail::Token> tokens;
    for (std::size_t steps = 0; ; ++steps) {
        assert(steps < 2 * xhtml.size() + 16);
        detail::Token token;
        bool emitted = false;
        const auto result = decoder.Step(stream, &token, &emitted);
        if (result == Result::End) return tokens;
        assert(result == Result::Ok || result == Result::Pending);
        if (emitted && token.codepoint != '\n' && token.codepoint != ' ') tokens.push_back(token);
    }
}

void RichDecoderTests() {
    const auto regular = TextStyle::Regular, bold = TextStyle::Bold, italic = TextStyle::Italic;
    const std::string source = "<p>A<strong>B<em>C中</em>D</strong>E<u>F</u><small>G</small>"
        "<b><b>H</b>I</b><b/><i />J<b><i>K</b>L</i><script><b>hidden</b></script>"
        "<b>&#x4e2d;</b>M</p><h1>N</h1>O";
    const auto tokens = DecodeXhtml(source);
    const std::u32string expected = U"ABC中DEFGHIJKL中MNO";
    const TextStyle styles[] = {regular, bold, bold | italic, bold | italic, bold, regular,
        TextStyle::Underline, TextStyle::Dim, bold, bold, regular, bold | italic, regular,
        bold, regular, bold, regular};
    assert(tokens.size() == expected.size() && tokens.size() == std::size(styles));
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        assert(tokens[i].codepoint == expected[i] && tokens[i].style == styles[i]);
        assert(tokens[i].start.offset < tokens[i].after.offset);
    }
    assert(source.substr(tokens[13].start.offset, tokens[13].after.offset - tokens[13].start.offset) == "&#x4e2d;");
    std::string nested;
    for (int i = 0; i < 40; ++i) nested += "<b>";
    nested += "X";
    for (int i = 0; i < 40; ++i) nested += "</b>";
    nested += "Y";
    const auto overflow = DecodeXhtml(nested);
    assert(overflow.size() == 2 && overflow[0].style == bold && overflow[1].style == regular);
    const auto invalid = DecodeXhtml(std::string("<b>\xe4") + "</b>A");
    assert(invalid.size() == 2 && invalid[0].codepoint == 0xfffd && invalid[0].style == bold);
    assert(invalid[1].codepoint == 'A' && invalid[1].style == regular);
    Bytes text("**Bold** _italic_ <b>literal</b>");
    Engine engine;
    assert(OpenReady(engine, text, Format::Text) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending && Finish(engine) == Result::Ok);
    assert(Text(engine.page()) == U"**Bold** _italic_ <b>literal</b>");
    for (std::size_t i = 0; i < engine.page().count; ++i) assert(engine.page().glyphs[i].style == regular);
}

void SamePage(const Page& expected, const Page& actual) {
    assert(expected.count == actual.count && expected.start == actual.start && expected.next == actual.next);
    assert(expected.font == actual.font && expected.end == actual.end);
    for (std::size_t i = 0; i < expected.count; ++i) {
        const auto& left = expected.glyphs[i]; const auto& right = actual.glyphs[i];
        assert(left.codepoint == right.codepoint && left.style == right.style && left.x == right.x && left.y == right.y);
    }
}

void RichPaginationTests(const std::string& dir) {
    assert(sizeof(Glyph) == 8);
    Bytes source(ReadFile(dir + "/styled.epub"));
    auto expected = DecodeXhtml(ReadFile(dir + "/styled.xhtml"));
    const auto last = DecodeXhtml("<p>Next chapter.</p>");
    expected.insert(expected.end(), last.begin(), last.end());
    for (auto font : {FontSize::Small, FontSize::Large}) {
        Engine forward, resumed;
        assert(OpenReady(forward, source, Format::Epub) == Result::Ok);
        assert(OpenReady(resumed, source, Format::Epub) == Result::Ok);
        assert(forward.Seek({}, font) == Result::Pending);
        std::size_t offset = 0, pages = 0;
        do {
            assert(Finish(forward, 7) == Result::Ok);
            const auto page = forward.page();
            Text(page);
            assert(resumed.Seek(page.start, font) == Result::Pending && Finish(resumed, 31) == Result::Ok);
            SamePage(page, resumed.page());
            assert(resumed.SetFont(font == FontSize::Small ? FontSize::Large : FontSize::Small) == Result::Pending);
            assert(Finish(resumed) == Result::Ok && resumed.page().start == page.start);
            assert(resumed.SetFont(font) == Result::Pending && Finish(resumed) == Result::Ok);
            SamePage(page, resumed.page());
            for (std::size_t i = 0; i < page.count; ++i) {
                const auto& glyph = page.glyphs[i];
                if (glyph.codepoint == ' ') continue;
                assert(offset < expected.size());
                assert(glyph.codepoint == expected[offset].codepoint && glyph.style == expected[offset].style);
                ++offset;
            }
            if (++pages == 3) {
                assert(forward.Previous() == Result::Pending && Finish(forward, 1) == Result::Ok);
                assert(forward.Next() == Result::Pending && Finish(forward, 1) == Result::Ok);
                SamePage(page, forward.page());
            }
            assert(pages < 100);
        } while (forward.Next() == Result::Pending);
        assert(offset == expected.size() && pages > 3);
        std::printf("MEASURE: styled EPUB font=%d pages=%zu glyphs=%zu, page buffer=%zu bytes.\n",
                    FontHeight(font), pages, offset, sizeof(Page));
    }
    Bytes bottom(ReadFile(dir + "/styled-bottom.epub"));
    Engine forward, resumed;
    assert(OpenReady(forward, bottom, Format::Epub) == Result::Ok);
    assert(OpenReady(resumed, bottom, Format::Epub) == Result::Ok);
    assert(forward.Seek({}, FontSize::Small) == Result::Pending && Finish(forward, 1) == Result::Ok);
    assert(Text(forward.page()).find(U"Bottom") == std::u32string::npos);
    assert(forward.Next() == Result::Pending && Finish(forward, 1) == Result::Ok);
    assert(Text(forward.page()) == U"Bottom underline中 and continuation.");
    assert(forward.page().glyphs[0].y == 0);
    assert(resumed.Seek(forward.page().start, FontSize::Small) == Result::Pending && Finish(resumed, 1) == Result::Ok);
    SamePage(forward.page(), resumed.page());
}

class Store final : public BookmarkStore {
public:
    std::vector<uint8_t> local, outbound, inbound;
    uint32_t sent = 0, received = 0;
    unsigned writes = 0;
    bool fail_save = false, offline = false;
    Result Load(uint8_t* output, std::size_t capacity, std::size_t* size) override {
        if (local.empty()) return Result::End;
        if (local.size() > capacity) return Result::TooLarge;
        *size = local.size(); std::memcpy(output, local.data(), *size); return Result::Ok;
    }
    Result Save(const uint8_t* bytes, std::size_t size) override {
        if (fail_save) return Result::IoError;
        local.assign(bytes, bytes + size); ++writes; return Result::Ok;
    }
    Result Publish(uint32_t revision, const uint8_t* bytes, std::size_t size) override {
        if (offline) return Result::Pending;
        const std::vector<uint8_t> value(bytes, bytes + size);
        assert(revision >= sent);
        if (revision == sent) assert(value == outbound);
        sent = revision; outbound = value; return Result::Ok;
    }
    Result Receive(uint32_t* revision, uint8_t* output, std::size_t capacity, std::size_t* size) override {
        if (inbound.empty()) return Result::End;
        assert(inbound.size() <= capacity);
        *revision = received; *size = inbound.size(); std::memcpy(output, inbound.data(), *size); return Result::Ok;
    }
};

void BookmarkTests() {
    Store store;
    Bookmarks marks(store);
    assert(marks.Load() == Result::Ok);
    Bookmark mark;
    std::strcpy(mark.book_id.data(), "test.epub");
    mark.source_bytes = 30000; mark.position = {451, 2}; mark.progress_per_mille = 45;
    std::array<uint8_t, kBookmarkBytes> bytes{};
    std::size_t size = 0;
    assert(EncodeBookmark(mark, bytes.data(), bytes.size(), &size));
    const uint8_t prefix[] = {1, 0, 2, 0, 0xc3, 1, 0, 0, 0x30, 0x75, 0, 0, 45, 0, 9};
    assert(std::memcmp(bytes.data(), prefix, sizeof(prefix)) == 0);
    Bookmark copy;
    assert(DecodeBookmark(bytes.data(), size, &copy) && copy == mark);
    assert(!DecodeBookmark(bytes.data(), size - 1, &copy));
    assert(marks.Save(mark) == Result::Ok && marks.pending_sync());
    assert(marks.Save(mark) == Result::Ok && store.writes == 1);
    store.offline = true;
    assert(marks.Sync() == Result::Pending && marks.pending_sync());
    Bookmarks reboot(store);
    assert(reboot.Load() == Result::Ok);
    assert(*reboot.Find("test.epub", 30000) == mark);
    assert(!reboot.Find("test.epub", 31000));
    store.offline = false;
    assert(reboot.Sync() == Result::Ok && !reboot.pending_sync());
    assert(store.sent == 1);
    mark.position.offset = 900;
    store.fail_save = true;
    assert(reboot.Save(mark) == Result::IoError);
    assert(reboot.Find("test.epub", 30000)->position.offset == 451);
    store.fail_save = false;
    assert(reboot.Save(mark) == Result::Ok);
    assert(reboot.Sync() == Result::Ok && store.sent == 2);
    mark.position.offset = 1234;
    assert(EncodeBookmark(mark, bytes.data(), bytes.size(), &size));
    store.inbound.assign(bytes.begin(), bytes.begin() + size);
    store.received = 1;
    assert(reboot.Sync() == Result::Ok);
    assert(reboot.remote()->position.offset == 1234);
    assert(reboot.Find("test.epub", 30000)->position.offset == 900);
    store.fail_save = true;
    assert(reboot.ApplyRemote() == Result::IoError && reboot.remote());
    store.fail_save = false;
    assert(reboot.ApplyRemote() == Result::Ok && !reboot.remote());
    assert(reboot.Find("test.epub", 30000)->position.offset == 1234);
    Bookmarks again(store);
    assert(again.Load() == Result::Ok && again.Sync() == Result::Ok && !again.remote());
    assert(store.sent == 3);
    assert(again.Find("test.epub", 30000)->position.offset == 1234);
    store.inbound.clear();
    assert(again.ResetPeer() == Result::Ok);
    assert(again.Find("test.epub", 30000)->position.offset == 1234);
    mark.position.offset = 777;
    assert(EncodeBookmark(mark, bytes.data(), bytes.size(), &size));
    store.inbound.assign(bytes.begin(), bytes.begin() + size);
    store.received = 1;
    assert(again.Sync() == Result::Ok && again.remote()->position.offset == 777);
    Bookmark invalid = mark;
    invalid.book_id.fill('x');
    assert(again.Save(invalid) == Result::Invalid);
    for (unsigned i = 0; i < 10; ++i) {
        std::snprintf(mark.book_id.data(), mark.book_id.size(), "book%u.txt", i);
        assert(again.Save(mark) == Result::Ok);
    }
    assert(!again.Find("test.epub", 30000));
    store.local[0] = 99;
    const auto saved = store.local;
    Bookmarks corrupt(store);
    assert(corrupt.Load() == Result::Invalid);
    assert(corrupt.Save(mark) == Result::Invalid);
    assert(store.local == saved);
}

class TestLibrary final : public Library {
public:
    explicit TestLibrary(Bytes& text, Bytes& epub) : sources{{&text, &epub}} {}
    std::array<Bytes*, 2> sources;
    bool opened = false;
    bool fail_open = false;
    bool remove_last_on_open = false;
    std::size_t listed_count = 2;
    uint32_t listed_size = 0;
    Result refresh_result = Result::Ok;
    Result Refresh() override { Close(); return refresh_result; }
    std::size_t count() const override { return refresh_result == Result::Ok ? listed_count : 0; }
    bool truncated() const override { return false; }
    BookInfo Get(std::size_t index) const override {
        BookInfo info;
        assert(index < count());
        std::strcpy(info.id.data(), index ? "other.epub" : "小说.txt");
        info.bytes = listed_size ? listed_size : sources[index]->Size();
        info.format = index ? Format::Epub : Format::Text;
        return info;
    }
    Result Open(std::size_t index, Source** source) override {
        if (remove_last_on_open) { --listed_count; *source = nullptr; return Result::End; }
        if (fail_open) { *source = nullptr; return Result::IoError; }
        *source = sources[index]; opened = true; return Result::Ok;
    }
    void Close() override { opened = false; }
};

void ControllerTests(const std::string& dir) {
    using namespace note4::app;
    using note4::sdk::Button;
    using note4::sdk::InputAction;
    using note4::sdk::InputEvent;
    constexpr InputEvent next{Button::Down, InputAction::Click};
    constexpr InputEvent ok{Button::Ok, InputAction::Click};
    constexpr InputEvent back{Button::Ok, InputAction::LongPress};
    Bytes source(std::string(12000, 'w'));
    Bytes epub(ReadFile(dir + "/long-hidden.epub"));
    TestLibrary library(source, epub);
    Store store;
    Bookmarks bookmarks(store);
    ReaderController reader(library, bookmarks, 0);
    assert(note4::sdk::IsOk(reader.Start()));
    assert(reader.scene() == ReaderScene::Library && !library.opened);
    assert(reader.Tick(0) == ReaderDecision::None);
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reader.scene() == ReaderScene::Reading && library.opened);
    assert(reader.engine().has_page() && !reader.busy());
    const auto first = reader.engine().page().start;
    reader.Presented(false);
    assert(store.writes == 0);
    assert(reader.Tick(1) == ReaderDecision::RenderQuality);
    reader.Presented(false);
    assert(reader.Tick(2) == ReaderDecision::RenderQuality);
    assert(store.writes == 0);
    reader.Presented(true);
    assert(bookmarks.Find("小说.txt", source.Size())->position == first);
    assert(reader.Handle(next) == ReaderDecision::RenderFast);
    const auto second = reader.engine().page().start;
    assert(first < second);
    reader.Presented(false);
    assert(bookmarks.Find("小说.txt", source.Size())->position == first);
    assert(reader.Tick(3) == ReaderDecision::RenderQuality);
    reader.Presented(true);
    assert(bookmarks.Find("小说.txt", source.Size())->position == second);
    const auto writes = store.writes;
    assert(reader.Tick(5000000) == ReaderDecision::None);
    reader.Presented(true);
    assert(store.writes == writes);
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reader.scene() == ReaderScene::Options);
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reader.engine().page().font == FontSize::Medium);
    assert(reader.engine().page().start == second);
    assert(bookmarks.Find("小说.txt", source.Size())->font == FontSize::Small);
    reader.Presented(true);
    assert(bookmarks.Find("小说.txt", source.Size())->font == FontSize::Medium);
    // Cycle Medium -> Large -> Small cleanly.
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reader.engine().page().font == FontSize::Large);
    reader.Presented(true);
    assert(bookmarks.Find("小说.txt", source.Size())->font == FontSize::Large);

    Bookmark remote = *bookmarks.Find("小说.txt", source.Size());
    remote.position = {};
    remote.font = FontSize::Small;
    std::array<uint8_t, kBookmarkBytes> bytes{};
    std::size_t size = 0;
    assert(EncodeBookmark(remote, bytes.data(), bytes.size(), &size));
    store.inbound.assign(bytes.begin(), bytes.begin() + size);
    store.received = 1;
    assert(reader.Tick(10000000) == ReaderDecision::RenderFast);
    assert(reader.remote_available() && reader.engine().page().start == second);
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reader.Handle(next) == ReaderDecision::RenderFast);
    assert(reader.option() == 1);
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    reader.Presented(false);
    assert(bookmarks.Find("小说.txt", source.Size())->position == second);
    assert(reader.Tick(10000001) == ReaderDecision::RenderQuality);
    reader.Presented(true);
    assert(!reader.remote_available());
    assert(bookmarks.Find("小说.txt", source.Size())->position == first);
    assert(reader.engine().page().font == FontSize::Small);

    store.fail_save = true;
    assert(reader.Handle(next) == ReaderDecision::RenderFast);
    reader.Presented(true);
    assert(reader.save_result() == Result::IoError);
    assert(bookmarks.Find("小说.txt", source.Size())->position == first);
    store.fail_save = false;
    assert(reader.Tick(15000000) == ReaderDecision::RenderFast);
    assert(reader.save_result() == Result::Ok);
    assert(bookmarks.Find("小说.txt", source.Size())->position == second);
    assert(reader.Handle(back) == ReaderDecision::RenderQuality);
    assert(reader.scene() == ReaderScene::Library && !library.opened);
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reader.engine().page().start == second);
    assert(reader.Handle(back) == ReaderDecision::RenderQuality);
    assert(reader.Handle(next) == ReaderDecision::RenderFast);
    assert(reader.selected() == 1);
    assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reader.busy());
    assert(reader.Handle({Button::Down, InputAction::LongPress}) == ReaderDecision::Shutdown);
    assert(reader.Handle(back) == ReaderDecision::RenderQuality);
    assert(!reader.busy() && !library.opened && reader.selected() == 1);
    assert(reader.Handle(back) == ReaderDecision::Back);
    reader.Stop();
    reader.Stop();
    assert(!library.opened);
    const auto writes_after_exit = store.writes;
    reader.Presented(true);
    assert(reader.Handle(ok) == ReaderDecision::None);
    assert(reader.Tick(20000000) == ReaderDecision::None);
    assert(store.writes == writes_after_exit && !library.opened);

    Bookmarks restarted(store);
    ReaderController reboot(library, restarted);
    assert(note4::sdk::IsOk(reboot.Start()));
    assert(reboot.Handle(ok) == ReaderDecision::RenderQuality);
    assert(reboot.engine().page().start == second);
    reboot.Presented(true);
    source.fail = true;
    assert(reboot.Handle({Button::Up, InputAction::Click}) == ReaderDecision::RenderFast);
    assert(reboot.result() == Result::IoError);
    reboot.Presented(true);
    assert(restarted.Find("小说.txt", source.Size())->position == second);
    reboot.Stop();
}

void ContinueReadingTests(const std::string& dir) {
    using namespace note4::app;
    using note4::sdk::Button;
    using note4::sdk::InputAction;
    const note4::sdk::InputEvent back{Button::Ok, InputAction::LongPress};
    const note4::sdk::InputEvent ok{Button::Ok, InputAction::Click};
    Bytes text(std::string(12000, 'w'));
    Bytes epub(ReadFile(dir + "/long-hidden.epub"));
    TestLibrary library(text, epub);
    Store store;
    Bookmarks marks(store);
    assert(marks.Load() == Result::Ok);
    {
        ReaderController empty(library, marks, 1);
        assert(note4::sdk::IsOk(empty.Start(true)));
        assert(empty.scene() == ReaderScene::Library && empty.selected() == 1 && !library.opened);
    }
    Bookmark saved;
    saved.book_id = library.Get(0).id;
    saved.source_bytes = text.Size();
    saved.position.offset = 8000;
    saved.font = FontSize::Large;
    assert(marks.Save(saved) == Result::Ok);
    const auto writes = store.writes;
    {
        // Continue chooses the latest ID, independently of the old list index.
        Bookmarks loaded(store);
        ReaderController resumed(library, loaded, 1);
        assert(note4::sdk::IsOk(resumed.Start(true)));
        assert(resumed.scene() == ReaderScene::Reading && resumed.selected() == 0);
        assert(resumed.engine().page().start == saved.position && resumed.engine().page().font == saved.font);
        resumed.Presented(false);
        assert(store.writes == writes && *loaded.Latest() == saved);
        assert(resumed.Tick(1) == ReaderDecision::RenderQuality);
        resumed.Presented(true);
        assert(loaded.Latest()->position == saved.position && store.writes == writes + 1);
        assert(resumed.Handle(back) == ReaderDecision::RenderQuality);
        assert(resumed.scene() == ReaderScene::Library && !library.opened);
        assert(resumed.Handle(back) == ReaderDecision::Back);
    }
    {
        Bookmarks loaded(store);
        ReaderController manual(library, loaded, 1);
        assert(note4::sdk::IsOk(manual.Start()));
        assert(manual.scene() == ReaderScene::Library && manual.selected() == 1 && !library.opened);
    }

    for (unsigned scenario = 0; scenario < 7; ++scenario) {
        Store unavailable_store;
        Bookmarks unavailable_marks(unavailable_store);
        assert(unavailable_marks.Load() == Result::Ok);
        auto mark = saved;
        auto expected = ReaderNotice::RecentChanged;
        if (scenario == 0) {
            std::strcpy(mark.book_id.data(), "deleted.txt");
            expected = ReaderNotice::RecentUnavailable;
        }
        if (scenario == 1) --mark.source_bytes;
        if (scenario == 2) library.listed_size = ++mark.source_bytes;
        if (scenario == 3) {
            library.fail_open = true;
            expected = ReaderNotice::RecentUnavailable;
        }
        if (scenario == 4) mark.position.offset = text.Size() + 1;
        if (scenario == 5) {
            mark.book_id = library.Get(1).id;
            mark.source_bytes = epub.Size();
            mark.position.chapter = 100;
        }
        if (scenario == 6) {
            mark.book_id = library.Get(1).id;
            mark.source_bytes = epub.Size();
            library.remove_last_on_open = true;
            expected = ReaderNotice::RecentUnavailable;
        }
        assert(unavailable_marks.Save(mark) == Result::Ok);
        const auto persisted = unavailable_store.local;
        ReaderController recent(library, unavailable_marks);
        assert(note4::sdk::IsOk(recent.Start(true)));
        for (unsigned poll = 0; recent.busy() && poll < 10000; ++poll) recent.Tick(poll);
        assert(recent.scene() == ReaderScene::Library && recent.notice() == expected);
        assert(!library.opened && !recent.busy() && unavailable_store.local == persisted);
        if (scenario == 6) assert(recent.selected() == 0 && library.count() == 1);
        assert(recent.Handle(back) == ReaderDecision::Back);
        library.listed_size = 0;
        library.fail_open = false;
        library.remove_last_on_open = false;
        library.listed_count = 2;
    }

    {
        Store damaged;
        damaged.local = {99, 0, 0, 0};
        Bookmarks history(damaged);
        ReaderController reader(library, history);
        assert(note4::sdk::IsOk(reader.Start(true)));
        assert(reader.scene() == ReaderScene::Library && reader.notice() == ReaderNotice::HistoryUnavailable);
        assert(reader.Handle(ok) == ReaderDecision::RenderQuality);
        assert(reader.engine().has_page());
        reader.Presented(true);
        assert(reader.save_result() == Result::Invalid && damaged.local[0] == 99);
    }
    {
        library.refresh_result = Result::IoError;
        Bookmarks history(store);
        ReaderController reader(library, history);
        assert(note4::sdk::IsOk(reader.Start(true)));
        assert(reader.scene() == ReaderScene::Library && reader.result() == Result::IoError);
        assert(!reader.busy() && !library.opened);
        library.refresh_result = Result::Ok;
    }
    {
        Store pending_store;
        Bookmarks history(pending_store);
        assert(history.Load() == Result::Ok);
        saved.book_id = library.Get(1).id;
        saved.source_bytes = epub.Size();
        saved.position = {};
        assert(history.Save(saved) == Result::Ok);
        const auto persisted = pending_store.local;
        ReaderController reader(library, history);
        assert(note4::sdk::IsOk(reader.Start(true)));
        assert(reader.scene() == ReaderScene::Reading && reader.busy());
        assert(reader.Handle({Button::Down, InputAction::LongPress}) == ReaderDecision::Shutdown);
        assert(reader.Handle(back) == ReaderDecision::RenderQuality);
        assert(reader.scene() == ReaderScene::Library && !reader.busy() && !library.opened);
        assert(pending_store.local == persisted);
    }
}
void CjkLayoutTests() {
    auto line_glyphs = [](const Page& page, uint16_t row_y) {
        std::vector<Glyph> result;
        for (std::size_t i = 0; i < page.count; ++i)
            if (page.glyphs[i].y == row_y) result.push_back(page.glyphs[i]);
        return result;
    };

    // 1. Smart paragraph indentation: pure English has 0 indent; Chinese with leading U+3000
    // strips duplicate fullwidth spaces and keeps a single 2-em indent (32px at Small, 48px at Large).
    {
        std::string text = "Pure English paragraph without CJK characters.\n"
                           "\xe3\x80\x80\xe3\x80\x80中文段落测试。\n"
                           "Note4 是一款墨水屏阅读器。\n";
        Bytes source(text);
        Engine engine;
        assert(engine.Open(source, Format::Text) == Result::Ok);
        assert(engine.Seek({}, FontSize::Small) == Result::Pending && Finish(engine) == Result::Ok);
        const auto& page = engine.page();
        const auto rendered = Text(page);
        assert(rendered.find(U'\u3000') == std::u32string::npos);
        const auto row0 = line_glyphs(page, 0);
        const auto row1 = line_glyphs(page, 20);
        const auto row2 = line_glyphs(page, 40);
        assert(!row0.empty() && row0[0].codepoint == 'P' && row0[0].x == 0);
        assert(!row1.empty() && row1[0].codepoint == U'中' && row1[0].x == 32);
        assert(!row2.empty() && row2[0].codepoint == 'N' && row2[0].x == 32);

        // Resuming directly at '中' after U+3000 still recovers 2-em indent.
        const auto anchor = static_cast<uint32_t>(text.find("中文"));
        assert(engine.Seek({anchor, 0}, FontSize::Small) == Result::Pending && Finish(engine) == Result::Ok);
        assert(engine.page().glyphs[0].codepoint == U'中' && engine.page().glyphs[0].x == 32);
        assert(engine.Seek({anchor, 0}, FontSize::Large) == Result::Pending && Finish(engine) == Result::Ok);
        assert(engine.page().glyphs[0].codepoint == U'中' && engine.page().glyphs[0].x == 48);
    }

    // 2. Expanded kinsoku: U+2014 (em-dash), U+00B7 (middle dot), U+2026 (ellipsis),
    // and Japanese small kana (っ, ー) must not start a wrapped line.
    {
        // 22 fullwidth chars + 2em indent = 24 * 16 = 384px on line 1.
        // Putting 22 ideographs before each prohibited char forces a wrap right before it.
        const std::string prefix = "一二三四五六七八九十一二三四五六七八九十一二";
        const std::pair<const char*, uint32_t> cases[] = {
            {"——破折号测试", 0x2014},
            {"·中点测试", 0x00b7},
            {"……省略号测试", 0x2026},
            {"っ小假名测试", 0x3063},
            {"ー长音测试", 0x30fc},
        };
        for (const auto& [suffix, forbidden] : cases) {
            Bytes source(prefix + suffix);
            Engine engine;
            assert(engine.Open(source, Format::Text) == Result::Ok);
            assert(engine.Seek({}, FontSize::Small) == Result::Pending && Finish(engine) == Result::Ok);
            const auto& page = engine.page();
            Text(page);
            const auto row1 = line_glyphs(page, 20);
            assert(!row1.empty());
            assert(row1[0].codepoint != forbidden);
            // Paired em-dash must stay together on the same line.
            if (forbidden == 0x2014) {
                int dash_y = -1;
                int dashes = 0;
                for (std::size_t i = 0; i < page.count; ++i) {
                    if (page.glyphs[i].codepoint == 0x2014) {
                        if (dash_y < 0) dash_y = page.glyphs[i].y;
                        assert(page.glyphs[i].y == dash_y);
                        ++dashes;
                    }
                }
                assert(dashes == 2);
            }
        }
    }

    // 3. Consecutive fullwidth punctuation compression (moji-tsume) and CJK-Latin optical spacing.
    {
        Bytes source("《书名》，「引文」。\n使用Note4阅读。\n你好，Note4。\n");
        Engine engine;
        assert(engine.Open(source, Format::Text) == Result::Ok);
        for (auto font : {FontSize::Small, FontSize::Large}) {
            assert(engine.Seek({}, font) == Result::Pending && Finish(engine) == Result::Ok);
            const auto& page = engine.page();
            Text(page);
            const int em = FontHeight(font);
            const int opt = em / 5;
            bool checked_close_close = false, checked_close_open = false;
            bool checked_cjk_latin = false, checked_latin_cjk = false, checked_punct_latin = false;
            for (std::size_t i = 1; i < page.count; ++i) {
                if (page.glyphs[i].y != page.glyphs[i - 1].y) continue;
                const uint32_t left = page.glyphs[i - 1].codepoint;
                const uint32_t right = page.glyphs[i].codepoint;
                const int dx = page.glyphs[i].x - page.glyphs[i - 1].x;
                if (left == U'》' && right == U'，') {
                    assert(dx == em - em / 2);
                    checked_close_close = true;
                } else if (left == U'，' && right == U'「') {
                    assert(dx == em - em / 2);
                    checked_close_open = true;
                } else if (left == U'用' && right == 'N') {
                    assert(dx == GlyphWidth(left, font) + opt);
                    checked_cjk_latin = true;
                } else if (left == '4' && right == U'阅') {
                    assert(dx == GlyphWidth(left, font) + opt);
                    checked_latin_cjk = true;
                } else if (left == U'，' && right == 'N') {
                    assert(dx == GlyphWidth(left, font));
                    checked_punct_latin = true;
                }
            }
            assert(checked_close_close && checked_close_open &&
                   checked_cjk_latin && checked_latin_cjk && checked_punct_latin);
        }
    }

    // 4. Full-line justification on wrapped lines (both CJK and English), ragged-right on final line.
    {
        // CJK paragraph whose first line wraps early due to kinsoku, leaving slack to justify.
        Bytes cjk("一二三四五六七八九十一二三四五六七八九十一，二三四五。\n");
        Engine engine;
        assert(engine.Open(cjk, Format::Text) == Result::Ok);
        assert(engine.Seek({}, FontSize::Small) == Result::Pending && Finish(engine) == Result::Ok);
        const auto& page = engine.page();
        Text(page);
        const auto row0 = line_glyphs(page, 0);
        const auto row1 = line_glyphs(page, 20);
        assert(!row0.empty() && !row1.empty());
        const auto& last0 = row0.back();
        const auto& last1 = row1.back();
        assert(last0.x + GlyphWidth(last0.codepoint, page.font, last0.style) == Page::kWidth);
        assert(last1.x + GlyphWidth(last1.codepoint, page.font, last1.style) < Page::kWidth);

        // English paragraph: wrapped line justifies across spaces without splitting words.
        Bytes eng("The quick brown fox jumps over the lazy dog and keeps running down the road.\n");
        assert(engine.Open(eng, Format::Text) == Result::Ok);
        assert(engine.Seek({}, FontSize::Small) == Result::Pending && Finish(engine) == Result::Ok);
        const auto& epage = engine.page();
        Text(epage);
        const auto erow0 = line_glyphs(epage, 0);
        const auto erow1 = line_glyphs(epage, 20);
        assert(!erow0.empty() && !erow1.empty());
        assert(erow0[0].x == 0);
        assert(erow0.back().x + GlyphWidth(erow0.back().codepoint, epage.font) == Page::kWidth);
        assert(erow1.back().x + GlyphWidth(erow1.back().codepoint, epage.font) < Page::kWidth);
        // Letters inside words remain tightly adjacent.
        for (std::size_t i = 1; i < erow0.size(); ++i) {
            if (erow0[i - 1].codepoint != ' ' && erow0[i].codepoint != ' ')
                assert(erow0[i].x - erow0[i - 1].x == GlyphWidth(erow0[i - 1].codepoint, epage.font));
        }
    }
}

std::vector<uint8_t> BuildSyntheticN4fp() {
    auto push16 = [](std::vector<uint8_t>& out, uint16_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };
    auto push32 = [&](std::vector<uint8_t>& out, uint32_t v) {
        push16(out, static_cast<uint16_t>(v & 0xFFFF));
        push16(out, static_cast<uint16_t>((v >> 16) & 0xFFFF));
    };
    // Single 20px 2bpp Raw face with 2 glyphs: 'A' (0x41, advance 11) and '中' (0x4E2D, advance 20).
    // 2 ranges: [0x41, 1, glyph 0], [0x4E2D, 1, glyph 1].
    const uint32_t header_size = 32;
    const uint32_t face_size = 40;
    const uint32_t ranges_off = header_size + face_size;
    const uint32_t metrics_off = ranges_off + 2 * 12;
    const uint32_t bitmap_off = metrics_off + 2 * 12;

    // Glyph 0 ('A'): 8x12 2bpp -> stride 2 bytes/row -> 24 bytes
    std::vector<uint8_t> bmp0(24, 0xFF);
    // Glyph 1 ('中'): 16x16 2bpp -> stride 4 bytes/row -> 64 bytes (mix of ink=3 and ink=1)
    std::vector<uint8_t> bmp1(64, 0xD5);  // 0b11_01_01_01 per 4 pixels

    const uint32_t bitmap_size = static_cast<uint32_t>(bmp0.size() + bmp1.size());
    const uint32_t total_size = bitmap_off + bitmap_size;

    std::vector<uint8_t> buf;
    buf.reserve(total_size);
    // Header (32 bytes)
    buf.insert(buf.end(), {'N', '4', 'F', 'P'});
    push16(buf, kFontPackVersion);
    push16(buf, 0);
    push32(buf, total_size);
    push32(buf, 1);  // face_count
    push32(buf, 0);  // crc32 (filled later or opened with verify_crc32=false)
    buf.resize(header_size, 0);

    // Face 0 (40 bytes): 20px 2bpp Raw
    buf.push_back(20);  // pixel_size
    buf.push_back(2);   // bpp
    buf.push_back(0);   // Raw
    buf.push_back(0);   // flags
    buf.push_back(19);  // ascent
    buf.push_back(5);   // descent
    buf.push_back(24);  // line_height
    buf.push_back(0);   // chunk_glyphs
    push32(buf, 2);     // range_count
    push32(buf, 2);     // glyph_count
    push32(buf, ranges_off);
    push32(buf, metrics_off);
    push32(buf, bitmap_off);
    push32(buf, bitmap_size);
    push32(buf, 0);     // chunk_count
    push32(buf, 0);     // reserved

    // Ranges
    push32(buf, 0x41); push32(buf, 1); push32(buf, 0);
    push32(buf, 0x4E2D); push32(buf, 1); push32(buf, 1);

    // Metrics (12 bytes each)
    // Glyph 0 ('A')
    push32(buf, 0); push16(buf, static_cast<uint16_t>(bmp0.size()));
    buf.push_back(8); buf.push_back(12); buf.push_back(1); buf.push_back(4); buf.push_back(11); buf.push_back(0);
    // Glyph 1 ('中')
    push32(buf, static_cast<uint32_t>(bmp0.size())); push16(buf, static_cast<uint16_t>(bmp1.size()));
    buf.push_back(16); buf.push_back(16); buf.push_back(2); buf.push_back(2); buf.push_back(20); buf.push_back(0);

    // Bitmaps
    buf.insert(buf.end(), bmp0.begin(), bmp0.end());
    buf.insert(buf.end(), bmp1.begin(), bmp1.end());
    assert(buf.size() == total_size);
    return buf;
}

void MediumFontAndPackTests() {
    assert(FontHeight(FontSize::Small) == 16 && FontLeading(FontSize::Small) == 4);
    assert(FontHeight(FontSize::Medium) == 20 && FontLeading(FontSize::Medium) == 6);
    assert(FontHeight(FontSize::Large) == 24 && FontLeading(FontSize::Large) == 8);
    assert(static_cast<uint8_t>(FontSize::Small) == 0);
    assert(static_cast<uint8_t>(FontSize::Large) == 1);
    assert(static_cast<uint8_t>(FontSize::Medium) == 2);
    assert(NextFontSize(FontSize::Small) == FontSize::Medium);
    assert(NextFontSize(FontSize::Medium) == FontSize::Large);
    assert(NextFontSize(FontSize::Large) == FontSize::Small);

    // Bookmark wire backward compatibility: Small=0, Large=1, Medium=2, >=3 rejected.
    Bookmark mark{};
    std::strcpy(mark.book_id.data(), "compat.epub");
    mark.source_bytes = 4096;
    mark.position = {128, 1};
    mark.progress_per_mille = 500;
    for (auto font : {FontSize::Small, FontSize::Large, FontSize::Medium}) {
        mark.font = font;
        std::array<uint8_t, kBookmarkBytes> encoded{};
        std::size_t size = 0;
        assert(EncodeBookmark(mark, encoded.data(), encoded.size(), &size));
        assert(encoded[1] == static_cast<uint8_t>(font));
        Bookmark decoded{};
        assert(DecodeBookmark(encoded.data(), size, &decoded));
        assert(decoded == mark);
    }
    {
        mark.font = FontSize::Medium;
        std::array<uint8_t, kBookmarkBytes> encoded{};
        std::size_t size = 0;
        assert(EncodeBookmark(mark, encoded.data(), encoded.size(), &size));
        encoded[1] = 3;  // invalid future enum value
        Bookmark decoded{};
        assert(!DecodeBookmark(encoded.data(), size, &decoded));
    }

    // Medium (20px, leading +6px -> 26px line pitch) pagination & CJK indent (40px).
    std::string book;
    for (int i = 0; i < 40; ++i) book += "中文排版测试第二行继续展示效果。";
    Bytes source(book);
    Engine engine;
    assert(engine.Open(source, Format::Text) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending && Finish(engine) == Result::Ok);
    const std::size_t small_count = engine.page().count;
    assert(engine.SetFont(FontSize::Medium) == Result::Pending && Finish(engine) == Result::Ok);
    const std::size_t medium_count = engine.page().count;
    assert(engine.page().font == FontSize::Medium);
    assert(engine.page().glyphs[0].x == 40);  // 2 * 20px CJK indent
    int second_line_y = 0;
    for (std::size_t i = 1; i < engine.page().count; ++i) {
        if (engine.page().glyphs[i].y > 0) {
            second_line_y = engine.page().glyphs[i].y;
            break;
        }
    }
    assert(second_line_y == 26);  // 20px + 6px leading
    assert(engine.SetFont(FontSize::Large) == Result::Pending && Finish(engine) == Result::Ok);
    const std::size_t large_count = engine.page().count;
    assert(large_count < medium_count && medium_count < small_count);

    // Optional .n4fp runtime font pack provider & LRU cache integration.
    assert(ActiveFontPack() == nullptr && ActiveFontCache() == nullptr);
    const int unifont_a_20 = GlyphWidth('A', FontSize::Medium);
    assert(unifont_a_20 == 10);

    const auto raw_pack = BuildSyntheticN4fp();
    FontPack pack;
    assert(pack.Open(raw_pack.data(), raw_pack.size(), false));
    GlyphLruCache cache(32 * 1024);
    assert(cache.valid());

    SetFontPack(&pack, &cache);
    assert(ActiveFontPack() == &pack && ActiveFontCache() == &cache);
    assert(GlyphWidth('A', FontSize::Medium) == 11);      // native .n4fp advance
    assert(GlyphWidth(0x4E2D, FontSize::Medium) == 20);   // native .n4fp advance
    assert(GlyphWidth('B', FontSize::Medium) == 10);      // fallback to Unifont

    const auto face20 = pack.FindFace(20, 2);
    assert(face20.valid());
    const auto* g1 = cache.Get(face20, 0x4E2D);
    assert(g1 != nullptr && g1->bpp == 2 && g1->width == 16 && g1->height == 16);
    const auto* g2 = cache.Get(face20, 0x4E2D);
    assert(g2 == g1 && cache.stats().hits == 1 && cache.stats().misses == 1);

    SetFontPack(nullptr);
    assert(ActiveFontPack() == nullptr && ActiveFontCache() == nullptr);
    assert(GlyphWidth('A', FontSize::Medium) == unifont_a_20);
}
}  // namespace

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string dir = argv[1];
    RichDecoderTests();
    RichPaginationTests(dir);
    TextTests();
    CjkLayoutTests();
    MediumFontAndPackTests();
    const auto text = EpubTest(dir + "/stored.epub");
    assert(text == EpubTest(dir + "/deflated.epub"));
    assert(text == EpubTest(dir + "/descriptor.epub"));
    Bytes hidden(ReadFile(dir + "/long-hidden.epub"));
    Engine engine;
    assert(OpenReady(engine, hidden, Format::Epub) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    for (unsigned i = 0; i < 10; ++i) assert(engine.Poll(1000) == Result::Pending);
    engine.Cancel();
    assert(!engine.busy());
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    assert(Finish(engine) == Result::Ok && Text(engine.page()) == U"VISIBLE");
    Bytes empty(ReadFile(dir + "/empty-chapter.epub"));
    assert(OpenReady(engine, empty, Format::Epub) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    assert(Finish(engine) == Result::Ok && Text(engine.page()) == U"Visible chapter");
    Bytes truncated(ReadFile(dir + "/deflated.epub"));
    truncated.bytes.resize(truncated.bytes.size() - 1);
    assert(OpenReady(engine, truncated, Format::Epub) == Result::Invalid);
    Bytes metadata(ReadFile(dir + "/long-metadata.epub"));
    assert(engine.Open(metadata, Format::Epub) == Result::Pending);
    for (unsigned i = 0; i < 20; ++i) assert(engine.Poll(32) == Result::Pending);
    assert(!engine.has_page() && engine.chapters() == 0);
    engine.Cancel();
    assert(!engine.busy());
    assert(OpenReady(engine, metadata, Format::Epub) == Result::Ok);
    Bytes bad_crc(ReadFile(dir + "/bad-crc.epub"));
    assert(OpenReady(engine, bad_crc, Format::Epub) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    Result crc_result;
    do {
        crc_result = Finish(engine);
        if (crc_result != Result::Ok) break;
    } while (engine.Next() == Result::Pending);
    assert(crc_result == Result::Invalid && !engine.busy());
    Bytes huge_metadata(ReadFile(dir + "/huge-metadata.epub"));
    assert(OpenReady(engine, huge_metadata, Format::Epub) == Result::TooLarge);
    Bytes unsupported(ReadFile(dir + "/bzip2.epub"));
    assert(OpenReady(engine, unsupported, Format::Epub) == Result::Unsupported);
    Bytes encrypted(ReadFile(dir + "/encrypted.epub"));
    assert(OpenReady(engine, encrypted, Format::Epub) == Result::Unsupported);
    Bytes empty_blocks(ReadFile(dir + "/empty-blocks.epub"));
    assert(OpenReady(engine, empty_blocks, Format::Epub) == Result::Ok);
    assert(engine.Seek({}, FontSize::Small) == Result::Pending);
    const auto before_empty = empty_blocks.total_read;
    assert(engine.Poll() == Result::Pending && engine.busy());
    assert(empty_blocks.total_read - before_empty <= 1024);
    assert(Finish(engine) == Result::Ok && Text(engine.page()) == U"VISIBLE");
    char path[192];
    assert(detail::ResolvePath("OPS/package.opf", "text/../chapter%201.xhtml#id", path, sizeof(path)));
    assert(std::strcmp(path, "OPS/chapter 1.xhtml") == 0);
    assert(!detail::ResolvePath("OPS/package.opf", "../../outside", path, sizeof(path)));
    assert(!detail::ResolvePath("", "https://example.com/book", path, sizeof(path)));
    BookmarkTests();
    ControllerTests(dir);
    ContinueReadingTests(dir);
    TestReaderPlatform(argv[1]);
}
