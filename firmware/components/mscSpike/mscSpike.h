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

struct MscSpikeCaps {
  bool ready;             // volume is attached and the buffer exists
  uint32_t total_bytes;   // active volume size; UINT32_MAX when larger
  uint32_t free_bytes;    // free space on the active volume; UINT32_MAX when larger
  uint32_t buffer_bytes;  // PSRAM staging buffer size
  uint32_t max_file;      // min(buffer, free - margin); UINT32_MAX when larger
};

void mscSpikeInit();

bool mscSpikeGetCaps(MscSpikeCaps* caps);

// Begin a single file transfer. The name is sanitized; sha256 must be 32 B.
// The file is staged in PSRAM and only written to flash on EndTransfer().
bool mscSpikeBeginTransfer(uint32_t id, const char* name, uint32_t size,
                           const uint8_t* sha256, char* err, size_t errlen);

// Copy one contiguous chunk into the staging buffer. offset must equal the
// bytes received so far.
bool mscSpikeWriteChunk(uint32_t id, uint32_t offset, const uint8_t* data,
                        size_t len, uint32_t* received, char* err, size_t errlen);

// Verify SHA-256, disconnect USB, write the file to UPLOADS/, reconnect USB.
// This blocks for a few seconds (flash write + re-enumeration).
bool mscSpikeEndTransfer(uint32_t id, char* err, size_t errlen);

// Cancel the active transfer. Returns false when no transfer with this id is
// active — the caller then knows the file was already stored or never started,
// and must not report a cancellation it did not perform.
bool mscSpikeAbortTransfer(uint32_t id);

// Abort whatever transfer is active, no id needed. Used on BLE disconnect:
// the sending client is gone, so a half-received transfer can never complete.
void mscSpikeAbortActive();

// Delete all files in UPLOADS/ (the spike test files at the root stay).
// Returns 0 on success, 1 on failure.
uint8_t mscSpikeClearUploads(char* err, size_t errlen);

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
