#ifndef IDENTITY_WRAP_H
#define IDENTITY_WRAP_H

#include <cstddef>
#include <cstdint>

// AEAD key wrapping for the suite-2 ML-DSA-65 board identity.
//
// The identity secret key is wrapped before it goes to NVS so a flash dump
// alone cannot recover it. The wrapping key is derived from a per-chip KEK
// stored in the ATECC608B and from the chip serial number:
//
//   K_wrap = HKDF-SHA256(ikm = KEK, salt = chipSerial,
//                        info = "toothpaste/pqc-ident/v1", len = 32)
//   blob   = ver(1) || nonce(12) || AES-256-GCM(K_wrap, aad, sk) || tag(16)
//   aad    = "TPQ1" || ver || chipSerial
//
// This module is pure construction logic. The crypto primitives live in
// identity_wrap_crypto_mbedtls.cpp on the device and in an OpenSSL backend
// during host tests, so the same code runs in both places.
namespace toothpaste {

constexpr uint8_t kIdentityWrapVersion = 1;
constexpr size_t kIdentityWrapNonceBytes = 12;
constexpr size_t kIdentityWrapTagBytes = 16;
constexpr size_t kIdentityWrapOverhead =
    1 + kIdentityWrapNonceBytes + kIdentityWrapTagBytes;

// Serial numbers are 9 bytes on ATECC608B. The limit exists only to bound the
// AAD assembly buffer on the stack.
constexpr size_t kIdentityWrapMaxSerialBytes = 64;

// Wrap `plain` into `out`. Returns false and sets *outLen to 0 on any error
// (bad lengths, capacity, RNG or AEAD failure). Empty plaintext is rejected.
bool identityWrap(const uint8_t kek[32], const uint8_t* chipSerial, size_t serialLen,
                  const uint8_t* plain, size_t plainLen,
                  uint8_t* out, size_t outCap, size_t* outLen);

// Unwrap `blob` into `out`. Returns false and sets *outLen to 0 on any error,
// including a tag failure, wrong version, wrong KEK or wrong serial number.
// The output buffer is zeroed on authentication failure.
bool identityUnwrap(const uint8_t kek[32], const uint8_t* chipSerial, size_t serialLen,
                    const uint8_t* blob, size_t blobLen,
                    uint8_t* out, size_t outCap, size_t* outLen);

}  // namespace toothpaste

#endif  // IDENTITY_WRAP_H
