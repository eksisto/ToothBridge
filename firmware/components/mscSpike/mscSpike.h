#pragma once

#include <stddef.h>
#include <stdint.h>

// Read-only USB MSC volume + file transfer staging.
//
// mscSpikeInit() formats the "storage" partition as FAT16 on first boot,
// writes the compatibility test files, and exposes the volume read-only over
// TinyUSB MSC. When enabled, it also allocates a PSRAM staging buffer for
// files received over BLE.
//
// File writes happen only while the USB MSC interface is disconnected. The
// volume is re-enumerated after the write so the host sees a consistent FAT.

// FILE_CAPS v2 backend byte. 0 means no volume, 1 the internal flash
// partition, 2 the microSD card. The numbers are wire values, not an enum the
// firmware branches on.
enum MscSpikeBackend : uint8_t {
  kMscBackendNone = 0,
  kMscBackendInternal = 1,
  kMscBackendSd = 2,
};

// FILE_CAPS v2 flags. docs/PROTOCOL.md "FILE_CAPS" is the authority.
enum MscSpikeCapFlags : uint8_t {
  kMscCapEncrypted = 1u << 0,
  kMscCapSdPresent = 1u << 1,
  kMscCapSdNeedsFormat = 1u << 2,
  kMscCapSdForeign = 1u << 3,
  kMscCapStreaming = 1u << 4,  // the SD staging path accepts large files
  kMscCapSecureErase = 1u << 5,
  // Not in docs/SD_STORAGE_PLAN.md 6.5's original table. A card whose header
  // opened but whose filesystem did not mount has no other wire value, and
  // "present but the active volume is internal" alone also covers the one
  // tick between inserting a good card and switching to it.
  kMscCapSdError = 1u << 6,
  // This build acts on FileFormatRequest (TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD).
  // Without it the App must not offer a destructive entry point that the
  // firmware always refuses with "not ready".
  kMscCapFormatAllowed = 1u << 7,
};

struct MscSpikeCaps {
  bool ready;             // volume is attached and the buffer exists
  uint64_t total_bytes;   // active volume size
  uint64_t free_bytes;    // free space on the active volume
  uint32_t buffer_bytes;  // PSRAM staging buffer size
  uint64_t max_file;      // min(volume free, staging area); PSRAM-capped without staging
  uint8_t backend;        // MscSpikeBackend
  uint8_t flags;          // MscSpikeCapFlags
};

void mscSpikeInit();

// Prepares card watching and format handling. Called from hidSetup() right after
// tudsetup(), so the queue exists before a client can send a format request.
// It allocates only the small queue; the format itself runs later on the main
// task's existing 16 KiB stack. A separate 6 KiB task is what pushed the hwUI
// task over the internal-RAM cliff in 0.15.0 (docs/FIRMWARE.md, "hwUI 任务与
// 内部 RAM 预算"). Returns false when this build has no card slot or storage was
// not initialized.
bool mscSpikeStorageInit();

// One non-blocking slice of card/format work, called from the main loop. Card
// events are debounced across calls (150 ms). A format request can keep this
// call busy for minutes; that is why it must never run on the BLE packet task.
void mscSpikeStoragePoll();

bool mscSpikeGetCaps(MscSpikeCaps* caps);

// Begin a single file transfer. The name is sanitized.
//
//   sha256  either the 32-byte digest of the whole file or nullptr when the
//           client computes it while reading and sends it with FILE_END. At
//           least one of the two must be present; the firmware cannot verify a
//           transfer that carries neither.
//   offset  bytes already staged for this transferId (0 = new transfer). A
//           non-zero offset resumes a staged transfer after a dropped link; the
//           firmware accepts it only when the card holds a staged journal with
//           the same id, size and name hash, and the offset does not run past
//           what was received. Otherwise the call fails and the client starts
//           over at 0.
//
// On a card with a staging area the file is streamed to that area, so `size`
// is bounded by the staging area and the card's free space, not by PSRAM. The
// internal volume keeps the whole-file PSRAM path.
bool mscSpikeBeginTransfer(uint32_t id, const char* name, uint32_t size,
                           const uint8_t* sha256, uint32_t offset, char* err,
                           size_t errlen);

// Copy one contiguous chunk into the staging area or the PSRAM buffer. offset
// must equal the bytes received so far.
bool mscSpikeWriteChunk(uint32_t id, uint32_t offset, const uint8_t* data,
                        size_t len, uint32_t* received, char* err, size_t errlen);

// Make the progress up to now resumable and return the offset the client may
// resume from. The BLE layer calls this before a progress FILE_ACK so the value
// it reports is backed by staged bytes. On the PSRAM path this only reports the
// received count: that buffer does not survive a disconnect.
bool mscSpikeCheckpointTransfer(uint32_t id, uint32_t* resumable, char* err,
                                size_t errlen);

// Verify the digest, write the file to UPLOADS/ and reconnect USB. On the
// staging path the bytes are copied out of the staging area and hashed while
// they are written, so a corrupt staging read is caught before FILE_OK. This
// blocks for the duration of the copy (minutes for a large file).
//
// `sha256` is the digest from FileEndPacket, or nullptr when the client sent it
// with BEGIN. When both are present both must match.
bool mscSpikeEndTransfer(uint32_t id, const uint8_t* sha256, char* err,
                         size_t errlen);

// Cancel the active transfer. Returns false when no transfer with this id is
// active — the caller then knows the file was already stored or never started,
// and must not report a cancellation it did not perform.
bool mscSpikeAbortTransfer(uint32_t id);

// Abort whatever transfer is active, no id needed. Used on BLE disconnect:
// the sending client is gone, so a half-received transfer can never complete.
void mscSpikeAbortActive();

// Apply an abort requested by mscSpikeAbortActive(). Called by the BLE packet
// task between packets: the transfer state, crypto context and storage lock
// are owned by that task, so the disconnect callback only raises the request.
void mscSpikeApplyPendingAbort();

// Delete all files in UPLOADS/ (the spike test files at the root stay).
// Returns 0 on success, 1 on failure.
uint8_t mscSpikeClearUploads(char* err, size_t errlen);

// Asynchronous SD format. The request is queued for the main-task poll, which
// releases the active volume, formats the card, mounts it, re-enumerates USB and
// then reports kMscSpikeFormatFinished through the event sink, followed by
// kMscSpikeVolumeChanged. Returns false when this build has no card slot, the
// format permission is compiled out, or a request is already queued; in that
// case no event follows and the caller answers immediately.
bool mscSpikeRequestFormatSd(bool secure_erase);

// Events the storage poll reports to the BLE layer. Plain integers so this
// header does not pull in a protocol dependency.
enum MscSpikeEvent : int {
  // The active backend, its capacity or the card's verdict changed. The App's
  // cached FILE_CAPS is stale; send a fresh one.
  kMscSpikeVolumeChanged = 1,
  // A format request finished. `error` is the storage error code; the BLE layer
  // answers FILE_FORMATTED with it.
  kMscSpikeFormatFinished = 2,
};
using MscSpikeEventSink = void (*)(void* ctx, int event, int error);

// Installs the receiver for the events above. Called once from BLE setup, after
// the response characteristic exists. The callbacks run on the main task's
// storage poll. Null disables reporting.
void mscSpikeSetEventSink(MscSpikeEventSink sink, void* ctx);

// Log correlation only: the BLE layer passes the client's `s<n>` log id on AUTH
// so transfer lines carry the same key as the connection lines
// (docs/OBSERVABILITY.md). 0 means none and prints `s=-`; nothing branches on
// this value.
void mscSpikeSetLogSession(uint64_t id);
const char* mscSpikeLogSession();

// Same as ESP_LOGx with the session id in front.
#define MSC_LOGE(tag, fmt, ...) ESP_LOGE(tag, "s=%s " fmt, mscSpikeLogSession(), ##__VA_ARGS__)
#define MSC_LOGW(tag, fmt, ...) ESP_LOGW(tag, "s=%s " fmt, mscSpikeLogSession(), ##__VA_ARGS__)
#define MSC_LOGI(tag, fmt, ...) ESP_LOGI(tag, "s=%s " fmt, mscSpikeLogSession(), ##__VA_ARGS__)
