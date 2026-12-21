#include "identity_wrap_crypto.h"

#include <climits>
#include <cstring>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace toothpaste {

bool identityWrapHkdfSha256(const uint8_t* ikm, size_t ikmLen,
                            const uint8_t* salt, size_t saltLen,
                            const uint8_t* info, size_t infoLen,
                            uint8_t out[32])
{
    if (ikm == nullptr || salt == nullptr || out == nullptr) return false;
    if (info == nullptr && infoLen != 0) return false;
    if (saltLen > INT_MAX || ikmLen > INT_MAX || infoLen > 511) return false;

    // Extract: PRK = HMAC-SHA256(salt, IKM).
    uint8_t prk[32];
    unsigned int prkLen = 0;
    if (HMAC(EVP_sha256(), salt, static_cast<int>(saltLen),
             ikm, ikmLen, prk, &prkLen) == nullptr || prkLen != 32) {
        return false;
    }

    // Expand one block: T(1) = HMAC-SHA256(PRK, info || 0x01).
    uint8_t msg[512];
    if (infoLen > 0) memcpy(msg, info, infoLen);
    msg[infoLen] = 0x01;
    unsigned int outLen = 0;
    const bool ok = HMAC(EVP_sha256(), prk, sizeof(prk),
                         msg, infoLen + 1, out, &outLen) != nullptr &&
                    outLen == 32;
    memset(prk, 0, sizeof(prk));
    memset(msg, 0, sizeof(msg));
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
    if (aadLen > INT_MAX || plainLen > INT_MAX) return false;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) return false;
    int len = 0;
    int total = 0;
    bool ok =
        EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
        EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, nonce) == 1;
    if (ok && aadLen > 0) {
        ok = EVP_EncryptUpdate(ctx, nullptr, &len, aad, static_cast<int>(aadLen)) == 1;
    }
    if (ok) {
        ok = EVP_EncryptUpdate(ctx, cipher, &len, plain,
                               static_cast<int>(plainLen)) == 1;
        total = len;
    }
    if (ok) {
        ok = EVP_EncryptFinal_ex(ctx, cipher + total, &len) == 1;
        total += len;
    }
    if (ok) {
        ok = total == static_cast<int>(plainLen) &&
             EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok;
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
    if (aadLen > INT_MAX || plainLen > INT_MAX) return false;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) return false;
    int len = 0;
    int total = 0;
    bool ok =
        EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) == 1 &&
        EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, nonce) == 1;
    if (ok && aadLen > 0) {
        ok = EVP_DecryptUpdate(ctx, nullptr, &len, aad, static_cast<int>(aadLen)) == 1;
    }
    if (ok) {
        ok = EVP_DecryptUpdate(ctx, plain, &len, cipher,
                               static_cast<int>(plainLen)) == 1;
        total = len;
    }
    if (ok) {
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16,
                                 const_cast<uint8_t*>(tag)) == 1;
    }
    if (ok) {
        ok = EVP_DecryptFinal_ex(ctx, plain + total, &len) == 1;
        total += len;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok || total != static_cast<int>(plainLen)) {
        memset(plain, 0, plainLen);
        return false;
    }
    return true;
}

bool identityWrapHostRandomFail = false;

bool identityWrapRandom(uint8_t nonce[12])
{
    if (nonce == nullptr) return false;
    if (identityWrapHostRandomFail) return false;
    return RAND_bytes(nonce, 12) == 1;
}

}  // namespace toothpaste
