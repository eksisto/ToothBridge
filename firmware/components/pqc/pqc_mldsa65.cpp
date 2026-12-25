// ML-DSA-65 wrapper (docs/PQC.md "Suite 2").
//
// Sign and verify are the plain FIPS 204 variants (no context string). The
// handshake domain separator is prepended by the caller, so the signature
// bytes are interoperable with noble's ml_dsa65.sign/verify and
// cryptography's MLDSA65PrivateKey.sign.

#include "pqc.h"

#include <cstring>
#include <mutex>

#include "pqc_randombytes.h"

static void wipe_buf(void* p, size_t n)
{
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--) *v++ = 0;
}

extern "C" {
#include "fips202.h"
#include "mldsa65/sign.h"
}

namespace {

// pqc_randombytes.c records RNG failure in a process-wide flag because the
// vendored code ignores randombytes()'s return value. Hold this mutex across
// clear/call/check so concurrent keypair or sign calls cannot clear each
// other's failure flag.
std::mutex& randombytesMutex()
{
    static std::mutex mutex;
    return mutex;
}

}  // namespace

extern "C" int pqc_mldsa65_keypair(uint8_t* pk, uint8_t* sk)
{
    if (pk == nullptr || sk == nullptr) return -1;
    std::lock_guard<std::mutex> lock(randombytesMutex());
    pqcRandombytesClearError();
    int rc = PQCLEAN_MLDSA65_CLEAN_crypto_sign_keypair(pk, sk);
    if (rc != 0 || pqcRandombytesHadError()) {
        memset(pk, 0, PQC_MLDSA65_PUBLICKEYBYTES);
        wipe_buf(sk, PQC_MLDSA65_SECRETKEYBYTES);
        return -1;
    }
    return 0;
}

extern "C" int pqc_mldsa65_sign(uint8_t* sig, size_t* siglen,
                                const uint8_t* msg, size_t msg_len,
                                const uint8_t* sk)
{
    if (sig == nullptr || siglen == nullptr || sk == nullptr) return -1;
    if (msg == nullptr && msg_len != 0) return -1;

    std::lock_guard<std::mutex> lock(randombytesMutex());
    size_t len = 0;
    pqcRandombytesClearError();
    int rc = PQCLEAN_MLDSA65_CLEAN_crypto_sign_signature(
        sig, &len, msg, msg_len, sk);
    if (rc != 0 || pqcRandombytesHadError()) {
        wipe_buf(sig, PQC_MLDSA65_SIGNATUREBYTES);
        *siglen = 0;
        return -1;
    }
    *siglen = len;
    return 0;
}

extern "C" int pqc_mldsa65_verify(const uint8_t* sig, size_t sig_len,
                                  const uint8_t* msg, size_t msg_len,
                                  const uint8_t* pk)
{
    if (sig == nullptr || pk == nullptr) return -1;
    if (msg == nullptr && msg_len != 0) return -1;
    return PQCLEAN_MLDSA65_CLEAN_crypto_sign_verify(sig, sig_len, msg, msg_len, pk);
}

extern "C" int pqc_mldsa65_public_key_matches(const uint8_t* pk, const uint8_t* sk)
{
    if (pk == nullptr || sk == nullptr) return -1;
    // ML-DSA secret key layout: rho (32) || key (32) || tr (64) || ...
    // tr = SHAKE256(pk, 64) is written by keypair() and checked by sign().
    uint8_t tr[64];
    shake256(tr, sizeof(tr), pk, PQC_MLDSA65_PUBLICKEYBYTES);
    const int match = memcmp(tr, sk + 32 + 32, sizeof(tr)) == 0 ? 1 : 0;
    wipe_buf(tr, sizeof(tr));
    return match;
}
