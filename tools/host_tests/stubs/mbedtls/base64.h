#pragma once
// Host-test mbedTLS base64 shim backed by OpenSSL.

#include <climits>
#include <cstddef>
#include <openssl/evp.h>

inline int mbedtls_base64_encode(unsigned char* dst, size_t dlen, size_t* olen,
                                 const unsigned char* src, size_t slen)
{
    if (dst == nullptr || olen == nullptr) return -1;
    if (src == nullptr && slen != 0) return -1;
    if (slen > static_cast<size_t>(INT_MAX)) return -1;
    const size_t need = 4 * ((slen + 2) / 3) + 1;
    if (dlen < need) return -1;
    const int n = EVP_EncodeBlock(dst, src, static_cast<int>(slen));
    if (n < 0) return -1;
    *olen = static_cast<size_t>(n);
    return 0;
}
