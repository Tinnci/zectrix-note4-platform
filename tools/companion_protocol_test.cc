#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

#include "note4_companion_protocol.h"
#include "note4_clock_sync.h"

using note4::companion::DecodeCompanionIdentityValue;
using note4::companion::DecodeEnrollmentProofValue;
using note4::companion::DecodeFrame;
using note4::companion::DecodeHelloAckStatusValue;
using note4::companion::EncodeCompanionIdentityValue;
using note4::companion::EncodeEnrollmentProofValue;
using note4::companion::EncodeHelloAckStatusValue;
using note4::companion::ControlMessage;
using note4::companion::EncodeFragment;
using note4::companion::EncodeFrame;
using note4::companion::FragmentCount;
using note4::companion::FragmentReassembler;
using note4::companion::FrameHeader;
using note4::companion::FrameView;
using note4::companion::MessageClass;
using note4::companion::ProtocolStatus;
using note4::companion::TlvField;
using note4::companion::TlvReader;
using note4::companion::TlvWriter;

namespace {

void TestClockHint() {
    using namespace note4::companion;
    const ClockSample source{1709179200123, -19800};
    const std::array<uint8_t, 12> expected{0x7b, 0xe2, 0x04, 0xf3, 0x8d, 0x01, 0, 0, 0xa8, 0xb2, 0xff, 0xff};
    std::array<uint8_t, kClockSampleValueSize> encoded{};
    std::size_t size = 0;
    assert(EncodeClockSampleValue(source, encoded.data(), encoded.size(), &size) == ProtocolStatus::kOk);
    assert(size == expected.size() && encoded == expected);
    ClockSample decoded;
    assert(DecodeClockSampleValue(encoded.data(), encoded.size(), &decoded) == ProtocolStatus::kOk);
    assert(decoded.unix_milliseconds == source.unix_milliseconds && decoded.utc_offset_seconds == -19800);
    for (std::size_t truncated = 0; truncated < encoded.size(); ++truncated)
        assert(DecodeClockSampleValue(encoded.data(), truncated, &decoded) != ProtocolStatus::kOk);
    encoded[7] = 0x80;
    assert(DecodeClockSampleValue(encoded.data(), encoded.size(), &decoded) != ProtocolStatus::kOk);
    encoded = expected;
    encoded[8] = 0xff; encoded[9] = 0x7f; encoded[10] = 1; encoded[11] = 0;
    assert(DecodeClockSampleValue(encoded.data(), encoded.size(), &decoded) != ProtocolStatus::kOk);
    assert(EncodeClockSampleValue({-1, 0}, encoded.data(), encoded.size(), &size) != ProtocolStatus::kOk);
    assert(EncodeClockSampleValue({0, 50401}, encoded.data(), encoded.size(), &size) != ProtocolStatus::kOk);

    // Existing peers can skip the optional hint without changing Hello v1.
    std::array<uint8_t, 16> tlv{};
    TlvWriter writer(tlv.data(), tlv.size());
    assert(writer.Add(kHelloClockSampleType, expected.data(), expected.size()) == ProtocolStatus::kOk);
    TlvReader reader(tlv.data(), writer.Size());
    TlvField field;
    bool present = false;
    assert(reader.Next(&field, &present) == ProtocolStatus::kOk && present);
    assert(field.type == kHelloClockSampleType && !field.required);

    ClockMailbox mailbox;
    ClockSample sample{-1, 0};
    assert(!mailbox.Take(7, 0, &sample));
    mailbox.Offer(source, 7, 1000);
    assert(!mailbox.Take(0, 2000, &sample));  // No current authorization.
    assert(sample.unix_milliseconds == -1);
    mailbox.Offer(source, 7, 1000);
    assert(!mailbox.Take(8, 2000, &sample));  // Replaced session.
    mailbox.Offer(source, 7, 1000);
    assert(!mailbox.Take(7, 31001, &sample));
    mailbox.Offer(source, 7, 1000);
    assert(!mailbox.Take(7, 999, &sample));
    mailbox.Offer(source, 7, 1000);
    mailbox.Clear();
    assert(!mailbox.Take(7, 1500, &sample));
    mailbox.Offer(source, 7, 1000);
    assert(mailbox.Take(7, 31000, &sample));
    assert(sample.unix_milliseconds == source.unix_milliseconds + 30000 && sample.utc_offset_seconds == -19800);
    assert(!mailbox.Take(7, 31000, &sample));
    mailbox.Offer({INT64_MAX, 0}, 7, 1000);
    assert(!mailbox.Take(7, 1001, &sample));
    mailbox.Offer(source, 7, UINT32_MAX - 1000ULL);
    assert(mailbox.Take(7, UINT32_MAX + 1000ULL, &sample));
    assert(sample.unix_milliseconds == source.unix_milliseconds + 2000);
}

std::vector<uint8_t> MakeFrame() {
    std::array<uint8_t, 32> payload{};
    TlvWriter writer(payload.data(), payload.size());
    assert(writer.AddUInt32(0x8001, 0x12345678) == ProtocolStatus::kOk);
    const uint8_t text[] = {'o', 'k'};
    assert(writer.Add(2, text, sizeof(text)) == ProtocolStatus::kOk);

    FrameHeader header{};
    header.message_class = MessageClass::kCommand;
    header.flags = note4::companion::kAckRequested |
                   note4::companion::kRetriable;
    header.message_type = 0x0102;
    header.request_id = 0x11223344;
    header.sequence = 0x55667788;
    std::vector<uint8_t> frame(note4::companion::kMaximumFrameSize);
    std::size_t frame_size = 0;
    assert(EncodeFrame(header, payload.data(), writer.Size(), frame.data(),
                       frame.size(), &frame_size) == ProtocolStatus::kOk);
    frame.resize(frame_size);
    return frame;
}

void TestCrcAndFrame() {
    const uint8_t crc_input[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    assert(note4::companion::Crc32(crc_input, sizeof(crc_input)) ==
           0xcbf43926U);

    const auto frame = MakeFrame();
    const uint8_t golden[] = {
        0x5a, 0x43, 0x01, 0x00, 0x02, 0x05, 0x02, 0x01,
        0x44, 0x33, 0x22, 0x11, 0x88, 0x77, 0x66, 0x55,
        0x0e, 0x00, 0x00, 0x00, 0x5f, 0xae, 0xbb, 0x01,
        0x01, 0x80, 0x04, 0x00, 0x78, 0x56, 0x34, 0x12,
        0x02, 0x00, 0x02, 0x00, 0x6f, 0x6b,
    };
    assert(frame.size() == sizeof(golden));
    assert(std::memcmp(frame.data(), golden, sizeof(golden)) == 0);
    FrameView view{};
    assert(DecodeFrame(frame.data(), frame.size(), 1, 0, &view) ==
           ProtocolStatus::kOk);
    assert(view.header.message_class == MessageClass::kCommand);
    assert(view.header.message_type == 0x0102);
    assert(view.header.request_id == 0x11223344);
    assert(view.header.sequence == 0x55667788);
    assert(view.payload_size == 14);

    TlvReader reader(view.payload, view.payload_size);
    TlvField field{};
    bool present = false;
    assert(reader.Next(&field, &present) == ProtocolStatus::kOk && present);
    assert(field.required && field.type == 1 && field.value_size == 4);
    assert(reader.Next(&field, &present) == ProtocolStatus::kOk && present);
    assert(!field.required && field.type == 2 && field.value_size == 2);
    assert(reader.Next(&field, &present) == ProtocolStatus::kOk && !present);

    for (std::size_t index = 0; index < frame.size(); ++index) {
        auto corrupt = frame;
        corrupt[index] ^= 0x01;
        const auto status = DecodeFrame(corrupt.data(), corrupt.size(), 1, 0,
                                        &view);
        assert(status != ProtocolStatus::kOk);
    }

    assert(DecodeFrame(frame.data(), frame.size() - 1, 1, 0, &view) ==
           ProtocolStatus::kTruncated);
    std::vector<uint8_t> extra = frame;
    extra.push_back(0);
    assert(DecodeFrame(extra.data(), extra.size(), 1, 0, &view) ==
           ProtocolStatus::kOversized);
    assert(DecodeFrame(frame.data(), frame.size(), 2, 0, &view) ==
           ProtocolStatus::kUnsupportedVersion);
}

void TestBoundsAndTlvErrors() {
    std::array<uint8_t, 8> output{};
    TlvWriter writer(output.data(), output.size());
    const uint8_t value[5]{};
    assert(writer.Add(1, value, sizeof(value)) ==
           ProtocolStatus::kBufferTooSmall);

    const uint8_t truncated[] = {1, 0, 4, 0, 1, 2};
    TlvReader reader(truncated, sizeof(truncated));
    TlvField field{};
    bool present = false;
    assert(reader.Next(&field, &present) == ProtocolStatus::kMalformedTlv);

    std::array<uint8_t, note4::companion::kMaximumPayloadSize + 1> payload{};
    std::array<uint8_t, note4::companion::kMaximumFrameSize + 1> frame{};
    std::size_t size = 0;
    assert(EncodeFrame({}, payload.data(), payload.size(), frame.data(),
                       frame.size(), &size) == ProtocolStatus::kOversized);
}

void TestEnrollmentProof() {
    uint8_t token[16];
    uint8_t companion_id[16];
    for (std::size_t i = 0; i < sizeof(token); ++i) token[i] = static_cast<uint8_t>(i + 1);
    for (std::size_t i = 0; i < sizeof(companion_id); ++i) {
        companion_id[i] = static_cast<uint8_t>(0xa0 + i);
    }
    std::array<uint8_t, 36> value{};
    std::size_t value_size = 0;
    assert(EncodeEnrollmentProofValue(0x89abcdef, token, companion_id,
                                      value.data(), value.size(),
                                      &value_size) == ProtocolStatus::kOk);
    assert(value_size == 36);
    assert(value[0] == 0xef && value[1] == 0xcd && value[2] == 0xab &&
           value[3] == 0x89);
    assert(value[4] == 1 && value[19] == 16);
    assert(value[20] == 0xa0 && value[35] == 0xaf);

    uint32_t generation = 0;
    uint8_t decoded_token[16]{};
    uint8_t decoded_companion_id[16]{};
    assert(DecodeEnrollmentProofValue(value.data(), value_size, &generation,
                                      decoded_token,
                                      decoded_companion_id) ==
           ProtocolStatus::kOk);
    assert(generation == 0x89abcdef);
    assert(std::memcmp(token, decoded_token, sizeof(token)) == 0);
    assert(std::memcmp(companion_id, decoded_companion_id,
                       sizeof(companion_id)) == 0);
    assert(DecodeEnrollmentProofValue(value.data(), 35, &generation,
                                      decoded_token,
                                      decoded_companion_id) ==
           ProtocolStatus::kMalformedTlv);
    assert(EncodeEnrollmentProofValue(1, token, companion_id, value.data(),
                                      35, &value_size) ==
           ProtocolStatus::kBufferTooSmall);
}

void TestCompanionIdentityAndHelloAckStatus() {
    uint8_t companion_id[16];
    for (std::size_t i = 0; i < sizeof(companion_id); ++i) {
        companion_id[i] = static_cast<uint8_t>(0x10 + i);
    }
    std::array<uint8_t, 16> identity{};
    std::size_t identity_size = 0;
    assert(EncodeCompanionIdentityValue(companion_id, identity.data(),
                                        identity.size(), &identity_size) ==
           ProtocolStatus::kOk);
    assert(identity_size == 16);
    uint8_t decoded_identity[16]{};
    assert(DecodeCompanionIdentityValue(identity.data(), identity_size,
                                        decoded_identity) ==
           ProtocolStatus::kOk);
    assert(std::memcmp(companion_id, decoded_identity, sizeof(companion_id)) == 0);
    assert(DecodeCompanionIdentityValue(identity.data(), 15,
                                        decoded_identity) ==
           ProtocolStatus::kMalformedTlv);

    std::array<uint8_t, 4> status{};
    std::size_t status_size = 0;
    assert(EncodeHelloAckStatusValue(
               note4::companion::kHelloAckStatusOk,
               note4::companion::kHelloAckPeerAuthorizedFlag, 0,
               status.data(), status.size(), &status_size) ==
           ProtocolStatus::kOk);
    assert(status_size == 4);
    assert(status[0] == 0 && status[1] == 1 && status[2] == 0 &&
           status[3] == 0);
    uint8_t decoded_status = 0;
    uint8_t decoded_flags = 0;
    uint16_t decoded_reason = 0;
    assert(DecodeHelloAckStatusValue(status.data(), status_size,
                                     &decoded_status, &decoded_flags,
                                     &decoded_reason) == ProtocolStatus::kOk);
    assert(decoded_status == 0 && decoded_flags == 1 && decoded_reason == 0);
    assert(DecodeHelloAckStatusValue(status.data(), 3, &decoded_status,
                                     &decoded_flags, &decoded_reason) ==
           ProtocolStatus::kMalformedTlv);

    std::array<uint8_t, note4::companion::kHubHmacTagSize> tag{};
    for (std::size_t i = 0; i < tag.size(); ++i) tag[i] = static_cast<uint8_t>(i + 0x20);
    std::array<uint8_t, note4::companion::kHelloHubHmacValueSize> hmac_value{};
    std::size_t hmac_size = 0;
    assert(note4::companion::EncodeHelloHubHmacValue(
               0x11223344U, tag.data(), hmac_value.data(), hmac_value.size(),
               &hmac_size) == ProtocolStatus::kOk);
    assert(hmac_size == 36 && hmac_value[0] == 0x44 && hmac_value[3] == 0x11);
    uint32_t nonce = 0;
    std::array<uint8_t, note4::companion::kHubHmacTagSize> decoded_tag{};
    assert(note4::companion::DecodeHelloHubHmacValue(
               hmac_value.data(), hmac_size, &nonce, decoded_tag.data()) ==
           ProtocolStatus::kOk);
    assert(nonce == 0x11223344U && decoded_tag == tag);
    assert(note4::companion::DecodeHelloHubHmacValue(
               hmac_value.data(), 35, &nonce, decoded_tag.data()) ==
           ProtocolStatus::kMalformedTlv);
}

void TestFragmentation() {
    const auto frame = MakeFrame();
    constexpr std::size_t packet_capacity = 23;
    const std::size_t count = FragmentCount(frame.size(), packet_capacity);
    assert(count == 3);

    FragmentReassembler reassembler;
    std::array<uint8_t, packet_capacity> packet{};
    for (std::size_t index = 0; index < count; ++index) {
        std::size_t packet_size = 0;
        assert(EncodeFragment(frame.data(), frame.size(), 42, index,
                              packet_capacity, packet.data(), packet.size(),
                              &packet_size) == ProtocolStatus::kOk);
        const ProtocolStatus expected = index + 1 == count
                                            ? ProtocolStatus::kFrameComplete
                                            : ProtocolStatus::kFragmentAccepted;
        assert(reassembler.Accept(packet.data(), packet_size) == expected);
    }
    assert(reassembler.FrameId() == 42);
    assert(reassembler.Size() == frame.size());
    assert(std::memcmp(reassembler.Data(), frame.data(), frame.size()) == 0);

    std::size_t first_size = 0;
    std::size_t last_size = 0;
    std::array<uint8_t, packet_capacity> first{};
    std::array<uint8_t, packet_capacity> last{};
    assert(EncodeFragment(frame.data(), frame.size(), 7, 0, packet_capacity,
                          first.data(), first.size(), &first_size) ==
           ProtocolStatus::kOk);
    assert(EncodeFragment(frame.data(), frame.size(), 7, count - 1,
                          packet_capacity, last.data(), last.size(),
                          &last_size) == ProtocolStatus::kOk);
    reassembler.Reset();
    assert(reassembler.Accept(first.data(), first_size) ==
           ProtocolStatus::kFragmentAccepted);
    assert(reassembler.Accept(last.data(), last_size) ==
           ProtocolStatus::kOutOfOrderFragment);

    reassembler.Reset();
    assert(reassembler.Accept(last.data(), last_size) ==
           ProtocolStatus::kUnexpectedFragment);
}

}  // namespace

int main() {
    static_assert(static_cast<uint16_t>(ControlMessage::kHello) == 1);
    static_assert(static_cast<uint16_t>(ControlMessage::kHelloAck) == 2);
    TestCrcAndFrame();
    TestBoundsAndTlvErrors();
    TestEnrollmentProof();
    TestCompanionIdentityAndHelloAckStatus();
    TestFragmentation();
    TestClockHint();
    return 0;
}
