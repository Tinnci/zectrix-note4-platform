#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace note4::companion {

constexpr uint16_t kTodoSyncKey = 0x0103;
constexpr uint8_t kTodoWireVersion = 1;
constexpr std::size_t kMaxTodoItems = 8;
constexpr std::size_t kMaxTodoItemTextBytes = 36;
constexpr std::size_t kMaxTodoPayloadBytes = 256;
constexpr std::size_t kTodoHeaderBytes = 11;

constexpr uint8_t kTodoFlagHasMoreItems = 0x01;
constexpr uint8_t kTodoItemFlagCompleted = 0x01;
constexpr uint8_t kTodoItemFlagPriorityShift = 1;
constexpr uint8_t kTodoItemFlagPriorityMask = 0x06;

struct TodoItem {
    std::array<char, kMaxTodoItemTextBytes + 1> text{};
    bool completed = false;
    uint8_t priority = 0;  // 0..3
};

struct TodoSnapshot {
    std::array<TodoItem, kMaxTodoItems> items{};
    uint8_t item_count = 0;
    bool has_more_items = false;
    uint32_t updated_at = 0;
    uint32_t expires_at = 0;  // 0 = no expiry

    bool Fresh(int64_t now) const {
        if (updated_at == 0) return false;
        if (now < static_cast<int64_t>(updated_at) - 300) return false;
        if (expires_at != 0 && now >= static_cast<int64_t>(expires_at)) return false;
        return true;
    }
};

namespace detail {

inline bool IsValidTodoUtf8(const uint8_t* data, std::size_t size) {
    if (!data || size == 0 || size > kMaxTodoItemTextBytes) return false;
    // Labels are bounded UTF-8 text, never control sequences or malformed codepoints.
    for (std::size_t i = 0; i < size; ++i) {
        const uint8_t c = data[i];
        if (c < 32 || c == 127) return false;
        if (c < 128) continue;
        const unsigned extra = c >= 0xc2 && c <= 0xdf ? 1 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : 0;
        if (!extra || extra >= size - i) return false;
        uint32_t cp = c & (extra == 1 ? 31U : extra == 2 ? 15U : 7U);
        for (unsigned n = 0; n < extra; ++n) {
            if ((data[++i] & 0xc0U) != 0x80U) return false;
            cp = (cp << 6) | (data[i] & 63U);
        }
        if (cp < (extra == 1 ? 0x80U : extra == 2 ? 0x800U : 0x10000U) ||
            cp > 0x10ffffU || (cp >= 0xd800U && cp <= 0xdfffU)) {
            return false;
        }
    }
    return true;
}

inline uint32_t ReadTodoU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void WriteTodoU32Le(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value & 0xffU);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xffU);
    p[2] = static_cast<uint8_t>((value >> 16) & 0xffU);
    p[3] = static_cast<uint8_t>((value >> 24) & 0xffU);
}

}  // namespace detail

inline bool EncodeTodoSnapshot(const TodoSnapshot& input, uint8_t* output,
                               std::size_t capacity, std::size_t* out_size) {
    if (!output || !out_size || capacity < kTodoHeaderBytes) return false;
    if (input.item_count > kMaxTodoItems) return false;
    if (input.expires_at != 0 && input.expires_at <= input.updated_at) return false;

    const std::size_t limit = capacity < kMaxTodoPayloadBytes ? capacity : kMaxTodoPayloadBytes;
    std::size_t offset = kTodoHeaderBytes;
    for (std::size_t i = 0; i < input.item_count; ++i) {
        const auto& item = input.items[i];
        if (item.priority > 3) return false;
        std::size_t text_len = 0;
        while (text_len < item.text.size() && item.text[text_len] != '\0') ++text_len;
        if (text_len == 0 || text_len > kMaxTodoItemTextBytes) return false;
        const auto* bytes = reinterpret_cast<const uint8_t*>(item.text.data());
        if (!detail::IsValidTodoUtf8(bytes, text_len)) return false;
        if (offset + 2 + text_len > limit) return false;
        output[offset++] = static_cast<uint8_t>((item.completed ? kTodoItemFlagCompleted : 0U) |
                                                ((item.priority & 0x03U) << kTodoItemFlagPriorityShift));
        output[offset++] = static_cast<uint8_t>(text_len);
        std::memcpy(output + offset, bytes, text_len);
        offset += text_len;
    }

    output[0] = kTodoWireVersion;
    output[1] = input.has_more_items ? kTodoFlagHasMoreItems : 0U;
    detail::WriteTodoU32Le(output + 2, input.updated_at);
    detail::WriteTodoU32Le(output + 6, input.expires_at);
    output[10] = input.item_count;
    *out_size = offset;
    return true;
}

inline bool DecodeTodoSnapshot(const uint8_t* data, std::size_t size, TodoSnapshot* output) {
    if (!data || !output || size < kTodoHeaderBytes || size > kMaxTodoPayloadBytes) return false;
    if (data[0] != kTodoWireVersion) return false;
    if ((data[1] & static_cast<uint8_t>(~kTodoFlagHasMoreItems)) != 0) return false;
    const uint8_t count = data[10];
    if (count > kMaxTodoItems) return false;

    TodoSnapshot value;
    value.has_more_items = (data[1] & kTodoFlagHasMoreItems) != 0;
    value.updated_at = detail::ReadTodoU32Le(data + 2);
    value.expires_at = detail::ReadTodoU32Le(data + 6);
    value.item_count = count;
    if (value.expires_at != 0 && value.expires_at <= value.updated_at) return false;

    std::size_t offset = kTodoHeaderBytes;
    for (std::size_t i = 0; i < count; ++i) {
        if (offset + 2 > size) return false;
        const uint8_t item_flags = data[offset++];
        const uint8_t text_len = data[offset++];
        if ((item_flags & static_cast<uint8_t>(~(kTodoItemFlagCompleted | kTodoItemFlagPriorityMask))) != 0) {
            return false;
        }
        if (text_len == 0 || text_len > kMaxTodoItemTextBytes || offset + text_len > size) return false;
        if (!detail::IsValidTodoUtf8(data + offset, text_len)) return false;

        auto& item = value.items[i];
        item.completed = (item_flags & kTodoItemFlagCompleted) != 0;
        item.priority = static_cast<uint8_t>((item_flags & kTodoItemFlagPriorityMask) >> kTodoItemFlagPriorityShift);
        std::memcpy(item.text.data(), data + offset, text_len);
        item.text[text_len] = '\0';
        offset += text_len;
    }

    if (offset != size) return false;
    *output = value;
    return true;
}

}  // namespace note4::companion
