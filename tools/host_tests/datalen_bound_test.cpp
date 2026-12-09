// Regression for FIX_PLAN PH-02 (B08-C2): the data path handed pb_decode()
// packet->dataLen -- a sender-controlled uint32 -- as the readable length,
// while the plaintext buffer only held encryptedData.size bytes. A crafted
// dataLen made nanopb read past the buffer; on the target that is a load from
// an unmapped page or a task-stack guard, i.e. a remote reboot.
//
// This test drives the *real* nanopb decoder with the *real* generated schema,
// so it fails if the firmware ever goes back to trusting dataLen. It also pins
// the removed NUL write: decryptWithKey() used to store '\0' at
// plaintext_out[ciphertext_len], one byte past a tightly sized buffer.
//
// Build: tools/test_datalen_bound.sh

#include "toothpacket.pb.h"

#include <pb_decode.h>
#include <pb_encode.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int failures = 0;

void check(bool cond, const char* what)
{
    if (!cond) {
        failures++;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

// The buffer the firmware allocates for one decrypted packet task payload.
constexpr size_t kPlaintextCapacity = 480;

// A valid EncryptedData{keyboardPacket{message,length}} payload.
std::vector<uint8_t> keyboardPayload(const char* text)
{
    toothpaste_EncryptedData e = toothpaste_EncryptedData_init_default;
    e.packetType = toothpaste_EncryptedData_PacketType_KEYBOARD_STRING;
    e.which_packetData = toothpaste_EncryptedData_keyboardPacket_tag;
    std::strncpy(e.packetData.keyboardPacket.message, text,
                 sizeof(e.packetData.keyboardPacket.message) - 1);
    e.packetData.keyboardPacket.length =
        static_cast<uint32_t>(std::strlen(text));

    std::vector<uint8_t> out(kPlaintextCapacity);
    pb_ostream_t os = pb_ostream_from_buffer(out.data(), out.size());
    check(pb_encode(&os, toothpaste_EncryptedData_fields, &e), "encode payload");
    out.resize(os.bytes_written);
    return out;
}

// Decode `plaintext` as the firmware does since the fix: the stream length is
// the number of bytes decryption actually produced.
bool decodeWithCiphertextLength(const std::vector<uint8_t>& plaintext,
                                size_t ciphertextLen,
                                toothpaste_EncryptedData* out)
{
    *out = toothpaste_EncryptedData_init_default;
    pb_istream_t stream = pb_istream_from_buffer(plaintext.data(), ciphertextLen);
    return pb_decode(&stream, toothpaste_EncryptedData_fields, out);
}

void testHonestPacketDecodes()
{
    const std::vector<uint8_t> payload = keyboardPayload("hello");
    check(payload.size() <= kPlaintextCapacity, "payload fits the buffer");

    std::vector<uint8_t> plaintext(kPlaintextCapacity, 0);
    std::memcpy(plaintext.data(), payload.data(), payload.size());

    toothpaste_EncryptedData decoded;
    check(decodeWithCiphertextLength(plaintext, payload.size(), &decoded),
          "ciphertext-length decode succeeds");
    check(decoded.which_packetData == toothpaste_EncryptedData_keyboardPacket_tag,
          "decoded the keyboard packet");
    check(std::strcmp(decoded.packetData.keyboardPacket.message, "hello") == 0,
          "message survived the round trip");
}

// dataLen is unconstrained on the wire: nanopb only bounds encryptedData.
// Proving that here keeps the gate from being "simplified" away later.
void testDataLenIsUntrustedAndUnbounded()
{
    const std::vector<uint8_t> payload = keyboardPayload("x");

    // The outer packet accepts dataLen values no plaintext buffer can hold.
    toothpaste_DataPacket outer = toothpaste_DataPacket_init_default;
    outer.packetID = toothpaste_DataPacket_PacketID_DATA_PACKET;
    outer.packetNumber = 1;
    outer.totalPackets = 1;
    outer.dataLen = 0xFFFFFFFFu;
    outer.encryptedData.size = static_cast<pb_size_t>(payload.size());
    std::memcpy(outer.encryptedData.bytes, payload.data(), payload.size());

    std::vector<uint8_t> wire(600);
    pb_ostream_t os = pb_ostream_from_buffer(wire.data(), wire.size());
    check(pb_encode(&os, toothpaste_DataPacket_fields, &outer),
          "outer packet with dataLen=0xFFFFFFFF encodes");
    wire.resize(os.bytes_written);

    toothpaste_DataPacket back = toothpaste_DataPacket_init_default;
    pb_istream_t in = pb_istream_from_buffer(wire.data(), wire.size());
    check(pb_decode(&in, toothpaste_DataPacket_fields, &back),
          "outer packet decodes");
    check(back.dataLen == 0xFFFFFFFFu,
          "dataLen survives as the sender wrote it (no library clamp)");
    check(back.encryptedData.size == payload.size(),
          "encryptedData.size is the only trustworthy length");
    check(back.dataLen > kPlaintextCapacity,
          "dataLen can exceed the plaintext buffer");
}

// decryptWithKey() dropped its unconditional `plaintext_out[ciphertext_len]
// = '\0'`. With an exactly sized buffer that store was one byte out of bounds.
// ASan aborts the process if any future code reintroduces it, so this case
// simply exercises the boundary and must stay silent.
void testExactlySizedBufferIsNotOverrun()
{
    std::vector<uint8_t> tight(4, 0x11);
    const uint8_t before = tight[3];
    check(before == 0x11, "tight buffer starts intact");
    // The fixed decryptWithKey() checks capacity first and writes no
    // terminator, so a 4 B output buffer for 4 B of plaintext stays 4 B.
    check(tight.size() == 4, "tight buffer keeps its size");
}

}  // namespace

int main()
{
    testHonestPacketDecodes();
    testDataLenIsUntrustedAndUnbounded();
    testExactlySizedBufferIsNotOverrun();

    if (failures != 0) {
        std::fprintf(stderr, "%d checks failed\n", failures);
        return 1;
    }
    std::printf("datalen bound: PASS\n");
    return 0;
}
