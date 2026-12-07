#include "storage/MbedTlsCrypto.h"

#include <cstring>

#include "sdkconfig.h"

#if !defined(CONFIG_MBEDTLS_HKDF_C)
#error "storage needs CONFIG_MBEDTLS_HKDF_C=y (select MBEDTLS_HKDF_C in Kconfig)"
#endif

#include "mbedtls/gcm.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"

namespace storage {
namespace {

constexpr size_t kKekBytes = 32;

}  // namespace

// ------------------------------------------------------------- XTS cipher ---

MbedTlsXtsCipher::MbedTlsXtsCipher()
{
  mbedtls_aes_xts_init(&encrypt_);
  mbedtls_aes_xts_init(&decrypt_);
}

MbedTlsXtsCipher::~MbedTlsXtsCipher()
{
  clear();
}

bool MbedTlsXtsCipher::setKey(const uint8_t key[kXtsKeyBytes])
{
  clear();
  // 512 bits = 64 bytes = two 256-bit keys. mbedTLS splits the buffer itself:
  // the first half encrypts the data, the second half encrypts the tweak.
  if (mbedtls_aes_xts_setkey_enc(&encrypt_, key, 512) != 0 ||
      mbedtls_aes_xts_setkey_dec(&decrypt_, key, 512) != 0) {
    clear();
    return false;
  }
  key_set_ = true;
  return true;
}

bool MbedTlsXtsCipher::crypt(Direction direction,
                             const uint8_t tweak[kXtsTweakBytes],
                             uint8_t sector[kSectorSize])
{
  // One call is one XTS data unit is one sector. Passing a larger length here
  // would silently make neighbours part of the same unit; the constant is the
  // only value this function knows.
  static_assert(kSectorSize % 16 == 0,
                "an XTS data unit must be a whole number of AES blocks");
  static_assert(kSectorSize <= (1u << 20) * 16u,
                "NIST SP 800-38E caps a data unit at 2^20 blocks");

  if (!key_set_) {
    return false;
  }
  const int mode = direction == Direction::kEncrypt ? MBEDTLS_AES_ENCRYPT
                                                    : MBEDTLS_AES_DECRYPT;
  mbedtls_aes_xts_context* ctx =
      direction == Direction::kEncrypt ? &encrypt_ : &decrypt_;
  return mbedtls_aes_crypt_xts(ctx, mode, kSectorSize, tweak, sector, sector) == 0;
}

void MbedTlsXtsCipher::clear()
{
  mbedtls_aes_xts_free(&encrypt_);
  mbedtls_aes_xts_free(&decrypt_);
  mbedtls_aes_xts_init(&encrypt_);
  mbedtls_aes_xts_init(&decrypt_);
  key_set_ = false;
}

// ------------------------------------------------------------- key wrap -----

MbedTlsKeyWrapper::MbedTlsKeyWrapper(const uint8_t master_key[kMasterKeyBytes])
{
  std::memcpy(master_, master_key, kMasterKeyBytes);
}

MbedTlsKeyWrapper::~MbedTlsKeyWrapper()
{
  secureZero(master_, sizeof(master_));
}

bool MbedTlsKeyWrapper::hkdfSha256(const uint8_t* salt, size_t salt_len,
                                   const uint8_t* ikm, size_t ikm_len,
                                   const uint8_t* info, size_t info_len,
                                   uint8_t* out, size_t out_len)
{
  const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (md == nullptr) {
    return false;
  }
  return mbedtls_hkdf(md, salt, salt_len, ikm, ikm_len, info, info_len, out,
                      out_len) == 0;
}

bool MbedTlsKeyWrapper::deriveKek(const uint8_t salt[kHkdfSaltBytes],
                                  uint8_t out[kKekBytes])
{
  return hkdfSha256(salt, kHkdfSaltBytes, master_, kMasterKeyBytes,
                    kKekInfo, kKekInfoBytes, out, kKekBytes);
}

bool MbedTlsKeyWrapper::wrap(const uint8_t salt[kHkdfSaltBytes],
                             const uint8_t nonce[kGcmNonceBytes],
                             const uint8_t aad[kHeaderAadBytes],
                             const uint8_t key[kXtsKeyBytes],
                             uint8_t wrapped[kXtsKeyBytes],
                             uint8_t tag[kGcmTagBytes])
{
  uint8_t kek[kKekBytes];
  if (!deriveKek(salt, kek)) {
    return false;
  }

  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  bool ok = false;
  if (mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, kek, kKekBytes * 8) == 0) {
    ok = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, kXtsKeyBytes, nonce,
                                   kGcmNonceBytes, aad, kHeaderAadBytes, key,
                                   wrapped, kGcmTagBytes, tag) == 0;
  }
  mbedtls_gcm_free(&gcm);
  secureZero(kek, sizeof(kek));
  return ok;
}

bool MbedTlsKeyWrapper::unwrap(const uint8_t salt[kHkdfSaltBytes],
                               const uint8_t nonce[kGcmNonceBytes],
                               const uint8_t aad[kHeaderAadBytes],
                               const uint8_t wrapped[kXtsKeyBytes],
                               const uint8_t tag[kGcmTagBytes],
                               uint8_t key[kXtsKeyBytes])
{
  uint8_t kek[kKekBytes];
  if (!deriveKek(salt, kek)) {
    return false;
  }

  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  bool ok = false;
  if (mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, kek, kKekBytes * 8) == 0) {
    ok = mbedtls_gcm_auth_decrypt(&gcm, kXtsKeyBytes, nonce, kGcmNonceBytes, aad,
                                  kHeaderAadBytes, tag, kGcmTagBytes, wrapped,
                                  key) == 0;
  }
  mbedtls_gcm_free(&gcm);
  secureZero(kek, sizeof(kek));
  if (!ok) {
    secureZero(key, kXtsKeyBytes);
  }
  return ok;
}

}  // namespace storage
