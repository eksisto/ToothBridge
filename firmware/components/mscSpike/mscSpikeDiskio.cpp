#include "mscSpikeDiskio.h"

#include "sdkconfig.h"

#if CONFIG_TOOTHPASTE_MSC_SPIKE

#include <cstdio>

#include "esp_log.h"

#include "diskio.h"
#include "diskio_impl.h"

#include "storage/BlockDevice.h"
#include "storage/StorageManager.h"

namespace mscdisk {
namespace {

const char* TAG = "MSC_DISKIO";

constexpr uint32_t kBlockSize = storage::kSectorSize;
// Physical flash erases 4 KB at a time; FatFS uses this only to align its data
// area, so it stays a constant rather than a query into the backend.
constexpr uint32_t kEraseBlock = storage::kEraseBlockBytes;
constexpr int kSectorsPerEraseBlock = (int)(kEraseBlock / kBlockSize);

storage::StorageManager* s_storage = nullptr;
BYTE s_pdrv = 0xFF;
char s_drv[3] = {0, 0, 0};

DSTATUS diskStatus(BYTE pdrv)
{
  (void)pdrv;
  // kReady is the only state with readable sectors behind it. Reporting ready
  // for a volume that has no key installed makes FatFS read sectors that
  // StorageManager will refuse, which shows up as a mount failure with a
  // confusing error code instead of "not ready".
  return (s_storage != nullptr &&
          s_storage->state() == storage::StorageState::kReady)
             ? 0
             : STA_NOINIT;
}

DSTATUS diskInit(BYTE pdrv)
{
  return diskStatus(pdrv);
}

DRESULT diskRead(BYTE pdrv, BYTE* buff, uint32_t sector, unsigned count)
{
  (void)pdrv;
  if (s_storage == nullptr) return RES_NOTRDY;
  const int err = s_storage->readSectors(sector, buff, count);
  switch (err) {
    case storage::kStorageOk:
      return RES_OK;
    case storage::kStorageErrNotReady:
      return RES_NOTRDY;
    default:
      // The mount error the caller reports is only "mount failed (N)". On a
      // card that has just taken a long write, the difference between "the
      // card stopped answering" and "the cipher rejected a sector" is the
      // whole diagnosis, so log the storage code with the range.
      ESP_LOGW(TAG, "read lba=%lu count=%u failed: %s",
               (unsigned long)sector, count,
               storage::StorageErrorName(err));
      return RES_ERROR;
  }
}

DRESULT diskWrite(BYTE pdrv, const BYTE* buff, uint32_t sector, unsigned count)
{
  (void)pdrv;
  if (s_storage == nullptr) return RES_NOTRDY;
  switch (s_storage->writeSectors(sector, buff, count)) {
    case storage::kStorageOk:
      return RES_OK;
    case storage::kStorageErrNotReady:
      return RES_NOTRDY;
    default:
      return RES_ERROR;
  }
}

DRESULT diskIoctl(BYTE pdrv, BYTE cmd, void* buff)
{
  (void)pdrv;
  switch (cmd) {
    case CTRL_SYNC:
      // FatFS' f_sync lands here. The buffer has to reach the medium before
      // this returns, otherwise the host can read sectors the flash has not
      // been given yet after USB reconnects.
      if (s_storage == nullptr) return RES_NOTRDY;
      return s_storage->flush() == storage::kStorageOk ? RES_OK : RES_ERROR;

    case GET_SECTOR_COUNT:
      // Asked from f_mkfs as well as from mount, so it must answer from the
      // manager and not from a cached copy: the volume does not exist yet when
      // a rebuild asks, and a cached zero makes f_mkfs abort.
      if (s_storage == nullptr) return RES_NOTRDY;
      *(DWORD*)buff = (DWORD)s_storage->volumeSectors();
      return RES_OK;

    case GET_SECTOR_SIZE:
      *(WORD*)buff = (WORD)kBlockSize;
      return RES_OK;

    case GET_BLOCK_SIZE:
      *(DWORD*)buff = (DWORD)kSectorsPerEraseBlock;
      return RES_OK;

    case CTRL_TRIM:
      return RES_OK;

    default:
      return RES_PARERR;
  }
}

const ff_diskio_impl_t kDiskio = {
    .init = &diskInit,
    .status = &diskStatus,
    .read = &diskRead,
    .write = &diskWrite,
    .ioctl = &diskIoctl,
};

}  // namespace

bool bind(storage::StorageManager* manager)
{
  if (manager == nullptr) return false;

  if (s_pdrv != 0xFF) {
    // Already registered: only the manager behind it changes.
    s_storage = manager;
    return true;
  }

  BYTE pdrv = 0xFF;
  if (ff_diskio_get_drive(&pdrv) != ESP_OK) {
    ESP_LOGE(TAG, "no free FatFS drive slot");
    return false;
  }

  s_pdrv = pdrv;
  snprintf(s_drv, sizeof(s_drv), "%c:", (char)('0' + pdrv));
  manager->setDrive(s_drv);
  s_storage = manager;
  ff_diskio_register(s_pdrv, &kDiskio);
  ESP_LOGI(TAG, "drive %s registered on pdrv %u", s_drv, (unsigned)s_pdrv);
  return true;
}

void unbind()
{
  if (s_pdrv != 0xFF) {
    ff_diskio_unregister(s_pdrv);
  }
  s_pdrv = 0xFF;
  s_drv[0] = '\0';
  s_drv[1] = '\0';
  s_storage = nullptr;
}

bool bound()
{
  return s_pdrv != 0xFF;
}

const char* drive()
{
  return s_drv;
}

const char* Path(const char* name)
{
  static char bufs[4][224];
  static unsigned next = 0;
  char* buf = bufs[next];
  next = (next + 1) % 4;
  snprintf(buf, sizeof(bufs[0]), "%s/%s", s_drv, name);
  return buf;
}

}  // namespace mscdisk

#endif  // CONFIG_TOOTHPASTE_MSC_SPIKE
