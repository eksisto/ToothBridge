#pragma once

#include <cstdint>
#include <mutex>

#include "storage/BlockDevice.h"

namespace storage {

// Erase granularity of the internal flash this backend sits on. Both the cache
// buffer and the geometry checks are sized from it, so there is exactly one
// number to change: ESP32-S3 flash erases 4 KB at a time.
inline constexpr uint32_t kEraseBlockBytes = 4096;

// Raw byte access to a flash partition.
//
// Flash can only be programmed after an erase, and erase granularity is 4 KB,
// so this interface exposes erase separately from write. InternalBackend turns
// that into 512-byte sector semantics. Splitting it out keeps the read-modify-
// write logic free of esp_partition and testable on a host.
class FlashRegion {
 public:
  virtual ~FlashRegion() = default;

  virtual uint32_t sizeBytes() const = 0;

  // Reads len bytes at offset. No alignment requirement.
  virtual bool read(uint32_t offset, void* dst, uint32_t len) = 0;

  // Programs len bytes at offset. The target range must already be erased.
  virtual bool write(uint32_t offset, const void* src, uint32_t len) = 0;

  // Erases the 4 KB block containing offset. offset must be block aligned.
  virtual bool erase(uint32_t offset) = 0;

  // Size of one erase block.
  virtual uint32_t eraseBlockBytes() const { return kEraseBlockBytes; }
};

// Presents a flash partition as 512-byte sectors.
//
// FatFS and the MSC read callback both rewrite single sectors while flash can
// only be erased in 4 KB blocks, so writes go through one 4 KB cache block:
// load, patch, erase, program. Reads of the dirty block are served from the
// cache, so a read after a write returns what the caller just wrote even before
// the flush reaches the medium. Reads of a clean block go to the medium, so the
// backend never reports bytes the medium no longer holds - a header copy read
// back after sync() really is read from flash.
//
// The volume header currently goes through read()/write()/sync() like any other
// sector: VolumeHeaderStore writes one sector per copy. rawRead/rawWrite exist
// for the paths that must bypass the cache (format, rebuild); nothing calls them
// yet - docs/SD_STORAGE_PLAN.md 5.5 describes the header path as raw, which is
// still the design goal, not what the code does today.
class InternalBackend final : public BlockDevice {
 public:
  explicit InternalBackend(FlashRegion* region);
  ~InternalBackend() override;
  InternalBackend(const InternalBackend&) = delete;
  InternalBackend& operator=(const InternalBackend&) = delete;

  uint32_t sectorCount() const override;
  bool read(uint32_t lba, void* dst, uint32_t count) override;
  bool write(uint32_t lba, const void* src, uint32_t count) override;
  bool sync() override;

  // Sector access that skips the cache. Any pending cached write is flushed
  // first so the medium is consistent with what readers have seen.
  bool rawRead(uint32_t lba, void* dst, uint32_t count);

  // Erases every block covering the range, then programs the given sectors.
  // The remainder of the erased blocks reads back as 0xFF.
  bool rawWrite(uint32_t lba, const void* src, uint32_t count);

  // Erases the whole partition and invalidates the cache. Used when rebuilding
  // an internal volume so no old ciphertext survives.
  bool eraseAll();

  bool hasPendingWrite() const;

  // True when the constructor accepted the region: erase block is
  // kEraseBlockBytes and the partition holds a whole number of them. A backend
  // built on any other region reports sectorCount() == 0 and fails every call,
  // so a caller can diagnose "wrong geometry" instead of "empty disk".
  bool valid() const { return region_ != nullptr; }

 private:
  bool inRange(uint32_t lba, uint32_t count) const;
  bool flushLocked();
  bool loadBlockLocked(uint32_t block);

  mutable std::mutex mutex_;
  FlashRegion* region_ = nullptr;
  uint32_t block_bytes_ = kEraseBlockBytes;
  uint32_t sectors_per_block_ = kEraseBlockBytes / kSectorSize;

  uint32_t cache_block_ = UINT32_MAX;
  bool cache_dirty_ = false;
  // The cached block, and the scratch buffer rawWrite rebuilds a block in when
  // that block is not the cached one. Aligned because flash programming reads
  // this buffer directly and the array would otherwise only promise byte
  // alignment to the SPI write path.
  alignas(8) uint8_t cache_[kEraseBlockBytes] = {};
};

}  // namespace storage
