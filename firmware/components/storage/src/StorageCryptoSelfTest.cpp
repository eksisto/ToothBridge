#include "storage/StorageCryptoSelfTest.h"

#include <cstdio>
#include <cstring>

#include "storage/CryptoVectors.h"
#include "storage/MbedTlsCrypto.h"
#include "storage/VolumeHeader.h"

namespace storage {
namespace {

// Returns the offset of the first differing byte, or `len` when equal.
size_t firstDiff(const uint8_t* a, const uint8_t* b, size_t len)
{
  for (size_t i = 0; i < len; i++) {
    if (a[i] != b[i]) {
      return i;
    }
  }
  return len;
}

bool testXts(char* err, size_t errlen)
{
  MbedTlsXtsCipher cipher;
  if (!cipher.setKey(vectors::kXtsKey)) {
    std::snprintf(err, errlen, "xts: setKey failed");
    return false;
  }

  uint8_t sector[kSectorSize];
  std::memcpy(sector, vectors::kXtsPlaintext, sizeof(sector));
  if (!cipher.crypt(XtsCipher::Direction::kEncrypt, vectors::kXtsTweak, sector)) {
    std::snprintf(err, errlen, "xts: encrypt failed");
    return false;
  }
  size_t diff = firstDiff(sector, vectors::kXtsCiphertext, sizeof(sector));
  if (diff != sizeof(sector)) {
    std::snprintf(err, errlen, "xts: ciphertext differs at byte %u",
                  static_cast<unsigned>(diff));
    return false;
  }

  if (!cipher.crypt(XtsCipher::Direction::kDecrypt, vectors::kXtsTweak, sector)) {
    std::snprintf(err, errlen, "xts: decrypt failed");
    return false;
  }
  diff = firstDiff(sector, vectors::kXtsPlaintext, sizeof(sector));
  if (diff != sizeof(sector)) {
    std::snprintf(err, errlen, "xts: round trip differs at byte %u",
                  static_cast<unsigned>(diff));
    return false;
  }
  return true;
}

bool testHkdf(char* err, size_t errlen)
{
  uint8_t okm[sizeof(vectors::kRfc5869Output)];
  if (!MbedTlsKeyWrapper::hkdfSha256(
          vectors::kRfc5869Salt, sizeof(vectors::kRfc5869Salt),
          vectors::kRfc5869IkM, sizeof(vectors::kRfc5869IkM),
          vectors::kRfc5869Info, sizeof(vectors::kRfc5869Info), okm, sizeof(okm))) {
    std::snprintf(err, errlen, "hkdf: derive failed");
    return false;
  }
  const size_t diff = firstDiff(okm, vectors::kRfc5869Output, sizeof(okm));
  if (diff != sizeof(okm)) {
    std::snprintf(err, errlen, "hkdf: output differs at byte %u (RFC 5869 A.1)",
                  static_cast<unsigned>(diff));
    return false;
  }
  return true;
}

bool testHeaderWrap(char* err, size_t errlen)
{
  HeaderSecrets secrets;
  std::memcpy(secrets.volume_key, vectors::kVolumeKey, kXtsKeyBytes);
  std::memcpy(secrets.volume_id, vectors::kVolumeId, kVolumeIdBytes);
  std::memcpy(secrets.hkdf_salt, vectors::kHkdfSalt, kHkdfSaltBytes);

  // The nonce is derived from the sequence number, so the vector also pins
  // that rule: a build that drew random nonces would fail here.
  uint8_t nonce[kGcmNonceBytes];
  DeriveNonce(vectors::kGcmNonceSeq, nonce);
  size_t diff = firstDiff(nonce, vectors::kGcmNonce, kGcmNonceBytes);
  if (diff != kGcmNonceBytes) {
    std::snprintf(err, errlen, "header: derived nonce differs at byte %u",
                  static_cast<unsigned>(diff));
    return false;
  }

  MbedTlsKeyWrapper wrapper(vectors::kMasterKey);
  VolumeGeometry geometry;
  geometry.volume_sectors = vectors::kHeaderVolumeSectors;
  geometry.staging_sectors = vectors::kHeaderStagingSectors;
  VolumeHeader header;
  if (!BuildHeader(secrets, geometry, vectors::kHeaderSeq,
                   vectors::kHeaderFlags, wrapper, &header)) {
    std::snprintf(err, errlen, "header: wrap failed");
    return false;
  }

  diff = firstDiff(header.wrapped_key, vectors::kWrappedKey, kXtsKeyBytes);
  if (diff != kXtsKeyBytes) {
    std::snprintf(err, errlen, "header: wrapped key differs at byte %u",
                  static_cast<unsigned>(diff));
    return false;
  }
  diff = firstDiff(header.gcm_tag, vectors::kGcmTag, kGcmTagBytes);
  if (diff != kGcmTagBytes) {
    std::snprintf(err, errlen, "header: gcm tag differs at byte %u",
                  static_cast<unsigned>(diff));
    return false;
  }

  uint8_t key[kXtsKeyBytes];
  if (!UnwrapVolumeKey(header, wrapper, key)) {
    std::snprintf(err, errlen, "header: unwrap failed");
    return false;
  }
  diff = firstDiff(key, vectors::kVolumeKey, kXtsKeyBytes);
  secureZero(key, sizeof(key));
  if (diff != kXtsKeyBytes) {
    std::snprintf(err, errlen, "header: unwrapped key differs at byte %u",
                  static_cast<unsigned>(diff));
    return false;
  }

  // A flipped tag bit must not authenticate.
  VolumeHeader tampered = header;
  tampered.gcm_tag[0] ^= 0x01;
  if (UnwrapVolumeKey(tampered, wrapper, key)) {
    std::snprintf(err, errlen, "header: tampered tag authenticated");
    return false;
  }
  secureZero(key, sizeof(key));

  // A different master key must not open this header.
  uint8_t other_master[kMasterKeyBytes];
  std::memcpy(other_master, vectors::kMasterKey, sizeof(other_master));
  other_master[0] ^= 0xFF;
  MbedTlsKeyWrapper other(other_master);
  if (UnwrapVolumeKey(header, other, key)) {
    std::snprintf(err, errlen, "header: foreign master key authenticated");
    return false;
  }
  secureZero(key, sizeof(key));
  secureZero(&header, sizeof(header));
  secureZero(&secrets, sizeof(secrets));
  return true;
}

}  // namespace

bool runCryptoSelfTest(char* err, size_t errlen)
{
  if (err != nullptr && errlen > 0) {
    err[0] = '\0';
  }
  return testXts(err, errlen) && testHkdf(err, errlen) &&
         testHeaderWrap(err, errlen);
}

}  // namespace storage
