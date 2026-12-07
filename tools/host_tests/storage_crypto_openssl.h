#pragma once

#include "storage/StorageCrypto.h"

// Host-side implementations of the storage crypto interfaces, backed by
// OpenSSL. The firmware uses mbedTLS / the ESP32-S3 AES engine through
// storage/MbedTlsCrypto.h; both must agree with storage/CryptoVectors.h, which
// tools/storage_vectors.py generates from the spec with Python `cryptography`.
namespace storage::host {

class OpenSslXtsCipher final : public XtsCipher {
 public:
  OpenSslXtsCipher() = default;
  ~OpenSslXtsCipher() override;

  bool setKey(const uint8_t key[kXtsKeyBytes]) override;
  bool crypt(Direction direction, const uint8_t tweak[kXtsTweakBytes],
             uint8_t sector[kSectorSize]) override;
  void clear() override;

 private:
  uint8_t key_[kXtsKeyBytes] = {};
  bool key_set_ = false;
};

class OpenSslKeyWrapper final : public KeyWrapper {
 public:
  explicit OpenSslKeyWrapper(const uint8_t master_key[kMasterKeyBytes]);
  ~OpenSslKeyWrapper() override;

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

 private:
  uint8_t master_[kMasterKeyBytes] = {};
};

}  // namespace storage::host
