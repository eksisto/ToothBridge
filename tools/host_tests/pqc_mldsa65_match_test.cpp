// Host test for pqc_mldsa65_public_key_matches against the vendored ML-DSA
// implementation. The NVS state-machine test mocks this function, so this
// pins the real secret-key layout and tr computation.
#include <cstdint>
#include <cstdio>

#include "pqc.h"

extern "C" int PQCLEAN_randombytes(uint8_t* output, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        output[i] = static_cast<uint8_t>(i * 37u + 11u);
    }
    return 0;
}

int main()
{
    static uint8_t pk[PQC_MLDSA65_PUBLICKEYBYTES];
    static uint8_t sk[PQC_MLDSA65_SECRETKEYBYTES];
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

    check(pqc_mldsa65_public_key_matches(nullptr, sk) == -1,
          "null public key rejected");
    check(pqc_mldsa65_public_key_matches(pk, nullptr) == -1,
          "null secret key rejected");

    if (failures != 0) {
        std::fprintf(stderr, "%d pqc_mldsa65_public_key_matches check(s) failed\n",
                     failures);
        return 1;
    }
    std::printf("pqc_mldsa65_public_key_matches: all checks passed\n");
    return 0;
}
