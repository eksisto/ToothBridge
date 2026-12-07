#pragma once

#include <cstddef>
#include <cstdint>

namespace storage {

// Logical sector size used by every backend, by FatFS and by the USB MSC
// descriptor. SD cards, the internal flash partition and the RAM backend all
// present 512-byte sectors so the encryption layer never has to re-block data.
inline constexpr uint32_t kSectorSize = 512;

// A sector-addressed block device that holds ciphertext.
//
// Backends perform no encryption and no buffering beyond what their own medium
// needs (the internal flash backend merges 512-byte writes into 4 KB erase
// blocks). All I/O is whole sectors. A call that returns false may already have
// transferred some sectors; callers must treat the entire call as failed and
// must not assume the medium matches the buffer.
class BlockDevice {
 public:
  virtual ~BlockDevice() = default;

  virtual uint32_t sectorCount() const = 0;

  // Reads count sectors starting at lba into dst (count * kSectorSize bytes).
  virtual bool read(uint32_t lba, void* dst, uint32_t count) = 0;

  // Writes count sectors from src (count * kSectorSize bytes).
  virtual bool write(uint32_t lba, const void* src, uint32_t count) = 0;

  // Flushes buffered writes to the medium. Returns true when nothing was
  // pending either.
  virtual bool sync() { return true; }
};

}  // namespace storage
