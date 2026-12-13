#include "mscSpike.h"
#include "sdkconfig.h"

#include <cstdint>
#include <cstdio>

// Log correlation for the connection that drives the transfer. Defined outside
// the CONFIG_TOOTHPASTE_MSC_SPIKE guard: the BLE layer calls the setter in both
// builds, and the stub build has no transfer lines to prefix.
static char s_logSession[24] = "-";

const char* mscSpikeLogSession()
{
  return s_logSession;
}

void mscSpikeSetLogSession(uint64_t id)
{
  if (id == 0) {
    s_logSession[0] = '-';
    s_logSession[1] = '\0';
    return;
  }
  snprintf(s_logSession, sizeof(s_logSession), "%llu", (unsigned long long)id);
}

#if CONFIG_TOOTHPASTE_MSC_SPIKE

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "mbedtls/sha256.h"

#include "ff.h"

#include "mscSpikeDiskio.h"
#include "mscSpikeTestFiles.h"
#include "storage/BlockDevice.h"
#include "storage/CardWatcher.h"
#include "storage/StorageCryptoSelfTest.h"
#include "storage/StorageManager.h"
#include "storage/StorageManagerDevice.h"

#include "tusb.h"

static const char* TAG = "MSC_SPIKE";

// TinyUSB's SCSI enum only lists MODE SENSE(6); MODE SENSE(10) is 0x5A.
#define SCSI_CMD_MODE_SENSE_10 0x5A

static const uint32_t kBlockSize = storage::kSectorSize;

// The volume lives behind StorageManager: it owns the partition, the volume
// header and the XTS layer. This file only mounts FatFS on the drive the manager
// exposes and serves the MSC callbacks from it.
//
// s_storage is a pointer rather than an object because the MSC callbacks are
// plain C functions and FatFS re-enters the diskio driver from whichever task
// mounts the volume.
static storage::StorageManager* s_storage = nullptr;
static FATFS s_fs;
// Read by the USB MSC callbacks on the TinyUSB task and written by the packet
// and storage tasks. Atomic because the two cores really do run these at the
// same time, and a switch sets it false before it touches the volume.
static std::atomic<bool> s_ready{false};
// Capacity of the mounted volume, published for the MSC callbacks. They run on
// the TinyUSB task and must not take the manager lock: a format holds it for its
// whole run, and blocking there would stall HID too. 0 means "no volume".
static std::atomic<uint32_t> s_capacity_blocks{0};
static uint8_t s_bounce[8192];

// File staging: whole file lives in PSRAM until EndTransfer(), then the USB
// MSC interface is disconnected while the FAT volume is written.
static uint8_t* s_file_buf = nullptr;
static size_t s_file_buf_size = 0;
static uint64_t s_free_bytes = 0;

static bool s_xfer_active = false;
static uint32_t s_xfer_id = 0;
static uint32_t s_xfer_size = 0;
static uint32_t s_xfer_received = 0;
static uint8_t s_xfer_sha[32] = {};
static char s_xfer_name[128] = {};
static mbedtls_sha256_context s_sha;

static FIL s_upload_fil;
static bool s_fat_mounted = false;

// One storage operation at a time: a file transfer (which owns the volume from
// BEGIN to END), a format, a clear, or a card switch. The storage task and the
// packet task race for it, so the flag is atomic and the winner keeps it.
static std::atomic<bool> s_storage_busy{false};
// Set while the card in use has been pulled out. Chunk writes check it before
// touching the buffer, so an in-flight transfer ends with FILE_ERROR instead of
// waiting for the driver to time out on every remaining chunk.
static std::atomic<bool> s_card_gone{false};

// Card events and format requests are serialized by one task. Formatting can
// take minutes with secure erase and must not run on the packet task.
struct FormatRequest {
  bool secure_erase;
};
static QueueHandle_t s_format_queue = nullptr;
// Owned by mscSpikeStorageInit() on the main task. The watcher needs a stable
// address across polls, so it lives in a function-local static.
static storage::CardWatcher* s_card_watcher = nullptr;
static bool s_watch_cards = false;
static std::atomic<bool> s_switch_pending{false};
// True from the moment the storage task picks up a format until it finishes.
// A second request while the first is still erasing would format the card twice
// (and the App can already be back at its UI after a timeout).
static std::atomic<bool> s_format_active{false};

static MscSpikeEventSink s_event_sink = nullptr;
static void* s_event_sink_ctx = nullptr;

static bool acquireStorageOp()
{
  bool expected = false;
  return s_storage_busy.compare_exchange_strong(expected, true);
}

static void releaseStorageOp()
{
  s_storage_busy.store(false, std::memory_order_release);
}

// StorageManager::format() calls this between writing the FORMATTING header and
// clearing it. f_mkfs writes through the diskio driver, which is already
// registered, so the new filesystem is laid down encrypted like every other
// sector.
//
// The medium comes from the manager, not from `ctx`: format() installs the
// backend before calling the hook, so backend() already says which one is being
// laid down. Formats differ on purpose - the internal partition keeps the
// FAT16 / 512-byte-cluster layout the host compatibility tests use, while a card
// is formatted the way docs/SD_STORAGE_PLAN.md 6.5 describes: let FatFS choose
// the cluster size and FAT type for its capacity.
static bool mscSpikeMkfs(void* ctx, storage::StorageManager* manager)
{
  (void)ctx;  // nothing to pass: the manager knows the target
  const bool sd = manager != nullptr &&
                  manager->backend() == storage::StorageBackend::kSd;

  MKFS_PARM opt = {};
  opt.fmt = sd ? FM_ANY : FM_FAT;  // internal: FAT16; SD: FatFS picks FAT16/32
  opt.n_fat = 2;
  opt.align = 1;
  opt.n_root = 512;
  opt.au_size = sd ? 0 : kBlockSize;

  // The manager owns the drive letter; using mscdisk::drive() here would bind
  // the hook to the primary FatFS slot and break a format that runs on any
  // other one.
  const char* drive = manager != nullptr ? manager->drive() : mscdisk::drive();
  void* work = heap_caps_malloc(8192, MALLOC_CAP_8BIT);
  if (work == nullptr) {
    MSC_LOGE(TAG, "no memory for mkfs work buffer");
    return false;
  }
  FRESULT fr = f_mkfs(drive, &opt, work, 8192);
  free(work);
  if (fr != FR_OK) {
    MSC_LOGE(TAG, "f_mkfs failed: %d", (int)fr);
    return false;
  }

  // FatFS label syntax is "<drive>:<label>", not a path. Set here rather than
  // with the test files so a rebuilt volume is labelled even when the files are
  // already there.
  //
  // f_setlabel() goes through mount_volume(), which starts at `fs = FatFs[vol]`
  // and fails with FR_NOT_ENABLED (12) when nothing has registered a work area
  // for the drive yet - which is the case inside format(), before the caller's
  // f_mount(). So mount, label, unmount here: the caller still mounts from a
  // clean state, and s_fat_mounted stays false.
  const FRESULT mr = f_mount(&s_fs, drive, 1);
  if (mr != FR_OK) {
    MSC_LOGW(TAG, "cannot mount the new volume to label it: %d", (int)mr);
  } else {
    char label[16];
    snprintf(label, sizeof(label), "%sTOOTHBRIDGE", drive);
    const FRESULT lr = f_setlabel(label);
    if (lr != FR_OK) {
      MSC_LOGW(TAG, "f_setlabel failed: %d", (int)lr);
    }
    f_mount(nullptr, drive, 0);
  }

  MSC_LOGI(TAG, "formatted %s as FAT", drive);
  return true;
}

// ------------------------------------------------------ file staging ------

static void setErr(char* err, size_t errlen, const char* msg)
{
  if (err != nullptr && errlen > 0) {
    strncpy(err, msg, errlen - 1);
    err[errlen - 1] = '\0';
  }
}

static void updateFreeBytes()
{
  DWORD nclst = 0;
  FATFS* fs = nullptr;
  if (f_getfree(mscdisk::drive(), &nclst, &fs) == FR_OK && fs != nullptr) {
    // 64-bit on purpose: a 64 GB card has more free space than a uint32_t can
    // hold, and the wrap would show up as a tiny free-space figure in the App.
    s_free_bytes = (uint64_t)nclst * fs->csize * kBlockSize;
  }
  // The manager reports it through FILE_CAPS; without this the host and the
  // App see zero free bytes after every reboot.
  if (s_storage != nullptr) {
    s_storage->setFreeBytes(s_free_bytes);
  }
}

static bool mountFatForWrite(char* err, size_t errlen)
{
  if (s_fat_mounted) return true;
  if (s_storage == nullptr || s_storage->state() != storage::StorageState::kReady) {
    setErr(err, errlen, "no storage volume");
    return false;
  }

  FRESULT fr = f_mount(&s_fs, mscdisk::drive(), 1);
  if (fr != FR_OK) {
    setErr(err, errlen, "mount failed");
    return false;
  }
  s_fat_mounted = true;
  return true;
}

static void unmountFatAfterWrite()
{
  if (!s_fat_mounted) return;
  f_mount(nullptr, mscdisk::drive(), 0);
  // FatFS' own sync only helps if the diskio CTRL_SYNC reached the medium; make
  // sure the internal 4 KB cache is flushed before the host can read again.
  if (s_storage != nullptr) {
    s_storage->flush();
  }
  s_fat_mounted = false;
}

static const char* backendName(storage::StorageBackend backend)
{
  switch (backend) {
    case storage::StorageBackend::kInternal:
      return "internal";
    case storage::StorageBackend::kSd:
      return "SD";
    case storage::StorageBackend::kNone:
      break;
  }
  return "none";
}

static const char* storageStateName(storage::StorageState state)
{
  switch (state) {
    case storage::StorageState::kAbsent:
      return "absent";
    case storage::StorageState::kReady:
      return "ready";
    case storage::StorageState::kNeedsFormat:
      return "needs format";
    case storage::StorageState::kForeign:
      return "foreign volume";
    case storage::StorageState::kError:
      return "error";
  }
  return "unknown";
}

static bool rebuildInternal()
{
  const int err = s_storage->format(storage::StorageTarget::kInternal,
                                    /*confirmed=*/true, &mscSpikeMkfs, nullptr);
  if (err != storage::kStorageOk) {
    MSC_LOGE(TAG, "internal rebuild failed: %s", storage::StorageErrorName(err));
    return false;
  }
  return true;
}

// Mounts the active volume. A FAT12 internal volume is rebuilt as FAT16 because
// some hosts handle FAT12 badly; a card is never rebuilt here - it belongs to
// the user, and only an explicit format request may rewrite it.
static FRESULT mountActive()
{
  const FRESULT fr = f_mount(&s_fs, mscdisk::drive(), 1);
  if (fr != FR_OK) {
    return fr;
  }
  if (s_fs.fs_type != FS_FAT12) {
    return FR_OK;
  }
  if (s_storage->backend() == storage::StorageBackend::kInternal) {
    MSC_LOGW(TAG, "internal volume is FAT12; rebuilding as FAT16");
    f_mount(nullptr, mscdisk::drive(), 0);
    return FR_NO_FILESYSTEM;
  }
  MSC_LOGW(TAG, "SD volume is FAT12; leaving it as-is");
  return FR_OK;
}

#if CONFIG_TOOTHBRIDGE_SD_FORMAT_ON_BOOT
// f_mkfs writes the FAT synchronously. With the debug log profile the SDMMC
// driver prints about thirty lines per 4 KB write, which at 115200 baud turns
// a few seconds of writes into minutes. Quiet the driver for the bench format
// only; SD init and the rest of the boot keep the configured levels.
static void quietSdmmcLogs()
{
  static const char* const tags[] = {
      "sdmmc_req", "sdmmc_cmd", "sdmmc_periph", "sdmmc_io",
      "sdmmc_init", "sdmmc_common", "sdmmc_sd", "sdmmc_host",
  };
  for (const char* tag : tags) {
    esp_log_level_set(tag, ESP_LOG_WARN);
  }
}

// Bench-only path. It runs before the normal open so a new card gets a fresh
// encrypted volume without waiting for the App's format request (phase 3).
// Every failure is a warning: no card, a card that does not answer, or a
// write-protected card must all end in the normal internal fallback.
static bool formatSdForBench()
{
  quietSdmmcLogs();
  const int err = s_storage->format(storage::StorageTarget::kSd,
                                    /*confirmed=*/true, &mscSpikeMkfs, nullptr);
  if (err == storage::kStorageOk) {
    MSC_LOGW(TAG, "SD card formatted at boot (TOOTHBRIDGE_SD_FORMAT_ON_BOOT)");
    return true;
  }
  MSC_LOGW(TAG, "SD format at boot skipped: %s",
           storage::StorageErrorName(err));
  return false;
}
#endif

// Opens the internal volume, mounts it, and rebuilds it once when either step
// says the medium carries nothing this device can use.
//
// This is the only place the boot path formats anything. It never touches the
// card: a card's contents belong to the user, and only an explicit request may
// rewrite them. A medium that cannot be read is not formatted either, because
// that is a bus or key failure, not a blank disk.
static bool bringUpInternal()
{
  const int err = s_storage->open(storage::StorageTarget::kInternal);
  if (err == storage::kStorageOk) {
    const FRESULT fr = mountActive();
    if (fr == FR_OK) {
      s_fat_mounted = true;
      return true;
    }
    // The header opened but the filesystem did not mount. A rebuild is the only
    // way forward, and the internal partition is a cache, so it costs nothing
    // the user cares about.
    MSC_LOGW(TAG, "internal mount failed (%d), rebuilding the volume",
             (int)fr);
  } else if (err == storage::kStorageErrNoVolume ||
             err == storage::kStorageErrNeedsFormat ||
             err == storage::kStorageErrForeign) {
    // kForeign is worth a loud line: it means the flash carries a volume this
    // device key cannot open, which is different from a blank one.
    MSC_LOGW(TAG, "rebuilding internal volume (%s)",
             storage::StorageErrorName(err));
  } else {
    MSC_LOGE(TAG, "internal volume unavailable: %s; MSC stays not ready",
             storage::StorageErrorName(err));
    return false;
  }

  if (!rebuildInternal()) {
    return false;
  }
  if (s_storage->volumeSectors() == 0) {
    MSC_LOGE(TAG, "volume reports zero sectors");
    return false;
  }
  const FRESULT fr = mountActive();
  if (fr != FR_OK) {
    MSC_LOGE(TAG, "mount after rebuild failed: %d", (int)fr);
    return false;
  }
  s_fat_mounted = true;
  return true;
}

// Opens the volume this build prefers and mounts it. Runs before anything is
// mounted and before the USB volume exists, so a failure here leaves a clean
// "no storage" state.
static bool bringUpVolume()
{
#if CONFIG_TOOTHBRIDGE_SD_FORMAT_ON_BOOT
  // Only once, at boot. bringUpVolume() also runs for every card switch now, and
  // a bench build that re-formatted a just-inserted card would destroy whatever
  // the previous format wrote.
  static bool bench_format_attempted = false;
  if (!bench_format_attempted && formatSdForBench()) {
    bench_format_attempted = true;
    // format() leaves the fresh volume open. Mount it directly instead of
    // re-initializing the card: a second sdmmc_card_init right after f_mkfs
    // can fail while the card is still finishing its internal programming.
    const FRESULT fr = mountActive();
    if (fr == FR_OK) {
      s_fat_mounted = true;
      return true;
    }
    MSC_LOGE(TAG, "mount of the formatted SD volume failed: %d", (int)fr);
  }
  bench_format_attempted = true;
#endif

  const int err = s_storage->open(storage::StorageTarget::kActive);
  if (err != storage::kStorageOk) {
    switch (err) {
      case storage::kStorageErrNoVolume:
      case storage::kStorageErrNeedsFormat:
      case storage::kStorageErrForeign:
        // open(kActive) already fell back to the internal volume and it carries
        // nothing usable. The card's own verdict is in status().sd_state.
        return bringUpInternal();
      default:
        // Not fixable by formatting: no partition, an unreadable medium, or no
        // master key. Formatting over any of those destroys a volume the right
        // hardware would still open.
        MSC_LOGE(TAG, "storage open failed: %s; MSC stays not ready",
                 storage::StorageErrorName(err));
        return false;
    }
  }

  const FRESULT fr = mountActive();
  if (fr == FR_OK) {
    s_fat_mounted = true;
    return true;
  }

  if (s_storage->backend() == storage::StorageBackend::kSd) {
    // The card's header opened but its filesystem is unusable. Never format it
    // from the boot path: the user's files may still be recoverable, and the
    // App has to ask before a card is rewritten. close() keeps the card verdict
    // for status(), so the boot log and the App can still report it.
    MSC_LOGE(TAG, "SD filesystem unusable (%d); falling back to internal",
             (int)fr);
    s_storage->close();
    return bringUpInternal();
  }

  // The header opened but the filesystem did not. An open internal volume that
  // will not mount is a rebuild; bringUpInternal() logs that and does it.
  return bringUpInternal();
}

static void detachUsbForWrite()
{
  s_ready = false;
  tud_disconnect();
  // Give the host time to release the volume before the FAT is modified.
  vTaskDelay(pdMS_TO_TICKS(500));
}

static void attachUsbAfterWrite()
{
  tud_connect();
  // A card that was pulled while the write was running is not a usable volume,
  // even though TinyUSB is connected again. The storage task switches to the
  // internal volume as soon as the operation releases it.
  s_ready = !s_card_gone;
}

static bool isReservedBase(const char* name)
{
  char base[8] = {};
  size_t n = 0;
  for (size_t i = 0; name[i] != '\0' && name[i] != '.' && n + 1 < sizeof(base); i++) {
    base[n++] = (char)toupper((unsigned char)name[i]);
  }
  base[n] = '\0';
  static const char* reserved[] = {
      "CON", "PRN", "AUX", "NUL",
      "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
      "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
  };
  for (const char* r : reserved) {
    if (strcmp(base, r) == 0) return true;
  }
  return false;
}

static bool sanitizeName(const char* in, char* out, size_t outlen)
{
  if (in == nullptr || out == nullptr || outlen < 2) return false;

  size_t j = 0;
  for (size_t i = 0; in[i] != '\0' && j + 1 < outlen; i++) {
    unsigned char c = (unsigned char)in[i];
    if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
        c == '"' || c == '<' || c == '>' || c == '|') {
      out[j++] = '_';
    } else {
      out[j++] = (char)c;
    }
  }
  out[j] = '\0';

  // Trim leading/trailing spaces and dots (Windows-hostile names).
  size_t first = 0;
  while (out[first] == ' ' || out[first] == '.') first++;
  size_t len = strlen(out + first);
  while (len > 0 && (out[first + len - 1] == ' ' || out[first + len - 1] == '.')) {
    len--;
  }
  if (len == 0) {
    strncpy(out, "FILE.BIN", outlen - 1);
    out[outlen - 1] = '\0';
    return true;
  }
  if (first > 0) {
    memmove(out, out + first, len);
  }
  out[len] = '\0';

  if (isReservedBase(out)) {
    if (len + 2 <= outlen) {
      memmove(out + 1, out, len + 1);
      out[0] = '_';
    } else {
      return false;
    }
  }
  return true;
}

static bool ensureUploads(char* err, size_t errlen)
{
  FRESULT fr = f_mkdir(mscdisk::Path("UPLOADS"));
  if (fr == FR_OK || fr == FR_EXIST) return true;

  FILINFO info;
  if (f_stat(mscdisk::Path("UPLOADS"), &info) == FR_OK && (info.fattrib & AM_DIR)) {
    return true;
  }
  setErr(err, errlen, "mkdir UPLOADS failed");
  return false;
}

static void resetTransfer()
{
  s_xfer_active = false;
  s_xfer_id = 0;
  s_xfer_size = 0;
  s_xfer_received = 0;
  s_xfer_name[0] = '\0';
}

static bool storeFile(const char* name, const uint8_t* data, size_t size,
                      char* err, size_t errlen)
{
  const int64_t t0 = esp_timer_get_time();
  detachUsbForWrite();

  bool ok = false;
  bool file_open = false;
  FRESULT fr = FR_OK;
  char final_path[192];
  char tmp_path[64];
  snprintf(tmp_path, sizeof(tmp_path), "%s/UPLOADS/TPART.TMP",
           mscdisk::drive());

  if (!mountFatForWrite(err, errlen)) goto done;
  if (!ensureUploads(err, errlen)) goto done;

  f_unlink(tmp_path);
  fr = f_open(&s_upload_fil, tmp_path, FA_CREATE_ALWAYS | FA_WRITE);
  if (fr != FR_OK) {
    setErr(err, errlen, "open temp failed");
    goto done;
  }
  file_open = true;

  {
    size_t off = 0;
    while (off < size) {
      UINT written = 0;
      size_t n = size - off;
      if (n > 16384) n = 16384;
      fr = f_write(&s_upload_fil, data + off, n, &written);
      if (fr != FR_OK || written != n) {
        setErr(err, errlen, "write failed");
        goto done;
      }
      off += n;
    }
    if (f_sync(&s_upload_fil) != FR_OK) {
      setErr(err, errlen, "sync failed");
      goto done;
    }
    if (f_close(&s_upload_fil) != FR_OK) {
      file_open = false;
      setErr(err, errlen, "close failed");
      goto done;
    }
    file_open = false;
  }

  snprintf(final_path, sizeof(final_path), "%s/UPLOADS/%s",
           mscdisk::drive(), name);
  f_unlink(final_path);
  if (f_rename(tmp_path, final_path) != FR_OK) {
    setErr(err, errlen, "rename failed");
    goto done;
  }

  updateFreeBytes();
  ok = true;
  // The path ends in the user's file name, so the log keeps the size and the
  // duration only. The id and success flag come from the end-transfer line.
  MSC_LOGI(TAG, "stored %u bytes in %lld ms", (unsigned)size,
           (esp_timer_get_time() - t0) / 1000);

done:
  if (file_open) {
    f_close(&s_upload_fil);
  }
  if (!ok) {
    f_unlink(tmp_path);
  }
  if (s_fat_mounted) {
    unmountFatAfterWrite();
  }
  attachUsbAfterWrite();
  return ok;
}

// -------------------------------------------------- volume lifecycle ------

static uint32_t cardNowMs()
{
  return (uint32_t)(esp_timer_get_time() / 1000);
}

static void emitStorageEvent(int event, int error)
{
  if (s_event_sink != nullptr) {
    s_event_sink(s_event_sink_ctx, event, error);
  }
}

// A card whose header authenticated but whose filesystem did not mount ends up
// with the internal volume active and sd_state still kReady, because the probe
// succeeded. Nothing else produces that combination: no card, a blank card, a
// foreign card and a card that did not answer all leave a different verdict.
// Record it as an error so the App offers a format instead of "SD ready".
static void normalizeCardVerdict()
{
  if (s_storage == nullptr) return;
  const storage::StorageStatus st = s_storage->status();
  if (st.backend == storage::StorageBackend::kInternal && st.sd_present &&
      st.sd_state == storage::StorageState::kReady) {
    MSC_LOGW(TAG, "SD header opened but its filesystem did not mount");
    s_storage->noteSdState(storage::StorageState::kError);
  }
}

// Creates the entries every usable volume carries. Called with the volume
// mounted, both at boot and after a switch or a format. The compatibility files
// belong to the internal cache; a card only gets UPLOADS/.
static void prepareVolumeContents()
{
  if (s_storage == nullptr) return;

  if (s_storage->backend() == storage::StorageBackend::kInternal) {
    FILINFO info;
    if (f_stat(mscdisk::Path("README.TXT"), &info) != FR_OK) {
      mscfiles::createTestFiles();
    }
  }
  if (!ensureUploads(nullptr, 0)) {
    MSC_LOGW(TAG, "UPLOADS directory unavailable; file transfers will fail");
  }
  updateFreeBytes();
}

// Re-opens and mounts whichever volume the card socket and the card's header
// allow. The caller holds the storage operation. Returns true when a volume is
// mounted and s_ready has been raised.
static bool switchVolumeNow()
{
  if (s_storage == nullptr) return true;
  if (!acquireStorageOp()) return false;

  const storage::StorageBackend before = s_storage->backend();
  const uint32_t sectors_before = s_storage->volumeSectors();

  // Stop serving the old volume before a single byte of it is detached. The MSC
  // callbacks answer NOT READY from here until the new one is mounted.
  s_ready = false;
  if (s_fat_mounted) {
    f_mount(nullptr, mscdisk::drive(), 0);
    s_fat_mounted = false;
  }
  s_storage->close();

  if (!bringUpVolume()) {
    MSC_LOGE(TAG, "no volume after a card event; MSC stays not ready");
    s_ready = false;
    s_capacity_blocks = 0;
    releaseStorageOp();
    emitStorageEvent(kMscSpikeVolumeChanged, 0);
    return true;
  }

  normalizeCardVerdict();
  prepareVolumeContents();

  const storage::StorageBackend after = s_storage->backend();
  const uint32_t sectors_after = s_storage->volumeSectors();
  // Release FatFS before the host can read again. The flush inside is what
  // makes a freshly created UPLOADS/ visible to the first MSC read.
  unmountFatAfterWrite();

  // The host keeps the old capacity and partition table until it re-enumerates.
  // A switch between media changes both; a fallback that kept the internal
  // volume does not, so it avoids a pointless USB disconnect.
  if (before != after || sectors_before != sectors_after) {
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  // Publish the new geometry before connecting: the host may read the capacity
  // immediately after enumeration, and it must not see the previous volume's
  // numbers.
  s_ready = true;
  s_capacity_blocks = s_storage->volumeSectors();
  if (before != after || sectors_before != sectors_after) {
    tud_connect();
  }
  s_card_gone = false;
  releaseStorageOp();
  MSC_LOGI(TAG, "active volume is now %s (%s), %lu sectors",
           backendName(after), storageStateName(s_storage->state()),
           (unsigned long)sectors_after);
  emitStorageEvent(kMscSpikeVolumeChanged, 0);
  return true;
}

// Runs on the storage task. The active volume is released so f_mkfs can use the
// one diskio drive; USB stays enumerated, because a secure erase can run for
// minutes and HID must keep working. MSC reports NOT READY meanwhile, and the
// host is forced to re-enumerate at the end because the capacity changed.
//
// Reports nothing itself: the caller publishes the result, because
// mscSpikeGetCaps() answers "not ready" while s_format_active is set and the
// FILE_CAPS that follows a format must carry the new geometry. Returns the
// storage error and sets *volume_changed when the active volume or its geometry
// may have changed (so the App owes itself a fresh FILE_CAPS).
static int handleFormatRequest(const FormatRequest& req, bool* volume_changed)
{
  const int64_t started = esp_timer_get_time();
  *volume_changed = false;

  if (s_storage == nullptr) {
    return storage::kStorageErrNotReady;
  }
  if (!acquireStorageOp()) {
    return storage::kStorageErrNotReady;
  }

  s_ready = false;
  int err = s_storage->format(storage::StorageTarget::kSd,
                              /*confirmed=*/true, &mscSpikeMkfs, nullptr,
                              req.secure_erase);
  if ((err == storage::kStorageErrNoMedium ||
       err == storage::kStorageErrUnsupported) &&
      s_storage->state() == storage::StorageState::kReady) {
    // A request refused before anything was released (no slot, empty socket,
    // no erase hook) leaves the open volume serving. A card that was present at
    // the pin but did not answer also reports kStorageErrNoMedium, but by then
    // format() has already released the volume - that case must fall through to
    // the recovery below.
    s_ready = true;
    releaseStorageOp();
    MSC_LOGW(TAG, "SD format refused: %s", storage::StorageErrorName(err));
    return err;
  }

  bool have_volume = false;
  bool sd_mount_failed = false;
  if (err == storage::kStorageOk) {
    // format() leaves the new volume open. Mount it from here instead of
    // re-initializing the card: the phase-2 bench note applies, a second
    // sdmmc_card_init() right after f_mkfs can fail while the card finishes its
    // internal programming.
    const FRESULT fr = mountActive();
    if (fr == FR_OK) {
      s_fat_mounted = true;
      prepareVolumeContents();
      unmountFatAfterWrite();
      have_volume = true;
    } else {
      MSC_LOGE(TAG, "formatted card did not mount: %d", (int)fr);
      sd_mount_failed = true;
      err = storage::kStorageErrIo;
    }
  }

  if (!have_volume) {
    // A format that failed halfway must not leave the device without a volume.
    // Fall back to the internal cache; the card's verdict stays visible.
    if (s_fat_mounted) unmountFatAfterWrite();
    s_storage->close();
    if (!bringUpVolume()) {
      s_ready = false;
    } else {
      normalizeCardVerdict();
      prepareVolumeContents();
      unmountFatAfterWrite();
      have_volume = true;
      if (sd_mount_failed) {
        // bringUpVolume() probed the card again and reported kReady because its
        // header authenticated; the filesystem is what failed, so say that.
        s_storage->noteSdState(storage::StorageState::kError);
      }
    }
  }

  // Even a failed format can have changed the active medium. Re-enumerate so a
  // host never keeps a capacity or partition table that does not exist. Publish
  // the geometry before connecting so the first capacity query after
  // enumeration is the new one.
  tud_disconnect();
  vTaskDelay(pdMS_TO_TICKS(500));
  s_ready = have_volume;
  s_capacity_blocks = have_volume ? s_storage->volumeSectors() : 0;
  tud_connect();
  s_card_gone = false;
  releaseStorageOp();

  MSC_LOGI(TAG, "format request finished: %s in %lld ms",
           storage::StorageErrorName(err),
           (esp_timer_get_time() - started) / 1000);
  *volume_changed = true;
  return err;
}

void mscSpikeStoragePoll()
{
  if (s_storage == nullptr) return;

  FormatRequest req;
  if (s_format_queue != nullptr &&
      xQueueReceive(s_format_queue, &req, 0) == pdTRUE) {
    bool volume_changed = false;
    const int err = handleFormatRequest(req, &volume_changed);
    // Cleared before the reports below: mscSpikeGetCaps() answers "not ready"
    // while the flag is set, and the FILE_CAPS that follows a format must carry
    // the new geometry, not a zeroed snapshot.
    s_format_active = false;
    // The socket may have changed while the format held the task.
    if (s_card_watcher != nullptr) {
      s_card_watcher->reset(s_storage->cardPresent());
    }
    // Result first, then the new geometry: the App needs FILE_FORMATTED before
    // it can make sense of the FILE_CAPS that follows.
    emitStorageEvent(kMscSpikeFormatFinished, err);
    if (volume_changed) {
      emitStorageEvent(kMscSpikeVolumeChanged, 0);
    }
    return;
  }

  if (s_switch_pending.exchange(false)) {
    if (!switchVolumeNow()) {
      // A transfer or a write still owns the volume. Keep the request and try
      // again on the next poll; the in-flight operation will finish or fail.
      s_switch_pending.store(true);
    }
  }

  if (!s_watch_cards || s_card_watcher == nullptr) return;

  // Drain an interrupt edge, then sample. The main loop runs every 10 ms, which
  // is the real latency bound; draining keeps the binary semaphore from staying
  // full and lets a future blocking caller use it.
  s_storage->waitForCardEvent(0);
  const bool present = s_storage->cardPresent();
  switch (s_card_watcher->update(present, cardNowMs())) {
    case storage::CardEvent::kRemoved:
      s_storage->noteCardPresence(false);
      MSC_LOGW(TAG, "SD card removed");
      if (s_storage->backend() == storage::StorageBackend::kSd) {
        // The active medium is gone, so stop serving it immediately. The
        // switch waits for an in-flight transfer to unwind; chunk writes see
        // s_card_gone and fail with FILE_ERROR.
        s_card_gone = true;
        s_ready = false;
        s_switch_pending.store(true);
      } else {
        // The internal volume is unaffected; only the card verdict changed.
        // Clearing s_card_gone matters here: a blank card can be pulled while
        // the internal volume is active, and the flag must not then block
        // every later transfer.
        s_card_gone = false;
        emitStorageEvent(kMscSpikeVolumeChanged, 0);
      }
      break;

    case storage::CardEvent::kInserted:
      s_storage->noteCardPresence(true);
      s_card_gone = false;
      MSC_LOGI(TAG, "SD card inserted");
      if (s_storage->backend() != storage::StorageBackend::kSd) {
        s_switch_pending.store(true);
      } else {
        emitStorageEvent(kMscSpikeVolumeChanged, 0);
      }
      break;

    case storage::CardEvent::kNone:
      break;
  }
}

// ------------------------------------------------------------- public ------

void mscSpikeInit()
{
  // Check the XTS / HKDF / GCM wiring against the vectors committed in
  // storage/CryptoVectors.h before any volume exists. Takes milliseconds and
  // needs no storage medium.
  //
  // This is a gate, not a log line: if the crypto path disagrees with the
  // reference vectors then every sector this firmware writes is suspect, and
  // mounting or formatting a volume would corrupt it further. Staying not-ready
  // keeps the USB volume absent, so the host sees "no storage" instead of a
  // corrupt FAT.
  {
    char err[96] = {};
    if (!storage::runCryptoSelfTest(err, sizeof(err))) {
      MSC_LOGE(TAG, "storage crypto self-test FAILED: %s", err);
      MSC_LOGE(TAG, "storage disabled; not mounting or formatting any volume");
      s_ready = false;
      return;
    }
    MSC_LOGI(TAG, "storage crypto self-test: pass");
  }

  MSC_LOGI(TAG, "PSRAM total=%u free=%u",
           (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

  // Reserve most of PSRAM for the file staging buffer, leaving headroom for
  // the rest of the system. SuperMini has 2 MB; V2 boards have 8 MB.
  {
    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t want = (psram_free > 384 * 1024) ? psram_free - 256 * 1024 : 0;
    const size_t max_want = 6u * 1024u * 1024u;
    if (want > max_want) want = max_want;
    for (size_t sz = want; sz >= 128 * 1024; sz /= 2) {
      s_file_buf = (uint8_t*)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (s_file_buf != nullptr) {
        s_file_buf_size = sz;
        break;
      }
    }
    MSC_LOGI(TAG, "file staging buffer: %u bytes", (unsigned)s_file_buf_size);
  }

  // The volume: the internal flash partition behind an A/B volume header and
  // AES-XTS. StorageManager opens an existing volume and reports what is wrong
  // with it; it never formats on its own, so the decision to rebuild stays here
  // where the log line explains it.
  static storage::StorageManager s_manager(storage::DeviceStoragePlatform());
  s_storage = &s_manager;

  // Bind the diskio driver first. A rebuild runs f_mkfs inside format(), and
  // f_mkfs asks the driver for GET_SECTOR_COUNT: with no driver registered that
  // call dereferences a null slot in FatFS' s_impls[] table.
  if (!mscdisk::bind(s_storage)) {
    s_storage = nullptr;
    s_ready = false;
    return;
  }

  if (!bringUpVolume()) {
    mscdisk::unbind();
    s_storage = nullptr;
    s_ready = false;
    return;
  }
  normalizeCardVerdict();

  uint32_t volume_sectors = s_storage->volumeSectors();
  const storage::StorageStatus status = s_storage->status();
  MSC_LOGI(TAG, "mounted %s (%s volume), fs_type=%u, sectors=%lu, cluster=%u",
           mscdisk::drive(), backendName(status.backend), (unsigned)s_fs.fs_type,
           (unsigned long)volume_sectors, (unsigned)s_fs.csize);
  if (status.sd_state != storage::StorageState::kAbsent &&
      status.sd_state != storage::StorageState::kReady) {
    // The App cannot report a card condition yet; the boot log is the only
    // place that says why the internal volume is in use.
    MSC_LOGW(TAG, "SD card verdict: %s", storageStateName(status.sd_state));
  }

  prepareVolumeContents();
  MSC_LOGI(TAG, "free bytes after init: %llu",
           (unsigned long long)s_free_bytes);

  // Unmount FatFS but keep the diskio driver registered: the MSC callbacks read
  // the volume directly through the manager, and a file write mounts it again
  // through mountFatForWrite(). Going through unmountFatAfterWrite() rather than
  // calling f_mount() here is what keeps s_fat_mounted honest - left true, the
  // next mountFatForWrite() would return success with no filesystem mounted.
  unmountFatAfterWrite();

  s_capacity_blocks = s_storage->volumeSectors();
  s_ready = true;
  MSC_LOGI(TAG, "MSC ready: %lu blocks x %lu bytes (read-only), staging=%u",
           (unsigned long)volume_sectors, (unsigned long)kBlockSize,
           (unsigned)s_file_buf_size);
}

bool mscSpikeStorageInit()
{
#if CONFIG_TOOTHBRIDGE_SD_ENABLE
  if (s_storage == nullptr) {
    return false;
  }
  if (s_card_watcher != nullptr) {
    return true;
  }

  // The queue is the only heap allocation this path needs. One slot: a second
  // request while one is queued is a duplicate, not work to schedule.
  s_format_queue = xQueueCreate(1, sizeof(FormatRequest));
  if (s_format_queue == nullptr) {
    MSC_LOGE(TAG, "format queue allocation failed; card watching continues");
  }

  static storage::CardWatcher watcher(s_storage->status().sd_present, 150);
  s_card_watcher = &watcher;
  s_watch_cards = s_storage->hasCardDetect();

  MSC_LOGI(TAG, "storage polling started (card detect %s)",
           s_watch_cards ? "wired" : "absent; boot-time probe only");
  return true;
#else
  return false;
#endif
}

bool mscSpikeRequestFormatSd(bool secure_erase)
{
#if CONFIG_TOOTHBRIDGE_SD_ENABLE && CONFIG_TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD
  if (s_format_queue == nullptr) {
    return false;
  }
  // The flag covers the whole request, from queueing to the end of the report.
  // Without the compare-exchange two near-simultaneous requests could both see
  // false, queue (one is dropped by the depth-1 queue) and format twice.
  bool expected = false;
  if (!s_format_active.compare_exchange_strong(expected, true)) {
    return false;
  }
  const FormatRequest req{secure_erase};
  if (xQueueSend(s_format_queue, &req, 0) != pdTRUE) {
    s_format_active = false;
    return false;
  }
  return true;
#else
  (void)secure_erase;
  return false;
#endif
}

void mscSpikeSetEventSink(MscSpikeEventSink sink, void* ctx)
{
  s_event_sink = sink;
  s_event_sink_ctx = ctx;
}

// ------------------------------------------------------- file transfer ------

bool mscSpikeGetCaps(MscSpikeCaps* caps)
{
  if (caps == nullptr) return false;
  *caps = MscSpikeCaps{};
  if (!s_ready || s_storage == nullptr || s_format_active.load()) {
    // During a switch or a format the manager lock is held for a long time.
    // Answer "not ready" from the flags we already have instead of blocking
    // this (packet) task, which would hold up every other BLE message.
    return false;
  }

  // tryStatus() rather than status(): a switch or a format that started after
  // the flag check above still owns the manager lock, and this task must not
  // wait for it. A failed snapshot means "not ready now"; the operation that
  // holds the lock publishes a fresh FILE_CAPS when it finishes.
  storage::StorageStatus st;
  if (!s_storage->tryStatus(&st)) {
    return false;
  }

  const bool buffer_ok = (s_file_buf != nullptr && s_file_buf_size > 0);
  const bool mounted = st.state == storage::StorageState::kReady;
  caps->ready = buffer_ok && mounted;

  // Volume geometry and free space come from the manager, which owns both. The
  // 8 KB header area is not addressable by the host or by FatFS, so reporting
  // the partition size here would be a lie the first read at the end of the
  // volume would expose. max_file is the manager's answer too: it already holds
  // back the FatFS metadata margin, and a second copy of that formula here is
  // how the host and the App start disagreeing.
  caps->total_bytes = st.total_bytes;
  caps->free_bytes = st.free_bytes;
  caps->buffer_bytes = static_cast<uint32_t>(s_file_buf_size);

  // The staging buffer is a second ceiling the manager knows nothing about.
  const uint64_t by_volume = st.max_file;
  caps->max_file = by_volume < (uint64_t)s_file_buf_size ? by_volume
                                                         : (uint64_t)s_file_buf_size;

  switch (st.backend) {
    case storage::StorageBackend::kInternal:
      caps->backend = kMscBackendInternal;
      break;
    case storage::StorageBackend::kSd:
      caps->backend = kMscBackendSd;
      break;
    case storage::StorageBackend::kNone:
      caps->backend = kMscBackendNone;
      break;
  }

  caps->flags = 0;
  if (st.encrypted) caps->flags |= kMscCapEncrypted;
  if (st.sd_present) caps->flags |= kMscCapSdPresent;
  if (st.sd_state == storage::StorageState::kNeedsFormat) {
    caps->flags |= kMscCapSdNeedsFormat;
  } else if (st.sd_state == storage::StorageState::kForeign) {
    caps->flags |= kMscCapSdForeign;
  }
  if (st.sd_state == storage::StorageState::kError) {
    caps->flags |= kMscCapSdError;
  }
  if (st.supports_secure_erase) {
    caps->flags |= kMscCapSecureErase;
  }
#if CONFIG_TOOTHBRIDGE_SD_ENABLE && CONFIG_TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD
  caps->flags |= kMscCapFormatAllowed;
#endif
  return caps->ready;
}

bool mscSpikeBeginTransfer(uint32_t id, const char* name, uint32_t size,
                           const uint8_t* sha256, char* err, size_t errlen)
{
  if (!s_ready || s_file_buf == nullptr || s_file_buf_size == 0) {
    setErr(err, errlen, "storage not ready");
    return false;
  }
  if (s_xfer_active) {
    setErr(err, errlen, "transfer already active");
    return false;
  }
  // The volume is owned from BEGIN to END/ABORT. A card switch or a format must
  // not slip in between two chunks, so the transfer holds the same operation
  // flag as the storage task.
  if (!acquireStorageOp()) {
    setErr(err, errlen, "storage busy");
    return false;
  }
  if (s_card_gone) {
    releaseStorageOp();
    setErr(err, errlen, "storage medium removed");
    return false;
  }
  if (size == 0 || size > s_file_buf_size) {
    releaseStorageOp();
    setErr(err, errlen, "file too large for PSRAM buffer");
    return false;
  }
  if (sha256 == nullptr) {
    releaseStorageOp();
    setErr(err, errlen, "missing sha256");
    return false;
  }
  if (s_storage == nullptr || s_storage->state() != storage::StorageState::kReady) {
    releaseStorageOp();
    setErr(err, errlen, "storage not ready");
    return false;
  }
  // max_file already carries the FatFS metadata margin and the volume ceiling.
  if (s_storage->status().max_file < size) {
    releaseStorageOp();
    setErr(err, errlen, "not enough flash space");
    return false;
  }
  if (!sanitizeName(name, s_xfer_name, sizeof(s_xfer_name))) {
    releaseStorageOp();
    setErr(err, errlen, "invalid file name");
    return false;
  }

  s_xfer_active = true;
  s_xfer_id = id;
  s_xfer_size = size;
  s_xfer_received = 0;
  memcpy(s_xfer_sha, sha256, sizeof(s_xfer_sha));
  mbedtls_sha256_init(&s_sha);
  mbedtls_sha256_starts(&s_sha, 0);

  MSC_LOGI(TAG, "begin transfer id=%lu name_len=%u size=%lu",
           (unsigned long)id, (unsigned)strlen(s_xfer_name), (unsigned long)size);
  return true;
}

bool mscSpikeWriteChunk(uint32_t id, uint32_t offset, const uint8_t* data,
                        size_t len, uint32_t* received, char* err, size_t errlen)
{
  if (!s_xfer_active || id != s_xfer_id) {
    setErr(err, errlen, "no matching transfer");
    return false;
  }
  if (s_card_gone) {
    // The transfer cannot land. Drop it here rather than letting every
    // remaining chunk fill PSRAM for a store that must fail.
    setErr(err, errlen, "storage medium removed");
    mbedtls_sha256_free(&s_sha);
    resetTransfer();
    releaseStorageOp();
    return false;
  }
  if (offset != s_xfer_received) {
    setErr(err, errlen, "offset mismatch");
    return false;
  }
  if (len == 0 || (uint64_t)offset + len > s_xfer_size) {
    setErr(err, errlen, "chunk out of range");
    return false;
  }

  memcpy(s_file_buf + offset, data, len);
  mbedtls_sha256_update(&s_sha, data, len);
  s_xfer_received += (uint32_t)len;
  if (received != nullptr) *received = s_xfer_received;
  return true;
}

bool mscSpikeEndTransfer(uint32_t id, char* err, size_t errlen)
{
  if (!s_xfer_active || id != s_xfer_id) {
    setErr(err, errlen, "no matching transfer");
    return false;
  }
  if (s_card_gone) {
    setErr(err, errlen, "storage medium removed");
    mbedtls_sha256_free(&s_sha);
    resetTransfer();
    releaseStorageOp();
    return false;
  }
  if (s_xfer_received != s_xfer_size) {
    setErr(err, errlen, "incomplete file");
    mbedtls_sha256_free(&s_sha);
    resetTransfer();
    releaseStorageOp();
    return false;
  }

  uint8_t digest[32];
  mbedtls_sha256_finish(&s_sha, digest);
  mbedtls_sha256_free(&s_sha);

  if (memcmp(digest, s_xfer_sha, sizeof(digest)) != 0) {
    setErr(err, errlen, "sha256 mismatch");
    resetTransfer();
    releaseStorageOp();
    return false;
  }

  char name[sizeof(s_xfer_name)];
  memcpy(name, s_xfer_name, sizeof(name));
  const uint32_t size = s_xfer_size;
  resetTransfer();

  bool ok = storeFile(name, s_file_buf, size, err, errlen);
  releaseStorageOp();
  MSC_LOGI(TAG, "end transfer id=%lu stored=%d", (unsigned long)id, ok ? 1 : 0);
  return ok;
}

bool mscSpikeAbortTransfer(uint32_t id)
{
  if (!s_xfer_active || id != s_xfer_id) return false;
  mbedtls_sha256_free(&s_sha);
  resetTransfer();
  releaseStorageOp();
  MSC_LOGW(TAG, "transfer id=%lu aborted", (unsigned long)id);
  return true;
}

// Runs on the NimBLE host task while the packet task may be mid-chunk, so
// only the state variables are reset here: mbedtls_sha256_free() from this
// task could race with a concurrent sha256_update(). The context holds no
// heap and is re-initialized by the next BeginTransfer, so skipping the
// free is safe.
void mscSpikeAbortActive()
{
  if (!s_xfer_active) return;
  MSC_LOGW(TAG, "transfer id=%lu aborted on disconnect", (unsigned long)s_xfer_id);
  resetTransfer();
  releaseStorageOp();
}

uint8_t mscSpikeClearUploads(char* err, size_t errlen)
{
  if (!acquireStorageOp()) {
    setErr(err, errlen, "storage busy");
    return 1;
  }
  if (s_card_gone) {
    setErr(err, errlen, "storage medium removed");
    releaseStorageOp();
    return 1;
  }

  detachUsbForWrite();

  bool ok = false;
  if (mountFatForWrite(err, errlen)) {
    // FR_NO_FILE is not a failure here: a concurrent delete (the host, or a
    // previous clear that stopped halfway) may have removed the entry between
    // readdir and unlink. Everything else means the volume still holds files
    // the caller believes are gone, so report the first failure and its op.
    FRESULT firstErr = FR_OK;
    const char* firstOp = "unlink";
    bool failed = false;
    auto record = [&](const char* op, FRESULT fr, bool ignoreNoFile) {
      if (fr == FR_OK || (ignoreNoFile && fr == FR_NO_FILE)) return;
      if (!failed) {
        failed = true;
        firstErr = fr;
        firstOp = op;
      }
    };

    FF_DIR dir;
    FILINFO info;
    FRESULT fr = f_opendir(&dir, mscdisk::Path("UPLOADS"));
    if (fr == FR_OK) {
      FRESULT rr = FR_OK;
      while ((rr = f_readdir(&dir, &info)) == FR_OK && info.fname[0] != '\0') {
        if (info.fattrib & AM_DIR) continue;
        char path[320];
        snprintf(path, sizeof(path), "%s/UPLOADS/%.200s", mscdisk::drive(),
                 info.fname);
        record("unlink", f_unlink(path), true);
      }
      record("readdir", rr, false);
      f_closedir(&dir);
    } else {
      record("opendir", fr, true);
    }

    record("unlink", f_unlink(mscdisk::Path("UPLOADS")), true);
    FRESULT mkdirFr = f_mkdir(mscdisk::Path("UPLOADS"));
    if (mkdirFr != FR_EXIST) {
      record("mkdir", mkdirFr, false);
    }

    if (failed) {
      char msg[72];
      snprintf(msg, sizeof(msg), "clear uploads: %s failed (FRESULT %d)",
               firstOp, (int)firstErr);
      MSC_LOGW(TAG, "%s", msg);
      setErr(err, errlen, msg);
    } else {
      updateFreeBytes();
      ok = true;
    }
  }

  if (s_fat_mounted) {
    unmountFatAfterWrite();
  }
  attachUsbAfterWrite();
  releaseStorageOp();
  return ok ? 0 : 1;
}

// ---------------------------------------------------------------- MSC ------

// Maps a StorageManager read failure to a SCSI sense code. A range error is the
// host asking for sectors past the medium, which is ILLEGAL REQUEST; a medium
// error is the flash or bus failing, which the host may retry.
static void setReadSense(uint8_t lun, int err)
{
  if (err == storage::kStorageErrRange) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
  } else if (err == storage::kStorageErrNotReady) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
  } else {
    tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x11, 0x00);
  }
}

extern "C" {

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16],
                        uint8_t product_rev[4])
{
  (void)lun;
  memset(vendor_id, ' ', 8);
  memset(product_id, ' ', 16);
  memset(product_rev, ' ', 4);
  memcpy(vendor_id, "ToothPST", 8);
  memcpy(product_id, "Read-Only Disk", 14);
  memcpy(product_rev, "1.0", 3);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
  if (!s_ready) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00); // medium not present
    return false;
  }
  return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t* block_count, uint16_t* block_size)
{
  (void)lun;
  // s_capacity_blocks is published by the tasks that mount a volume, so this
  // callback never waits on the manager lock. It is 0 unless a volume is ready.
  *block_count = s_capacity_blocks.load();
  *block_size = (uint16_t)kBlockSize;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start,
                           bool load_eject)
{
  (void)lun;
  (void)power_condition;
  (void)start;
  (void)load_eject;
  return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void* buffer,
                          uint32_t bufsize)
{
  if (!s_ready) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
    return -1;
  }

  if (s_storage == nullptr) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
    return -1;
  }

  const uint32_t volume_blocks = s_capacity_blocks.load();
  if (volume_blocks == 0) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
    return -1;
  }
  const uint64_t start = (uint64_t)lba * kBlockSize + offset;
  const uint64_t volume_bytes = (uint64_t)volume_blocks * kBlockSize;
  if (start + bufsize > volume_bytes) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00); // LBA out of range
    return -1;
  }

  // Aligned reads go straight into the caller's buffer: StorageManager decrypts
  // into it. Reads of an aligned range are what the host issues for the block
  // layer.
  if (offset == 0 && (bufsize % kBlockSize) == 0) {
    // tryReadSectors(): a format holds the manager lock for its whole run. A
    // blocking read here would stall the TinyUSB task (and HID) for minutes; the
    // host retries a NOT READY read.
    const int err = s_storage->tryReadSectors(lba, buffer, bufsize / kBlockSize);
    if (err != storage::kStorageOk) {
      setReadSense(lun, err);
      return -1;
    }
    return (int32_t)bufsize;
  }

  // Safety net for partial-block reads: decrypt whole sectors into the bounce
  // buffer, then slice. The volume is encrypted per sector, so a partial sector
  // cannot be decrypted in place.
  const uint32_t first = (uint32_t)(start / kBlockSize);
  const uint32_t last = (uint32_t)((start + bufsize - 1) / kBlockSize);
  const uint32_t total = (last - first + 1) * kBlockSize;
  if (total > sizeof(s_bounce)) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
    return -1;
  }
  const int err = s_storage->tryReadSectors(first, s_bounce, last - first + 1);
  if (err != storage::kStorageOk) {
    setReadSense(lun, err);
    return -1;
  }
  memcpy(buffer, s_bounce + (start - (uint64_t)first * kBlockSize), bufsize);
  return (int32_t)bufsize;
}

bool tud_msc_is_writable_cb(uint8_t lun)
{
  (void)lun;
  // TinyUSB uses this for MODE SENSE(6) and rejects WRITE(10) before it
  // reaches tud_msc_write10_cb. Returning false makes the host mount the
  // volume read-only instead of letting writes fail only at I/O time.
  return false;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
                           uint8_t* buffer, uint32_t bufsize)
{
  (void)lba;
  (void)offset;
  (void)buffer;
  (void)bufsize;
  // Defence in depth: TinyUSB normally rejects the write via
  // tud_msc_is_writable_cb() before this callback is reached.
  tud_msc_set_sense(lun, SCSI_SENSE_DATA_PROTECT, 0x27, 0x00);
  return -1;
}

int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void* buffer,
                        uint16_t bufsize)
{
  switch (scsi_cmd[0]) {
    case SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL:
      return 0;

    case SCSI_CMD_MODE_SENSE_6: {
      if (bufsize < 4) return -1;
      uint8_t* out = (uint8_t*)buffer;
      out[0] = 3;
      out[1] = 0;
      out[2] = 0x80; // write-protected
      out[3] = 0;
      return 4;
    }

    case SCSI_CMD_MODE_SENSE_10: {
      if (bufsize < 8) return -1;
      uint8_t* out = (uint8_t*)buffer;
      out[0] = 0;
      out[1] = 6;
      out[2] = 0;
      out[3] = 0x80; // write-protected
      out[4] = 0;
      out[5] = 0;
      out[6] = 0;
      out[7] = 0;
      return 8;
    }

    default:
      tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
      return -1;
  }
}

} // extern "C"

#else  // !CONFIG_TOOTHPASTE_MSC_SPIKE

// HID-only builds still compile the BLE file-transfer dispatch. These stubs
// keep that path linkable and let the app see "no storage" instead of a
// missing capability. MSC remains opt-in via CONFIG_TOOTHPASTE_MSC_SPIKE.

#include <cstring>

static void setStubErr(char* err, size_t errlen, const char* msg)
{
  if (err == nullptr || errlen == 0) return;
  strncpy(err, msg, errlen - 1);
  err[errlen - 1] = '\0';
}

void mscSpikeInit() {}

bool mscSpikeStorageInit() { return false; }

void mscSpikeStoragePoll() {}

bool mscSpikeRequestFormatSd(bool) { return false; }

void mscSpikeSetEventSink(MscSpikeEventSink, void*) {}

bool mscSpikeGetCaps(MscSpikeCaps* caps)
{
  if (caps != nullptr) *caps = MscSpikeCaps{};
  return false;
}

bool mscSpikeBeginTransfer(uint32_t, const char*, uint32_t, const uint8_t*,
                           char* err, size_t errlen)
{
  setStubErr(err, errlen, "file transfer not enabled in this build");
  return false;
}

bool mscSpikeWriteChunk(uint32_t, uint32_t, const uint8_t*, size_t,
                        uint32_t* received, char* err, size_t errlen)
{
  if (received != nullptr) *received = 0;
  setStubErr(err, errlen, "file transfer not enabled in this build");
  return false;
}

bool mscSpikeEndTransfer(uint32_t, char* err, size_t errlen)
{
  setStubErr(err, errlen, "file transfer not enabled in this build");
  return false;
}

bool mscSpikeAbortTransfer(uint32_t) { return false; }

void mscSpikeAbortActive() {}

uint8_t mscSpikeClearUploads(char* err, size_t errlen)
{
  setStubErr(err, errlen, "file transfer not enabled in this build");
  return 1;
}

#endif // CONFIG_TOOTHPASTE_MSC_SPIKE
