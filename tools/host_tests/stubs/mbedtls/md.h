#pragma once
// Host-test stub for the mbedTLS message-digest/HMAC API SecureSession's
// hkdf_sha256() uses, backed by OpenSSL EVP. Failure hooks let the test force
// any mbedTLS call to fail and verify that hkdf_sha256() reports the error and
// does not return residual stack data as a key.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <openssl/evp.h>

typedef enum {
    MBEDTLS_MD_SHA256 = 1,
} mbedtls_md_type_t;

struct mbedtls_md_info_t {
    mbedtls_md_type_t type;
};

namespace host_mbedtls_md {

inline int fail_info = 0;
inline int fail_hmac = 0;
inline int fail_setup = 0;
inline int fail_starts = 0;
inline int fail_update = 0;
inline int fail_finish = 0;

inline void reset()
{
    fail_info = fail_hmac = fail_setup = fail_starts = fail_update = fail_finish = 0;
}

}  // namespace host_mbedtls_md

struct mbedtls_md_context_t {
    EVP_MD_CTX* inner = nullptr;
    uint8_t ipad[64] = {};
    uint8_t opad[64] = {};
    bool started = false;
};

namespace host_mbedtls_md {

inline bool shouldFail(int& counter)
{
    if (counter <= 0) return false;
    counter--;
    return counter == 0;
}

inline int begin(mbedtls_md_context_t* ctx, const uint8_t* key, size_t keylen)
{
    if (ctx->inner == nullptr) return -1;
    uint8_t key_block[64] = {};
    if (keylen > sizeof(key_block)) {
        unsigned int digest_len = 0;
        if (EVP_Digest(key, keylen, key_block, &digest_len, EVP_sha256(),
                       nullptr) != 1) {
            return -1;
        }
    } else if (keylen > 0) {
        memcpy(key_block, key, keylen);
    }
    for (size_t i = 0; i < sizeof(key_block); i++) {
        ctx->ipad[i] = static_cast<uint8_t>(key_block[i] ^ 0x36);
        ctx->opad[i] = static_cast<uint8_t>(key_block[i] ^ 0x5c);
    }
    for (size_t i = 0; i < sizeof(key_block); i++) key_block[i] = 0;
    if (EVP_DigestInit_ex(ctx->inner, EVP_sha256(), nullptr) != 1) return -1;
    if (EVP_DigestUpdate(ctx->inner, ctx->ipad, sizeof(ctx->ipad)) != 1) return -1;
    ctx->started = true;
    return 0;
}

inline int update(mbedtls_md_context_t* ctx, const uint8_t* data, size_t len)
{
    if (!ctx->started) return -1;
    if (len == 0) return 0;
    return EVP_DigestUpdate(ctx->inner, data, len) == 1 ? 0 : -1;
}

inline int finish(mbedtls_md_context_t* ctx, uint8_t out[32])
{
    if (!ctx->started) return -1;
    uint8_t inner_digest[32] = {};
    unsigned int len = 0;
    if (EVP_DigestFinal_ex(ctx->inner, inner_digest, &len) != 1) return -1;
    ctx->started = false;
    EVP_MD_CTX* outer = EVP_MD_CTX_new();
    if (outer == nullptr) return -1;
    int ok = EVP_DigestInit_ex(outer, EVP_sha256(), nullptr) == 1 &&
             EVP_DigestUpdate(outer, ctx->opad, sizeof(ctx->opad)) == 1 &&
             EVP_DigestUpdate(outer, inner_digest, sizeof(inner_digest)) == 1 &&
             EVP_DigestFinal_ex(outer, out, &len) == 1;
    EVP_MD_CTX_free(outer);
    return ok ? 0 : -1;
}

}  // namespace host_mbedtls_md

inline const mbedtls_md_info_t* mbedtls_md_info_from_type(mbedtls_md_type_t type)
{
    if (host_mbedtls_md::fail_info > 0) {
        host_mbedtls_md::fail_info--;
        if (host_mbedtls_md::fail_info == 0) return nullptr;
    }
    static const mbedtls_md_info_t sha256 = {MBEDTLS_MD_SHA256};
    return type == MBEDTLS_MD_SHA256 ? &sha256 : nullptr;
}

inline void mbedtls_md_init(mbedtls_md_context_t* ctx)
{
    ctx->inner = nullptr;
    memset(ctx->ipad, 0, sizeof(ctx->ipad));
    memset(ctx->opad, 0, sizeof(ctx->opad));
    ctx->started = false;
}

inline int mbedtls_md_setup(mbedtls_md_context_t* ctx,
                            const mbedtls_md_info_t* md, int hmac)
{
    (void)md;
    (void)hmac;
    if (host_mbedtls_md::shouldFail(host_mbedtls_md::fail_setup)) return -1;
    if (ctx->inner == nullptr) ctx->inner = EVP_MD_CTX_new();
    return ctx->inner != nullptr ? 0 : -1;
}

inline void mbedtls_md_free(mbedtls_md_context_t* ctx)
{
    if (ctx == nullptr) return;
    if (ctx->inner != nullptr) {
        EVP_MD_CTX_free(ctx->inner);
        ctx->inner = nullptr;
    }
    memset(ctx->ipad, 0, sizeof(ctx->ipad));
    memset(ctx->opad, 0, sizeof(ctx->opad));
    ctx->started = false;
}

inline int mbedtls_md_hmac(const mbedtls_md_info_t* md,
                           const unsigned char* key, size_t keylen,
                           const unsigned char* input, size_t ilen,
                           unsigned char output[32])
{
    if (md == nullptr || output == nullptr) return -1;
    if (host_mbedtls_md::shouldFail(host_mbedtls_md::fail_hmac)) return -1;
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    // setup() owns the allocation; call the raw pieces directly to avoid
    // consuming the expand-stage failure counters.
    ctx.inner = EVP_MD_CTX_new();
    int ret = -1;
    if (ctx.inner != nullptr &&
        host_mbedtls_md::begin(&ctx, key, keylen) == 0 &&
        host_mbedtls_md::update(&ctx, input, ilen) == 0 &&
        host_mbedtls_md::finish(&ctx, output) == 0) {
        ret = 0;
    }
    mbedtls_md_free(&ctx);
    return ret;
}

inline int mbedtls_md_hmac_starts(mbedtls_md_context_t* ctx,
                                  const unsigned char* key, size_t keylen)
{
    if (host_mbedtls_md::shouldFail(host_mbedtls_md::fail_starts)) return -1;
    return host_mbedtls_md::begin(ctx, key, keylen);
}

inline int mbedtls_md_hmac_update(mbedtls_md_context_t* ctx,
                                  const unsigned char* input, size_t ilen)
{
    if (host_mbedtls_md::shouldFail(host_mbedtls_md::fail_update)) return -1;
    return host_mbedtls_md::update(ctx, input, ilen);
}

inline int mbedtls_md_hmac_finish(mbedtls_md_context_t* ctx,
                                  unsigned char output[32])
{
    if (host_mbedtls_md::shouldFail(host_mbedtls_md::fail_finish)) return -1;
    return host_mbedtls_md::finish(ctx, output);
}
