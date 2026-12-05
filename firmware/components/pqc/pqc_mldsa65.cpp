// ML-DSA-65 wrapper (PQC_PLAN.md batch 5).
//
// Sign and verify are the plain FIPS 204 variants (no context string). The
// handshake domain separator is prepended by the caller, so the signature
// bytes are interoperable with noble's ml_dsa65.sign/verify and
// cryptography's MLDSA65PrivateKey.sign.

#include "pqc.h"

extern "C" {
#include "mldsa65/sign.h"
}

extern "C" int pqc_mldsa65_keypair(uint8_t* pk, uint8_t* sk)
{
    if (pk == nullptr || sk == nullptr) return -1;
    return PQCLEAN_MLDSA65_CLEAN_crypto_sign_keypair(pk, sk);
}

extern "C" int pqc_mldsa65_sign(uint8_t* sig, size_t* siglen,
                                const uint8_t* msg, size_t msg_len,
                                const uint8_t* sk)
{
    if (sig == nullptr || siglen == nullptr || sk == nullptr) return -1;
    if (msg == nullptr && msg_len != 0) return -1;

    size_t len = 0;
    int rc = PQCLEAN_MLDSA65_CLEAN_crypto_sign_signature(
        sig, &len, msg, msg_len, sk);
    if (rc != 0) return rc;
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
