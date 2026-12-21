#include "identity_wrap.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using toothpaste::identityUnwrap;
using toothpaste::identityWrap;
using toothpaste::kIdentityWrapOverhead;

namespace toothpaste {
extern bool identityWrapHostRandomFail;
}

namespace {

int g_failures = 0;

void check(bool condition, const char* what)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

std::vector<uint8_t> makeBytes(size_t len, uint8_t seed)
{
    std::vector<uint8_t> out(len);
    for (size_t i = 0; i < len; ++i) {
        out[i] = static_cast<uint8_t>(seed + i * 17u + (i >> 4));
    }
    return out;
}

struct Fixture {
    std::vector<uint8_t> kek = makeBytes(32, 0x11);
    std::vector<uint8_t> serial = {0x01, 0x23, 0x87, 0xdd, 0x51, 0x07, 0x1d, 0x53, 0xee};
    std::vector<uint8_t> plain = makeBytes(4032, 0x42);
    std::vector<uint8_t> blob;
    size_t blobLen = 0;

    Fixture()
    {
        blob.resize(plain.size() + kIdentityWrapOverhead);
        check(identityWrap(kek.data(), serial.data(), serial.size(),
                           plain.data(), plain.size(),
                           blob.data(), blob.size(), &blobLen),
              "fixture wrap succeeds");
        check(blobLen == plain.size() + kIdentityWrapOverhead,
              "fixture blob length = plain + overhead");
    }
};

void expectUnwrapFails(const Fixture& f, const std::vector<uint8_t>& kek,
                       const std::vector<uint8_t>& serial,
                       const uint8_t* blob, size_t blobLen,
                       const char* what)
{
    std::vector<uint8_t> out(f.plain.size());
    size_t outLen = 12345;
    const bool ok = identityUnwrap(kek.data(), serial.data(), serial.size(),
                                   blob, blobLen,
                                   out.data(), out.size(), &outLen);
    check(!ok, what);
    check(outLen == 0, "failed unwrap sets outLen to 0");
    bool allZero = true;
    for (uint8_t b : out) allZero = allZero && b == 0;
    check(allZero, "failed unwrap zeroes output buffer");
}

std::vector<uint8_t> fromHex(const char* hex)
{
    std::vector<uint8_t> out;
    const size_t n = std::strlen(hex);
    out.reserve(n / 2);
    for (size_t i = 0; i + 1 < n; i += 2) {
        unsigned value = 0;
        for (size_t j = 0; j < 2; ++j) {
            const char c = hex[i + j];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') value |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= static_cast<unsigned>(c - 'A' + 10);
        }
        out.push_back(static_cast<uint8_t>(value));
    }
    return out;
}

}  // namespace

int main()
{
    const Fixture f;

    // Round trip, byte for byte.
    {
        std::vector<uint8_t> out(f.plain.size());
        size_t outLen = 0;
        check(identityUnwrap(f.kek.data(), f.serial.data(), f.serial.size(),
                             f.blob.data(), f.blobLen,
                             out.data(), out.size(), &outLen),
              "round trip unwrap succeeds");
        check(outLen == f.plain.size(), "round trip length matches");
        check(out == f.plain, "round trip bytes match");
    }

    // Independent known-answer vector (Python cryptography, fixed nonce):
    // pins HKDF parameters, AAD layout and the blob framing without relying on
    // the backend under test.
    {
        const std::vector<uint8_t> kek = fromHex(
            "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
        const std::vector<uint8_t> serial =
            fromHex("012387dd51071d53ee");
        const std::vector<uint8_t> plain = fromHex(
            "425364758697a8b9cadbecfd0e1f30415364758697a8b9cadbecfd0e1f3041"
            "5264758697a8b9cadbecfd0e1f30415263758697a8b9cadbecfd0e1f3041"
            "526374");
        const std::vector<uint8_t> blob = fromHex(
            "01000102030405060708090a0b29d65d0de5bf0c22411cdab01f30b43c"
            "7b47f5a84aba18119b2162472438ed89461cc6c28694492dc86073bf7d40"
            "506e2fb0654bb0520e704f3d617d8bc1247551c9f7056df78c7cfc88fd69d"
            "99eaac3");
        std::vector<uint8_t> out(plain.size());
        size_t outLen = 0;
        check(identityUnwrap(kek.data(), serial.data(), serial.size(),
                             blob.data(), blob.size(),
                             out.data(), out.size(), &outLen),
              "KAT unwrap succeeds");
        check(outLen == plain.size(), "KAT plaintext length matches");
        check(out == plain, "KAT plaintext bytes match");
    }

    // Header carries version and nonce; same plaintext wraps differently.
    {
        check(f.blob[0] == toothpaste::kIdentityWrapVersion, "blob starts with ver=1");
        std::vector<uint8_t> blob2(f.blob.size());
        size_t blob2Len = 0;
        check(identityWrap(f.kek.data(), f.serial.data(), f.serial.size(),
                           f.plain.data(), f.plain.size(),
                           blob2.data(), blob2.size(), &blob2Len),
              "second wrap succeeds");
        check(blob2Len == f.blobLen, "second wrap length matches");
        check(f.blob != blob2, "same plaintext yields different blob");
        bool nonceDiffers = false;
        for (size_t i = 1; i <= toothpaste::kIdentityWrapNonceBytes; ++i) {
            nonceDiffers = nonceDiffers || f.blob[i] != blob2[i];
        }
        check(nonceDiffers, "nonce differs between wraps");
    }

    // Wrong KEK.
    {
        std::vector<uint8_t> wrongKek = f.kek;
        wrongKek[0] ^= 0x01;
        expectUnwrapFails(f, wrongKek, f.serial, f.blob.data(), f.blobLen,
                          "wrong KEK rejected");
    }

    // Wrong serial number.
    {
        std::vector<uint8_t> wrongSerial = f.serial;
        wrongSerial[8] ^= 0x01;
        expectUnwrapFails(f, f.kek, wrongSerial, f.blob.data(), f.blobLen,
                          "wrong chip serial rejected");
    }

    // Tampered version (header and AAD).
    {
        std::vector<uint8_t> bad = f.blob;
        bad[0] = 2;
        expectUnwrapFails(f, f.kek, f.serial, bad.data(), bad.size(),
                          "version byte changed rejected");
    }

    // Tampered nonce.
    {
        std::vector<uint8_t> bad = f.blob;
        bad[5] ^= 0x80;
        expectUnwrapFails(f, f.kek, f.serial, bad.data(), bad.size(),
                          "nonce bit flip rejected");
    }

    // Tampered ciphertext.
    {
        std::vector<uint8_t> bad = f.blob;
        bad[1 + toothpaste::kIdentityWrapNonceBytes + 17] ^= 0x01;
        expectUnwrapFails(f, f.kek, f.serial, bad.data(), bad.size(),
                          "ciphertext bit flip rejected");
    }

    // Tampered tag.
    {
        std::vector<uint8_t> bad = f.blob;
        bad[bad.size() - 1] ^= 0x01;
        expectUnwrapFails(f, f.kek, f.serial, bad.data(), bad.size(),
                          "tag bit flip rejected");
    }

    // Truncated blob (trust tag removed) and extra trailing byte.
    {
        expectUnwrapFails(f, f.kek, f.serial, f.blob.data(), f.blobLen - 1,
                          "truncated blob rejected");
        std::vector<uint8_t> longer = f.blob;
        longer.push_back(0x00);
        expectUnwrapFails(f, f.kek, f.serial, longer.data(), longer.size(),
                          "blob with trailing byte rejected");
    }

    // Empty inputs.
    {
        std::vector<uint8_t> out(64);
        size_t outLen = 999;
        check(!identityWrap(f.kek.data(), f.serial.data(), f.serial.size(),
                            nullptr, 0, out.data(), out.size(), &outLen),
              "empty plaintext wrap rejected");
        check(outLen == 0, "empty plaintext wrap sets outLen 0");
        expectUnwrapFails(f, f.kek, f.serial, nullptr, 0, "empty blob rejected");
        check(!identityWrap(f.kek.data(), nullptr, 0, f.plain.data(), f.plain.size(),
                            out.data(), out.size(), &outLen),
              "empty serial wrap rejected");
        std::vector<uint8_t> emptySerial;
        expectUnwrapFails(f, f.kek, emptySerial, f.blob.data(), f.blobLen,
                          "empty serial unwrap rejected");
    }

    // Nonce source failure: wrap fails and leaves no half-written blob.
    {
        std::vector<uint8_t> out(f.plain.size() + kIdentityWrapOverhead, 0xAA);
        size_t outLen = 999;
        toothpaste::identityWrapHostRandomFail = true;
        check(!identityWrap(f.kek.data(), f.serial.data(), f.serial.size(),
                            f.plain.data(), f.plain.size(),
                            out.data(), out.size(), &outLen),
              "RNG failure rejects wrap");
        check(outLen == 0, "RNG failure wrap sets outLen 0");
        bool allZero = true;
        for (uint8_t b : out) allZero = allZero && b == 0;
        check(allZero, "RNG failure zeroes output buffer");
        toothpaste::identityWrapHostRandomFail = false;
    }

    // Output capacity and exact-size overflow checks.
    {
        std::vector<uint8_t> tiny(f.plain.size() + kIdentityWrapOverhead - 1);
        size_t outLen = 999;
        check(!identityWrap(f.kek.data(), f.serial.data(), f.serial.size(),
                            f.plain.data(), f.plain.size(),
                            tiny.data(), tiny.size(), &outLen),
              "wrap with too small output rejected");
        check(outLen == 0, "small output wrap sets outLen 0");

        std::vector<uint8_t> out(f.plain.size() - 1);
        outLen = 999;
        check(!identityUnwrap(f.kek.data(), f.serial.data(), f.serial.size(),
                              f.blob.data(), f.blobLen,
                              out.data(), out.size(), &outLen),
              "unwrap with too small output rejected");
        check(outLen == 0, "small output unwrap sets outLen 0");
    }

    // Null arguments fail instead of crashing.
    {
        std::vector<uint8_t> out(f.plain.size() + kIdentityWrapOverhead);
        size_t outLen = 0;
        check(!identityWrap(nullptr, f.serial.data(), f.serial.size(),
                            f.plain.data(), f.plain.size(),
                            out.data(), out.size(), &outLen),
              "null KEK rejected");
        check(!identityWrap(f.kek.data(), f.serial.data(), f.serial.size(),
                            f.plain.data(), f.plain.size(),
                            out.data(), out.size(), nullptr),
              "null outLen rejected");
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "%d identity_wrap check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("identity_wrap: all checks passed\n");
    return 0;
}
