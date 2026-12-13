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
//   erase         asks the card to erase [first, first+count) (SD CMD38). Used
//                 only by the secure-erase format path. May be null: the
//                 backend then reports that secure erase is unsupported, and a
//                 normal format still works.
//   release       stops the host and returns the slot pins to GPIO. Called
//                 before init() and when the backend is destroyed. May be
//                 null: the backend then leaves the host state alone.
struct SdCardOps {
  void* ctx = nullptr;
  int (*init)(void* ctx) = nullptr;
  uint32_t (*sector_count)(void* ctx) = nullptr;
  bool (*read)(void* ctx, uint32_t lba, void* dst, uint32_t count) = nullptr;
  bool (*write)(void* ctx, uint32_t lba, const void* src, uint32_t count) = nullptr;
  bool (*sync)(void* ctx) = nullptr;
  bool (*erase)(void* ctx, uint32_t first, uint32_t count) = nullptr;
  void (*release)(void* ctx) = nullptr;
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

  // Releases the host if the controller was brought up for this backend.
  ~SdBackend();

  // Runs ops.init and caches the capacity. Returns kStorageOk, or the error
  // init reported (kStorageErrIo when it reports a generic failure,
  // kStorageErrNoMedium when no card answered).
  int init();

  uint32_t sectorCount() const override;
  bool read(uint32_t lba, void* dst, uint32_t count) override;
  bool write(uint32_t lba, const void* src, uint32_t count) override;
  bool sync() override;

  // Erases [first, first+count) on the card. Returns kStorageErrUnsupported
  // when the platform has no erase hook and kStorageErrNotReady before init().
  // The card is deliberately not re-initialized here: docs/SD_STORAGE_PLAN.md
  // 5.9 asks the caller to run sdmmc_card_init() after an erase, and only the
  // caller knows when nothing else is holding the card.
  int erase(uint32_t first, uint32_t count);

  bool ready() const { return ready_; }

 private:
  bool inRange(uint32_t lba, uint32_t count) const;

  SdCardOps ops_;
  uint32_t sectors_ = 0;
  bool ready_ = false;
};

}  // namespace storage
