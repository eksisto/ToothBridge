#include "storage/StorageManagerDevice.h"

#include "sdkconfig.h"

#include <cstring>

#include "esp_log.h"
#include "esp_partition.h"

#if CONFIG_TOOTHBRIDGE_SD_ENABLE
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

#include "storage/StorageConfig.h"
#endif

#include "storage/MbedTlsCrypto.h"
#include "storage/PartitionFlashRegion.h"

namespace storage {
namespace {

const char* TAG = "STORAGE_MGR";

// The partition does not move while the device runs, so the found descriptor is
// cached. esp_partition_find_first() returns a pointer into the static partition
// table, not memory the caller owns.
const esp_partition_t* internalPartition()
{
  static const esp_partition_t* partition = nullptr;
  if (partition == nullptr) {
    partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                        ESP_PARTITION_SUBTYPE_DATA_FAT,
                                        kInternalPartitionLabel);
    if (partition == nullptr) {
      ESP_LOGE(TAG, "partition '%s' not found in the partition table",
               kInternalPartitionLabel);
    }
  }
  return partition;
}

FlashRegion* deviceRegion(void*)
{
  const esp_partition_t* partition = internalPartition();
  if (partition == nullptr) {
    return nullptr;
  }
  return new PartitionFlashRegion(partition);
}

XtsCipher* deviceCipher(void*)
{
  return new MbedTlsXtsCipher();
}

KeyWrapper* deviceWrapper(void*, const uint8_t master_key[kMasterKeyBytes])
{
  return new MbedTlsKeyWrapper(master_key);
}

KeyStoreStatus deviceMasterKey(void*, uint8_t* out)
{
  // The process-wide instance: two managers must not each open NVS and hold a
  // copy of the master key.
  return KeyStore::instance().ensureMasterKey(out);
}

#if CONFIG_TOOTHBRIDGE_SD_ENABLE

// One card lives at a time, so one static handle is enough. openRawSd() calls
// init on every probe; sdmmc_card_init() fills the handle again.
sdmmc_card_t s_card;
bool s_host_initialized = false;
bool s_slot_initialized = false;
#if CONFIG_TOOTHBRIDGE_SD_CD_PIN >= 0
bool s_cd_configured = false;

void configureCardDetect()
{
  if (s_cd_configured) {
    return;
  }
  s_cd_configured = true;

  gpio_config_t cfg = {};
  cfg.pin_bit_mask = 1ULL << kSdPinCardDetect;
  cfg.mode = GPIO_MODE_INPUT;
  cfg.pull_up_en = kSdCardDetectPull == 1 ? GPIO_PULLUP_ENABLE
                                          : GPIO_PULLUP_DISABLE;
  cfg.pull_down_en = kSdCardDetectPull == 2 ? GPIO_PULLDOWN_ENABLE
                                            : GPIO_PULLDOWN_DISABLE;
  cfg.intr_type = GPIO_INTR_DISABLE;
  const esp_err_t err = gpio_config(&cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "card-detect GPIO%d config failed: %s", kSdPinCardDetect,
             esp_err_to_name(err));
  }
}

bool deviceCardLevel(void*)
{
  configureCardDetect();
  return gpio_get_level(static_cast<gpio_num_t>(kSdPinCardDetect)) != 0;
}

#endif  // CONFIG_TOOTHBRIDGE_SD_CD_PIN >= 0

int deviceSdInit(void*)
{
  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.max_freq_khz = kSdFrequencyKhz;
  host.flags &= ~SDMMC_HOST_FLAG_DDR;  // SDR only

  if (!s_host_initialized) {
    // ESP_ERR_INVALID_STATE means another component already brought the host
    // up; that is a success for this backend.
    const esp_err_t err = sdmmc_host_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
      ESP_LOGE(TAG, "sdmmc_host_init failed: %s", esp_err_to_name(err));
      return kStorageErrIo;
    }
    s_host_initialized = true;
  }

  if (!s_slot_initialized) {
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = static_cast<gpio_num_t>(kSdPinClk);
    slot.cmd = static_cast<gpio_num_t>(kSdPinCmd);
    slot.d0 = static_cast<gpio_num_t>(kSdPinD0);
    slot.d1 = static_cast<gpio_num_t>(kSdPinD1);
    slot.d2 = static_cast<gpio_num_t>(kSdPinD2);
    slot.d3 = static_cast<gpio_num_t>(kSdPinD3);
    slot.width = static_cast<uint8_t>(kSdBusWidth);
    slot.cd = SDMMC_SLOT_NO_CD;  // detection is StorageManager's job
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags = 0;              // the board supplies the pull-ups

    const esp_err_t err = sdmmc_host_init_slot(host.slot, &slot);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "sdmmc_host_init_slot failed: %s", esp_err_to_name(err));
      return kStorageErrIo;
    }
    s_slot_initialized = true;
  }

  std::memset(&s_card, 0, sizeof(s_card));
  const esp_err_t err = sdmmc_card_init(&host, &s_card);
  if (err == ESP_ERR_TIMEOUT || err == ESP_ERR_NOT_FOUND) {
    // No card answered. Without a detect pin this is indistinguishable from a
    // removed card, so it is "no medium", not an I/O error.
    return kStorageErrNoMedium;
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "sdmmc_card_init failed: %s", esp_err_to_name(err));
    return kStorageErrIo;
  }
  return kStorageOk;
}

uint32_t deviceSdSectorCount(void*)
{
  // sdmmc_csd_t.capacity is a signed int (docs/SD_STORAGE_PLAN.md 1.3).
  const int sectors = s_card.csd.capacity;
  return sectors > 0 ? static_cast<uint32_t>(sectors) : 0;
}

bool deviceSdRead(void*, uint32_t lba, void* dst, uint32_t count)
{
  return sdmmc_read_sectors(&s_card, dst, lba, count) == ESP_OK;
}

bool deviceSdWrite(void*, uint32_t lba, const void* src, uint32_t count)
{
  const bool ok = sdmmc_write_sectors(&s_card, src, lba, count) == ESP_OK;

  // f_mkfs writes the FAT synchronously from whichever task opened the volume.
  // The task watchdog is fed by the idle task, so a long run of synchronous
  // writes starves it and the format ends in a watchdog backtrace. Let one tick
  // through whenever half a second has passed since the last yield: with the
  // default 100 Hz tick that is at most ~2% of throughput, and idle still runs
  // far more often than the 5 s default watchdog timeout needs.
  //
  // Throttled by elapsed time rather than by a write count: the callers use
  // 4 KB and 8 KB blocks, so a count would make the real interval depend on who
  // is writing. A failed write keeps the timestamp moving but still returns its
  // error.
  static TickType_t last_yield = 0;
  const TickType_t now = xTaskGetTickCount();
  if (last_yield == 0) {
    last_yield = now;
  } else if (now - last_yield >= pdMS_TO_TICKS(500)) {
    last_yield = now;
    vTaskDelay(1);
  }
  return ok;
}

bool deviceSdSync(void*)
{
  // sdmmc_write_sectors() does not return until the card accepted the data, and
  // the protocol has no flush command that would make this stronger.
  return true;
}

#endif  // CONFIG_TOOTHBRIDGE_SD_ENABLE

}  // namespace

StoragePlatform DeviceStoragePlatform()
{
  StoragePlatform platform;
  platform.ctx = nullptr;
  platform.region = &deviceRegion;
  platform.cipher = &deviceCipher;
  platform.wrapper = &deviceWrapper;
  platform.master_key = &deviceMasterKey;

#if CONFIG_TOOTHBRIDGE_SD_ENABLE
  platform.sd.ctx = nullptr;
  platform.sd.init = &deviceSdInit;
  platform.sd.sector_count = &deviceSdSectorCount;
  platform.sd.read = &deviceSdRead;
  platform.sd.write = &deviceSdWrite;
  platform.sd.sync = &deviceSdSync;
#if CONFIG_TOOTHBRIDGE_SD_CD_PIN >= 0
  platform.card_level = &deviceCardLevel;
  platform.card_active_level = kSdCardDetectActiveHigh;
#else
  // No detect pin: openSd() probes the card and treats "no answer" as no
  // medium. Hot-plug detection needs the pin and a task, and arrives in
  // phase 3.
  platform.card_level = nullptr;
#endif
#endif

  return platform;
}

}  // namespace storage
