#pragma once

#include <cstdint>

#include "storage/BlockDevice.h"
#include "storage/StorageCrypto.h"

namespace storage {

// Layout of the volume header area, at the end of the backend:
//
//   LBA 0 .. volume_sectors-1        volume data, encrypted
//   LBA volume_sectors .. +staging-1   staging area, encrypted (SD only)
//   LBA N-16 .. N-9                  header copy A
//   LBA N-8  .. N-1                  header copy B
//
// N = backend->sectorCount(). Only the first sector of each 8-sector copy is
// used; A and B sit in different 4 KB erase blocks, so a power cut while
// updating one cannot damage the other. The host and FatFS only ever see
// sectors [0, volume_sectors), so neither the header nor the staging area ever
// shows up in the volume.
inline constexpr uint32_t kHeaderSectors = 16;
inline constexpr uint32_t kHeaderCopySectors = 8;
inline constexpr uint32_t kHeaderBytes = 512;
inline constexpr uint16_t kHeaderVersion = 2;
inline constexpr char kHeaderMagic[8] = {'T', 'B', 'S', 'T', 'O', 'R', '0', '1'};
inline constexpr uint16_t kHeaderCipherXtsAes256 = 1;

// Sectors left for the volume on a backend of `backend_sectors` sectors, with
// `staging_sectors` reserved between the volume and the header area.
//
// This is the only place the reserved areas are subtracted. SecureBlockDevice
// derives its geometry through it, StorageManager sizes the staging view here
// and mscSpike reports the result to the host, so none of them can address
// sectors another one has reserved.
constexpr uint32_t VolumeSectors(uint32_t backend_sectors,
                                 uint32_t staging_sectors = 0)
{
  if (staging_sectors >= backend_sectors) {
    return 0;
  }
  const uint32_t after_staging = backend_sectors - staging_sectors;
  return after_staging > kHeaderSectors ? after_staging - kHeaderSectors : 0;
}

// Sector 0 of the staging area holds the journal; the file bytes start at
// sector 1. See storage/StagingArea.h for the record format.
inline constexpr uint32_t kStagingJournalSector = 0;
inline constexpr uint32_t kStagingFirstDataSector = 1;

// Sectors available for file bytes in a staging area of `staging_sectors`.
constexpr uint32_t StagingDataSectors(uint32_t staging_sectors)
{
  return staging_sectors > kStagingFirstDataSector
             ? staging_sectors - kStagingFirstDataSector
             : 0;
}

// Sectors the staging area may use on a medium of `backend_sectors`, given the
// configured maximum. A build with a different value cannot mount a volume
// another build formatted: the FAT's geometry and the reported volume size
// disagree, and the volume is reported as needing a format. That is why the
// size is part of the on-medium layout, not a free tuning knob.
//
// The result is a multiple of 8 sectors (4 KB) so the staging area starts on a
// 4 KB boundary, and never more than half the medium: a card that cannot hold
// the configured split gets no staging at all rather than a volume too small to
// be useful.
constexpr uint32_t StagingSectors(uint32_t backend_sectors, uint32_t configured)
{
  if (configured == 0) {
    return 0;
  }
  uint32_t staging = configured & ~7u;
  const uint32_t half = (backend_sectors / 2) & ~7u;
  if (staging > half) {
    staging = half;
  }
  if (VolumeSectors(backend_sectors, staging) == 0) {
    return 0;
  }
  return staging;
}

// flags field, offset 36. Every bit is covered by the GCM AAD, so clearing one
// requires rewrapping the volume key.
inline constexpr uint32_t kHeaderFlagDirty = 1u << 0;
inline constexpr uint32_t kHeaderFlagFormatting = 1u << 1;
// The data sectors did not go through this layer's software XTS: either the
// platform encrypts the medium below us (flash encryption on the internal
// partition), or the build sets TOOTHBRIDGE_STORAGE_ENCRYPT=n. Absent means the
// software-XTS layout. A volume written before this flag existed by a build
// that already skipped software XTS is therefore indistinguishable from a
// software-XTS one and asks for a format. StorageManager rejects the mismatch
// instead of mounting a FAT whose bytes are in the other layer.
inline constexpr uint32_t kHeaderFlagNoSoftwareXts = 1u << 2;

// The on-medium layout a volume was built with: the FAT volume's sector count
// and the staging area reserved behind it. Stored in the header and covered by
// the GCM AAD, so a build that reserves a different number of sectors rejects
// the volume as needing a format instead of mounting a FAT whose geometry no
// longer matches - which would let a staged transfer overwrite the tail of the
// old volume. Bump kHeaderVersion whenever the layout rules change; a v1
// header (pre-0.17.0) is rejected as "no volume" and reported for formatting.
struct VolumeGeometry {
  uint32_t volume_sectors = 0;
  uint32_t staging_sectors = 0;

  bool operator==(const VolumeGeometry& other) const
  {
    return volume_sectors == other.volume_sectors &&
           staging_sectors == other.staging_sectors;
  }
  bool operator!=(const VolumeGeometry& other) const
  {
    return !(*this == other);
  }
};

struct VolumeHeader {
  uint32_t seq = 0;
  uint32_t flags = 0;
  uint8_t volume_id[kVolumeIdBytes] = {};
  uint8_t hkdf_salt[kHkdfSaltBytes] = {};
  // Geometry the volume was formatted with. Compared against this build's
  // geometry before the volume is mounted.
  uint32_t volume_sectors = 0;
  uint32_t staging_sectors = 0;
  uint8_t gcm_nonce[kGcmNonceBytes] = {};
  uint8_t wrapped_key[kXtsKeyBytes] = {};
  uint8_t gcm_tag[kGcmTagBytes] = {};

  bool hasFlag(uint32_t flag) const { return (flags & flag) != 0; }
  VolumeGeometry geometry() const
  {
    return VolumeGeometry{volume_sectors, staging_sectors};
  }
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

// Parses the fixed fields without touching the wrapped key. A header whose
// magic, version, sizes or cipher do not match this build is rejected: the
// version bump that introduced the geometry fields is what makes a pre-0.17.0
// volume report as "no volume" instead of mounting a stale layout.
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

// Builds a header for `secrets` at the given sequence number, geometry and flag
// value. The nonce comes from DeriveNonce(seq), so callers cannot reuse one.
// A header is only ever written for a volume that has at least one sector;
// `geometry.volume_sectors == 0` is rejected instead of producing a header no
// manager would accept.
bool BuildHeader(const HeaderSecrets& secrets, const VolumeGeometry& geometry,
                 uint32_t seq, uint32_t flags, KeyWrapper& wrapper,
                 VolumeHeader* out);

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
  // `geometry` is recorded in the header and authenticated by the AAD: it is
  // the layout the filesystem is about to be built for, so a later build with
  // a different split refuses the volume at load time.
  //
  // Returns false once the sequence number is exhausted; the caller then has
  // to reformat, which mints a new volume key.
  bool store(const HeaderSecrets& secrets, const VolumeGeometry& geometry,
             uint32_t flags, VolumeHeader* out = nullptr);

  // sectorCount() - kHeaderSectors, i.e. everything above the header area.
  // StorageManager owns the real volume size (which also excludes the staging
  // area); this is the sanity bound used before a view is installed and by the
  // tests.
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
