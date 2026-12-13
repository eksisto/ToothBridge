#include "storage/SdBackend.h"

#include "storage/StorageError.h"
#include "storage/VolumeHeader.h"

namespace storage {

SdBackend::SdBackend(SdCardOps ops) : ops_(ops)
{
}

SdBackend::~SdBackend()
{
  // The next holder of the card (a reinsert, the format path) needs a stopped
  // bus. Leaving the host initialized keeps CLK running while the socket is
  // empty, and a card inserted into that state does not always answer the next
  // CMD0/CMD8 sequence, which shows up as send_scr timing out on re-plug.
  if (ops_.release != nullptr) {
    ops_.release(ops_.ctx);
  }
}

int SdBackend::init()
{
  ready_ = false;
  sectors_ = 0;
  if (ops_.init == nullptr || ops_.sector_count == nullptr ||
      ops_.read == nullptr || ops_.write == nullptr) {
    return kStorageErrUnsupported;
  }

  // A second init on the same backend (secure erase) must also start from a
  // stopped host instead of reusing whatever state the erase left behind.
  if (ops_.release != nullptr) {
    ops_.release(ops_.ctx);
  }

  const int err = ops_.init(ops_.ctx);
  if (err != kStorageOk) {
    return err;
  }

  sectors_ = ops_.sector_count(ops_.ctx);
  if (VolumeSectors(sectors_) == 0) {
    // Too small for the header area plus one sector. Same rule as the internal
    // backend: report unsupported instead of mounting a volume with no room.
    return kStorageErrUnsupported;
  }

  ready_ = true;
  return kStorageOk;
}

uint32_t SdBackend::sectorCount() const
{
  return ready_ ? sectors_ : 0;
}

bool SdBackend::inRange(uint32_t lba, uint32_t count) const
{
  if (count == 0) {
    return true;
  }
  if (lba >= sectors_) {
    return false;
  }
  return count <= sectors_ - lba;
}

bool SdBackend::read(uint32_t lba, void* dst, uint32_t count)
{
  if (!ready_ || (dst == nullptr && count != 0) || !inRange(lba, count)) {
    return false;
  }
  if (count == 0) {
    return true;
  }
  return ops_.read(ops_.ctx, lba, dst, count);
}

bool SdBackend::write(uint32_t lba, const void* src, uint32_t count)
{
  if (!ready_ || (src == nullptr && count != 0) || !inRange(lba, count)) {
    return false;
  }
  if (count == 0) {
    return true;
  }
  return ops_.write(ops_.ctx, lba, src, count);
}

bool SdBackend::sync()
{
  if (!ready_) {
    return false;
  }
  if (ops_.sync == nullptr) {
    return true;
  }
  return ops_.sync(ops_.ctx);
}

int SdBackend::erase(uint32_t first, uint32_t count)
{
  if (!ready_) {
    return kStorageErrNotReady;
  }
  if (ops_.erase == nullptr) {
    return kStorageErrUnsupported;
  }
  if (count == 0) {
    return kStorageOk;
  }
  if (first > sectors_ || count > sectors_ - first) {
    return kStorageErrRange;
  }
  return ops_.erase(ops_.ctx, first, count) ? kStorageOk : kStorageErrIo;
}

}  // namespace storage
