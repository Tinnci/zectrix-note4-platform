#include "note4_alert_sync.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace note4::companion;

namespace {

void SetAlertText(AlertSnapshot& snap, const char* title, const char* body) {
    snap.title.fill('\0');
    snap.body.fill('\0');
    const std::size_t title_len = std::strlen(title);
    const std::size_t body_len = std::strlen(body);
    assert(title_len < snap.title.size());
    assert(body_len < snap.body.size());
    if (title_len > 0) std::memcpy(snap.title.data(), title, title_len);
    if (body_len > 0) std::memcpy(snap.body.data(), body, body_len);
}

void TestNormativeStormVector() {
    static_assert(kAlertSyncKey == 0x0104);
    static_assert(kMaxAlertTitleBytes == 36);
    static_assert(kMaxAlertBodyBytes == 72);
    static_assert(kMaxAlertPayloadBytes == 122);
    static_assert(kAlertFlagAutoFocus == 0x01);

    AlertSnapshot input;
    input.severity = kAlertSeverityStorm;  // 3
    input.wmo_code = 95;
    input.auto_focus = true;
    input.issued_at = 1797169200U;
    input.expires_at = 1797176400U;
    SetAlertText(input, "雷阵雨提醒 · 静安 11°C", "出门请带伞\n睡前请关好门窗");

    std::array<uint8_t, kMaxAlertPayloadBytes> wire{};
    std::size_t wire_size = 0;
    assert(EncodeAlertSnapshot(input, wire.data(), wire.size(), &wire_size));

    const std::size_t expected_title_len = std::strlen("雷阵雨提醒 · 静安 11°C");
    const std::size_t expected_body_len = std::strlen("出门请带伞\n睡前请关好门窗");
    assert(expected_title_len == 31);
    assert(expected_body_len == 37);
    assert(wire_size == 14 + expected_title_len + expected_body_len);
    assert(wire_size == 82);

    assert(wire[0] == 1);     // version
    assert(wire[1] == 3);     // severity = storm
    assert(wire[2] == 95);    // wmo_code = 95 (0x5f)
    assert(wire[3] == 0x01);  // flags = auto_focus
    // issued_at = 1797169200 = 0x6B1EA030 -> LE: 30 A0 1E 6B
    assert(wire[4] == 0x30 && wire[5] == 0xA0 && wire[6] == 0x1E && wire[7] == 0x6B);
    // expires_at = 1797176400 = 0x6B1EBC50 -> LE: 50 BC 1E 6B
    assert(wire[8] == 0x50 && wire[9] == 0xBC && wire[10] == 0x1E && wire[11] == 0x6B);
    assert(wire[12] == expected_title_len);
    assert(wire[13] == expected_body_len);
    assert(std::memcmp(wire.data() + 14, input.title.data(), expected_title_len) == 0);
    assert(std::memcmp(wire.data() + 14 + expected_title_len, input.body.data(), expected_body_len) == 0);

    std::printf("NORMATIVE_0x0104_HEX(%zuB): ", wire_size);
    for (std::size_t i = 0; i < wire_size; ++i) {
        std::printf("%02x", wire[i]);
    }
    std::printf("\n");

    AlertSnapshot decoded;
    assert(DecodeAlertSnapshot(wire.data(), wire_size, &decoded));
    assert(decoded.severity == 3);
    assert(decoded.wmo_code == 95);
    assert(decoded.auto_focus == true);
    assert(decoded.issued_at == 1797169200U);
    assert(decoded.expires_at == 1797176400U);
    assert(std::strcmp(decoded.title.data(), "雷阵雨提醒 · 静安 11°C") == 0);
    assert(std::strcmp(decoded.body.data(), "出门请带伞\n睡前请关好门窗") == 0);
}

void TestClearAndBoundaryPayloads() {
    std::array<uint8_t, kMaxAlertPayloadBytes> wire{};
    std::size_t wire_size = 0;
    AlertSnapshot decoded;

    // Clear alert: severity=0, empty title & body, no expiry -> exact 14-byte header.
    AlertSnapshot clear;
    clear.severity = kAlertSeverityNone;
    clear.wmo_code = 0;
    clear.auto_focus = false;
    clear.issued_at = 1797176400U;
    clear.expires_at = 0;
    assert(EncodeAlertSnapshot(clear, wire.data(), wire.size(), &wire_size));
    assert(wire_size == 14);
    assert(DecodeAlertSnapshot(wire.data(), wire_size, &decoded));
    assert(decoded.severity == 0 && decoded.wmo_code == 0 && !decoded.auto_focus);
    assert(decoded.title[0] == '\0' && decoded.body[0] == '\0');
    assert(!decoded.Active(1797176400LL));
    assert(!decoded.ShouldAutoFocus(1797176400LL));

    // Exact maximum payload size: 14 + 36 + 72 = 122 bytes.
    AlertSnapshot full;
    full.severity = kAlertSeverityAdvisory;
    full.wmo_code = 65;
    full.auto_focus = true;
    full.issued_at = 1797169200U;
    full.expires_at = 0;
    SetAlertText(full,
                 "123456789012345678901234567890123456",
                 "12345678901234567890123456789012345\n123456789012345678901234567890123456");
    assert(std::strlen(full.title.data()) == 36);
    assert(std::strlen(full.body.data()) == 72);
    assert(EncodeAlertSnapshot(full, wire.data(), wire.size(), &wire_size));
    assert(wire_size == kMaxAlertPayloadBytes);
    assert(DecodeAlertSnapshot(wire.data(), wire_size, &decoded));
    assert(std::strcmp(decoded.title.data(), full.title.data()) == 0);
    assert(std::strcmp(decoded.body.data(), full.body.data()) == 0);

    // Every valid WMO code round-trips.
    constexpr uint8_t valid_codes[] = {
        0, 1, 2, 3, 45, 48, 51, 53, 55, 56, 57, 61, 63, 65,
        66, 67, 71, 73, 75, 77, 80, 81, 82, 85, 86, 95, 96, 99,
    };
    for (const uint8_t code : valid_codes) {
        AlertSnapshot s = clear;
        s.severity = kAlertSeverityInfo;
        s.wmo_code = code;
        assert(EncodeAlertSnapshot(s, wire.data(), wire.size(), &wire_size));
        assert(DecodeAlertSnapshot(wire.data(), wire_size, &decoded));
        assert(decoded.wmo_code == code);
    }
}

void TestRejectInvalidInputs() {
    std::array<uint8_t, 160> wire{};
    std::size_t wire_size = 0;
    AlertSnapshot decoded;

    AlertSnapshot valid;
    valid.severity = kAlertSeverityAdvisory;
    valid.wmo_code = 61;
    valid.auto_focus = true;
    valid.issued_at = 1797169200U;
    valid.expires_at = 1797176400U;
    SetAlertText(valid, "Rain", "Take umbrella\nClose windows");

    // Null args & insufficient buffer capacity.
    assert(!EncodeAlertSnapshot(valid, nullptr, wire.size(), &wire_size));
    assert(!EncodeAlertSnapshot(valid, wire.data(), wire.size(), nullptr));
    assert(!EncodeAlertSnapshot(valid, wire.data(), 13, &wire_size));
    const std::size_t needed = 14 + 4 + 27;
    assert(!EncodeAlertSnapshot(valid, wire.data(), needed - 1, &wire_size));
    assert(EncodeAlertSnapshot(valid, wire.data(), needed, &wire_size) && wire_size == needed);
    assert(!DecodeAlertSnapshot(nullptr, needed, &decoded));
    assert(!DecodeAlertSnapshot(wire.data(), needed, nullptr));
    assert(!DecodeAlertSnapshot(wire.data(), 13, &decoded));
    assert(!DecodeAlertSnapshot(wire.data(), needed - 1, &decoded));

    // Trailing garbage byte.
    wire[needed] = 0x00;
    assert(!DecodeAlertSnapshot(wire.data(), needed + 1, &decoded));

    // Bad version.
    auto bad = wire;
    bad[0] = 2;
    assert(!DecodeAlertSnapshot(bad.data(), needed, &decoded));

    // Invalid severity (> 3).
    AlertSnapshot bad_sev = valid;
    bad_sev.severity = 4;
    assert(!EncodeAlertSnapshot(bad_sev, wire.data(), wire.size(), &wire_size));
    bad = wire;
    bad[1] = 4;
    assert(!DecodeAlertSnapshot(bad.data(), needed, &decoded));

    // Invalid WMO code.
    for (const uint8_t code : {uint8_t(4), uint8_t(44), uint8_t(50), uint8_t(94), uint8_t(97), uint8_t(255)}) {
        AlertSnapshot bad_wmo = valid;
        bad_wmo.wmo_code = code;
        assert(!EncodeAlertSnapshot(bad_wmo, wire.data(), wire.size(), &wire_size));
        bad = wire;
        bad[2] = code;
        assert(!DecodeAlertSnapshot(bad.data(), needed, &decoded));
    }

    // Reserved flag bits non-zero.
    for (const uint8_t flag : {uint8_t(0x02), uint8_t(0x04), uint8_t(0x80), uint8_t(0xff)}) {
        bad = wire;
        bad[3] = flag;
        assert(!DecodeAlertSnapshot(bad.data(), needed, &decoded));
    }

    // expires_at <= issued_at when non-zero.
    AlertSnapshot bad_exp = valid;
    bad_exp.expires_at = bad_exp.issued_at;
    assert(!EncodeAlertSnapshot(bad_exp, wire.data(), wire.size(), &wire_size));
    bad_exp.expires_at = bad_exp.issued_at - 1;
    assert(!EncodeAlertSnapshot(bad_exp, wire.data(), wire.size(), &wire_size));
    bad = wire;
    bad[8] = bad[4]; bad[9] = bad[5]; bad[10] = bad[6]; bad[11] = bad[7];
    assert(!DecodeAlertSnapshot(bad.data(), needed, &decoded));

    // Title rejects ALL control chars including '\n'.
    for (const uint8_t ctrl : {uint8_t(0x01), uint8_t('\t'), uint8_t('\n'), uint8_t('\r'), uint8_t(0x1f), uint8_t(0x7f)}) {
        AlertSnapshot s = valid;
        s.title[1] = static_cast<char>(ctrl);
        assert(!EncodeAlertSnapshot(s, wire.data(), wire.size(), &wire_size));
        bad = wire;
        bad[14 + 1] = ctrl;
        assert(!DecodeAlertSnapshot(bad.data(), needed, &decoded));
    }

    // Body allows '\n' (0x0A), rejects all other control chars (<32 or 127).
    for (const uint8_t ctrl : {uint8_t(0x01), uint8_t('\t'), uint8_t('\r'), uint8_t(0x1f), uint8_t(0x7f)}) {
        AlertSnapshot s = valid;
        s.body[1] = static_cast<char>(ctrl);
        assert(!EncodeAlertSnapshot(s, wire.data(), wire.size(), &wire_size));
        bad = wire;
        bad[14 + 4 + 1] = ctrl;
        assert(!DecodeAlertSnapshot(bad.data(), needed, &decoded));
    }

    // Unterminated title/body arrays rejected on encode.
    AlertSnapshot unterminated = valid;
    unterminated.title.fill('A');
    assert(!EncodeAlertSnapshot(unterminated, wire.data(), wire.size(), &wire_size));
    unterminated = valid;
    unterminated.body.fill('B');
    assert(!EncodeAlertSnapshot(unterminated, wire.data(), wire.size(), &wire_size));

    // Over-length header fields rejected on decode.
    bad = wire;
    bad[12] = 37;
    assert(!DecodeAlertSnapshot(bad.data(), 14 + 37 + 27, &decoded));
    bad = wire;
    bad[13] = 73;
    assert(!DecodeAlertSnapshot(bad.data(), 14 + 4 + 73, &decoded));

    // Invalid UTF-8 sequences rejected in both title and body.
    const std::array<std::pair<const uint8_t*, std::size_t>, 6> bad_utf8 = {{
        {reinterpret_cast<const uint8_t*>("\x80"), 1},
        {reinterpret_cast<const uint8_t*>("\xc0\xaf"), 2},
        {reinterpret_cast<const uint8_t*>("\xe0\x80\xaf"), 3},
        {reinterpret_cast<const uint8_t*>("\xed\xa0\x80"), 3},
        {reinterpret_cast<const uint8_t*>("\xf4\x90\x80\x80"), 4},
        {reinterpret_cast<const uint8_t*>("\xe4\xb8"), 2},
    }};
    for (const auto& [bytes, len] : bad_utf8) {
        AlertSnapshot bad_title = valid;
        bad_title.title.fill('\0');
        std::memcpy(bad_title.title.data(), bytes, len);
        assert(!EncodeAlertSnapshot(bad_title, wire.data(), wire.size(), &wire_size));

        AlertSnapshot bad_body = valid;
        bad_body.body.fill('\0');
        std::memcpy(bad_body.body.data(), bytes, len);
        assert(!EncodeAlertSnapshot(bad_body, wire.data(), wire.size(), &wire_size));

        std::array<uint8_t, 32> raw{};
        raw[0] = 1;
        raw[1] = 2;
        raw[2] = 61;
        raw[4] = 1;
        raw[12] = static_cast<uint8_t>(len);
        raw[13] = 0;
        std::memcpy(raw.data() + 14, bytes, len);
        assert(!DecodeAlertSnapshot(raw.data(), 14 + len, &decoded));

        raw[12] = 0;
        raw[13] = static_cast<uint8_t>(len);
        std::memcpy(raw.data() + 14, bytes, len);
        assert(!DecodeAlertSnapshot(raw.data(), 14 + len, &decoded));
    }
}

void TestActiveAndAutoFocus() {
    AlertSnapshot uninit;
    assert(!uninit.Active(1797169200LL));
    assert(!uninit.ShouldAutoFocus(1797169200LL));

    AlertSnapshot storm;
    storm.severity = kAlertSeverityStorm;
    storm.wmo_code = 95;
    storm.auto_focus = true;
    storm.issued_at = 1797169200U;
    storm.expires_at = 1797176400U;

    assert(!storm.Active(1797169200LL - 301));
    assert(storm.Active(1797169200LL - 300));
    assert(storm.ShouldAutoFocus(1797169200LL));
    assert(storm.ShouldAutoFocus(1797176399LL));
    assert(!storm.Active(1797176400LL));
    assert(!storm.ShouldAutoFocus(1797176400LL));

    // auto_focus = false: active, but does not auto-focus.
    storm.auto_focus = false;
    assert(storm.Active(1797169200LL));
    assert(!storm.ShouldAutoFocus(1797169200LL));

    // severity = 0: never active or auto-focus even if flag set.
    storm.auto_focus = true;
    storm.severity = kAlertSeverityNone;
    assert(!storm.Active(1797169200LL));
    assert(!storm.ShouldAutoFocus(1797169200LL));

    // No expiry (expires_at == 0): stays active indefinitely after issued_at - 300.
    AlertSnapshot persistent;
    persistent.severity = kAlertSeverityInfo;
    persistent.wmo_code = 3;
    persistent.auto_focus = true;
    persistent.issued_at = 1797169200U;
    persistent.expires_at = 0;
    assert(persistent.Active(1797169200LL + 86400LL * 365));
    assert(persistent.ShouldAutoFocus(1797169200LL + 86400LL * 365));
}

}  // namespace

int main() {
    TestNormativeStormVector();
    TestClearAndBoundaryPayloads();
    TestRejectInvalidInputs();
    TestActiveAndAutoFocus();
    std::puts("PASS: alert sync 0x0104 codec wire format, UTF-8 multiline bounds, and auto-focus tests.");
    return 0;
}
