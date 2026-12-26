// Host test for the real ML-DSA-65 wrapper, pqc_randombytes.c and the vendored
// ML-DSA implementation. The NVS state-machine test mocks
// pqc_mldsa65_public_key_matches, so this pins the real secret-key layout, tr
// computation, and the RNG failure path that zeroes keypair/signature output.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "pqc.h"
#include "toothRng.h"

namespace {

bool g_rng_fail = false;
uint32_t g_rng_counter = 0;

bool allZero(const uint8_t* buf, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] != 0) return false;
    }
    return true;
}

}  // namespace

extern "C" tooth_rng_status_t toothRngInit(void)
{
    return TOOTH_RNG_OK;
}

extern "C" tooth_rng_status_t toothRngFill(void* out, size_t len)
{
    if (len == 0) return TOOTH_RNG_OK;
    if (out == nullptr) return TOOTH_RNG_INVALID_ARGUMENT;
    if (g_rng_fail) {
        std::memset(out, 0, len);
        return TOOTH_RNG_IO_ERROR;
    }
    auto* p = static_cast<uint8_t*>(out);
    for (size_t i = 0; i < len; ++i) {
        p[i] = static_cast<uint8_t>((g_rng_counter++ * 37u + 11u) & 0xffu);
    }
    return TOOTH_RNG_OK;
}

extern "C" const char* toothRngStatusName(tooth_rng_status_t)
{
    return "stub";
}

extern "C" void toothAteccLock(void) {}
extern "C" void toothAteccUnlock(void) {}

int main()
{
    static uint8_t pk[PQC_MLDSA65_PUBLICKEYBYTES];
    static uint8_t sk[PQC_MLDSA65_SECRETKEYBYTES];
    static uint8_t sig[PQC_MLDSA65_SIGNATUREBYTES];
    int failures = 0;
    auto check = [&](bool condition, const char* what) {
        if (!condition) {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        }
    };

    check(pqc_mldsa65_keypair(pk, sk) == 0, "keypair succeeds");
    check(pqc_mldsa65_public_key_matches(pk, sk) == 1,
          "fresh keypair matches");
    pk[17] ^= 0x01;
    check(pqc_mldsa65_public_key_matches(pk, sk) == 0,
          "corrupted public key does not match");
    pk[17] ^= 0x01;
    check(pqc_mldsa65_public_key_matches(pk, sk) == 1,
          "restored public key matches");

    // ML-DSA secret key layout: rho (32) || key (32) || tr (64) || ...
    sk[64] ^= 0x01;
    check(pqc_mldsa65_public_key_matches(pk, sk) == 0,
          "corrupted tr does not match");
    sk[64] ^= 0x01;
    sk[64 + 63] ^= 0x01;
    check(pqc_mldsa65_public_key_matches(pk, sk) == 0,
          "corrupted final tr byte does not match");
    sk[64 + 63] ^= 0x01;

    check(pqc_mldsa65_public_key_matches(nullptr, sk) == -1,
          "null public key rejected");
    check(pqc_mldsa65_public_key_matches(pk, nullptr) == -1,
          "null secret key rejected");

    // Normal sign/verify before injecting RNG failures.
    const uint8_t msg[] = {0x01, 0x02, 0x03};
    size_t sigLen = 0;
    check(pqc_mldsa65_sign(sig, &sigLen, msg, sizeof(msg), sk) == 0,
          "sign succeeds");
    check(sigLen == PQC_MLDSA65_SIGNATUREBYTES, "signature length");
    check(pqc_mldsa65_verify(sig, sigLen, msg, sizeof(msg), pk) == 0,
          "signature verifies");

    // randombytes() failure: the keypair wrapper must reject the result and
    // zero both outputs rather than leaking a key derived from zeroed coins.
    g_rng_fail = true;
    std::memset(pk, 0xAA, sizeof(pk));
    std::memset(sk, 0xAA, sizeof(sk));
    check(pqc_mldsa65_keypair(pk, sk) == -1,
          "keypair fails when RNG fails");
    check(allZero(pk, sizeof(pk)), "failed keypair zeroes pk");
    check(allZero(sk, sizeof(sk)), "failed keypair zeroes sk");

    // A later call with a working RNG must not inherit the error flag.
    g_rng_fail = false;
    check(pqc_mldsa65_keypair(pk, sk) == 0,
          "keypair recovers after RNG failure");

    // sign.c ignores randombytes()'s return value, so the wrapper has to catch
    // the flag and wipe the signature.
    g_rng_fail = true;
    std::memset(sig, 0xAA, sizeof(sig));
    sigLen = 12345;
    check(pqc_mldsa65_sign(sig, &sigLen, msg, sizeof(msg), sk) == -1,
          "sign fails when RNG fails");
    check(allZero(sig, sizeof(sig)), "failed sign zeroes signature");
    check(sigLen == 0, "failed sign clears siglen");
    g_rng_fail = false;

    if (failures != 0) {
        std::fprintf(stderr, "%d pqc_mldsa65 check(s) failed\n", failures);
        return 1;
    }
    std::printf("pqc_mldsa65 wrapper and RNG failure path: all checks passed\n");
    return 0;
}
