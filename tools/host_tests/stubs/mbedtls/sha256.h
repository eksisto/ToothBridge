#pragma once
// Host-test mbedTLS SHA-256 shim backed by OpenSSL.

#include <cstddef>
#include <openssl/sha.h>

inline int mbedtls_sha256(const unsigned char* input, size_t ilen,
                          unsigned char output[32], int is224)
{
    if (is224 != 0 || output == nullptr) return -1;
    if (input == nullptr && ilen != 0) return -1;
    SHA256(input, ilen, output);
    return 0;
}
