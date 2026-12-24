#include "identity_wrap_crypto.h"

#include <cstring>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>

#include "secure_zero.h"
#include "toothRng.h"

namespace toothpaste {

bool identityWrapHkdfSha256(const uint8_t* ikm, size_t ikmLen,
                            const uint8_t* salt, size_t saltLen,
                            const uint8_t* info, size_t infoLen,
                            uint8_t out[32])
{
    if (ikm == nullptr || salt == nullptr || out == nullptr) return false;
    if (info == nullptr && infoLen != 0) return false;

    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md == nullptr) return false;

    // HKDF-Extract: PRK = HMAC-SHA256(salt, IKM).
    uint8_t prk[32];
    if (mbedtls_md_hmac(md, salt, saltLen, ikm, ikmLen, prk) != 0) {
        secureZero(prk, sizeof(prk));
        return false;
    }

    // HKDF-Expand: T(i) = HMAC-SHA256(PRK, T(i-1) || info || i).
    // Two blocks are enough for 32 bytes. Written with mbedtls_md HMAC
    // because CONFIG_MBEDTLS_HKDF_C is not enabled in every build variant.
    uint8_t t[32];
    size_t tLen = 0;
    size_t pos = 0;
    uint8_t counter = 1;
    bool ok = true;
    while (pos < 32) {
        mbedtls_md_context_t ctx;
        mbedtls_md_init(&ctx);
        int rc = mbedtls_md_setup(&ctx, md, 1);
        if (rc == 0) rc = mbedtls_md_hmac_starts(&ctx, prk, sizeof(prk));
        if (rc == 0 && tLen > 0) rc = mbedtls_md_hmac_update(&ctx, t, tLen);
        if (rc == 0 && infoLen > 0) rc = mbedtls_md_hmac_update(&ctx, info, infoLen);
        if (rc == 0) rc = mbedtls_md_hmac_update(&ctx, &counter, 1);
        if (rc == 0) rc = mbedtls_md_hmac_finish(&ctx, t);
        mbedtls_md_free(&ctx);
        if (rc != 0) {
            ok = false;
            break;
        }
        const size_t take = (32 - pos < sizeof(t)) ? (32 - pos) : sizeof(t);
        memcpy(out + pos, t, take);
        pos += take;
        tLen = sizeof(t);
        counter++;
    }

    secureZero(prk, sizeof(prk));
    secureZero(t, sizeof(t));
    return ok;
}

bool identityWrapGcmEncrypt(const uint8_t key[32], const uint8_t nonce[12],
                            const uint8_t* aad, size_t aadLen,
                            const uint8_t* plain, size_t plainLen,
                            uint8_t* cipher, uint8_t tag[16])
{
    if (key == nullptr || nonce == nullptr || plain == nullptr ||
        cipher == nullptr || tag == nullptr) {
        return false;
    }
    if (aad == nullptr && aadLen != 0) return false;

    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, plainLen,
                                       nonce, 12, aad, aadLen,
                                       plain, cipher, 16, tag);
    }
    mbedtls_gcm_free(&gcm);
    return rc == 0;
}

bool identityWrapGcmDecrypt(const uint8_t key[32], const uint8_t nonce[12],
                            const uint8_t* aad, size_t aadLen,
                            const uint8_t* cipher, size_t plainLen,
                            const uint8_t tag[16], uint8_t* plain)
{
    if (key == nullptr || nonce == nullptr || cipher == nullptr ||
        tag == nullptr || plain == nullptr) {
        return false;
    }
    if (aad == nullptr && aadLen != 0) return false;

    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(&gcm, plainLen,
                                      nonce, 12, aad, aadLen,
                                      tag, 16, cipher, plain);
    }
    mbedtls_gcm_free(&gcm);
    return rc == 0;
}

bool identityWrapRandom(uint8_t nonce[12])
{
    if (nonce == nullptr) return false;
    return toothRngFill(nonce, 12) == TOOTH_RNG_OK;
}

}  // namespace toothpaste
