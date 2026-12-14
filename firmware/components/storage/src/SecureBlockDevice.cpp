#include "storage/SecureBlockDevice.h"

#include <cstring>

#include "storage/VolumeHeader.h"

namespace storage {

SecureBlockDevice::~SecureBlockDevice()
{
  end();
}

bool SecureBlockDevice::begin(BlockDevice* backend, XtsCipher* cipher,
                              const uint8_t volume_id[kVolumeIdBytes],
                              const uint8_t volume_key[kXtsKeyBytes])
{
  if (backend == nullptr) {
    return false;
  }
  return begin(backend, cipher, volume_id, volume_key, 0,
               VolumeSectors(backend->sectorCount()));
}

bool SecureBlockDevice::begin(BlockDevice* backend, XtsCipher* cipher,
                              const uint8_t volume_id[kVolumeIdBytes],
                              const uint8_t volume_key[kXtsKeyBytes],
                              uint32_t first_sector, uint32_t sector_count)
{
  std::lock_guard<std::mutex> lock(mutex_);
  endLocked();

  if (backend == nullptr || cipher == nullptr || sector_count == 0) {
    return false;
  }
  // The region must live inside the medium. Overflow-safe: first_sector is
  // compared before the sum is formed.
  const uint32_t backend_sectors = backend->sectorCount();
  if (first_sector >= backend_sectors ||
      sector_count > backend_sectors - first_sector) {
    return false;
  }
  if (!cipher->setKey(volume_key)) {
    return false;
  }

  backend_ = backend;
  cipher_ = cipher;
  first_sector_ = first_sector;
  sector_count_ = sector_count;
  // XTS tweaks only use the first 8 bytes of the volume ID; the rest is
  // reserved for future formats that need a longer tweak.
  std::memcpy(volume_prefix_, volume_id, sizeof(volume_prefix_));
  return true;
}

void SecureBlockDevice::end()
{
  std::lock_guard<std::mutex> lock(mutex_);
  endLocked();
}

void SecureBlockDevice::endLocked()
{
  if (cipher_ != nullptr) {
    cipher_->clear();
  }
  backend_ = nullptr;
  cipher_ = nullptr;
  first_sector_ = 0;
  sector_count_ = 0;
  secureZero(volume_prefix_, sizeof(volume_prefix_));
  secureZero(chunk_, sizeof(chunk_));
}

void SecureBlockDevice::TweakFor(const uint8_t volume_id[kVolumeIdBytes],
                                 uint64_t lba, uint8_t out[kXtsTweakBytes])
{
  std::memcpy(out, volume_id, 8);
  // 64-bit little-endian LBA in the second half, per IEEE 1619 / NIST SP 800-38E.
  for (int i = 0; i < 8; i++) {
    out[8 + i] = static_cast<uint8_t>((lba >> (8 * i)) & 0xFF);
  }
}

bool SecureBlockDevice::inRange(uint32_t lba, uint32_t count) const
{
  if (count == 0) {
    return true;
  }
  if (lba >= sector_count_) {
    return false;
  }
  return count <= sector_count_ - lba;
}

bool SecureBlockDevice::read(uint32_t lba, void* dst, uint32_t count)
{
  if (dst == nullptr && count != 0) {
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (backend_ == nullptr || !inRange(lba, count)) {
    return false;
  }

  auto* out = static_cast<uint8_t*>(dst);
  while (count > 0) {
    const uint32_t n = count < kChunkSectors ? count : kChunkSectors;
    // The caller's LBA is relative to this view; the medium address and the
    // tweak both use the physical one. Using `lba` for the backend read would
    // read the volume's own sectors for the staging view.
    const uint32_t physical = first_sector_ + lba;
    if (!backend_->read(physical, chunk_, n)) {
      return false;
    }
    for (uint32_t i = 0; i < n; i++) {
      uint8_t tweak[kXtsTweakBytes];
      TweakFor(volume_prefix_, static_cast<uint64_t>(physical) + i, tweak);
      if (!cipher_->crypt(XtsCipher::Direction::kDecrypt, tweak,
                          chunk_ + i * kSectorSize)) {
        return false;
      }
    }
    std::memcpy(out, chunk_, n * kSectorSize);
    out += n * kSectorSize;
    lba += n;
    count -= n;
  }
  return true;
}

bool SecureBlockDevice::write(uint32_t lba, const void* src, uint32_t count)
{
  if (src == nullptr && count != 0) {
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (backend_ == nullptr || !inRange(lba, count)) {
    return false;
  }

  const auto* in = static_cast<const uint8_t*>(src);
  while (count > 0) {
    const uint32_t n = count < kChunkSectors ? count : kChunkSectors;
    // Same split as read(): the write goes to the physical sector, the tweak
    // names it. Writing at `lba` was how the staging area's first sector ended
    // up replacing the volume's MBR.
    const uint32_t physical = first_sector_ + lba;
    std::memcpy(chunk_, in, n * kSectorSize);
    for (uint32_t i = 0; i < n; i++) {
      uint8_t tweak[kXtsTweakBytes];
      TweakFor(volume_prefix_, static_cast<uint64_t>(physical) + i, tweak);
      if (!cipher_->crypt(XtsCipher::Direction::kEncrypt, tweak,
                          chunk_ + i * kSectorSize)) {
        return false;
      }
    }
    if (!backend_->write(physical, chunk_, n)) {
      return false;
    }
    in += n * kSectorSize;
    lba += n;
    count -= n;
  }
  return true;
}

bool SecureBlockDevice::sync()
{
  std::lock_guard<std::mutex> lock(mutex_);
  return backend_ != nullptr && backend_->sync();
}

}  // namespace storage
