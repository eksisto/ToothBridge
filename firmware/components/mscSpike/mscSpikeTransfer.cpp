#include "mscSpikeInternal.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"

#include "mbedtls/sha256.h"

#include "mscSpikeDiskio.h"

static const char* TAG = "MSC_SPIKE";

using namespace mscspike;

namespace mscspike {

// One transfer in flight. s_file_buf holds the bytes; these fields are the
// bookkeeping EndTransfer() verifies and resetTransfer() clears.
static bool s_xfer_active = false;
static uint32_t s_xfer_id = 0;
static uint32_t s_xfer_size = 0;
static uint32_t s_xfer_received = 0;
static uint8_t s_xfer_sha[32] = {};
static char s_xfer_name[128] = {};
static mbedtls_sha256_context s_sha;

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

