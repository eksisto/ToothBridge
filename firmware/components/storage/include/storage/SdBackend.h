#pragma once

#include <cstdint>

#include "storage/BlockDevice.h"
#include "storage/StorageError.h"

namespace storage {

// Everything a card backend needs from the platform. The device fills these
// with the SDMMC driver; a host test fills them with a memory card.
//
//   init          configures the slot and initializes the card
//                 (sdmmc_host_init, sdmmc_host_init_slot, sdmmc_card_init).
//                 Returns a StorageError value.
//   sector_count  capacity in 512-byte sectors.
//   read/write    whole sectors. A false return means the transfer is not
//                 usable, not "some of it succeeded".
//   sync          completes pending writes; may be null when the medium has no
//                 write cache.
struct SdCardOps {
  void* ctx = nullptr;
  int (*init)(void* ctx) = nullptr;
  uint32_t (*sector_count)(void* ctx) = nullptr;
  bool (*read)(void* ctx, uint32_t lba, void* dst, uint32_t count) = nullptr;
  bool (*write)(void* ctx, uint32_t lba, const void* src, uint32_t count) = nullptr;
  bool (*sync)(void* ctx) = nullptr;
};

// The SD card as a BlockDevice.
//
// This class is deliberately thin: it calls init once, caches the capacity and
// forwards sector I/O. Volume selection and formatting live in StorageManager,
// so a host test can run those paths without an SDMMC driver and the driver
// code carries no policy.
class SdBackend final : public BlockDevice {
 public:
  explicit SdBackend(SdCardOps ops);

  // Runs ops.init and caches the capacity. Returns kStorageOk, or the error
  // init reported (kStorageErrIo when it reports a generic failure,
  // kStorageErrNoMedium when no card answered).
  int init();

  uint32_t sectorCount() const override;
  bool read(uint32_t lba, void* dst, uint32_t count) override;
  bool write(uint32_t lba, const void* src, uint32_t count) override;
  bool sync() override;

  bool ready() const { return ready_; }

 private:
  bool inRange(uint32_t lba, uint32_t count) const;

  SdCardOps ops_;
  uint32_t sectors_ = 0;
  bool ready_ = false;
};

}  // namespace storage
