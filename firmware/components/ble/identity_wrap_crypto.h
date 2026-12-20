#ifndef IDENTITY_WRAP_CRYPTO_H
#define IDENTITY_WRAP_CRYPTO_H

#include <cstddef>
#include <cstdint>

// Crypto backend for identity_wrap.cpp. The device build implements this with
// mbedTLS; host tests substitute an OpenSSL implementation. Keeping this small
// boundary explicit lets the wrapping construction be tested under ASan/UBSan
// without an ESP32 toolchain.
namespace toothpaste {

bool identityWrapHkdfSha256(const uint8_t* ikm, size_t ikmLen,
                            const uint8_t* salt, size_t saltLen,
                            const uint8_t* info, size_t infoLen,
                            uint8_t out[32]);

bool identityWrapGcmEncrypt(const uint8_t key[32], const uint8_t nonce[12],
                            const uint8_t* aad, size_t aadLen,
                            const uint8_t* plain, size_t plainLen,
                            uint8_t* cipher, uint8_t tag[16]);

bool identityWrapGcmDecrypt(const uint8_t key[32], const uint8_t nonce[12],
                            const uint8_t* aad, size_t aadLen,
                            const uint8_t* cipher, size_t plainLen,
                            const uint8_t tag[16], uint8_t* plain);

bool identityWrapRandom(uint8_t nonce[12]);

}  // namespace toothpaste

#endif  // IDENTITY_WRAP_CRYPTO_H
