// Host test for the pairing label formatter (docs/PQC.md "配对身份标签").
//
// pairing_label.cpp is the pure part of SecureSession::hashKey(): mbedTLS
// computes the SHA-256 on the device, truncation and hex rendering live here.
// This test has no ESP-IDF dependency, so CI compiles it natively with
// ASan + UBSan.
//
// The formatter alone cannot pin the label *definition* — a test that hashes
// nothing passes even if hashKey() started hashing the decoded key bytes
// instead of the base64 string (B03-O6). tools/test_pairing_label.sh therefore
// computes SHA-256 with coreutils over each vector in
// shared/pairing_label_vectors.txt and passes the digest in here
// (<digest-hex> <label> pairs). The two sides are independent implementations,
// and web/src/services/packetService/v2.test.ts replays the same file with
// WebCrypto.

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

static int hexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// <digest-hex> <label> pairs from the shell, one per file line.
static int checkVector(const char* digestHex, const char* expected)
{
    // SHA-256 output is 32 bytes; only its first kPairingLabelBytes reach the
    // label.
    if (std::strlen(digestHex) != 32 * 2) {
        return fail("vector digest is not 32 bytes of hex");
    }
    uint8_t digest[32];
    for (size_t i = 0; i < sizeof(digest); i++) {
        const int hi = hexNibble(digestHex[i * 2]);
        const int lo = hexNibble(digestHex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return fail("vector digest has a non-hex character");
        digest[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    char out[kPairingLabelHexLen + 1];
    pairingLabelHex(digest, out);
    if (std::strcmp(out, expected) != 0) {
        std::fprintf(stderr, "FAIL: vector label %s != %s\n", expected, out);
        return 1;
    }
    return 0;
}

int main(int argc, char** argv)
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

    // Vectors produced from the real AUTH payload (88-char base64 of the
    // transmitter's 65-byte uncompressed key). The digests come from the
    // shell's SHA-256, not from this binary.
    int vectors = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (checkVector(argv[i], argv[i + 1]) != 0) return 1;
        vectors++;
    }
    if (vectors == 0) {
        return fail("no vectors passed; run tools/test_pairing_label.sh");
    }

    std::printf("pairing label: PASS (%d vector(s), SHA-256/128 truncation and hex rendering)\n",
                vectors);
    return 0;
}
