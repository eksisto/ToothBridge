#pragma once

#include <mutex>

#include "storage/BlockDevice.h"
#include "storage/StorageCrypto.h"

namespace storage {

// Encrypts and decrypts a region of a ciphertext BlockDevice.
//
// FatFS, the USB MSC read callback and the file writer all go through this
// class; none of them ever sees ciphertext, and nothing that skips this class
// can read the medium. The default region covers sectors [0, volume_sectors),
// where
//
//   volume_sectors = backend->sectorCount() - kHeaderSectors
//
// so the header area is neither writable nor readable through this interface.
// A second instance covers the staging area with an explicit base sector, so
// its XTS tweaks use the physical LBA while its callers index from zero.
class SecureBlockDevice {
 public:
  // Sectors per internal bounce buffer. 8 * 512 B keeps the working set small
  // while still amortising the backend call for MSC's 4 KB reads.
  static constexpr uint32_t kChunkSectors = 8;

  SecureBlockDevice() = default;
  ~SecureBlockDevice();
  SecureBlockDevice(const SecureBlockDevice&) = delete;
  SecureBlockDevice& operator=(const SecureBlockDevice&) = delete;

  // Installs the volume key and the default geometry (the volume). See the
  // overload below for the staging view.
  bool begin(BlockDevice* backend, XtsCipher* cipher,
             const uint8_t volume_id[kVolumeIdBytes],
             const uint8_t volume_key[kXtsKeyBytes]);

  // Installs the volume key and a region of `sector_count` sectors that starts
  // at the physical sector `first_sector`. The XTS tweak is built from
  // `first_sector + lba`, so two regions of the same volume never encrypt a
  // sector with the same tweak even when both are addressed from zero.
  //
  // `cipher` is shared between the volume and the staging view, so every call
  // must be serialized by the owner (StorageManager holds one recursive lock
  // around all sector I/O).
  bool begin(BlockDevice* backend, XtsCipher* cipher,
             const uint8_t volume_id[kVolumeIdBytes],
             const uint8_t volume_key[kXtsKeyBytes], uint32_t first_sector,
             uint32_t sector_count);

  // Drops the key and detaches from the backend. Safe to call twice.
  void end();

  bool ready() const { return backend_ != nullptr; }
  uint32_t volumeSectors() const { return sector_count_; }
  // Physical sector the first logical sector maps to. Zero for the volume.
  uint32_t firstSector() const { return first_sector_; }

  bool read(uint32_t lba, void* dst, uint32_t count);
  bool write(uint32_t lba, const void* src, uint32_t count);
  bool sync();

  // tweak = volume_id[0..8) || le64(lba). Exposed for tests that compare the
  // ciphertext against a reference implementation.
  //
  // The 64-bit parameter is deliberate: IEEE 1619 defines the second tweak half
  // as a 64-bit little-endian block number, and an LBA that silently truncated
  // to 32 bits would reuse tweaks past 2 TiB. Callers holding a 32-bit LBA
  // widen implicitly, which is the safe direction.
  static void TweakFor(const uint8_t volume_id[kVolumeIdBytes], uint64_t lba,
                       uint8_t out[kXtsTweakBytes]);

 private:
  bool inRange(uint32_t lba, uint32_t count) const;
  void endLocked();

  std::mutex mutex_;
  BlockDevice* backend_ = nullptr;
  XtsCipher* cipher_ = nullptr;
  uint32_t first_sector_ = 0;
  uint32_t sector_count_ = 0;
  uint8_t volume_prefix_[8] = {};
  uint8_t chunk_[kChunkSectors * kSectorSize] = {};
};

}  // namespace storage
