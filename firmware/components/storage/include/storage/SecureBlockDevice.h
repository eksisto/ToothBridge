#pragma once

#include <mutex>

#include "storage/BlockDevice.h"
#include "storage/StorageCrypto.h"

namespace storage {

// Encrypts and decrypts a volume in place on top of a ciphertext BlockDevice.
//
// FatFS, the USB MSC read callback and the file writer all go through this
// class; none of them ever sees ciphertext, and nothing that skips this class
// can read the medium. The volume covers sectors [0, volume_sectors), where
//
//   volume_sectors = backend->sectorCount() - kHeaderSectors
//
// so the header area is neither writable nor readable through this interface.
class SecureBlockDevice {
 public:
  // Sectors per internal bounce buffer. 8 * 512 B keeps the working set small
  // while still amortising the backend call for MSC's 4 KB reads.
  static constexpr uint32_t kChunkSectors = 8;

  SecureBlockDevice() = default;
  ~SecureBlockDevice();
  SecureBlockDevice(const SecureBlockDevice&) = delete;
  SecureBlockDevice& operator=(const SecureBlockDevice&) = delete;

  // Installs the volume key and geometry. `volume_id` must be the one from the
  // header the key was unwrapped from: it is part of every sector tweak.
  bool begin(BlockDevice* backend, XtsCipher* cipher,
             const uint8_t volume_id[kVolumeIdBytes],
             const uint8_t volume_key[kXtsKeyBytes]);

  // Drops the key and detaches from the backend. Safe to call twice.
  void end();

  bool ready() const { return backend_ != nullptr; }
  uint32_t volumeSectors() const { return volume_sectors_; }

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
  uint32_t volume_sectors_ = 0;
  uint8_t volume_prefix_[8] = {};
  uint8_t chunk_[kChunkSectors * kSectorSize] = {};
};

}  // namespace storage
