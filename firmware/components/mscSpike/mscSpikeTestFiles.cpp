#include "mscSpikeTestFiles.h"

#include "sdkconfig.h"

#if CONFIG_TOOTHPASTE_MSC_SPIKE

#include <cstdint>
#include <cstdio>

#include "esp_log.h"

#include "ff.h"

#include "mscSpikeDiskio.h"

namespace mscfiles {
namespace {

const char* TAG = "MSC_FILES";

void put16le(uint8_t* p, uint16_t v)
{
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)(v >> 8);
}

void put32le(uint8_t* p, uint32_t v)
{
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff);
  p[3] = (uint8_t)((v >> 24) & 0xff);
}

bool writeFile(const char* path, const void* data, size_t len)
{
  FIL f;
  UINT written = 0;
  if (f_open(&f, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) {
    ESP_LOGE(TAG, "open %s failed", path);
    return false;
  }
  if (len > 0 && (f_write(&f, data, len, &written) != FR_OK || written != len)) {
    ESP_LOGE(TAG, "write %s failed (%u/%u)", path, (unsigned)written,
             (unsigned)len);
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
bool writeBmp(const char* path, int width, int height)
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

  bool ok = f_write(&f, header, sizeof(header), &written) == FR_OK &&
            written == sizeof(header);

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

bool writePattern(const char* path, size_t len)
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

}  // namespace

void createTestFiles()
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

  writeFile(mscdisk::Path("README.TXT"), readme, sizeof(readme) - 1);
  writeBmp(mscdisk::Path("IMAGE.BMP"), 128, 128);
  writePattern(mscdisk::Path("PATTERN.BIN"), 256 * 1024);

  static const char long_body[] = "long filename body\n";
  writeFile(mscdisk::Path("Long File Name - Test 0123456789.txt"), long_body,
            sizeof(long_body) - 1);

  static const char cjk_body[] = "UTF-8 filename test\n";
  writeFile(mscdisk::Path(
                "\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE4\xBB\xB6\xE5\x90\x8D.txt"),
            cjk_body, sizeof(cjk_body) - 1);

  writeFile(mscdisk::Path("EMPTY.TXT"), nullptr, 0);

  FILINFO folder_info;
  if (f_mkdir(mscdisk::Path("FOLDER")) == FR_OK ||
      f_stat(mscdisk::Path("FOLDER"), &folder_info) == FR_OK) {
    static const char inside[] = "inside folder\n";
    writeFile(mscdisk::Path("FOLDER/INSIDE.TXT"), inside, sizeof(inside) - 1);
  } else {
    ESP_LOGW(TAG, "mkdir FOLDER failed");
  }

  ESP_LOGI(TAG, "test files written");
}

}  // namespace mscfiles

#endif  // CONFIG_TOOTHPASTE_MSC_SPIKE
