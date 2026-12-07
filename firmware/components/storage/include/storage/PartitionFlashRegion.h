#pragma once

#include "esp_partition.h"

#include "storage/InternalBackend.h"

namespace storage {

// Adapts an esp_partition to FlashRegion.
//
// Only built in firmware images: the host tests use
// tools/host_tests/storage_fake_flash.h, which enforces the NOR flash rules
// (erased cells read 0xFF, programming can only clear bits) that this adapter
// relies on esp_partition to provide.
//
// The erase block comes from the partition table rather than from the default:
// InternalBackend rejects a region its 4 KB cache cannot serve, and that check
// is only meaningful if this reports what esp_partition will actually do.
class PartitionFlashRegion final : public FlashRegion {
 public:
  explicit PartitionFlashRegion(const esp_partition_t* partition);

  uint32_t sizeBytes() const override;
  bool read(uint32_t offset, void* dst, uint32_t len) override;
  bool write(uint32_t offset, const void* src, uint32_t len) override;
  bool erase(uint32_t offset) override;
  uint32_t eraseBlockBytes() const override;

 private:
  const esp_partition_t* partition_ = nullptr;
};

}  // namespace storage
