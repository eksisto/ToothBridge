#pragma once

#include <cstddef>
#include <cstdint>

#include "storage/BlockDevice.h"

namespace storage {

inline constexpr size_t kMasterKeyBytes = 32;
inline constexpr size_t kVolumeIdBytes = 16;
inline constexpr size_t kXtsKeyBytes = 64;  // AES-256-XTS: two 256-bit keys
inline constexpr size_t kXtsTweakBytes = 16;
inline constexpr size_t kHkdfSaltBytes = 16;
inline constexpr size_t kGcmNonceBytes = 12;
inline constexpr size_t kGcmTagBytes = 16;

// AAD of the volume header: bytes 0..75 of the encoded header. Covers the
// layout fields too, so a header cannot be re-labelled as a different geometry
// without failing the key unwrap. Version 2 layout, see VolumeHeader.h.
inline constexpr size_t kHeaderAadBytes = 76;

// HKDF info string. Changing it re-keys every existing volume.
//
// Typed as bytes rather than char so the length cannot be confused with a
// NUL-terminated string: this is an HMAC input, not text.
inline constexpr uint8_t kKekInfo[] = {
    'T', 'o', 'o', 't', 'h', 'B', 'r', 'i', 'd', 'g', 'e', ' ',
    's', 't', 'o', 'r', 'a', 'g', 'e', ' ', 'K', 'E', 'K', ' ',
    'v', '1',
};
inline constexpr size_t kKekInfoBytes = sizeof(kKekInfo);

// AES-XTS over single 512-byte sectors.
//
// XTS is deterministic and tweakable: the same sector encrypted twice yields
// the same ciphertext, so a volume can be mounted without a per-sector IV
// table. The tweak must be unique per (volume, LBA). SecureBlockDevice builds
// it as volume_id[0..8) || le64(lba).
//
// A sector is one XTS data unit. Encrypting several sectors as a single data
// unit would corrupt the neighbours on every FatFS single-sector rewrite. The
// interface enforces that by construction: crypt() takes exactly one sector
// and has no count parameter, so a multi-sector data unit cannot be expressed.
class XtsCipher {
 public:
  enum class Direction { kEncrypt, kDecrypt };

  virtual ~XtsCipher() = default;

  // Installs the 64-byte volume key: key[0..32) for the data, key[32..64) for
  // the tweak. Replaces any previously installed key.
  virtual bool setKey(const uint8_t key[kXtsKeyBytes]) = 0;

  // Encrypts or decrypts exactly one sector in place. There is deliberately no
  // length or count argument: one call is one XTS data unit is one sector.
  virtual bool crypt(Direction direction, const uint8_t tweak[kXtsTweakBytes],
                     uint8_t sector[kSectorSize]) = 0;

  // Drops the key material held by this cipher.
  virtual void clear() = 0;
};

// Passes sectors through unchanged.
//
// Only for a medium that is encrypted below this layer, for example the
// optional flash-encryption variant whose partition table marks storage as
// encrypted. Selecting it on an unencrypted medium writes plaintext, so
// StorageManager chooses it per backend and never for a card.
class PassthroughXtsCipher final : public XtsCipher {
 public:
  bool setKey(const uint8_t key[kXtsKeyBytes]) override;
  bool crypt(Direction direction, const uint8_t tweak[kXtsTweakBytes],
             uint8_t sector[kSectorSize]) override;
  void clear() override;
};

// Wraps a volume key with the device master key:
//
//   KEK         = HKDF-SHA256(master_key, salt, kKekInfo, 32)
//   wrapped_key = AES-256-GCM(KEK, nonce, volume_key, aad)
//   tag         = GCM tag over aad and wrapped_key
//
// Only the wrapped key reaches the medium, so a stolen card carries no usable
// key. The master key never leaves the device; a card written by another
// device, or a header with an edited AAD, fails to unwrap.
class KeyWrapper {
 public:
  virtual ~KeyWrapper() = default;

  virtual bool wrap(const uint8_t salt[kHkdfSaltBytes],
                    const uint8_t nonce[kGcmNonceBytes],
                    const uint8_t aad[kHeaderAadBytes],
                    const uint8_t key[kXtsKeyBytes],
                    uint8_t wrapped[kXtsKeyBytes],
                    uint8_t tag[kGcmTagBytes]) = 0;

  virtual bool unwrap(const uint8_t salt[kHkdfSaltBytes],
                      const uint8_t nonce[kGcmNonceBytes],
                      const uint8_t aad[kHeaderAadBytes],
                      const uint8_t wrapped[kXtsKeyBytes],
                      const uint8_t tag[kGcmTagBytes],
                      uint8_t key[kXtsKeyBytes]) = 0;
};

// Zeroizes memory without letting the compiler drop the stores.
void secureZero(void* data, size_t len);

}  // namespace storage
