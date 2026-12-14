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
int s_sd_slot = -1;
#if CONFIG_TOOTHBRIDGE_SD_CD_PIN >= 0
bool s_cd_configured = false;
SemaphoreHandle_t s_cd_sem = nullptr;

// The ISR only records the edge. Debounce, the actual level and the switch
// decision belong to the storage task, where blocking calls are allowed.
void IRAM_ATTR cardDetectIsr(void*)
{
  if (s_cd_sem == nullptr) {
    return;
  }
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(s_cd_sem, &woken);
  if (woken == pdTRUE) {
    portYIELD_FROM_ISR();
  }
}

void configureCardDetect()
{
  if (s_cd_configured) {
    return;
  }
  s_cd_configured = true;

  if (s_cd_sem == nullptr) {
    s_cd_sem = xSemaphoreCreateBinary();
    if (s_cd_sem == nullptr) {
      ESP_LOGE(TAG, "card-detect semaphore allocation failed");
    }
  }

  gpio_config_t cfg = {};
  cfg.pin_bit_mask = 1ULL << kSdPinCardDetect;
  cfg.mode = GPIO_MODE_INPUT;
  cfg.pull_up_en = kSdCardDetectPull == 1 ? GPIO_PULLUP_ENABLE
                                          : GPIO_PULLUP_DISABLE;
  cfg.pull_down_en = kSdCardDetectPull == 2 ? GPIO_PULLDOWN_ENABLE
                                            : GPIO_PULLDOWN_DISABLE;
  cfg.intr_type = GPIO_INTR_ANYEDGE;
  const esp_err_t err = gpio_config(&cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "card-detect GPIO%d config failed: %s", kSdPinCardDetect,
             esp_err_to_name(err));
  }

  // Another component may have brought the service up; that is a success for
  // this one. The handler is registered either way.
  const esp_err_t isr = gpio_install_isr_service(0);
  if (isr != ESP_OK && isr != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(isr));
  }
  const esp_err_t add = gpio_isr_handler_add(
      static_cast<gpio_num_t>(kSdPinCardDetect), &cardDetectIsr, nullptr);
  if (add != ESP_OK) {
    ESP_LOGE(TAG, "card-detect ISR registration failed: %s",
             esp_err_to_name(add));
  }
}

bool deviceCardLevel(void*)
{
  configureCardDetect();
  return gpio_get_level(static_cast<gpio_num_t>(kSdPinCardDetect)) != 0;
}

bool deviceCardEventWait(void*, uint32_t timeout_ms)
{
  configureCardDetect();
  if (s_cd_sem == nullptr) {
    // Report the timeout instead of returning immediately: the caller treats a
    // false return as "no edge" and would otherwise spin at full speed.
    vTaskDelay(pdMS_TO_TICKS(timeout_ms));
    return false;
  }
  return xSemaphoreTake(s_cd_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

#endif  // CONFIG_TOOTHBRIDGE_SD_CD_PIN >= 0

int deviceSdInit(void*)
{
  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.max_freq_khz = kSdFrequencyKhz;
  host.flags &= ~SDMMC_HOST_FLAG_DDR;  // SDR only
  s_sd_slot = host.slot;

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

// Stop the bus and return the slot pins to GPIO. A card that is pulled while
// CLK keeps running can power up in a state where it ignores the init sequence;
// releasing the slot on removal (and before every init) gives the next card a
// clean start. GPIO3 (card detect) is not part of the slot config, so its ISR
// stays installed.
void deviceSdRelease(void*)
{
  if (!s_host_initialized && !s_slot_initialized) {
    return;
  }
  if (s_slot_initialized && s_sd_slot >= 0) {
    const esp_err_t err = sdmmc_host_deinit_slot(s_sd_slot);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
      ESP_LOGW(TAG, "sdmmc_host_deinit_slot failed: %s", esp_err_to_name(err));
    }
  }
  if (s_host_initialized) {
    // deinit_slot already tears down the host when this was its only slot; the
    // INVALID_STATE that follows is expected, not an error.
    const esp_err_t err = sdmmc_host_deinit();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
      ESP_LOGW(TAG, "sdmmc_host_deinit failed: %s", esp_err_to_name(err));
    }
  }
  s_slot_initialized = false;
  s_host_initialized = false;
  ESP_LOGI(TAG, "SD host released");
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

bool deviceSdErase(void*, uint32_t first, uint32_t count)
{
  // CMD38 with SDMMC_ERASE_ARG. The card decides how much of this is a physical
  // erase; docs/SD_STORAGE_PLAN.md 5.9 requires the App to say so instead of
  // promising a wipe. SDMMC_DISCARD_ARG is not used: it is advisory and would
  // make "secure erase" a lie.
  const esp_err_t err =
      sdmmc_erase_sectors(&s_card, first, count, SDMMC_ERASE_ARG);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "sdmmc_erase_sectors(%lu, %lu) failed: %s",
             (unsigned long)first, (unsigned long)count, esp_err_to_name(err));
    return false;
  }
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

  // Kconfig bools that are n are absent from sdkconfig.h rather than defined
  // as 0, so the value has to be read through #ifdef.
#ifdef CONFIG_TOOTHBRIDGE_STORAGE_ENCRYPT
  platform.encrypt_data = true;
#else
  platform.encrypt_data = false;
#endif
#if CONFIG_SECURE_FLASH_ENC_ENABLED
  // The partition table is the authority: only a storage row marked encrypted
  // is decrypted by the flash layer. Reporting the flag without flash
  // encryption would tell the App the volume is protected when it is not.
  const esp_partition_t* storage_partition = internalPartition();
  platform.internal_data_encrypted_by_platform =
      storage_partition != nullptr && storage_partition->encrypted;
#endif

#if CONFIG_TOOTHBRIDGE_SD_ENABLE
  platform.sd.ctx = nullptr;
  platform.sd.init = &deviceSdInit;
  platform.sd.sector_count = &deviceSdSectorCount;
  platform.sd.read = &deviceSdRead;
  platform.sd.write = &deviceSdWrite;
  platform.sd.sync = &deviceSdSync;
  platform.sd.erase = &deviceSdErase;
  platform.sd.release = &deviceSdRelease;
  // Reserve part of the card for staged transfers (docs/SD_STORAGE_PLAN.md
  // phase 4). 0 disables staging and keeps the pre-0.17.0 layout, which the
  // host tests and a build for an existing card can still produce.
  platform.staging_sectors =
      (uint32_t)CONFIG_TOOTHBRIDGE_SD_STAGING_MB * 2048u;
#if CONFIG_TOOTHBRIDGE_SD_CD_PIN >= 0
  platform.card_level = &deviceCardLevel;
  platform.card_active_level = kSdCardDetectActiveHigh;
  platform.card_event = &deviceCardEventWait;
#else
  // No detect pin: openSd() probes the card and treats "no answer" as no
  // medium. There is no edge to wake on, so mscSpike's storage task polls a
  // timer instead and hot-plug is limited to the probe at open() time.
  platform.card_level = nullptr;
#endif
#endif

  return platform;
}

}  // namespace storage
