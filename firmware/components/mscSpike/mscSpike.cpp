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

#include "mscSpikeInternal.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "mscSpikeDiskio.h"
#include "storage/StorageCryptoSelfTest.h"
#include "storage/StorageManagerDevice.h"

static const char* TAG = "MSC_SPIKE";

using namespace mscspike;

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

  // The staged path's append window and copy block. Small and fixed: the
  // whole point of the staging area is that PSRAM no longer has to hold the
  // file. A card build without this buffer falls back to the PSRAM path.
  {
    constexpr size_t kStageBytes = 16 * 1024;
    s_stage_buf = (uint8_t*)heap_caps_malloc(kStageBytes,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_stage_buf != nullptr) {
      s_stage_buf_size = kStageBytes;
    }
    MSC_LOGI(TAG, "staging window: %u bytes", (unsigned)s_stage_buf_size);
  }

  // Reserve most of PSRAM for the whole-file staging buffer used by the
  // internal volume, leaving headroom for the rest of the system. SuperMini
  // has 2 MB; V2 boards have 8 MB.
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

void mscSpikeSetEventSink(MscSpikeEventSink sink, void* ctx)
{
  s_event_sink = sink;
  s_event_sink_ctx = ctx;
}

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
                           uint32_t, char* err, size_t errlen)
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

bool mscSpikeCheckpointTransfer(uint32_t, uint32_t* resumable, char*, size_t)
{
  if (resumable != nullptr) *resumable = 0;
  return false;
}

bool mscSpikeEndTransfer(uint32_t, const uint8_t*, char* err, size_t errlen)
{
  setStubErr(err, errlen, "file transfer not enabled in this build");
  return false;
}

bool mscSpikeAbortTransfer(uint32_t) { return false; }

void mscSpikeAbortActive() {}

void mscSpikeApplyPendingAbort() {}

uint8_t mscSpikeClearUploads(char* err, size_t errlen)
{
  setStubErr(err, errlen, "file transfer not enabled in this build");
  return 1;
}

#endif // CONFIG_TOOTHPASTE_MSC_SPIKE
