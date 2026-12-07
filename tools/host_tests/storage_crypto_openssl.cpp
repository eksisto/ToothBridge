#include "storage_crypto_openssl.h"

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/opensslv.h>

#include <algorithm>
#include <cstring>

#if OPENSSL_VERSION_NUMBER < 0x30000000L
#error "storage host tests need the OpenSSL 3 EVP_KDF API"
#endif

namespace storage::host {
namespace {

constexpr size_t kKekBytes = 32;

bool hkdfSha256(const uint8_t* salt, size_t salt_len, const uint8_t* ikm,
                size_t ikm_len, const uint8_t* info, size_t info_len,
                uint8_t* out, size_t out_len)
{
  bool ok = false;
  EVP_KDF* kdf = EVP_KDF_fetch(nullptr, "HKDF", nullptr);
  EVP_KDF_CTX* ctx = kdf != nullptr ? EVP_KDF_CTX_new(kdf) : nullptr;
  if (ctx != nullptr) {
    char digest[] = "SHA256";
    OSSL_PARAM params[5];
    params[0] = OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest, 0);
    params[1] = OSSL_PARAM_construct_octet_string(
        OSSL_KDF_PARAM_KEY, const_cast<uint8_t*>(ikm), ikm_len);
    params[2] = OSSL_PARAM_construct_octet_string(
        OSSL_KDF_PARAM_SALT, const_cast<uint8_t*>(salt), salt_len);
    params[3] = OSSL_PARAM_construct_octet_string(
        OSSL_KDF_PARAM_INFO, const_cast<uint8_t*>(info), info_len);
    params[4] = OSSL_PARAM_construct_end();
    ok = EVP_KDF_derive(ctx, out, out_len, params) > 0;
  }
  EVP_KDF_CTX_free(ctx);
  EVP_KDF_free(kdf);
  return ok;
}

// AES-256-GCM over `len` bytes with a 12-byte nonce and a 16-byte tag.
bool gcmCrypt(bool encrypt, const uint8_t* kek, const uint8_t* nonce,
              const uint8_t* aad, size_t aad_len, const uint8_t* in, size_t len,
              uint8_t* out, uint8_t* tag, size_t tag_len)
{
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) {
    return false;
  }

  bool ok = EVP_CipherInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr,
                              encrypt ? 1 : 0) == 1;
  ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN,
                                 static_cast<int>(kGcmNonceBytes), nullptr) == 1;
  ok = ok && EVP_CipherInit_ex(ctx, nullptr, nullptr, kek, nonce,
                               encrypt ? 1 : 0) == 1;

  int written = 0;
  if (ok && aad_len > 0) {
    ok = EVP_CipherUpdate(ctx, nullptr, &written, aad,
                          static_cast<int>(aad_len)) == 1;
  }
  if (ok) {
    ok = EVP_CipherUpdate(ctx, out, &written, in, static_cast<int>(len)) == 1;
  }

  // GCM emits its tag only after the final call, and it must be installed
  // before the final call when decrypting.
  if (ok && !encrypt) {
    ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG,
                             static_cast<int>(tag_len), tag) == 1;
  }
  int final_len = 0;
  uint8_t tail[16];
  if (ok) {
    ok = EVP_CipherFinal_ex(ctx, tail, &final_len) == 1 && final_len == 0;
  }
  if (ok && encrypt) {
    ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG,
                             static_cast<int>(tag_len), tag) == 1;
  }

  EVP_CIPHER_CTX_free(ctx);
  return ok;
}

bool deriveKek(const uint8_t master[kMasterKeyBytes],
               const uint8_t salt[kHkdfSaltBytes], uint8_t kek[kKekBytes])
{
  return hkdfSha256(salt, kHkdfSaltBytes, master, kMasterKeyBytes,
                    kKekInfo, kKekInfoBytes, kek, kKekBytes);
}

}  // namespace

// ------------------------------------------------------------------ XTS -----

OpenSslXtsCipher::~OpenSslXtsCipher()
{
  clear();
}

bool OpenSslXtsCipher::setKey(const uint8_t key[kXtsKeyBytes])
{
  clear();
  std::memcpy(key_, key, sizeof(key_));
  key_set_ = true;
  return true;
}

bool OpenSslXtsCipher::crypt(Direction direction,
                             const uint8_t tweak[kXtsTweakBytes],
                             uint8_t sector[kSectorSize])
{
  if (!key_set_) {
    return false;
  }

  // OpenSSL's XTS does not accept overlapping input and output, so copy the
  // sector first. The firmware path can work in place; this shim only has to
  // produce identical ciphertext.
  uint8_t in[kSectorSize];
  std::memcpy(in, sector, sizeof(in));

  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) {
    return false;
  }

  const int enc = direction == Direction::kEncrypt ? 1 : 0;
  bool ok = EVP_CipherInit_ex(ctx, EVP_aes_256_xts(), nullptr, key_, tweak, enc) == 1;
  ok = ok && EVP_CIPHER_CTX_set_padding(ctx, 0) == 1;

  int written = 0;
  int final_len = 0;
  if (ok) {
    ok = EVP_CipherUpdate(ctx, sector, &written, in, static_cast<int>(sizeof(in))) == 1;
  }
  if (ok) {
    ok = EVP_CipherFinal_ex(ctx, sector + written, &final_len) == 1;
  }
  EVP_CIPHER_CTX_free(ctx);
  return ok && static_cast<size_t>(written + final_len) == kSectorSize;
}

void OpenSslXtsCipher::clear()
{
  secureZero(key_, sizeof(key_));
  key_set_ = false;
}

// ------------------------------------------------------------- key wrap -----

OpenSslKeyWrapper::OpenSslKeyWrapper(const uint8_t master_key[kMasterKeyBytes])
{
  std::memcpy(master_, master_key, sizeof(master_));
}

OpenSslKeyWrapper::~OpenSslKeyWrapper()
{
  secureZero(master_, sizeof(master_));
}

bool OpenSslKeyWrapper::wrap(const uint8_t salt[kHkdfSaltBytes],
                             const uint8_t nonce[kGcmNonceBytes],
                             const uint8_t aad[kHeaderAadBytes],
                             const uint8_t key[kXtsKeyBytes],
                             uint8_t wrapped[kXtsKeyBytes],
                             uint8_t tag[kGcmTagBytes])
{
  uint8_t kek[kKekBytes];
  if (!deriveKek(master_, salt, kek)) {
    return false;
  }
  const bool ok = gcmCrypt(true, kek, nonce, aad, kHeaderAadBytes, key,
                           kXtsKeyBytes, wrapped, tag, kGcmTagBytes);
  secureZero(kek, sizeof(kek));
  return ok;
}

bool OpenSslKeyWrapper::unwrap(const uint8_t salt[kHkdfSaltBytes],
                               const uint8_t nonce[kGcmNonceBytes],
                               const uint8_t aad[kHeaderAadBytes],
                               const uint8_t wrapped[kXtsKeyBytes],
                               const uint8_t tag[kGcmTagBytes],
                               uint8_t key[kXtsKeyBytes])
{
  uint8_t kek[kKekBytes];
  if (!deriveKek(master_, salt, kek)) {
    return false;
  }
  const bool ok = gcmCrypt(false, kek, nonce, aad, kHeaderAadBytes, wrapped,
                           kXtsKeyBytes, key, const_cast<uint8_t*>(tag),
                           kGcmTagBytes);
  secureZero(kek, sizeof(kek));
  if (!ok) {
    secureZero(key, kXtsKeyBytes);
  }
  return ok;
}

}  // namespace storage::host
