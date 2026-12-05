// Host test for the pairing label formatter (PQC_PLAN.md batch 3).
//
// The formatter is the pure part of SecureSession::hashKey(): SHA-256 itself
// is provided by mbedTLS on the device, while truncation and hex rendering
// live in pairing_label.cpp. Keeping this test dependency-free lets CI run it
// with ASan + UBSan like the handshake reassembler test.

#include "pairing_label.h"

#include <cstdio>
#include <cstring>

using toothpaste::kPairingLabelBytes;
using toothpaste::kPairingLabelHexLen;
using toothpaste::pairingLabelHex;

static int fail(const char* msg)
{
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

int main()
{
    if (kPairingLabelBytes != 16 || kPairingLabelHexLen != 32) {
        return fail("label must be a 128-bit value rendered as 32 hex chars");
    }

    uint8_t digest[32];
    for (size_t i = 0; i < sizeof(digest); i++) digest[i] = static_cast<uint8_t>(i);

    char out[kPairingLabelHexLen + 1];
    pairingLabelHex(digest, out);

    if (std::strlen(out) != kPairingLabelHexLen) {
        return fail("label is not NUL-terminated at 32 characters");
    }
    const char* expected = "000102030405060708090a0b0c0d0e0f";
    if (std::strcmp(out, expected) != 0) {
        std::fprintf(stderr, "FAIL: expected %s, got %s\n", expected, out);
        return 1;
    }

    // Only the first 128 bits participate: changing the rest must not move
    // the label.
    uint8_t digest2[32];
    std::memcpy(digest2, digest, sizeof(digest));
    digest2[16] ^= 0xff;
    digest2[31] ^= 0xff;
    char out2[kPairingLabelHexLen + 1];
    pairingLabelHex(digest2, out2);
    if (std::strcmp(out, out2) != 0) {
        return fail("bytes past the 128-bit truncation changed the label");
    }

    // Lowercase hex only (the label is compared as a string and stored in NVS).
    for (size_t i = 0; i < kPairingLabelHexLen; i++) {
        const char c = out[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return fail("label contains a non-lowercase-hex character");
        }
    }

    // Vector for the real AUTH input: base64 of the transmitter's 65-byte
    // uncompressed key (0x04 || X=0..31 || Y=32..63), 88 chars:
    //   SHA-256(...) = b252c1eb124170e89b9d425b459d22ad...
    const uint8_t known[32] = {
        0xb2, 0x52, 0xc1, 0xeb, 0x12, 0x41, 0x70, 0xe8,
        0x9b, 0x9d, 0x42, 0x5b, 0x45, 0x9d, 0x22, 0xad,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    char knownLabel[kPairingLabelHexLen + 1];
    pairingLabelHex(known, knownLabel);
    if (std::strcmp(knownLabel, "b252c1eb124170e89b9d425b459d22ad") != 0) {
        std::fprintf(stderr, "FAIL: known vector rendered as %s\n", knownLabel);
        return 1;
    }

    std::puts("pairing label: PASS (SHA-256/128 truncation and hex rendering)");
    return 0;
}
