#include "storage/InternalBackend.h"

#include <algorithm>
#include <cstring>

namespace storage {

InternalBackend::InternalBackend(FlashRegion* region) : region_(region)
{
  // The cache is a fixed kEraseBlockBytes array, so a region with a different
  // erase block cannot be served by it; neither can one whose size is not a
  // whole number of blocks, because eraseAll() would be left with a partial
  // tail block it can never erase.
  if (region_ != nullptr) {
    block_bytes_ = region_->eraseBlockBytes();
    sectors_per_block_ = block_bytes_ / kSectorSize;
    const bool geometry_ok = block_bytes_ == sizeof(cache_) &&
                             region_->sizeBytes() >= block_bytes_ &&
                             region_->sizeBytes() % block_bytes_ == 0;
    if (!geometry_ok) {
      region_ = nullptr;
    }
  }
}

InternalBackend::~InternalBackend()
{
  sync();
}

uint32_t InternalBackend::sectorCount() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (region_ == nullptr) {
    return 0;
  }
  return region_->sizeBytes() / kSectorSize;
}

bool InternalBackend::inRange(uint32_t lba, uint32_t count) const
{
  if (count == 0) {
    return true;
  }
  const uint32_t sectors = region_->sizeBytes() / kSectorSize;
  if (lba >= sectors) {
    return false;
  }
  return count <= sectors - lba;
}

bool InternalBackend::loadBlockLocked(uint32_t block)
{
  if (cache_block_ == block) {
    return true;
  }
  if (!flushLocked()) {
    return false;
  }
  if (!region_->read(block * block_bytes_, cache_, block_bytes_)) {
    cache_block_ = UINT32_MAX;
    return false;
  }
  cache_block_ = block;
  cache_dirty_ = false;
  return true;
}

bool InternalBackend::flushLocked()
{
  if (cache_block_ == UINT32_MAX || !cache_dirty_) {
    return true;
  }
  const uint32_t offset = cache_block_ * block_bytes_;
  if (!region_->erase(offset)) {
    return false;
  }
  if (!region_->write(offset, cache_, block_bytes_)) {
    return false;
  }
  cache_dirty_ = false;
  return true;
}

bool InternalBackend::sync()
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (region_ == nullptr) {
    return false;
  }
  return flushLocked();
}

bool InternalBackend::hasPendingWrite() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return cache_dirty_;
}

bool InternalBackend::read(uint32_t lba, void* dst, uint32_t count)
{
  if (dst == nullptr && count != 0) {
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (region_ == nullptr || !inRange(lba, count)) {
    return false;
  }

  auto* out = static_cast<uint8_t*>(dst);
  while (count > 0) {
    const uint32_t block = lba / sectors_per_block_;
    const uint32_t in_block = lba % sectors_per_block_;
    const uint32_t avail = sectors_per_block_ - in_block;
    const uint32_t n = count < avail ? count : avail;

    // A dirty cached block holds the newest bytes: writes that have not reached
    // the medium yet. A clean one is nothing but a copy of the medium, so the
    // read goes to flash instead - that way a backend can never report bytes
    // the medium has lost, and a read back after sync() really verifies flash.
    if (cache_block_ == block && cache_dirty_) {
      std::memcpy(out, cache_ + in_block * kSectorSize, n * kSectorSize);
    } else if (!region_->read(lba * kSectorSize, out, n * kSectorSize)) {
      return false;
    }

    out += n * kSectorSize;
    lba += n;
    count -= n;
  }
  return true;
}

bool InternalBackend::write(uint32_t lba, const void* src, uint32_t count)
{
  if (src == nullptr && count != 0) {
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (region_ == nullptr || !inRange(lba, count)) {
    return false;
  }

  const auto* in = static_cast<const uint8_t*>(src);
  while (count > 0) {
    const uint32_t block = lba / sectors_per_block_;
    const uint32_t in_block = lba % sectors_per_block_;
    const uint32_t avail = sectors_per_block_ - in_block;
    const uint32_t n = count < avail ? count : avail;

    if (in_block == 0 && n == sectors_per_block_) {
      // The caller supplies the whole block, so there is nothing to preserve
      // and the 4 KB load would be wasted work. A dirty block still has to be
      // flushed before the cache is reused for a different one.
      if (cache_block_ != block && cache_dirty_ && !flushLocked()) {
        return false;
      }
      cache_block_ = block;
    } else if (!loadBlockLocked(block)) {
      return false;
    }
    std::memcpy(cache_ + in_block * kSectorSize, in, n * kSectorSize);
    cache_dirty_ = true;

    // Flush at block boundaries so the cache never holds more than one block
    // of unwritten data.
    if (in_block + n == sectors_per_block_ && !flushLocked()) {
      return false;
    }

    in += n * kSectorSize;
    lba += n;
    count -= n;
  }
  return true;
}

bool InternalBackend::rawRead(uint32_t lba, void* dst, uint32_t count)
{
  if (dst == nullptr && count != 0) {
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (region_ == nullptr || !inRange(lba, count)) {
    return false;
  }
  // A dirty data block must reach the medium before raw bytes are read, so the
  // two views never disagree.
  if (!flushLocked()) {
    return false;
  }
  return region_->read(lba * kSectorSize, dst, count * kSectorSize);
}

bool InternalBackend::rawWrite(uint32_t lba, const void* src, uint32_t count)
{
  if (src == nullptr && count != 0) {
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (region_ == nullptr || !inRange(lba, count)) {
    return false;
  }
  // A pending write must reach the medium first, and the cache must not outlive
  // this call either: if it fails halfway through a block, a cached copy that
  // no longer matches flash would let a later write() rebuild the block from
  // stale bytes and undo what this call already programmed. inRange() treats a
  // zero-length call as valid, so bail out before touching any block.
  if (!flushLocked()) {
    return false;
  }
  cache_block_ = UINT32_MAX;
  cache_dirty_ = false;
  if (count == 0) {
    return true;
  }

  const auto* in = static_cast<const uint8_t*>(src);
  const uint32_t end_lba = lba + count;
  const uint32_t last_block = (end_lba - 1) / sectors_per_block_;

  // Erase happens per block, so every block in range is rebuilt: read it,
  // overwrite only the sectors the caller supplied, erase, program. The rest of
  // the block keeps its previous contents, which matters because the header
  // copies share a block at the end of the partition.
  for (uint32_t block = lba / sectors_per_block_; block <= last_block; block++) {
    const uint32_t block_lba = block * sectors_per_block_;
    const uint32_t block_offset = block * block_bytes_;
    // Sector range of the caller's data that falls inside this block.
    const uint32_t lo = std::max(lba, block_lba);
    const uint32_t hi = std::min(end_lba, block_lba + sectors_per_block_);

    if (!region_->read(block_offset, cache_, block_bytes_)) {
      return false;
    }
    std::memcpy(cache_ + (lo - block_lba) * kSectorSize,
                in + (lo - lba) * kSectorSize, (hi - lo) * kSectorSize);

    if (!region_->erase(block_offset)) {
      return false;
    }
    if (!region_->write(block_offset, cache_, block_bytes_)) {
      return false;
    }
  }

  return true;
}

bool InternalBackend::eraseAll()
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (region_ == nullptr) {
    return false;
  }

  cache_block_ = UINT32_MAX;
  cache_dirty_ = false;

  // The constructor rejects a region that is not a whole number of erase
  // blocks, so counting blocks cannot leave an unerasable tail behind.
  const uint32_t blocks = region_->sizeBytes() / block_bytes_;
  for (uint32_t block = 0; block < blocks; block++) {
    if (!region_->erase(block * block_bytes_)) {
      return false;
    }
  }
  return true;
}

}  // namespace storage
