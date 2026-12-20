#ifndef TOOTHPASTE_PQC_H
#define TOOTHPASTE_PQC_H

#include <stddef.h>
#include <stdint.h>

// ML-KEM-768 / ML-KEM-1024 (FIPS 203) and ML-DSA-65 (FIPS 204) primitives.
// See README.md for provenance and validation. The handshake state machine
// lives in components/ble; this component only exposes keygen/encaps/decaps
// and sign/verify so a future mbedTLS or PSA implementation can replace it
// wholesale.
#ifdef __cplusplus
extern "C" {
#endif

#define PQC_MLKEM768_PUBLICKEYBYTES   1184
#define PQC_MLKEM768_SECRETKEYBYTES   2400
#define PQC_MLKEM768_CIPHERTEXTBYTES  1088
#define PQC_MLKEM768_SHAREDSECRETBYTES 32

#define PQC_MLKEM1024_PUBLICKEYBYTES   1568
#define PQC_MLKEM1024_SECRETKEYBYTES   3168
#define PQC_MLKEM1024_CIPHERTEXTBYTES  1568
#define PQC_MLKEM1024_SHAREDSECRETBYTES 32

#define PQC_MLDSA65_PUBLICKEYBYTES   1952
#define PQC_MLDSA65_SECRETKEYBYTES   4032
#define PQC_MLDSA65_SIGNATUREBYTES   3309

// Generate an ephemeral ML-KEM-768 keypair. Returns 0 on success.
int pqc_keypair(uint8_t* pk, uint8_t* sk);

// Encapsulate against a peer ML-KEM-768 public key. Returns 0 on success.
int pqc_encaps(uint8_t* ct, uint8_t* ss, const uint8_t* pk);

// Decapsulate an ML-KEM-768 ciphertext. Returns 0 on success.
int pqc_decaps(uint8_t* ss, const uint8_t* ct, const uint8_t* sk);

// ML-KEM-1024 (suite 2). Same contract as the 768 functions.
int pqc_kem1024_keypair(uint8_t* pk, uint8_t* sk);
int pqc_kem1024_encaps(uint8_t* ct, uint8_t* ss, const uint8_t* pk);
int pqc_kem1024_decaps(uint8_t* ss, const uint8_t* ct, const uint8_t* sk);

// ML-DSA-65 identity keys (suite 2). Signature output is always
// PQC_MLDSA65_SIGNATUREBYTES; *siglen receives the actual length.
int pqc_mldsa65_keypair(uint8_t* pk, uint8_t* sk);
int pqc_mldsa65_sign(uint8_t* sig, size_t* siglen,
                     const uint8_t* msg, size_t msg_len,
                     const uint8_t* sk);
int pqc_mldsa65_verify(const uint8_t* sig, size_t sig_len,
                       const uint8_t* msg, size_t msg_len,
                       const uint8_t* pk);

// Returns 1 when `pk` corresponds to `sk` (compares the public-key digest
// stored in the secret key), 0 when it does not, negative on invalid args.
int pqc_mldsa65_public_key_matches(const uint8_t* pk, const uint8_t* sk);

#ifdef __cplusplus
}
#endif

#endif  // TOOTHPASTE_PQC_H
