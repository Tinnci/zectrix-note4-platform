#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "note4_companion_protocol.h"
#include "note4_hub_auth.h"
#include "note4_ima_adpcm.h"
#include "note4_status_pill_sync.h"

namespace {

std::string ToHex(const uint8_t* data, std::size_t size) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0fU]);
        out.push_back(kHex[data[i] & 0x0fU]);
    }
    return out;
}

void TestSha256Vectors() {
    using note4::companion::Sha256;
    using note4::companion::Sha256Digest;

    std::array<uint8_t, 32> digest{};
    Sha256Digest(nullptr, 0, digest.data());
    assert(ToHex(digest.data(), digest.size()) ==
           "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    const char* abc = "abc";
    Sha256Digest(reinterpret_cast<const uint8_t*>(abc), 3, digest.data());
    assert(ToHex(digest.data(), digest.size()) ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    const char* block_edge =
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    Sha256Digest(reinterpret_cast<const uint8_t*>(block_edge),
                 std::strlen(block_edge), digest.data());
    assert(ToHex(digest.data(), digest.size()) ==
           "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // Streaming updates across arbitrary chunk boundaries must match one-shot.
    Sha256 streaming;
    const auto* ptr = reinterpret_cast<const uint8_t*>(block_edge);
    streaming.Update(ptr, 7);
    streaming.Update(ptr + 7, 19);
    streaming.Update(ptr + 26, std::strlen(block_edge) - 26);
    std::array<uint8_t, 32> stream_digest{};
    streaming.Finalize(stream_digest.data());
    assert(stream_digest == digest);
}

void TestRfc4231HmacVectors() {
    using note4::companion::HmacSha256;

    std::array<uint8_t, 32> mac{};

    // RFC 4231 Test Case 1
    std::array<uint8_t, 20> key1{};
    key1.fill(0x0b);
    const char* data1 = "Hi There";
    HmacSha256(key1.data(), key1.size(),
               reinterpret_cast<const uint8_t*>(data1), std::strlen(data1),
               mac.data());
    assert(ToHex(mac.data(), mac.size()) ==
           "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");

    // RFC 4231 Test Case 2
    const char* key2 = "Jefe";
    const char* data2 = "what do ya want for nothing?";
    HmacSha256(reinterpret_cast<const uint8_t*>(key2), std::strlen(key2),
               reinterpret_cast<const uint8_t*>(data2), std::strlen(data2),
               mac.data());
    assert(ToHex(mac.data(), mac.size()) ==
           "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");

    // RFC 4231 Test Case 6 (key longer than 64-byte block size)
    std::array<uint8_t, 131> key6{};
    key6.fill(0xaa);
    const char* data6 =
        "Test Using Larger Than Block-Size Key - Hash Key First";
    HmacSha256(key6.data(), key6.size(),
               reinterpret_cast<const uint8_t*>(data6), std::strlen(data6),
               mac.data());
    assert(ToHex(mac.data(), mac.size()) ==
           "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

void TestN4HabHmacVectorAndRejection() {
    using namespace note4::companion;

    // Cross-language golden vector shared with n4hab-ha:
    //   hub_psk      = 00 01 .. 1f
    //   mac          = 44:B1:76:AF:F2:42 (canonical big-endian)
    //   boot_nonce   = 0x11223344
    //   companion_id = a0 a1 .. af
    //   unix_ms      = 1797165668000
    std::array<uint8_t, kHubPskSize> hub_psk{};
    for (std::size_t i = 0; i < hub_psk.size(); ++i) {
        hub_psk[i] = static_cast<uint8_t>(i);
    }
    const std::array<uint8_t, 6> nimble_mac_le{0x42, 0xF2, 0xAF, 0x76, 0xB1, 0x44};
    std::array<uint8_t, 6> canonical_mac_be{};
    ReverseMacBytes(nimble_mac_le.data(), canonical_mac_be.data());
    const std::array<uint8_t, 6> expected_mac_be{0x44, 0xB1, 0x76, 0xAF, 0xF2, 0x42};
    assert(canonical_mac_be == expected_mac_be);

    // In-place reversal must also work cleanly.
    std::array<uint8_t, 6> inplace = nimble_mac_le;
    ReverseMacBytes(inplace.data(), inplace.data());
    assert(inplace == expected_mac_be);

    constexpr uint32_t kBootNonce = 0x11223344U;
    std::array<uint8_t, 16> companion_id{};
    for (std::size_t i = 0; i < companion_id.size(); ++i) {
        companion_id[i] = static_cast<uint8_t>(0xA0U + i);
    }
    constexpr int64_t kUnixMs = 1797165668000LL;

    std::array<uint8_t, kHubHmacMessageSize> message{};
    assert(BuildHubHmacMessage(canonical_mac_be.data(), kBootNonce,
                               companion_id.data(), kUnixMs, message.data()));
    assert(std::memcmp(message.data(), "N4HAB1", 6) == 0);
    assert(std::memcmp(message.data() + 6, expected_mac_be.data(), 6) == 0);
    assert(message[12] == 0x44 && message[13] == 0x33 &&
           message[14] == 0x22 && message[15] == 0x11);
    assert(std::memcmp(message.data() + 16, companion_id.data(), 16) == 0);
    // 1797165668000 == 0x000001a26f6bd6a0 -> LE: a0 d6 6b 6f a2 01 00 00
    const std::array<uint8_t, 8> expected_ts_le{
        0xa0, 0xd6, 0x6b, 0x6f, 0xa2, 0x01, 0x00, 0x00};
    assert(std::memcmp(message.data() + 32, expected_ts_le.data(), 8) == 0);
    assert(ToHex(message.data(), message.size()) ==
           "4e344841423144b176aff24244332211a0a1a2a3a4a5a6a7a8a9aaabacadaeaf"
           "a0d66b6fa2010000");

    std::array<uint8_t, kHubHmacTagSize> tag{};
    assert(ComputeHubHmac(hub_psk.data(), canonical_mac_be.data(), kBootNonce,
                          companion_id.data(), kUnixMs, tag.data()));
    assert(ToHex(tag.data(), tag.size()) ==
           "02828d3da5154b984f61f028554a971d219f6bd80c7503cc986f05653a8a75d6");
    assert(VerifyHubHmac(hub_psk.data(), canonical_mac_be.data(), kBootNonce,
                         companion_id.data(), kUnixMs, tag.data()));

    // Print exact vector for cross-verification against Python n4hab-ha.
    std::printf("N4HAB_VECTOR_M=%s\n", ToHex(message.data(), message.size()).c_str());
    std::printf("N4HAB_VECTOR_TAG=%s\n", ToHex(tag.data(), tag.size()).c_str());

    // TLV value encoding/decoding (36 bytes = nonce LE + 32B tag).
    std::array<uint8_t, kHelloHubHmacValueSize> tlv_val{};
    std::size_t tlv_size = 0;
    assert(EncodeHelloHubHmacValue(kBootNonce, tag.data(), tlv_val.data(),
                                   tlv_val.size(), &tlv_size) == ProtocolStatus::kOk);
    assert(tlv_size == 36);
    assert(tlv_val[0] == 0x44 && tlv_val[1] == 0x33 &&
           tlv_val[2] == 0x22 && tlv_val[3] == 0x11);
    std::printf("N4HAB_VECTOR_TLV=%s\n", ToHex(tlv_val.data(), tlv_val.size()).c_str());

    uint32_t decoded_nonce = 0;
    std::array<uint8_t, kHubHmacTagSize> decoded_tag{};
    assert(DecodeHelloHubHmacValue(tlv_val.data(), tlv_size, &decoded_nonce,
                                   decoded_tag.data()) == ProtocolStatus::kOk);
    assert(decoded_nonce == kBootNonce && decoded_tag == tag);
    assert(DecodeHelloHubHmacValue(tlv_val.data(), 35, &decoded_nonce,
                                   decoded_tag.data()) == ProtocolStatus::kMalformedTlv);

    // Reject wrong nonce, zero nonce, tampered timestamp, wrong MAC order, wrong key, tampered tag.
    assert(!VerifyHubHmac(hub_psk.data(), canonical_mac_be.data(), kBootNonce + 1,
                          companion_id.data(), kUnixMs, tag.data()));
    assert(!VerifyHubHmac(hub_psk.data(), canonical_mac_be.data(), 0,
                          companion_id.data(), kUnixMs, tag.data()));
    assert(!VerifyHubHmac(hub_psk.data(), canonical_mac_be.data(), kBootNonce,
                          companion_id.data(), kUnixMs + 1, tag.data()));
    assert(!VerifyHubHmac(hub_psk.data(), nimble_mac_le.data(), kBootNonce,
                          companion_id.data(), kUnixMs, tag.data()));

    auto wrong_psk = hub_psk;
    wrong_psk[31] ^= 0x01;
    assert(!VerifyHubHmac(wrong_psk.data(), canonical_mac_be.data(), kBootNonce,
                          companion_id.data(), kUnixMs, tag.data()));
    std::array<uint8_t, kHubPskSize> zero_psk{};
    assert(!ComputeHubHmac(zero_psk.data(), canonical_mac_be.data(), kBootNonce,
                           companion_id.data(), kUnixMs, tag.data()));

    auto wrong_cid = companion_id;
    wrong_cid[0] ^= 0x80;
    assert(!VerifyHubHmac(hub_psk.data(), canonical_mac_be.data(), kBootNonce,
                          wrong_cid.data(), kUnixMs, tag.data()));
    std::array<uint8_t, 16> zero_cid{};
    assert(!ComputeHubHmac(hub_psk.data(), canonical_mac_be.data(), kBootNonce,
                           zero_cid.data(), kUnixMs, tag.data()));

    auto bad_tag = tag;
    bad_tag[15] ^= 0x01;
    assert(!VerifyHubHmac(hub_psk.data(), canonical_mac_be.data(), kBootNonce,
                          companion_id.data(), kUnixMs, bad_tag.data()));
}

void TestHexPskParsingAndSecureZero() {
    using namespace note4::companion;

    const char* valid_hex =
        "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    std::array<uint8_t, kHubPskSize> parsed{};
    assert(ParseHexHubPsk(valid_hex, parsed.data()));
    for (std::size_t i = 0; i < parsed.size(); ++i) {
        assert(parsed[i] == static_cast<uint8_t>(i));
    }

    const char* upper_hex =
        "000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F";
    std::array<uint8_t, kHubPskSize> parsed_upper{};
    assert(ParseHexHubPsk(upper_hex, parsed_upper.data()));
    assert(parsed_upper == parsed);

    SecureZero(parsed.data(), parsed.size());
    assert(IsAllZeroKey(parsed.data(), parsed.size()));

    // Invalid lengths, non-hex, all-zero must all fail and leave buffer zeroed.
    const std::string all_zero(64, '0');
    const std::string too_short(62, 'a');
    const std::string too_long(66, 'a');
    std::string bad_char(64, 'f');
    bad_char[63] = 'g';
    for (const char* bad : {all_zero.c_str(), too_short.c_str(),
                            too_long.c_str(), bad_char.c_str(), "", "-"}) {
        parsed.fill(0x5a);
        assert(!ParseHexHubPsk(bad, parsed.data()));
        assert(IsAllZeroKey(parsed.data(), parsed.size()));
    }
}

void TestBeaconCodec() {
    using namespace note4::companion;

    static_assert(kHelloHubHmacType == 6);
    static_assert(kHubPskSize == 32);
    static_assert(kHubHmacTagSize == 32);
    static_assert(kHelloHubHmacValueSize == 36);
    static_assert(kN4HabBeaconServiceUuid == 0xFC4E);
    static_assert(kN4HabBeaconSize == 10);

    N4HabBeacon input{};
    input.version = 1;
    input.status_flags = kBeaconFlagClockInvalid | kBeaconFlagExternalPower |
                         kBeaconFlagHubPskProvisioned;
    input.battery_pct = 87;
    input.todo_rev_lo = 0x2a;
    input.weather_rev_lo = 0x7f;
    input.reserved = 0x99;  // encoder always forces reserved byte to 0
    input.boot_nonce = 0x11223344U;

    std::array<uint8_t, kN4HabBeaconSize> raw{};
    assert(EncodeN4HabBeacon(input, raw.data()));
    const std::array<uint8_t, 10> expected{
        0x01, 0x16, 87, 0x2a, 0x7f, 0x00, 0x44, 0x33, 0x22, 0x11};
    assert(raw == expected);

    std::array<uint8_t, kN4HabBeaconServiceDataSize> svc_data{};
    assert(EncodeN4HabBeaconServiceData(input, svc_data.data()));
    assert(svc_data[0] == 0x4E && svc_data[1] == 0xFC);
    assert(std::memcmp(svc_data.data() + 2, expected.data(), 10) == 0);

    N4HabBeacon decoded{};
    assert(DecodeN4HabBeacon(raw.data(), raw.size(), &decoded));
    assert(decoded.version == 1);
    assert(decoded.status_flags == 0x16);
    assert(decoded.battery_pct == 87);
    assert(decoded.todo_rev_lo == 0x2a);
    assert(decoded.weather_rev_lo == 0x7f);
    assert(decoded.reserved == 0);
    assert(decoded.boot_nonce == 0x11223344U);

    // Battery > 100 encodes as 255 (unknown).
    N4HabBeacon unknown_batt = input;
    unknown_batt.battery_pct = 200;
    assert(EncodeN4HabBeacon(unknown_batt, raw.data()));
    assert(raw[2] == 255);

    // Reject wrong sizes and unsupported versions.
    assert(!DecodeN4HabBeacon(raw.data(), 9, &decoded));
    assert(!DecodeN4HabBeacon(raw.data(), 11, &decoded));
    raw[0] = 2;
    assert(!DecodeN4HabBeacon(raw.data(), raw.size(), &decoded));
    raw[0] = 0;
    assert(!DecodeN4HabBeacon(raw.data(), raw.size(), &decoded));
    N4HabBeacon bad_ver = input;
    bad_ver.version = 2;
    assert(!EncodeN4HabBeacon(bad_ver, raw.data()));

    // N4-HAB v2 18-byte Primary-ADV beacon golden vector (matches Python test_note4_ble.py).
    N4HabBeacon v2{};
    v2.version = kN4HabBeaconVersionV2;
    v2.status_flags = kBeaconFlagExternalPower | kBeaconFlagHubPskProvisioned |
                      kBeaconFlagCharging | kBeaconFlagButtonSync;  // 0xb4
    v2.battery_pct = 94;
    v2.todo_rev_lo = 3;
    v2.weather_rev_lo = 8;
    v2.reserved = 2;  // alert_rev_lo
    v2.boot_nonce = 0x11223344U;
    v2.battery_mv = 4116;  // 0x1014
    v2.panel_temp_deci_c = 235;  // 23.5 C = 0x00eb
    v2.epd_refresh_cnt_lo = 17;
    v2.wake_cnt_lo = 9;
    v2.ui_state_flags = 1 | kBeaconStateFlagAudioMuted | kBeaconStateFlagTimerActive;  // 0x19
    v2.pill_rev_lo = 4;

    std::array<uint8_t, kN4HabBeaconV2Size> raw_v2{};
    assert(EncodeN4HabBeaconV2(v2, raw_v2.data()));
    const std::string v2_hex = ToHex(raw_v2.data(), raw_v2.size());
    assert(v2_hex == "02b45e030802443322111410eb0011091904");
    N4HabBeacon decoded_v2{};
    assert(DecodeN4HabBeacon(raw_v2.data(), raw_v2.size(), &decoded_v2));
    assert(decoded_v2.version == 2);
    assert(decoded_v2.status_flags == 0xb4);
    assert(decoded_v2.battery_pct == 94);
    assert(decoded_v2.battery_mv == 4116);
    assert(decoded_v2.panel_temp_deci_c == 235);
    assert(decoded_v2.epd_refresh_cnt_lo == 17);
    assert(decoded_v2.wake_cnt_lo == 9);
    assert(decoded_v2.ui_state_flags == 0x19);
    assert(decoded_v2.pill_rev_lo == 4);
    assert(decoded_v2.boot_nonce == 0x11223344U);

    // 36-byte HelloAckTelemetry TLV (type = 7) golden vector.
    HelloAckTelemetry tel{};
    tel.last_wake_reason = 3;
    tel.battery_mv = 4116;
    tel.panel_temp_deci_c = 230;
    tel.battery_pct = 97;
    tel.power_flags = kTelemetryFlagExternal | kTelemetryFlagChargeFull;
    tel.wake_count = 42;
    tel.active_ms_total = 123456;
    tel.ble_conn_ms_total = 4567;
    tel.epd_energy_mj_total = 890;
    tel.epd_full_count = 4;
    tel.epd_partial_count = 19;
    tel.audio_pa_ms_total = 1500;
    tel.free_heap_kb = 210;
    tel.ble_mtu = 256;
    std::array<uint8_t, kHelloAckTelemetryValueSize> tel_buf{};
    assert(EncodeHelloAckTelemetry(tel, tel_buf.data()));
    HelloAckTelemetry tel_dec{};
    assert(DecodeHelloAckTelemetry(tel_buf.data(), tel_buf.size(), &tel_dec));
    assert(tel_dec.battery_mv == 4116 && tel_dec.panel_temp_deci_c == 230);
    assert(tel_dec.wake_count == 42 && tel_dec.active_ms_total == 123456);
    assert(tel_dec.epd_full_count == 4 && tel_dec.epd_partial_count == 19);
    assert(tel_dec.audio_pa_ms_total == 1500 && tel_dec.ble_mtu == 256);

    // 0x0105 StatusPillSnapshot golden vector (UTF-8 + countdown timer).
    StatusPillSnapshot pill{};
    pill.inverted = true;
    pill.has_timer = true;
    pill.chime_on_expire = true;
    pill.icon_id = 2;
    pill.updated_at = 1797170000U;
    pill.expires_at = 1797173600U;
    pill.timer_end_unix = 1797170720U;
    pill.timer_total_seconds = 720U;
    std::snprintf(pill.text.data(), pill.text.size(), "%s", "洗衣机");
    std::array<uint8_t, kMaxStatusPillPayloadBytes> pill_buf{};
    std::size_t pill_len = 0;
    assert(EncodeStatusPillSnapshot(pill, pill_buf.data(), pill_buf.size(), &pill_len));
    assert(pill_len == 29);
    StatusPillSnapshot pill_dec{};
    assert(DecodeStatusPillSnapshot(pill_buf.data(), pill_len, &pill_dec));
    assert(pill_dec.inverted && pill_dec.has_timer && pill_dec.chime_on_expire);
    assert(pill_dec.icon_id == 2 && pill_dec.timer_total_seconds == 720U);
    assert(pill_dec.TimerRemainingSeconds(1797170120) == 600U);
    assert(std::strcmp(pill_dec.text.data(), "洗衣机") == 0);

    // IMA-ADPCM 8kHz -> 16kHz decoder sanity & determinism check.
    const std::array<uint8_t, 6> adpcm{0x00, 0x00, 0x00, 0x00, 0x74, 0x9b};
    ImaAdpcmState adpcm_state{};
    assert(InitImaAdpcmState(adpcm.data(), adpcm.size(), &adpcm_state));
    int16_t prev = 0;
    std::array<int16_t, 8> pcm_out{};
    const std::size_t n = DecodeImaAdpcmChunk8kTo16k(
        adpcm.data() + 4, 2, adpcm_state, prev, pcm_out.data(), pcm_out.size());
    assert(n == 8);
    assert(pcm_out[1] > 0 && pcm_out[3] > pcm_out[1]);
}

}  // namespace

int main() {
    TestSha256Vectors();
    TestRfc4231HmacVectors();
    TestN4HabHmacVectorAndRejection();
    TestHexPskParsingAndSecureZero();
    TestBeaconCodec();
    return 0;
}
