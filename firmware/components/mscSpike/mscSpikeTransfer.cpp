#include "mscSpikeInternal.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"

#include "mbedtls/sha256.h"

#include "mscSpikeDiskio.h"
#include "storage/StagingArea.h"

static const char* TAG = "MSC_SPIKE";

using namespace mscspike;

namespace mscspike {

// One transfer in flight. The two modes share these fields; EndTransfer()
// verifies them and resetTransfer() clears them.
static bool s_xfer_active = false;
static uint32_t s_xfer_id = 0;
static uint32_t s_xfer_size = 0;
static uint32_t s_xfer_received = 0;
static bool s_xfer_has_begin_sha = false;
static uint8_t s_xfer_sha[32] = {};
static char s_xfer_name[128] = {};
static mbedtls_sha256_context s_sha;
// Raised by mscSpikeAbortActive() on the NimBLE host task; applied by
// packetTask at a safe point between packets.
static std::atomic<bool> s_abort_requested{false};

// Consume a pending disconnect abort while packetTask is inside a store.
static bool takeAbortRequest()
{
  return s_abort_requested.exchange(false, std::memory_order_acq_rel);
}

// Staging append window. s_stage_buf holds bytes [s_stage_sector*512, ...);
// s_stage_len of them are valid, at most half a sector are the tail that has
// not been written yet. Staged sectors always cover a prefix of the file, so
// the journal never names a sector that was not issued to the card.
//
// That is weaker than "already durably on the medium": SdBackend::sync() is a
// no-op on this hardware (sdmmc_write_sectors() has no flush command), so the
// card's own write cache decides what survives a power cut. Resume is
// guaranteed across a BLE disconnect, not across a power loss.
static size_t s_stage_len = 0;
static uint32_t s_stage_sector = 0;

static FIL s_upload_fil;

void setErr(char* err, size_t errlen, const char* msg)
{
  if (err != nullptr && errlen > 0) {
    strncpy(err, msg, errlen - 1);
    err[errlen - 1] = '\0';
  }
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

bool ensureUploads(char* err, size_t errlen)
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

static void resetStageWindow()
{
  s_stage_len = 0;
  s_stage_sector = 0;
}

static void resetTransfer()
{
  s_xfer_active = false;
  s_xfer_mode = XferMode::kNone;
  s_xfer_id = 0;
  s_xfer_size = 0;
  s_xfer_received = 0;
  s_xfer_has_begin_sha = false;
  s_xfer_name[0] = '\0';
  resetStageWindow();
}

// Drops the transfer state and the volume ownership. The staging journal is
// deliberately left behind: it is what lets the App resume after a dropped
// link. `sha_release` is false when the caller runs on a different task than
// the one that may be inside mbedtls_sha256_update() (see mscSpikeAbortActive).
static void abortTransferState(bool sha_release)
{
  if (sha_release && s_xfer_mode == XferMode::kPsram) {
    mbedtls_sha256_free(&s_sha);
  }
  resetTransfer();
  releaseStorageOp();
}

static bool stagingEnabled()
{
  return s_storage != nullptr && s_stage_buf != nullptr &&
         s_stage_buf_size >= kBlockSize && s_storage->stagingSectors() > 1;
}

// Largest file the staging area can hold. 64-bit on purpose: at the Kconfig
// maximum the sector count times 512 fits uint32 with only 512 B to spare, and
// a future range bump would wrap silently.
static uint64_t stagingCapBytes()
{
  const uint64_t sectors =
      storage::StagingDataSectors(s_storage->stagingSectors());
  return sectors * storage::kSectorSize;
}

// -------------------------------------------------------- staging journal --

static bool writeJournal(uint32_t received, char* err, size_t errlen)
{
  storage::StagingRecord record;
  record.transfer_id = s_xfer_id;
  record.size = s_xfer_size;
  record.received = received;
  record.name_hash = storage::StagingNameHash(s_xfer_name);

  uint8_t sector[storage::kSectorSize];
  if (!storage::EncodeStagingRecord(record, sector)) {
    setErr(err, errlen, "staging journal rejected");
    return false;
  }
  // Every byte the journal names has been issued to the card in order, and the
  // journal itself is written after them. The storage layer's sync is a no-op
  // on SD (no flush command exists), so this orders writes but cannot promise
  // they reached the NAND: a power cut may still lose the tail. Resume is
  // therefore guaranteed across a BLE disconnect, not across a power loss.
  if (s_storage->stagingSync() != storage::kStorageOk) {
    setErr(err, errlen, "staging sync failed");
    return false;
  }
  if (s_storage->stagingWrite(storage::kStagingJournalSector, sector, 1) !=
      storage::kStorageOk) {
    setErr(err, errlen, "staging journal write failed");
    return false;
  }
  return true;
}

static bool clearJournal()
{
  uint8_t sector[storage::kSectorSize];
  storage::ClearStagingRecord(sector);
  return s_storage->stagingWrite(storage::kStagingJournalSector, sector, 1) ==
         storage::kStorageOk;
}

// Reads the journal sector. Returns false only when the medium could not be
// read; `*decoded` says whether the sector held a record. The two are different
// answers: an I/O error fails the BEGIN, a blank or stale sector simply means
// there is nothing to resume and the client starts over.
static bool readJournal(storage::StagingRecord* out, bool* decoded, char* err,
                        size_t errlen)
{
  uint8_t sector[storage::kSectorSize];
  if (s_storage->stagingRead(storage::kStagingJournalSector, sector, 1) !=
      storage::kStorageOk) {
    setErr(err, errlen, "staging journal read failed");
    return false;
  }
  *decoded = storage::DecodeStagingRecord(sector, out);
  return true;
}

// -------------------------------------------------------- staging writes --

// Writes the full sectors currently buffered and keeps the partial tail.
// `pad_tail` also writes the tail padded to a full sector without consuming it,
// which is what a checkpoint needs: the medium then covers every byte the
// journal claims, and the tail is rewritten when reception continues.
static bool flushStage(bool pad_tail, char* err, size_t errlen)
{
  const uint32_t full = (uint32_t)(s_stage_len / storage::kSectorSize);
  if (full > 0) {
    if (s_storage->stagingWrite(
            storage::kStagingFirstDataSector + s_stage_sector, s_stage_buf,
            full) != storage::kStorageOk) {
      setErr(err, errlen, "staging write failed");
      return false;
    }
    s_stage_sector += full;
    s_stage_len %= storage::kSectorSize;
    if (s_stage_len > 0) {
      memmove(s_stage_buf, s_stage_buf + full * storage::kSectorSize,
              s_stage_len);
    }
  }

  if (pad_tail && s_stage_len > 0) {
    // Zero the padding on our copy only. The caller's buffer is reused by the
    // append path, which overwrites the tail from s_stage_len on.
    const size_t tail = s_stage_len;
    memset(s_stage_buf + tail, 0, storage::kSectorSize - tail);
    if (s_storage->stagingWrite(
            storage::kStagingFirstDataSector + s_stage_sector, s_stage_buf,
            1) != storage::kStorageOk) {
      setErr(err, errlen, "staging write failed");
      return false;
    }
  }
  return true;
}

static bool appendStage(const uint8_t* data, size_t len, char* err,
                        size_t errlen)
{
  while (len > 0) {
    const size_t room = s_stage_buf_size - s_stage_len;
    const size_t n = len < room ? len : room;
    memcpy(s_stage_buf + s_stage_len, data, n);
    s_stage_len += n;
    data += n;
    len -= n;
    if (s_stage_len >= s_stage_buf_size) {
      if (!flushStage(false, err, errlen)) {
        return false;
      }
    }
  }
  return true;
}

// Verifies the staged bytes against the BEGIN/END digests before mounting the
// FAT volume, then copies them into UPLOADS/<name>. Both digests are checked
// when the client sent one with BEGIN and one with END.
static bool storeStaged(const char* name, uint32_t size, const uint8_t* begin_sha,
                        const uint8_t* end_sha, char* err, size_t errlen)
{
  const int64_t t0 = esp_timer_get_time();
  detachUsbForWrite();

  bool ok = false;
  bool file_open = false;
  bool sha_started = false;
  uint8_t digest[32] = {};
  char tmp_path[64];
  char final_path[192];
  snprintf(tmp_path, sizeof(tmp_path), "%s/UPLOADS/TPART.TMP",
           mscdisk::drive());

  if (takeAbortRequest()) {
    setErr(err, errlen, "aborted on disconnect");
    goto done;
  }

  // Verify SHA-256 over the encrypted staging area BEFORE writing any bytes
  // to the visible FAT filesystem so power loss cannot leave an unverified file.
  mbedtls_sha256_init(&s_sha);
  sha_started = true;
  mbedtls_sha256_starts(&s_sha, 0);

  {
    uint32_t hashed = 0;
    uint32_t sector = 0;
    while (hashed < size) {
      if (takeAbortRequest()) {
        setErr(err, errlen, "aborted on disconnect");
        goto done;
      }
      uint32_t n = size - hashed;
      if (n > s_stage_buf_size) n = (uint32_t)s_stage_buf_size;
      const uint32_t sectors =
          (n + storage::kSectorSize - 1) / storage::kSectorSize;
      if (s_storage->stagingRead(storage::kStagingFirstDataSector + sector,
                                 s_stage_buf, sectors) !=
          storage::kStorageOk) {
        setErr(err, errlen, "staging read failed");
        goto done;
      }
      mbedtls_sha256_update(&s_sha, s_stage_buf, n);
      hashed += n;
      sector += sectors;
    }
  }

  mbedtls_sha256_finish(&s_sha, digest);
  if ((begin_sha != nullptr && memcmp(digest, begin_sha, sizeof(digest)) != 0) ||
      (end_sha != nullptr && memcmp(digest, end_sha, sizeof(digest)) != 0)) {
    setErr(err, errlen, "sha256 mismatch");
    goto done;
  }

  if (!mountFatForWrite(err, errlen)) goto done;
  if (!ensureUploads(err, errlen)) goto done;

  f_unlink(tmp_path);
  if (f_open(&s_upload_fil, tmp_path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    setErr(err, errlen, "open temp failed");
    goto done;
  }
  file_open = true;

  {
    uint32_t copied = 0;
    uint32_t sector = 0;
    while (copied < size) {
      if (takeAbortRequest()) {
        setErr(err, errlen, "aborted on disconnect");
        goto done;
      }
      uint32_t n = size - copied;
      if (n > s_stage_buf_size) n = (uint32_t)s_stage_buf_size;
      const uint32_t sectors =
          (n + storage::kSectorSize - 1) / storage::kSectorSize;
      if (s_storage->stagingRead(storage::kStagingFirstDataSector + sector,
                                 s_stage_buf, sectors) !=
          storage::kStorageOk) {
        setErr(err, errlen, "staging read failed");
        goto done;
      }

      UINT written = 0;
      if (f_write(&s_upload_fil, s_stage_buf, n, &written) != FR_OK ||
          written != n) {
        setErr(err, errlen, "write failed");
        goto done;
      }
      copied += n;
      sector += sectors;
    }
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

  snprintf(final_path, sizeof(final_path), "%s/UPLOADS/%s",
           mscdisk::drive(), name);
  if (takeAbortRequest()) {
    setErr(err, errlen, "aborted on disconnect");
    goto done;
  }
  f_unlink(final_path);
  if (f_rename(tmp_path, final_path) != FR_OK) {
    setErr(err, errlen, "rename failed");
    goto done;
  }

  // The transfer is complete. A journal left here would let the App resume a
  // file that already exists, so clearing it is part of the commit. A failure
  // is a warning: the next BEGIN at offset 0 overwrites it anyway.
  if (!clearJournal()) {
    MSC_LOGW(TAG, "staged journal could not be cleared after storing");
  }

  updateFreeBytes();
  ok = true;
  MSC_LOGI(TAG, "stored %u staged bytes in %lld ms", (unsigned)size,
           (esp_timer_get_time() - t0) / 1000);

done:
  if (!ok) {
    MSC_LOGW(TAG, "staged store failed: %s", err != nullptr ? err : "(no detail)");
  }
  if (sha_started) {
    mbedtls_sha256_free(&s_sha);
  }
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

  if (takeAbortRequest()) {
    setErr(err, errlen, "aborted on disconnect");
    goto done;
  }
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
      if (takeAbortRequest()) {
        setErr(err, errlen, "aborted on disconnect");
        goto done;
      }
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
  if (takeAbortRequest()) {
    setErr(err, errlen, "aborted on disconnect");
    goto done;
  }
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

}  // namespace mscspike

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

  const bool staging = st.staging_bytes > 0 && s_stage_buf != nullptr;
  const bool buffer_ok = (s_file_buf != nullptr && s_file_buf_size > 0);
  const bool mounted = st.state == storage::StorageState::kReady;
  // The PSRAM buffer is only needed for the internal volume and for a card
  // build without a staging area. A staging transfer needs neither.
  caps->ready = mounted && (buffer_ok || staging);

  // Volume geometry and free space come from the manager, which owns both. The
  // 8 KB header area is not addressable by the host or by FatFS, so reporting
  // the partition size here would be a lie the first read at the end of the
  // volume would expose. max_file is the manager's answer too: it already holds
  // back the FatFS metadata margin, the staging ceiling and the free space, and
  // a second copy of that formula here is how the host and the App start
  // disagreeing.
  caps->total_bytes = st.total_bytes;
  caps->free_bytes = st.free_bytes;
  caps->buffer_bytes = static_cast<uint32_t>(s_file_buf_size);

  // The PSRAM buffer is a second ceiling, but only on the whole-file path.
  caps->max_file = staging ? st.max_file
                           : (st.max_file < (uint64_t)s_file_buf_size
                                  ? st.max_file
                                  : (uint64_t)s_file_buf_size);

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
  if (staging) {
    caps->flags |= kMscCapStreaming;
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
                           const uint8_t* sha256, uint32_t offset, char* err,
                           size_t errlen)
{
  if (!s_ready) {
    setErr(err, errlen, "storage not ready");
    return false;
  }
  // The volume is owned from BEGIN to END/ABORT. A card switch or a format must
  // not slip in between two chunks, so the transfer holds the same operation
  // flag as the storage task.
  if (s_xfer_active) {
    setErr(err, errlen, "transfer already active");
    return false;
  }
  if (!acquireStorageOp()) {
    setErr(err, errlen, "storage busy");
    return false;
  }
  if (s_card_gone) {
    releaseStorageOp();
    setErr(err, errlen, "storage medium removed");
    return false;
  }
  if (size == 0) {
    releaseStorageOp();
    setErr(err, errlen, "empty file");
    return false;
  }
  if (s_storage == nullptr || s_storage->state() != storage::StorageState::kReady) {
    releaseStorageOp();
    setErr(err, errlen, "storage not ready");
    return false;
  }
  if (!sanitizeName(name, s_xfer_name, sizeof(s_xfer_name))) {
    releaseStorageOp();
    setErr(err, errlen, "invalid file name");
    return false;
  }

  const bool staging = stagingEnabled();
  if (offset > 0 && !staging) {
    // The internal volume has no persistence between chunks: a resume request
    // there is a client bug (or a stale request after a card switch), not a
    // transfer this build can honour.
    releaseStorageOp();
    setErr(err, errlen, "resume needs the SD staging area");
    return false;
  }
  if (!staging && size > s_file_buf_size) {
    releaseStorageOp();
    setErr(err, errlen, "file too large for PSRAM buffer");
    return false;
  }

  // max_file already carries the FatFS metadata margin, the staging ceiling
  // and the volume's free space.
  if (s_storage->status().max_file < size) {
    releaseStorageOp();
    setErr(err, errlen, "not enough flash space");
    return false;
  }
  if (staging && size > stagingCapBytes()) {
    releaseStorageOp();
    setErr(err, errlen, "file larger than the staging area");
    return false;
  }

  s_xfer_id = id;
  s_xfer_size = size;
  s_xfer_has_begin_sha = sha256 != nullptr;
  if (s_xfer_has_begin_sha) {
    memcpy(s_xfer_sha, sha256, sizeof(s_xfer_sha));
  }

  if (staging) {
    s_xfer_mode = XferMode::kStaging;
    if (offset > 0) {
      storage::StagingRecord record;
      bool have_record = false;
      if (!readJournal(&record, &have_record, err, errlen)) {
        resetTransfer();
        releaseStorageOp();
        return false;
      }
      // The decision lives in storage::CheckResume() so every branch is
      // covered by a host test; this only maps it to a message.
      switch (storage::CheckResume(
          have_record ? &record : nullptr, id, size,
          storage::StagingNameHash(s_xfer_name), offset)) {
        case storage::ResumeCheck::kAccepted:
          break;
        case storage::ResumeCheck::kNoRecord:
          resetTransfer();
          releaseStorageOp();
          setErr(err, errlen, "no resumable transfer");
          return false;
        case storage::ResumeCheck::kMismatch:
          resetTransfer();
          releaseStorageOp();
          setErr(err, errlen, "staged transfer does not match");
          return false;
        case storage::ResumeCheck::kOffsetAhead:
          // The client's last ACK is ahead of what the medium holds. Resuming
          // there would leave a hole; the client restarts at 0.
          resetTransfer();
          releaseStorageOp();
          setErr(err, errlen, "resume offset ahead of staged data");
          return false;
      }

      s_xfer_received = offset;
      s_stage_sector = offset / storage::kSectorSize;
      s_stage_len = offset % storage::kSectorSize;
      if (s_stage_len > 0) {
        // Reload the partially filled sector so the next chunk appends after
        // the bytes that are already valid.
        if (s_storage->stagingRead(
                storage::kStagingFirstDataSector + s_stage_sector, s_stage_buf,
                1) != storage::kStorageOk) {
          resetTransfer();
          releaseStorageOp();
          setErr(err, errlen, "staging read failed");
          return false;
        }
      }
      // Truncate the journal to the offset the client asked for, so a later
      // resume can only move forward from here.
      if (!writeJournal(offset, err, errlen)) {
        resetTransfer();
        releaseStorageOp();
        return false;
      }
    } else {
      s_xfer_received = 0;
      resetStageWindow();
      // Claim the area before the first chunk arrives: a journal that still
      // describes an older transfer must not survive a BEGIN that resets it.
      if (!writeJournal(0, err, errlen)) {
        resetTransfer();
        releaseStorageOp();
        return false;
      }
    }
  } else {
    s_xfer_mode = XferMode::kPsram;
    s_xfer_received = 0;
    mbedtls_sha256_init(&s_sha);
    mbedtls_sha256_starts(&s_sha, 0);
  }

  s_xfer_active = true;
  MSC_LOGI(TAG, "begin transfer id=%lu name_len=%u size=%lu offset=%lu mode=%s",
           (unsigned long)id, (unsigned)strlen(s_xfer_name), (unsigned long)size,
           (unsigned long)offset, staging ? "staging" : "psram");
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
    // remaining chunk fill the buffer for a store that must fail.
    setErr(err, errlen, "storage medium removed");
    abortTransferState(true);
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

  if (s_xfer_mode == XferMode::kStaging) {
    if (!appendStage(data, len, err, errlen)) {
      MSC_LOGE(TAG, "staging append failed: %s", err != nullptr ? err : "");
      abortTransferState(false);
      return false;
    }
  } else {
    memcpy(s_file_buf + offset, data, len);
    mbedtls_sha256_update(&s_sha, data, len);
  }
  s_xfer_received += (uint32_t)len;
  if (received != nullptr) *received = s_xfer_received;
  return true;
}

bool mscSpikeCheckpointTransfer(uint32_t id, uint32_t* resumable, char* err,
                                size_t errlen)
{
  if (!s_xfer_active || id != s_xfer_id) {
    setErr(err, errlen, "no matching transfer");
    return false;
  }
  if (resumable != nullptr) *resumable = s_xfer_received;

  if (s_xfer_mode != XferMode::kStaging) {
    // The PSRAM buffer does not survive a disconnect, so the ACK stays a pure
    // progress report; there is nothing to make durable.
    return true;
  }

  // Order matters: every byte the journal claims must already be on the
  // medium, so the padded tail sector is written before the journal record.
  if (!flushStage(/*pad_tail=*/true, err, errlen)) {
    abortTransferState(false);
    return false;
  }
  if (!writeJournal(s_xfer_received, err, errlen)) {
    abortTransferState(false);
    return false;
  }
  return true;
}

bool mscSpikeEndTransfer(uint32_t id, const uint8_t* sha256, char* err,
                         size_t errlen)
{
  if (!s_xfer_active || id != s_xfer_id) {
    setErr(err, errlen, "no matching transfer");
    return false;
  }
  if (s_card_gone) {
    setErr(err, errlen, "storage medium removed");
    abortTransferState(true);
    return false;
  }
  if (s_xfer_received != s_xfer_size) {
    setErr(err, errlen, "incomplete file");
    abortTransferState(true);
    return false;
  }
  if (sha256 == nullptr && !s_xfer_has_begin_sha) {
    setErr(err, errlen, "missing sha256");
    abortTransferState(true);
    return false;
  }

  char name[sizeof(s_xfer_name)];
  memcpy(name, s_xfer_name, sizeof(name));
  const uint32_t size = s_xfer_size;
  const XferMode mode = s_xfer_mode;
  const uint8_t* begin_sha = s_xfer_has_begin_sha ? s_xfer_sha : nullptr;

  bool ok = false;
  if (mode == XferMode::kStaging) {
    // Put every received byte on the medium before the copy reads it back. A
    // failed flush leaves the journal pointing at the last checkpoint, which
    // is still a valid resume point.
    if (!flushStage(/*pad_tail=*/true, err, errlen)) {
      abortTransferState(false);
      return false;
    }
    resetTransfer();
    ok = storeStaged(name, size, begin_sha, sha256, err, errlen);
  } else {
    uint8_t digest[32];
    mbedtls_sha256_finish(&s_sha, digest);
    mbedtls_sha256_free(&s_sha);
    const bool sha_ok =
        (begin_sha == nullptr || memcmp(digest, begin_sha, sizeof(digest)) == 0) &&
        (sha256 == nullptr || memcmp(digest, sha256, sizeof(digest)) == 0);
    resetTransfer();
    if (!sha_ok) {
      setErr(err, errlen, "sha256 mismatch");
      releaseStorageOp();
      return false;
    }
    ok = storeFile(name, s_file_buf, size, err, errlen);
  }

  releaseStorageOp();
  MSC_LOGI(TAG, "end transfer id=%lu stored=%d", (unsigned long)id, ok ? 1 : 0);
  return ok;
}

bool mscSpikeAbortTransfer(uint32_t id)
{
  if (!s_xfer_active || id != s_xfer_id) return false;
  abortTransferState(true);
  MSC_LOGW(TAG, "transfer id=%lu aborted", (unsigned long)id);
  return true;
}

// Runs on the NimBLE host task while the packet task may be mid-chunk or
// inside a store. Only raise a request here: the packet task applies it at the
// next safe point between packets, where it owns the transfer state, the
// SHA-256 context and the storage lock.
void mscSpikeAbortActive()
{
  s_abort_requested.store(true, std::memory_order_release);
}

// Called by the packet task between packets. The staging journal is left in
// place on purpose: it is what makes the transfer resumable.
void mscSpikeApplyPendingAbort()
{
  if (!s_abort_requested.exchange(false, std::memory_order_acq_rel)) return;
  if (!s_xfer_active) return;
  MSC_LOGW(TAG, "transfer id=%lu aborted on disconnect", (unsigned long)s_xfer_id);
  abortTransferState(true);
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
