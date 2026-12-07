#pragma once

#include "storage/StorageCrypto.h"

// ESP-IDF maps the mbedTLS AES-XTS API onto the hardware-backed esp_aes_xts_*
// through port/include/aes_alt.h, so this file compiles against the same
// mbedtls headers on the device and on a host test build.
#include "mbedtls/aes.h"

namespace storage {

// AES-256-XTS over one 512-byte sector per call.
class MbedTlsXtsCipher final : public XtsCipher {
 public:
  MbedTlsXtsCipher();
  ~MbedTlsXtsCipher() override;
  MbedTlsXtsCipher(const MbedTlsXtsCipher&) = delete;
  MbedTlsXtsCipher& operator=(const MbedTlsXtsCipher&) = delete;

  bool setKey(const uint8_t key[kXtsKeyBytes]) override;
  bool crypt(Direction direction, const uint8_t tweak[kXtsTweakBytes],
             uint8_t sector[kSectorSize]) override;
  void clear() override;

 private:
  mbedtls_aes_xts_context encrypt_;
  mbedtls_aes_xts_context decrypt_;
  bool key_set_ = false;
};

// HKDF-SHA256 + AES-256-GCM, as described in storage/StorageCrypto.h.
class MbedTlsKeyWrapper final : public KeyWrapper {
 public:
  explicit MbedTlsKeyWrapper(const uint8_t master_key[kMasterKeyBytes]);
  ~MbedTlsKeyWrapper() override;
  MbedTlsKeyWrapper(const MbedTlsKeyWrapper&) = delete;
  MbedTlsKeyWrapper& operator=(const MbedTlsKeyWrapper&) = delete;

  bool wrap(const uint8_t salt[kHkdfSaltBytes],
            const uint8_t nonce[kGcmNonceBytes],
            const uint8_t aad[kHeaderAadBytes],
            const uint8_t key[kXtsKeyBytes],
            uint8_t wrapped[kXtsKeyBytes],
            uint8_t tag[kGcmTagBytes]) override;

  bool unwrap(const uint8_t salt[kHkdfSaltBytes],
              const uint8_t nonce[kGcmNonceBytes],
              const uint8_t aad[kHeaderAadBytes],
              const uint8_t wrapped[kXtsKeyBytes],
              const uint8_t tag[kGcmTagBytes],
              uint8_t key[kXtsKeyBytes]) override;

  // KEK = HKDF-SHA256(master, salt, kKekInfo, 32). Exposed so the boot
  // self-test can check it against the RFC 5869 vector.
  bool deriveKek(const uint8_t salt[kHkdfSaltBytes], uint8_t out[32]);

  // RFC 5869 HKDF-SHA256 over arbitrary inputs. Exposed for the self-test.
  static bool hkdfSha256(const uint8_t* salt, size_t salt_len,
                         const uint8_t* ikm, size_t ikm_len,
                         const uint8_t* info, size_t info_len, uint8_t* out,
                         size_t out_len);

 private:
  uint8_t master_[kMasterKeyBytes];
};

}  // namespace storage
