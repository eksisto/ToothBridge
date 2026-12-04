#ifndef TOOTHPASTE_PQC_H
#define TOOTHPASTE_PQC_H

#include <stddef.h>
#include <stdint.h>

// ML-KEM-768 (FIPS 203) primitives. See README.md for provenance and
// validation. The handshake state machine lives in components/ble; this
// component only exposes keygen/encaps/decaps so a future mbedTLS or PSA
// implementation can replace it wholesale.
#ifdef __cplusplus
extern "C" {
#endif

#define PQC_MLKEM768_PUBLICKEYBYTES   1184
#define PQC_MLKEM768_SECRETKEYBYTES   2400
#define PQC_MLKEM768_CIPHERTEXTBYTES  1088
#define PQC_MLKEM768_SHAREDSECRETBYTES 32

// Generate an ephemeral keypair. Returns 0 on success.
int pqc_keypair(uint8_t* pk, uint8_t* sk);

// Encapsulate against a peer public key. Returns 0 on success.
int pqc_encaps(uint8_t* ct, uint8_t* ss, const uint8_t* pk);

// Decapsulate a ciphertext. Returns 0 on success.
int pqc_decaps(uint8_t* ss, const uint8_t* ct, const uint8_t* sk);

#ifdef __cplusplus
}
#endif

#endif  // TOOTHPASTE_PQC_H
