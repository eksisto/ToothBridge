#include "mscSpikeInternal.h"

#include <cstdio>
#include <cstdlib>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

#include "mscSpikeDiskio.h"
#include "mscSpikeTestFiles.h"

#include "tusb.h"

static const char* TAG = "MSC_SPIKE";

using namespace mscspike;

namespace mscspike {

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

void updateFreeBytes()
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

bool mountFatForWrite(char* err, size_t errlen)
{
  if (s_fat_mounted) return true;
  if (s_storage == nullptr || s_storage->state() != storage::StorageState::kReady) {
    setErr(err, errlen, "no storage volume");
    return false;
  }

  FRESULT fr = f_mount(&s_fs, mscdisk::drive(), 1);
  if (fr != FR_OK) {
    // The FRESULT tells the difference between a medium that stopped answering
    // (FR_DISK_ERR), a volume that no longer looks like FAT (FR_NO_FILESYSTEM)
    // and a driver that reports no medium (FR_NOT_READY). The caller only sees
    // a short message, so it has to be in the log.
    MSC_LOGW(TAG, "mount for write failed: FRESULT %d", (int)fr);
    char msg[48];
    snprintf(msg, sizeof(msg), "mount failed (%d)", (int)fr);
    setErr(err, errlen, msg);
    return false;
  }
  s_fat_mounted = true;
  return true;
}

void unmountFatAfterWrite()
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

const char* backendName(storage::StorageBackend backend)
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

const char* storageStateName(storage::StorageState state)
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
bool bringUpVolume()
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

void detachUsbForWrite()
{
  s_ready = false;
  tud_disconnect();
  // Give the host time to release the volume before the FAT is modified.
  vTaskDelay(pdMS_TO_TICKS(500));
}

void attachUsbAfterWrite()
{
  tud_connect();
  // A card that was pulled while the write was running is not a usable volume,
  // even though TinyUSB is connected again. The storage task switches to the
  // internal volume as soon as the operation releases it.
  s_ready = !s_card_gone;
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
void normalizeCardVerdict()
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
void prepareVolumeContents()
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

}  // namespace mscspike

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

