// ATECC608B hardware RNG backend.
//
// Every random byte produced by firmware code on ATECC builds comes from
// atcab_random(). There is no fallback to the ESP32 RNG, no buffering and no
// extension of the chip stream. A failing chip call fails the caller.

#include "toothRng.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "cryptoauthlib.h"
#include "esp_log.h"

namespace {

constexpr char TAG[] = "RNG";
constexpr size_t kRandomBlockBytes = 32;

std::recursive_mutex& ateccMutex()
{
    static std::recursive_mutex mutex;
    return mutex;
}

std::atomic<bool> s_ready{false};

bool allZero(const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (data[i] != 0) return false;
    }
    return true;
}

// ATECC608 returns 0xFF,0xFF,0x00,0x00 repeated while the configuration zone
// is unlocked (documented Random test mode). It is deterministic and must
// never be consumed as random bytes.
bool isFixedTestPattern(const uint8_t* data, size_t len)
{
    if (len % 4 != 0) return false;
    for (size_t i = 0; i < len; i += 4) {
        if (data[i] != 0xFF || data[i + 1] != 0xFF ||
            data[i + 2] != 0x00 || data[i + 3] != 0x00) {
            return false;
        }
    }
    return true;
}

void wipeBlock(uint8_t block[kRandomBlockBytes])
{
    volatile uint8_t* p = block;
    for (size_t i = 0; i < kRandomBlockBytes; ++i) p[i] = 0;
}

void zeroOutput(void* out, size_t len)
{
    volatile uint8_t* p = static_cast<volatile uint8_t*>(out);
    while (len--) *p++ = 0;
}

tooth_rng_status_t initFail(tooth_rng_status_t status, const char* detail)
{
    (void)detail;  // the host test's ESP_LOGE stub discards its arguments
    s_ready.store(false);
    ESP_LOGE(TAG, "ATECC608B hardware RNG self-test failed: %s (%s)",
             toothRngStatusName(status), detail);
    return status;
}

}  // namespace

void toothAteccLock(void)
{
    ateccMutex().lock();
}

void toothAteccUnlock(void)
{
    ateccMutex().unlock();
}

tooth_rng_status_t toothRngInit(void)
{
    AteccGuard guard;
    s_ready.store(false);

    bool locked = false;
    ATCA_STATUS st = atcab_is_locked(LOCK_ZONE_CONFIG, &locked);
    if (st != ATCA_SUCCESS) {
        char detail[48];
        std::snprintf(detail, sizeof(detail), "atcab_is_locked=%d", (int)st);
        return initFail(TOOTH_RNG_IO_ERROR, detail);
    }
    if (!locked) {
        return initFail(TOOTH_RNG_CONFIG_UNLOCKED,
                        "configuration zone is not locked");
    }

    uint8_t first[kRandomBlockBytes] = {};
    uint8_t second[kRandomBlockBytes] = {};

    st = atcab_random(first);
    if (st != ATCA_SUCCESS) {
        char detail[48];
        std::snprintf(detail, sizeof(detail), "atcab_random[0]=%d", (int)st);
        wipeBlock(first);
        return initFail(TOOTH_RNG_IO_ERROR, detail);
    }
    st = atcab_random(second);
    if (st != ATCA_SUCCESS) {
        char detail[48];
        std::snprintf(detail, sizeof(detail), "atcab_random[1]=%d", (int)st);
        wipeBlock(first);
        wipeBlock(second);
        return initFail(TOOTH_RNG_IO_ERROR, detail);
    }

    if (allZero(first, sizeof(first)) || allZero(second, sizeof(second))) {
        wipeBlock(first);
        wipeBlock(second);
        return initFail(TOOTH_RNG_ALL_ZERO, "hardware returned all zero");
    }
    if (isFixedTestPattern(first, sizeof(first)) ||
        isFixedTestPattern(second, sizeof(second))) {
        wipeBlock(first);
        wipeBlock(second);
        return initFail(TOOTH_RNG_TEST_PATTERN,
                        "hardware returned the fixed test pattern");
    }
    if (std::memcmp(first, second, sizeof(first)) == 0) {
        wipeBlock(first);
        wipeBlock(second);
        return initFail(TOOTH_RNG_TEST_PATTERN,
                        "two consecutive samples were identical");
    }

    wipeBlock(first);
    wipeBlock(second);
    s_ready.store(true);
    ESP_LOGI(TAG, "ATECC608B hardware RNG self-test pass");
    return TOOTH_RNG_OK;
}

tooth_rng_status_t toothRngFill(void* out, size_t len)
{
    if (len == 0) return TOOTH_RNG_OK;
    if (out == nullptr) return TOOTH_RNG_INVALID_ARGUMENT;
    if (!s_ready.load()) return TOOTH_RNG_NOT_INITIALIZED;

    uint8_t* dst = static_cast<uint8_t*>(out);
    size_t offset = 0;
    while (offset < len) {
        uint8_t block[kRandomBlockBytes];
        ATCA_STATUS st;
        {
            AteccGuard guard;
            st = atcab_random(block);
        }
        if (st != ATCA_SUCCESS) {
            wipeBlock(block);
            zeroOutput(out, len);
            ESP_LOGE(TAG, "atcab_random failed: %d", (int)st);
            return TOOTH_RNG_IO_ERROR;
        }
        if (allZero(block, sizeof(block))) {
            wipeBlock(block);
            zeroOutput(out, len);
            ESP_LOGE(TAG, "ATECC RNG returned all zero");
            return TOOTH_RNG_ALL_ZERO;
        }
        if (isFixedTestPattern(block, sizeof(block))) {
            wipeBlock(block);
            zeroOutput(out, len);
            ESP_LOGE(TAG, "ATECC RNG returned the fixed test pattern");
            return TOOTH_RNG_TEST_PATTERN;
        }

        const size_t take =
            (len - offset < kRandomBlockBytes) ? (len - offset) : kRandomBlockBytes;
        std::memcpy(dst + offset, block, take);
        offset += take;
        wipeBlock(block);
    }
    return TOOTH_RNG_OK;
}
