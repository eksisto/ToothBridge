#include "mscSpike.h"
#include "sdkconfig.h"

#if CONFIG_TOOTHPASTE_MSC_SPIKE

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "mbedtls/sha256.h"

#include "ff.h"
#include "diskio.h"
#include "diskio_impl.h"

#include "storage/StorageCryptoSelfTest.h"

#include "tusb.h"

static const char* TAG = "MSC_SPIKE";

// TinyUSB's SCSI enum only lists MODE SENSE(6); MODE SENSE(10) is 0x5A.
#define SCSI_CMD_MODE_SENSE_10 0x5A

static const uint32_t kBlockSize = 512;    // USB MSC logical block size
static const uint32_t kEraseBlock = 4096;  // physical flash erase block
static const int kSectorsPerEraseBlock = (int)(kEraseBlock / kBlockSize);

static const esp_partition_t* s_partition = nullptr;
static FATFS s_fs;
static bool s_ready = false;
static uint32_t s_block_count = 0;
static uint32_t s_sector_count = 0;

// Single 4 KB write cache: FatFS writes 512-byte sectors, flash needs 4 KB
// read-modify-erase-write cycles. Only used while formatting/populating the
// volume at boot; the host sees a read-only volume afterwards.
static uint32_t s_cache_block = UINT32_MAX;
static bool s_cache_dirty = false;
static uint8_t s_cache[kEraseBlock];
static uint8_t s_bounce[8192];

// File staging: whole file lives in PSRAM until EndTransfer(), then the USB
// MSC interface is disconnected while the FAT volume is written.
static uint8_t* s_file_buf = nullptr;
static size_t s_file_buf_size = 0;
static uint32_t s_free_bytes = 0;

static bool s_xfer_active = false;
static uint32_t s_xfer_id = 0;
static uint32_t s_xfer_size = 0;
static uint32_t s_xfer_received = 0;
static uint8_t s_xfer_sha[32] = {};
static char s_xfer_name[128] = {};
static mbedtls_sha256_context s_sha;

static FIL s_upload_fil;
static bool s_fat_mounted = false;
static BYTE s_fat_pdrv = 0xFF;
static char s_fat_drv[3] = {0, 0, 0};

static void put16le(uint8_t* p, uint16_t v)
{
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)(v >> 8);
}

static void put32le(uint8_t* p, uint32_t v)
{
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff);
  p[3] = (uint8_t)((v >> 24) & 0xff);
}

// ---------------------------------------------------------------- diskio ---

static DRESULT flushCache()
{
  if (s_cache_block == UINT32_MAX || !s_cache_dirty) {
    return RES_OK;
  }
  const size_t addr = (size_t)s_cache_block * kEraseBlock;
  esp_err_t err = esp_partition_erase_range(s_partition, addr, kEraseBlock);
  if (err == ESP_OK) {
    err = esp_partition_write(s_partition, addr, s_cache, kEraseBlock);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "cache flush at 0x%lx failed: %s", (unsigned long)addr,
             esp_err_to_name(err));
    return RES_ERROR;
  }
  s_cache_dirty = false;
  return RES_OK;
}

static DSTATUS diskStatus(BYTE pdrv)
{
  (void)pdrv;
  return 0;
}

static DSTATUS diskInit(BYTE pdrv)
{
  (void)pdrv;
  return s_partition != nullptr ? 0 : STA_NOINIT;
}

static DRESULT diskRead(BYTE pdrv, BYTE* buff, uint32_t sector, unsigned count)
{
  (void)pdrv;
  if (s_partition == nullptr) return RES_NOTRDY;

  for (unsigned i = 0; i < count; i++) {
    const uint32_t byte_addr = (sector + i) * kBlockSize;
    const uint32_t blk = byte_addr / kEraseBlock;
    const uint32_t off = byte_addr % kEraseBlock;
    if (blk == s_cache_block) {
      memcpy(buff + (size_t)i * kBlockSize, s_cache + off, kBlockSize);
    } else if (esp_partition_read(s_partition, byte_addr,
                                  buff + (size_t)i * kBlockSize, kBlockSize) != ESP_OK) {
      return RES_ERROR;
    }
  }
  return RES_OK;
}

static DRESULT diskWrite(BYTE pdrv, const BYTE* buff, uint32_t sector, unsigned count)
{
  (void)pdrv;
  if (s_partition == nullptr) return RES_NOTRDY;

  for (unsigned i = 0; i < count; i++) {
    const uint32_t byte_addr = (sector + i) * kBlockSize;
    const uint32_t blk = byte_addr / kEraseBlock;
    const uint32_t off = byte_addr % kEraseBlock;
    if (blk != s_cache_block) {
      if (flushCache() != RES_OK) return RES_ERROR;
      if (esp_partition_read(s_partition, (size_t)blk * kEraseBlock, s_cache,
                             kEraseBlock) != ESP_OK) {
        return RES_ERROR;
      }
      s_cache_block = blk;
      s_cache_dirty = false;
    }
    memcpy(s_cache + off, buff + (size_t)i * kBlockSize, kBlockSize);
    s_cache_dirty = true;
    if (off + kBlockSize >= kEraseBlock && flushCache() != RES_OK) {
      return RES_ERROR;
    }
  }
  return RES_OK;
}

static DRESULT diskIoctl(BYTE pdrv, BYTE cmd, void* buff)
{
  (void)pdrv;
  switch (cmd) {
    case CTRL_SYNC:
      return flushCache();
    case GET_SECTOR_COUNT:
      *(DWORD*)buff = s_sector_count;
      return RES_OK;
    case GET_SECTOR_SIZE:
      *(WORD*)buff = (WORD)kBlockSize;
      return RES_OK;
    case GET_BLOCK_SIZE:
      *(DWORD*)buff = (DWORD)kSectorsPerEraseBlock;
      return RES_OK;
    case CTRL_TRIM:
      return RES_OK;
    default:
      return RES_PARERR;
  }
}

static const ff_diskio_impl_t kDiskio = {
    .init = &diskInit,
    .status = &diskStatus,
    .read = &diskRead,
    .write = &diskWrite,
    .ioctl = &diskIoctl,
};

// ----------------------------------------------------------- test files ---

static bool writeFile(const char* path, const void* data, size_t len)
{
  FIL f;
  UINT written = 0;
  if (f_open(&f, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    ESP_LOGE(TAG, "open %s failed", path);
    return false;
  }
  if (len > 0 && (f_write(&f, data, len, &written) != FR_OK || written != len)) {
    ESP_LOGE(TAG, "write %s failed (%u/%u)", path, (unsigned)written, (unsigned)len);
    f_close(&f);
    return false;
  }
  if (f_close(&f) != FR_OK) {
    ESP_LOGE(TAG, "close %s failed", path);
    return false;
  }
  return true;
}

// 24-bit bottom-up BMP. A real image so hosts exercise their preview path.
static bool writeBmp(const char* path, int width, int height)
{
  FIL f;
  UINT written = 0;
  if (f_open(&f, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    ESP_LOGE(TAG, "open %s failed", path);
    return false;
  }

  const uint32_t row_bytes = ((uint32_t)width * 3 + 3) & ~3u;
  const uint32_t pixel_bytes = row_bytes * (uint32_t)height;
  const uint32_t file_size = 54 + pixel_bytes;

  uint8_t header[54] = {};
  header[0] = 'B';
  header[1] = 'M';
  put32le(header + 2, file_size);
  put32le(header + 10, 54);
  put32le(header + 14, 40);
  put32le(header + 18, (uint32_t)width);
  put32le(header + 22, (uint32_t)height);
  put16le(header + 26, 1);
  put16le(header + 28, 24);
  put32le(header + 34, pixel_bytes);
  put32le(header + 38, 2835);
  put32le(header + 42, 2835);

  bool ok = f_write(&f, header, sizeof(header), &written) == FR_OK && written == sizeof(header);

  uint8_t row[512];
  for (int y = 0; ok && y < height; y++) {
    for (int x = 0; x < width; x++) {
      uint8_t* p = row + x * 3;
      p[0] = (uint8_t)(x & 0xff);
      p[1] = (uint8_t)(y & 0xff);
      p[2] = (uint8_t)((x + y) & 0xff);
    }
    for (uint32_t i = (uint32_t)width * 3; i < row_bytes; i++) {
      row[i] = 0;
    }
    if (f_write(&f, row, row_bytes, &written) != FR_OK || written != row_bytes) {
      ok = false;
    }
  }

  if (f_close(&f) != FR_OK) {
    ok = false;
  }
  if (!ok) {
    ESP_LOGE(TAG, "write %s failed", path);
  }
  return ok;
}

static bool writePattern(const char* path, size_t len)
{
  FIL f;
  UINT written = 0;
  if (f_open(&f, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    ESP_LOGE(TAG, "open %s failed", path);
    return false;
  }

  static uint8_t chunk[4096];
  size_t left = len;
  uint32_t seed = 0x12345678;
  bool ok = true;
  while (left > 0 && ok) {
    size_t n = left < sizeof(chunk) ? left : sizeof(chunk);
    for (size_t i = 0; i < n; i++) {
      seed = seed * 1664525u + 1013904223u;
      chunk[i] = (uint8_t)(seed >> 24);
    }
    if (f_write(&f, chunk, n, &written) != FR_OK || written != n) {
      ok = false;
    }
    left -= n;
  }

  if (f_close(&f) != FR_OK) {
    ok = false;
  }
  if (!ok) {
    ESP_LOGE(TAG, "write %s failed", path);
  }
  return ok;
}

static void createTestFiles()
{
  static const char readme[] =
      "ToothBridge MSC spike\r\n"
      "====================\r\n"
      "\r\n"
      "This disk is a read-only test volume exposed by an ESP32-S3.\r\n"
      "Nothing here is written to the target machine.\r\n"
      "\r\n"
      "Files:\r\n"
      "  IMAGE.BMP    128x128 24-bit test image\r\n"
      "  PATTERN.BIN  256 KB pattern data\r\n"
      "  LONG-...txt  long file name test\r\n"
      "  CJK .txt     UTF-8 file name test\r\n"
      "\r\n";

  // FatFS label syntax is "<drive>:<label>", not a path.
  FRESULT lr = f_setlabel("0:TOOTHBRIDGE");
  if (lr != FR_OK) {
    ESP_LOGW(TAG, "f_setlabel failed: %d", (int)lr);
  }

  writeFile("0:/README.TXT", readme, sizeof(readme) - 1);
  writeBmp("0:/IMAGE.BMP", 128, 128);
  writePattern("0:/PATTERN.BIN", 256 * 1024);

  static const char long_body[] = "long filename body\n";
  writeFile("0:/Long File Name - Test 0123456789.txt", long_body, sizeof(long_body) - 1);

  static const char cjk_body[] = "UTF-8 filename test\n";
  writeFile("0:/\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE4\xBB\xB6\xE5\x90\x8D.txt",
            cjk_body, sizeof(cjk_body) - 1);

  writeFile("0:/EMPTY.TXT", nullptr, 0);

  FILINFO folder_info;
  if (f_mkdir("0:/FOLDER") == FR_OK || f_stat("0:/FOLDER", &folder_info) == FR_OK) {
    static const char inside[] = "inside folder\n";
    writeFile("0:/FOLDER/INSIDE.TXT", inside, sizeof(inside) - 1);
  } else {
    ESP_LOGW(TAG, "mkdir FOLDER failed");
  }

  ESP_LOGI(TAG, "test files written");
}

static bool formatFat16(const char* drv)
{
  MKFS_PARM opt = {};
  opt.fmt = FM_FAT;   // FatFS picks FAT12/FAT16; ~2.4 MB with 512 B clusters is FAT16
  opt.n_fat = 2;
  opt.align = 1;
  opt.n_root = 512;
  opt.au_size = kBlockSize;

  void* work = heap_caps_malloc(8192, MALLOC_CAP_8BIT);
  if (work == nullptr) {
    ESP_LOGE(TAG, "no memory for mkfs work buffer");
    return false;
  }
  FRESULT fr = f_mkfs(drv, &opt, work, 8192);
  free(work);
  if (fr != FR_OK) {
    ESP_LOGE(TAG, "f_mkfs failed: %d", (int)fr);
    return false;
  }
  ESP_LOGI(TAG, "formatted %s as FAT", drv);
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
  if (f_getfree("0:", &nclst, &fs) == FR_OK && fs != nullptr) {
    s_free_bytes = (uint32_t)nclst * fs->csize * kBlockSize;
  }
}

static bool mountFatForWrite(char* err, size_t errlen)
{
  if (s_fat_mounted) return true;

  BYTE pdrv = 0xFF;
  if (ff_diskio_get_drive(&pdrv) != ESP_OK) {
    setErr(err, errlen, "no FatFS drive slot");
    return false;
  }
  ff_diskio_register(pdrv, &kDiskio);
  s_fat_pdrv = pdrv;
  s_fat_drv[0] = (char)('0' + pdrv);
  s_fat_drv[1] = ':';
  s_fat_drv[2] = '\0';
  s_cache_block = UINT32_MAX;
  s_cache_dirty = false;

  FRESULT fr = f_mount(&s_fs, s_fat_drv, 1);
  if (fr != FR_OK) {
    ff_diskio_unregister(pdrv);
    s_fat_pdrv = 0xFF;
    setErr(err, errlen, "mount failed");
    return false;
  }
  s_fat_mounted = true;
  return true;
}

static void unmountFatAfterWrite()
{
  if (!s_fat_mounted) return;
  f_mount(nullptr, s_fat_drv, 0);
  flushCache();
  ff_diskio_unregister(s_fat_pdrv);
  s_fat_pdrv = 0xFF;
  s_fat_mounted = false;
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
  s_ready = true;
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
  FRESULT fr = f_mkdir("0:/UPLOADS");
  if (fr == FR_OK || fr == FR_EXIST) return true;

  FILINFO info;
  if (f_stat("0:/UPLOADS", &info) == FR_OK && (info.fattrib & AM_DIR)) {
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
  char tmp_path[] = "0:/UPLOADS/TPART.TMP";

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

  snprintf(final_path, sizeof(final_path), "0:/UPLOADS/%s", name);
  f_unlink(final_path);
  if (f_rename(tmp_path, final_path) != FR_OK) {
    setErr(err, errlen, "rename failed");
    goto done;
  }

  updateFreeBytes();
  ok = true;
  ESP_LOGI(TAG, "stored %s (%u bytes) in %lld ms", final_path, (unsigned)size,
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
      ESP_LOGE(TAG, "storage crypto self-test FAILED: %s", err);
      ESP_LOGE(TAG, "storage disabled; not mounting or formatting any volume");
      s_ready = false;
      return;
    }
    ESP_LOGI(TAG, "storage crypto self-test: pass");
  }

  ESP_LOGI(TAG, "PSRAM total=%u free=%u",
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
    ESP_LOGI(TAG, "file staging buffer: %u bytes", (unsigned)s_file_buf_size);
  }

  s_partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                         ESP_PARTITION_SUBTYPE_DATA_FAT, "storage");
  if (s_partition == nullptr) {
    ESP_LOGE(TAG, "storage partition not found; MSC stays not ready");
    return;
  }
  ESP_LOGI(TAG, "storage partition '%s' at 0x%lx size=%lu",
           s_partition->label, (unsigned long)s_partition->address,
           (unsigned long)s_partition->size);
  s_sector_count = (uint32_t)(s_partition->size / kBlockSize);

  BYTE pdrv = 0xFF;
  if (ff_diskio_get_drive(&pdrv) != ESP_OK) {
    ESP_LOGE(TAG, "no free FatFS drive slot");
    return;
  }
  ff_diskio_register(pdrv, &kDiskio);
  char drv[3] = {(char)('0' + pdrv), ':', 0};

  FRESULT fr = f_mount(&s_fs, drv, 1);
  if (fr == FR_OK && s_fs.fs_type == FS_FAT12) {
    ESP_LOGW(TAG, "volume is FAT12; reformatting to force FAT16");
    f_mount(nullptr, drv, 0);
    fr = FR_NO_FILESYSTEM;
  }

  if (fr != FR_OK) {
    ESP_LOGW(TAG, "mount failed (%d), formatting", (int)fr);
    // Each 4 KB block is read-modify-erase-written by diskWrite(), so there is
    // no need to erase the whole 2.4 MB partition up front.
    s_cache_block = UINT32_MAX;
    s_cache_dirty = false;

    if (!formatFat16(drv)) {
      ff_diskio_unregister(pdrv);
      return;
    }
    fr = f_mount(&s_fs, drv, 1);
    if (fr != FR_OK) {
      ESP_LOGE(TAG, "mount after format failed: %d", (int)fr);
      ff_diskio_unregister(pdrv);
      return;
    }
  }

  ESP_LOGI(TAG, "mounted %s, fs_type=%u, sectors=%lu, cluster=%u",
           drv, (unsigned)s_fs.fs_type, (unsigned long)s_sector_count,
           (unsigned)s_fs.csize);

  FILINFO info;
  if (f_stat("0:/README.TXT", &info) != FR_OK) {
    createTestFiles();
  }

  if (!ensureUploads(nullptr, 0)) {
    ESP_LOGW(TAG, "UPLOADS directory unavailable; file transfers will fail");
  }
  updateFreeBytes();
  ESP_LOGI(TAG, "free bytes after init: %u", (unsigned)s_free_bytes);

  // Flush FatFS and release the diskio driver. The volume is now a plain
  // FAT16 image in the storage partition; the MSC callbacks read it directly.
  f_mount(nullptr, drv, 0);
  if (flushCache() != RES_OK) {
    ESP_LOGE(TAG, "final cache flush failed");
  }
  ff_diskio_unregister(pdrv);

  s_block_count = (uint32_t)(s_partition->size / kBlockSize);
  if (s_block_count == 0) {
    ESP_LOGE(TAG, "zero-sized volume");
    return;
  }
  s_ready = true;
  ESP_LOGI(TAG, "MSC ready: %lu blocks x %lu bytes (read-only), staging=%u",
           (unsigned long)s_block_count, (unsigned long)kBlockSize,
           (unsigned)s_file_buf_size);
}

// ------------------------------------------------------- file transfer ------

bool mscSpikeGetCaps(MscSpikeCaps* caps)
{
  if (caps == nullptr) return false;

  const bool buffer_ok = (s_file_buf != nullptr && s_file_buf_size > 0);
  caps->ready = s_ready && buffer_ok;
  caps->total_bytes = (s_partition != nullptr) ? (uint32_t)s_partition->size : 0;
  caps->free_bytes = s_free_bytes;
  caps->buffer_bytes = (uint32_t)s_file_buf_size;

  const uint32_t free_for_file = (s_free_bytes > 65536) ? s_free_bytes - 65536 : 0;
  caps->max_file = (uint32_t)s_file_buf_size < free_for_file
                       ? (uint32_t)s_file_buf_size
                       : free_for_file;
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
  if (size == 0 || size > s_file_buf_size) {
    setErr(err, errlen, "file too large for PSRAM buffer");
    return false;
  }
  if (sha256 == nullptr) {
    setErr(err, errlen, "missing sha256");
    return false;
  }
  if (s_free_bytes > 0 && size + 65536 > s_free_bytes) {
    setErr(err, errlen, "not enough flash space");
    return false;
  }
  if (!sanitizeName(name, s_xfer_name, sizeof(s_xfer_name))) {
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

  ESP_LOGI(TAG, "begin transfer id=%lu name='%s' size=%lu",
           (unsigned long)id, s_xfer_name, (unsigned long)size);
  return true;
}

bool mscSpikeWriteChunk(uint32_t id, uint32_t offset, const uint8_t* data,
                        size_t len, uint32_t* received, char* err, size_t errlen)
{
  if (!s_xfer_active || id != s_xfer_id) {
    setErr(err, errlen, "no matching transfer");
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
  if (s_xfer_received != s_xfer_size) {
    setErr(err, errlen, "incomplete file");
    mbedtls_sha256_free(&s_sha);
    resetTransfer();
    return false;
  }

  uint8_t digest[32];
  mbedtls_sha256_finish(&s_sha, digest);
  mbedtls_sha256_free(&s_sha);

  if (memcmp(digest, s_xfer_sha, sizeof(digest)) != 0) {
    setErr(err, errlen, "sha256 mismatch");
    resetTransfer();
    return false;
  }

  char name[sizeof(s_xfer_name)];
  memcpy(name, s_xfer_name, sizeof(name));
  const uint32_t size = s_xfer_size;
  resetTransfer();

  bool ok = storeFile(name, s_file_buf, size, err, errlen);
  ESP_LOGI(TAG, "end transfer id=%lu stored=%d", (unsigned long)id, ok ? 1 : 0);
  return ok;
}

void mscSpikeAbortTransfer(uint32_t id)
{
  if (!s_xfer_active || id != s_xfer_id) return;
  mbedtls_sha256_free(&s_sha);
  resetTransfer();
  ESP_LOGW(TAG, "transfer id=%lu aborted", (unsigned long)id);
}

// Runs on the NimBLE host task while the packet task may be mid-chunk, so
// only the state variables are reset here: mbedtls_sha256_free() from this
// task could race with a concurrent sha256_update(). The context holds no
// heap and is re-initialized by the next BeginTransfer, so skipping the
// free is safe.
void mscSpikeAbortActive()
{
  if (!s_xfer_active) return;
  ESP_LOGW(TAG, "transfer id=%lu aborted on disconnect", (unsigned long)s_xfer_id);
  resetTransfer();
}

uint8_t mscSpikeClearUploads(char* err, size_t errlen)
{
  detachUsbForWrite();

  bool ok = false;
  if (mountFatForWrite(err, errlen)) {
    FF_DIR dir;
    FILINFO info;
    FRESULT fr = f_opendir(&dir, "0:/UPLOADS");
    if (fr == FR_OK) {
      while (f_readdir(&dir, &info) == FR_OK && info.fname[0] != '\0') {
        if (!(info.fattrib & AM_DIR)) {
          char path[320];
          snprintf(path, sizeof(path), "0:/UPLOADS/%.250s", info.fname);
          f_unlink(path);
        }
      }
      f_closedir(&dir);
    }
    f_unlink("0:/UPLOADS");
    f_mkdir("0:/UPLOADS");
    updateFreeBytes();
    ok = true;
  }

  if (s_fat_mounted) {
    unmountFatAfterWrite();
  }
  attachUsbAfterWrite();
  return ok ? 0 : 1;
}

// ---------------------------------------------------------------- MSC ------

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
  *block_count = s_block_count;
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

  const uint64_t start = (uint64_t)lba * kBlockSize + offset;
  const uint64_t volume_bytes = (uint64_t)s_block_count * kBlockSize;
  if (start + bufsize > volume_bytes) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00); // LBA out of range
    return -1;
  }

  if (offset == 0 && (bufsize % kBlockSize) == 0) {
    if (esp_partition_read(s_partition, (size_t)start, buffer, bufsize) != ESP_OK) {
      tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x11, 0x00);
      return -1;
    }
    return (int32_t)bufsize;
  }

  // Safety net for partial-block reads: read whole blocks and slice.
  const uint32_t first = (uint32_t)(start / kBlockSize);
  const uint32_t last = (uint32_t)((start + bufsize - 1) / kBlockSize);
  const uint32_t total = (last - first + 1) * kBlockSize;
  if (total > sizeof(s_bounce)) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
    return -1;
  }
  if (esp_partition_read(s_partition, (size_t)first * kBlockSize, s_bounce, total) != ESP_OK) {
    tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x11, 0x00);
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

void mscSpikeAbortTransfer(uint32_t) {}

void mscSpikeAbortActive() {}

uint8_t mscSpikeClearUploads(char* err, size_t errlen)
{
  setStubErr(err, errlen, "file transfer not enabled in this build");
  return 1;
}

#endif // CONFIG_TOOTHPASTE_MSC_SPIKE
