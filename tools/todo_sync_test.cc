#include "note4_todo_sync.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace note4::companion;

namespace {

void SetItem(TodoSnapshot& snapshot, std::size_t index, const char* text,
             bool completed, uint8_t priority) {
    auto& item = snapshot.items[index];
    item.text.fill('\0');
    const std::size_t len = std::strlen(text);
    assert(len < item.text.size());
    std::memcpy(item.text.data(), text, len);
    item.completed = completed;
    item.priority = priority;
}

void TestWireFormatExactBytes() {
    static_assert(kTodoSyncKey == 0x0103);
    static_assert(kMaxTodoItems == 8);
    static_assert(kMaxTodoItemTextBytes == 36);
    static_assert(kMaxTodoPayloadBytes == 256);

    TodoSnapshot input;
    input.has_more_items = true;
    input.updated_at = 0x6789ABCDU;
    input.expires_at = 0x6789C000U;
    input.item_count = 2;
    SetItem(input, 0, "Buy milk", false, 2);
    SetItem(input, 1, "买咖啡", true, 3);

    std::array<uint8_t, kMaxTodoPayloadBytes> wire{};
    std::size_t wire_size = 0;
    assert(EncodeTodoSnapshot(input, wire.data(), wire.size(), &wire_size));

    // Header: 11 B + item0 (2 + 8 = 10 B) + item1 (2 + 9 = 11 B) = 32 B.
    assert(wire_size == 32);
    assert(wire[0] == 1);      // version
    assert(wire[1] == 0x01);   // flags: has_more_items
    // updated_at LE
    assert(wire[2] == 0xCD && wire[3] == 0xAB && wire[4] == 0x89 && wire[5] == 0x67);
    // expires_at LE
    assert(wire[6] == 0x00 && wire[7] == 0xC0 && wire[8] == 0x89 && wire[9] == 0x67);
    assert(wire[10] == 2);     // item_count

    // Item 0: completed=0, priority=2 -> (2 << 1) = 0x04, len=8
    assert(wire[11] == 0x04);
    assert(wire[12] == 8);
    assert(std::memcmp(wire.data() + 13, "Buy milk", 8) == 0);

    // Item 1: completed=1, priority=3 -> 1 | (3 << 1) = 0x07, len=9 (3 CJK chars)
    assert(wire[21] == 0x07);
    assert(wire[22] == 9);
    assert(std::memcmp(wire.data() + 23, "买咖啡", 9) == 0);

    TodoSnapshot decoded;
    assert(DecodeTodoSnapshot(wire.data(), wire_size, &decoded));
    assert(decoded.has_more_items == true);
    assert(decoded.updated_at == 0x6789ABCDU);
    assert(decoded.expires_at == 0x6789C000U);
    assert(decoded.item_count == 2);
    assert(!decoded.items[0].completed && decoded.items[0].priority == 2);
    assert(std::strcmp(decoded.items[0].text.data(), "Buy milk") == 0);
    assert(decoded.items[1].completed && decoded.items[1].priority == 3);
    assert(std::strcmp(decoded.items[1].text.data(), "买咖啡") == 0);
}

void TestEmptyAndUnicodeRoundTrip() {
    // Empty list (0 items, no expiry) -> exact 11-byte payload.
    TodoSnapshot empty;
    empty.updated_at = 1770000000U;
    empty.expires_at = 0;
    empty.item_count = 0;
    std::array<uint8_t, kMaxTodoPayloadBytes> wire{};
    std::size_t wire_size = 0;
    assert(EncodeTodoSnapshot(empty, wire.data(), wire.size(), &wire_size));
    assert(wire_size == 11);
    TodoSnapshot decoded;
    assert(DecodeTodoSnapshot(wire.data(), wire_size, &decoded));
    assert(decoded.item_count == 0 && !decoded.has_more_items);
    assert(decoded.updated_at == 1770000000U && decoded.expires_at == 0);

    // Mix of 1-byte ASCII, 2-byte Latin, 3-byte CJK, 4-byte emoji.
    TodoSnapshot multi;
    multi.updated_at = 1770000000U;
    multi.expires_at = 0;
    multi.item_count = 4;
    SetItem(multi, 0, "ASCII task 01", false, 0);
    SetItem(multi, 1, "Café résumé", true, 1);
    SetItem(multi, 2, "整理书桌并给电纸书充电", false, 2);  // 11 CJK chars = 33 bytes
    SetItem(multi, 3, "Walk dog 🐕", false, 3);
    assert(EncodeTodoSnapshot(multi, wire.data(), wire.size(), &wire_size));
    assert(wire_size <= kMaxTodoPayloadBytes);
    assert(DecodeTodoSnapshot(wire.data(), wire_size, &decoded));
    assert(decoded.item_count == 4);
    for (std::size_t i = 0; i < 4; ++i) {
        assert(decoded.items[i].completed == multi.items[i].completed);
        assert(decoded.items[i].priority == multi.items[i].priority);
        assert(std::strcmp(decoded.items[i].text.data(), multi.items[i].text.data()) == 0);
    }
}

void TestRejectInvalidInputs() {
    std::array<uint8_t, 300> wire{};
    std::size_t wire_size = 0;
    TodoSnapshot decoded;

    // Null pointers / tiny buffers.
    TodoSnapshot valid;
    valid.updated_at = 1770000000U;
    valid.item_count = 1;
    SetItem(valid, 0, "Task", false, 0);
    assert(!EncodeTodoSnapshot(valid, nullptr, 256, &wire_size));
    assert(!EncodeTodoSnapshot(valid, wire.data(), 256, nullptr));
    assert(!EncodeTodoSnapshot(valid, wire.data(), 10, &wire_size));
    assert(!EncodeTodoSnapshot(valid, wire.data(), 16, &wire_size));  // needs 11+2+4=17
    assert(EncodeTodoSnapshot(valid, wire.data(), 17, &wire_size) && wire_size == 17);
    assert(!DecodeTodoSnapshot(nullptr, 17, &decoded));
    assert(!DecodeTodoSnapshot(wire.data(), 17, nullptr));
    assert(!DecodeTodoSnapshot(wire.data(), 10, &decoded));

    // Trailing garbage byte.
    wire[17] = 0x00;
    assert(!DecodeTodoSnapshot(wire.data(), 18, &decoded));

    // Truncated payload.
    assert(!DecodeTodoSnapshot(wire.data(), 16, &decoded));

    // Bad version.
    auto bad = wire;
    bad[0] = 2;
    assert(!DecodeTodoSnapshot(bad.data(), 17, &decoded));

    // Unknown header flags.
    bad = wire;
    bad[1] = 0x02;
    assert(!DecodeTodoSnapshot(bad.data(), 17, &decoded));

    // item_count > 8.
    bad = wire;
    bad[10] = 9;
    assert(!DecodeTodoSnapshot(bad.data(), 17, &decoded));

    // Unknown item_flags bits.
    bad = wire;
    bad[11] = 0x08;
    assert(!DecodeTodoSnapshot(bad.data(), 17, &decoded));

    // text_len == 0 or > 36.
    bad = wire;
    bad[12] = 0;
    assert(!DecodeTodoSnapshot(bad.data(), 13, &decoded));
    bad = wire;
    bad[12] = 37;
    assert(!DecodeTodoSnapshot(bad.data(), 50, &decoded));

    // expires_at <= updated_at when non-zero.
    TodoSnapshot bad_expiry = valid;
    bad_expiry.expires_at = bad_expiry.updated_at;
    assert(!EncodeTodoSnapshot(bad_expiry, wire.data(), 256, &wire_size));
    bad_expiry.expires_at = bad_expiry.updated_at - 1;
    assert(!EncodeTodoSnapshot(bad_expiry, wire.data(), 256, &wire_size));

    // Control characters (< 32 and 127) rejected on both encode and decode.
    for (const uint8_t ctrl : {uint8_t(0x01), uint8_t('\t'), uint8_t('\n'), uint8_t('\r'), uint8_t(0x1f), uint8_t(0x7f)}) {
        TodoSnapshot ctrl_snap = valid;
        ctrl_snap.items[0].text[1] = static_cast<char>(ctrl);
        assert(!EncodeTodoSnapshot(ctrl_snap, wire.data(), 256, &wire_size));

        bad = wire;
        bad[14] = ctrl;
        assert(!DecodeTodoSnapshot(bad.data(), 17, &decoded));
    }

    // Invalid UTF-8 sequences rejected on both encode and decode.
    const std::array<std::pair<const uint8_t*, std::size_t>, 6> bad_utf8 = {{
        {reinterpret_cast<const uint8_t*>("\x80"), 1},               // lone continuation
        {reinterpret_cast<const uint8_t*>("\xc0\xaf"), 2},           // overlong '/'
        {reinterpret_cast<const uint8_t*>("\xe0\x80\xaf"), 3},       // overlong 3-byte
        {reinterpret_cast<const uint8_t*>("\xed\xa0\x80"), 3},       // UTF-16 surrogate U+D800
        {reinterpret_cast<const uint8_t*>("\xf4\x90\x80\x80"), 4},   // > U+10FFFF
        {reinterpret_cast<const uint8_t*>("\xe4\xb8"), 2},           // truncated CJK
    }};
    for (const auto& [bytes, len] : bad_utf8) {
        TodoSnapshot utf8_snap;
        utf8_snap.updated_at = 1770000000U;
        utf8_snap.item_count = 1;
        std::memcpy(utf8_snap.items[0].text.data(), bytes, len);
        utf8_snap.items[0].text[len] = '\0';
        assert(!EncodeTodoSnapshot(utf8_snap, wire.data(), 256, &wire_size));

        std::array<uint8_t, 32> raw{};
        raw[0] = 1;
        raw[2] = 0x01;  // updated_at = 1
        raw[10] = 1;
        raw[11] = 0;
        raw[12] = static_cast<uint8_t>(len);
        std::memcpy(raw.data() + 13, bytes, len);
        assert(!DecodeTodoSnapshot(raw.data(), 13 + len, &decoded));
    }

    // > 256 byte payload rejected even when item_count <= 8 and each item <= 36 bytes.
    // 8 items * (2 + 36) + 11 = 315 bytes > 256.
    TodoSnapshot oversized;
    oversized.updated_at = 1770000000U;
    oversized.item_count = 8;
    for (std::size_t i = 0; i < 8; ++i) {
        SetItem(oversized, i, "123456789012345678901234567890123456", false, 0);
    }
    assert(!EncodeTodoSnapshot(oversized, wire.data(), wire.size(), &wire_size));
    assert(!DecodeTodoSnapshot(wire.data(), 257, &decoded));

    // Exact 256-byte boundary succeeds: 11 + 7*(2+33) = 256 bytes!
    TodoSnapshot exact_max;
    exact_max.updated_at = 1770000000U;
    exact_max.item_count = 7;
    for (std::size_t i = 0; i < 7; ++i) {
        SetItem(exact_max, i, "123456789012345678901234567890123", false, 1);  // 33 B
    }
    assert(EncodeTodoSnapshot(exact_max, wire.data(), kMaxTodoPayloadBytes, &wire_size));
    assert(wire_size == kMaxTodoPayloadBytes);
    assert(DecodeTodoSnapshot(wire.data(), wire_size, &decoded));
    assert(decoded.item_count == 7);
}

void TestFreshness() {
    TodoSnapshot uninit;
    assert(!uninit.Fresh(1770000000LL));

    // No expiry (expires_at == 0).
    TodoSnapshot persistent;
    persistent.updated_at = 1770000000U;
    persistent.expires_at = 0;
    assert(!persistent.Fresh(1770000000LL - 301));
    assert(persistent.Fresh(1770000000LL - 300));
    assert(persistent.Fresh(1770000000LL));
    assert(persistent.Fresh(1770000000LL + 86400LL * 365));

    // Expiring snapshot.
    TodoSnapshot expiring;
    expiring.updated_at = 1770000000U;
    expiring.expires_at = 1770003600U;
    assert(!expiring.Fresh(1770000000LL - 301));
    assert(expiring.Fresh(1770000000LL - 300));
    assert(expiring.Fresh(1770003599LL));
    assert(!expiring.Fresh(1770003600LL));
}

}  // namespace

int main() {
    TestWireFormatExactBytes();
    TestEmptyAndUnicodeRoundTrip();
    TestRejectInvalidInputs();
    TestFreshness();
    std::puts("PASS: todo sync codec wire format, UTF-8 bounds, and freshness tests.");
    return 0;
}
