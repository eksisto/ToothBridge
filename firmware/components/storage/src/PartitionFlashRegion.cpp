#include "storage/PartitionFlashRegion.h"

namespace storage {

PartitionFlashRegion::PartitionFlashRegion(const esp_partition_t* partition)
    : partition_(partition)
{
}

uint32_t PartitionFlashRegion::sizeBytes() const
{
  return partition_ != nullptr ? static_cast<uint32_t>(partition_->size) : 0;
}

uint32_t PartitionFlashRegion::eraseBlockBytes() const
{
  return partition_ != nullptr ? partition_->erase_size : kEraseBlockBytes;
}

bool PartitionFlashRegion::read(uint32_t offset, void* dst, uint32_t len)
{
  if (partition_ == nullptr) {
    return false;
  }
  if (static_cast<uint64_t>(offset) + len > partition_->size) {
    return false;
  }
  return esp_partition_read(partition_, offset, dst, len) == ESP_OK;
}

bool PartitionFlashRegion::write(uint32_t offset, const void* src, uint32_t len)
{
  if (partition_ == nullptr) {
    return false;
  }
  if (static_cast<uint64_t>(offset) + len > partition_->size) {
    return false;
  }
  return esp_partition_write(partition_, offset, src, len) == ESP_OK;
}

bool PartitionFlashRegion::erase(uint32_t offset)
{
  if (partition_ == nullptr) {
    return false;
  }
  const uint32_t block_bytes = eraseBlockBytes();
  if (block_bytes == 0 || offset % block_bytes != 0 ||
      static_cast<uint64_t>(offset) + block_bytes > partition_->size) {
    return false;
  }
  return esp_partition_erase_range(partition_, offset, block_bytes) == ESP_OK;
}

}  // namespace storage
