#pragma once

#include <cstdint>

#include "storage/BlockDevice.h"
#include "storage/StorageCrypto.h"

namespace storage {

// Layout of the volume header area, at the end of the backend:
//
//   LBA 0 .. volume_sectors-1        volume data, encrypted
//   LBA N-16 .. N-9                  header copy A
//   LBA N-8  .. N-1                  header copy B
//
// N = backend->sectorCount(). Only the first sector of each 8-sector copy is
// used; A and B sit in different 4 KB erase blocks, so a power cut while
// updating one cannot damage the other. The host and FatFS only ever see
// sectors [0, volume_sectors), so the header never shows up in the volume.
inline constexpr uint32_t kHeaderSectors = 16;
inline constexpr uint32_t kHeaderCopySectors = 8;
inline constexpr uint32_t kHeaderBytes = 512;
inline constexpr uint16_t kHeaderVersion = 1;
inline constexpr char kHeaderMagic[8] = {'T', 'B', 'S', 'T', 'O', 'R', '0', '1'};
inline constexpr uint16_t kHeaderCipherXtsAes256 = 1;

// Sectors left for the volume on a backend of `backend_sectors` sectors.
//
// This is the only place the header area is subtracted. SecureBlockDevice and
// VolumeHeaderStore both derive their geometry through it, so the two cannot
// drift apart and let one of them address sectors the other reserves.
constexpr uint32_t VolumeSectors(uint32_t backend_sectors)
{
  return backend_sectors > kHeaderSectors ? backend_sectors - kHeaderSectors
                                          : 0;
}

// flags field, offset 36. Both bits are covered by the GCM AAD, so clearing
// them requires rewrapping the volume key.
inline constexpr uint32_t kHeaderFlagDirty = 1u << 0;
inline constexpr uint32_t kHeaderFlagFormatting = 1u << 1;

struct VolumeHeader {
  uint32_t seq = 0;
  uint32_t flags = 0;
  uint8_t volume_id[kVolumeIdBytes] = {};
  uint8_t hkdf_salt[kHkdfSaltBytes] = {};
  uint8_t gcm_nonce[kGcmNonceBytes] = {};
  uint8_t wrapped_key[kXtsKeyBytes] = {};
  uint8_t gcm_tag[kGcmTagBytes] = {};

  bool hasFlag(uint32_t flag) const { return (flags & flag) != 0; }
};

// Random values for one header. It is a struct rather than a call to
// esp_fill_random() so tests can pin every byte.
//
// There is deliberately no nonce here: it is derived from the sequence number
// (see DeriveNonce), so no caller can make two copies share one.
struct HeaderSecrets {
  uint8_t volume_key[kXtsKeyBytes] = {};  // plaintext; never written as-is
  uint8_t volume_id[kVolumeIdBytes] = {};
  uint8_t hkdf_salt[kHkdfSaltBytes] = {};
};

enum class HeaderDecode {
  kOk,
  kInvalid,  // magic, version, sizes or cipher do not match this build
};

// Serializes a header into its 512-byte on-medium form. The reserved tail is
// always zero. Field offsets follow docs/SD_STORAGE_PLAN.md 5.3.
void EncodeHeader(const VolumeHeader& header, uint8_t out[kHeaderBytes]);

// Parses the fixed fields without touching the wrapped key.
HeaderDecode DecodeHeader(const uint8_t in[kHeaderBytes], VolumeHeader* out);

// GCM nonce of the header copy with this sequence number:
//
//   nonce = le32(seq) || zeros
//
// A GCM nonce must be unique per key, and nothing else. Deriving it from `seq`
// - which VolumeHeaderStore::store() keeps monotonic - makes reuse impossible
// instead of relying on every caller to mint fresh randomness. It also means a
// volume whose salt never changes still never repeats a nonce.
//
// Reusing one nonce for two headers is what makes a header pair leak the GCM
// authentication key, so this is a security property, not a style choice.
void DeriveNonce(uint32_t seq, uint8_t out[kGcmNonceBytes]);

// Builds a header for `secrets` at the given sequence number and flag value.
// The nonce comes from DeriveNonce(seq), so callers cannot reuse one.
bool BuildHeader(const HeaderSecrets& secrets, uint32_t seq, uint32_t flags,
                 KeyWrapper& wrapper, VolumeHeader* out);

// Authenticates the header and returns the plaintext volume key. Returns false
// when the header was made by another device or any AAD-protected field or the
// wrapped key was modified.
bool UnwrapVolumeKey(const VolumeHeader& header, KeyWrapper& wrapper,
                     uint8_t key_out[kXtsKeyBytes]);

enum class HeaderSlot { kNone, kA, kB };

enum class HeaderLoad {
  kOk,          // a copy authenticated; *out holds the newest one
  kNoVolume,    // both copies decoded as "not a header" - a fresh volume
  kAuthFailed,  // at least one copy is well-formed but did not authenticate
  kIoError,     // the medium could not be read; the state is unknown
};

// Why this distinction matters: kNoVolume and kAuthFailed are judgements about
// the data and lead to "format it" / "this card belongs to another device".
// kIoError is a judgement about the bus and must not: a card that dropped off
// the bus or was yanked mid-read would otherwise look like a blank card and get
// formatted, destroying the user's data.

// Reads and writes the A/B header copies at the end of a backend.
//
// Write order follows docs/SD_STORAGE_PLAN.md 5.5: the stale copy first, the
// current one last, each read back and compared. A power cut between the two
// writes leaves one authentic copy behind. When only the flags change the
// volume key is the same in both copies, so the surviving copy still opens the
// volume; when the key changes (format) the volume is rewritten anyway.
class VolumeHeaderStore {
 public:
  VolumeHeaderStore(BlockDevice* backend, KeyWrapper* wrapper);

  HeaderLoad load(VolumeHeader* out, HeaderSlot* slot = nullptr);

  // Rewrites both copies with seq = newest+1 and seq = newest+2. To change
  // only the flags, pass the existing volume key and volume ID in `secrets`.
  // Each copy gets its own nonce (DeriveNonce), so the two never share one.
  //
  // Returns false once the sequence number is exhausted; the caller then has
  // to reformat, which mints a new volume key.
  bool store(const HeaderSecrets& secrets, uint32_t flags,
             VolumeHeader* out = nullptr);

  // Sectors available to the volume: sectorCount() - kHeaderSectors.
  uint32_t volumeSectors() const;

 private:
  enum class CopyState { kOk, kInvalid, kAuthFailed, kIoError };

  uint32_t slotSector(HeaderSlot slot) const;
  CopyState readCopy(HeaderSlot slot, VolumeHeader* out) const;
  bool writeAndVerify(HeaderSlot slot, const VolumeHeader& header);

  BlockDevice* backend_;
  KeyWrapper* wrapper_;
};

}  // namespace storage
