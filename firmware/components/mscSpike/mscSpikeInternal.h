#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "sdkconfig.h"

#if CONFIG_TOOTHPASTE_MSC_SPIKE

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "ff.h"

#include "mscSpike.h"
#include "storage/BlockDevice.h"
#include "storage/CardWatcher.h"
#include "storage/StorageManager.h"

// State shared by the mscSpike translation units:
//
//   mscSpike.cpp          boot, event sink, log session, HID-only stubs
//   mscSpikeStorage.cpp   volume bring-up, card events, format requests
//   mscSpikeTransfer.cpp  file staging, UPLOADS/ writes, FILE_CAPS
//   mscSpikeMsc.cpp       TinyUSB MSC callbacks
//
// The variables are inline so every unit sees the same object. They are the
// file-scope statics this component used to keep in a single file; comments
// that name a variable (s_ready, s_card_gone, ...) apply to the definitions
// below.
namespace mscspike {

inline constexpr uint32_t kBlockSize = storage::kSectorSize;

// The volume lives behind StorageManager: it owns the partition, the volume
// header and the XTS layer. This component only mounts FatFS on the drive the
// manager exposes and serves the MSC callbacks from it.
//
// s_storage is a pointer rather than an object because the MSC callbacks are
// plain C functions and FatFS re-enters the diskio driver from whichever task
// mounts the volume.
inline storage::StorageManager* s_storage = nullptr;
inline FATFS s_fs;
// Read by the USB MSC callbacks on the TinyUSB task and written by the packet
// and storage tasks. Atomic because the two cores really do run these at the
// same time, and a switch sets it false before it touches the volume.
inline std::atomic<bool> s_ready{false};
// Capacity of the mounted volume, published for the MSC callbacks. They run on
// the TinyUSB task and must not take the manager lock: a format holds it for its
// whole run, and blocking there would stall HID too. 0 means "no volume".
inline std::atomic<uint32_t> s_capacity_blocks{0};

// File staging. Two modes share the transfer state:
//
//   * kPsram   - the whole file lives in the PSRAM buffer until EndTransfer()
//                (internal volume, and any card build with staging disabled).
//   * kStaging - chunks are appended to the card's staging area as they
//                arrive, so the host keeps seeing the old volume and the file
//                is not limited by PSRAM. EndTransfer() copies the staged
//                bytes into UPLOADS/.
//
// s_file_buf is allocated once by mscSpikeInit(); the staging path uses the
// much smaller s_stage_buf for appending and for the final copy.
enum class XferMode { kNone, kPsram, kStaging };
inline XferMode s_xfer_mode = XferMode::kNone;

inline uint8_t* s_file_buf = nullptr;
inline size_t s_file_buf_size = 0;
// One buffer for the staged path's append window (reception) and its copy
// block (EndTransfer). The two phases never overlap.
inline uint8_t* s_stage_buf = nullptr;
inline size_t s_stage_buf_size = 0;
inline uint64_t s_free_bytes = 0;

inline bool s_fat_mounted = false;

// One storage operation at a time: a file transfer (which owns the volume from
// BEGIN to END), a format, a clear, or a card switch. The storage task and the
// packet task race for it, so the flag is atomic and the winner keeps it. The
// owner task handle lets releaseStorageOp() ignore a mistaken or already
// completed release instead of dropping a lock another operation now holds.
inline std::atomic<bool> s_storage_busy{false};
inline std::atomic<TaskHandle_t> s_storage_op_owner{nullptr};
// Set while the card in use has been pulled out. Chunk writes check it before
// touching the buffer, so an in-flight transfer ends with FILE_ERROR instead of
// waiting for the driver to time out on every remaining chunk.
inline std::atomic<bool> s_card_gone{false};

inline bool acquireStorageOp()
{
  bool expected = false;
  if (!s_storage_busy.compare_exchange_strong(expected, true,
                                              std::memory_order_acq_rel)) {
    return false;
  }
  s_storage_op_owner.store(xTaskGetCurrentTaskHandle(),
                           std::memory_order_release);
  return true;
}

inline void releaseStorageOp()
{
  TaskHandle_t expected = xTaskGetCurrentTaskHandle();
  if (!s_storage_op_owner.compare_exchange_strong(expected, nullptr,
                                                  std::memory_order_acq_rel)) {
    return;
  }
  s_storage_busy.store(false, std::memory_order_release);
}

// Card events and format requests are serialized by one task. Formatting can
// take minutes with secure erase and must not run on the packet task.
struct FormatRequest {
  bool secure_erase;
};
inline QueueHandle_t s_format_queue = nullptr;
// Owned by mscSpikeStorageInit() on the main task. The watcher needs a stable
// address across polls, so it lives in a function-local static.
inline storage::CardWatcher* s_card_watcher = nullptr;
inline bool s_watch_cards = false;
inline std::atomic<bool> s_switch_pending{false};
// True from the moment the storage task picks up a format until it finishes.
// A second request while the first is still erasing would format the card twice
// (and the App can already be back at its UI after a timeout).
inline std::atomic<bool> s_format_active{false};

inline MscSpikeEventSink s_event_sink = nullptr;
inline void* s_event_sink_ctx = nullptr;

// Helpers used by more than one unit. The comment names the file that defines
// the function.
void setErr(char* err, size_t errlen, const char* msg);       // Transfer
bool ensureUploads(char* err, size_t errlen);                 // Transfer
void updateFreeBytes();                                       // Storage
bool mountFatForWrite(char* err, size_t errlen);              // Storage
void unmountFatAfterWrite();                                  // Storage
const char* backendName(storage::StorageBackend backend);     // Storage
const char* storageStateName(storage::StorageState state);    // Storage
bool bringUpVolume();                                         // Storage
void detachUsbForWrite();                                     // Storage
void attachUsbAfterWrite();                                   // Storage
void normalizeCardVerdict();                                  // Storage
void prepareVolumeContents();                                 // Storage

}  // namespace mscspike

#endif  // CONFIG_TOOTHPASTE_MSC_SPIKE
