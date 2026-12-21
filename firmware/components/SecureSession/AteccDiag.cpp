#include "AteccDiag.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "sdkconfig.h"

#if defined(CONFIG_TOOTHPASTE_ATECC_DIAG) && !defined(USE_SOFTWARE_CRYPTO)

#include "cryptoauthlib.h"
#include "esp_log.h"
#include "toothRng.h"

namespace {

constexpr char kAteccDiagTag[] = "ATECC_DIAG";

const char* ateccDeviceKind(const uint8_t info[4])
{
    if (info[2] == 0x60 && info[3] >= 0x03) return "ATECC608B";
    if (info[2] == 0x60) return "ATECC608A";
    if (info[2] == 0x50) return "ATECC508A";
    if (info[2] == 0x00 || info[2] == 0x02) return "ATSHA204A";
    return "unknown";
}

// ATECC608 returns 0xFF,0xFF,0x00,0x00 repeated while the configuration zone
// is unlocked (documented Random test mode, not an RNG failure).
bool isFixedTestRandom(const uint8_t rng[32])
{
    for (size_t i = 0; i < 32; i += 4) {
        if (rng[i] != 0xFF || rng[i + 1] != 0xFF ||
            rng[i + 2] != 0x00 || rng[i + 3] != 0x00) {
            return false;
        }
    }
    return true;
}

void logHex(const char* label, const uint8_t* data, size_t len)
{
    for (size_t off = 0; off < len; off += 16) {
        char line[96];
        int pos = snprintf(line, sizeof(line), "%s+%03u", label, (unsigned)off);
        for (size_t i = 0; i < 16 && off + i < len; ++i) {
            pos += snprintf(line + pos, sizeof(line) - pos, " %02x",
                            data[off + i]);
        }
        ESP_LOGI(kAteccDiagTag, "%s", line);
    }
}

void ateccConfigDiagnostic()
{
    // Diagnostics run before toothRngInit() and share the chip handle and
    // TempKey with every other ATECC command, so they take the same lock.
    AteccGuard guard;
    uint8_t info[4] = {};
    ATCA_STATUS st = atcab_info(info);
    ESP_LOGI(kAteccDiagTag, "info status=%d bytes=%02x %02x %02x %02x kind=%s",
             st, info[0], info[1], info[2], info[3], ateccDeviceKind(info));

    uint8_t config[ATCA_ECC_CONFIG_SIZE] = {};
    st = atcab_read_config_zone(config);
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(kAteccDiagTag, "atcab_read_config_zone failed status=%d", st);
        return;
    }
    logHex("config", config, sizeof(config));

    atecc608_config_t c;
    memcpy(&c, config, sizeof(c));
    bool cfgLocked = false;
    bool dataLocked = false;
    const ATCA_STATUS cfgSt = atcab_is_locked(LOCK_ZONE_CONFIG, &cfgLocked);
    const ATCA_STATUS dataSt = atcab_is_locked(LOCK_ZONE_DATA, &dataLocked);
    ESP_LOGI(kAteccDiagTag,
             "I2C_Address=0x%02x CountMatch=0x%02x LockConfig=0x%02x "
             "LockValue=0x%02x SlotLocked=0x%04x cfg_locked=%u(st=%d) "
             "data_locked=%u(st=%d)",
             c.I2C_Address, c.CountMatch, c.LockConfig, c.LockValue,
             c.SlotLocked, cfgLocked ? 1u : 0u, cfgSt,
             dataLocked ? 1u : 0u, dataSt);

    for (unsigned i = 0; i < 16; ++i) {
        const uint16_t sc = c.SlotConfig[i];
        const uint16_t kc = c.KeyConfig[i];
        ESP_LOGI(kAteccDiagTag,
                 "slot %2u: SlotConfig=0x%04x[ReadKey=%u NoMac=%u LimitedUse=%u "
                 "EncryptRead=%u IsSecret=%u WriteKey=0x%x WriteConfig=0x%x] "
                 "KeyConfig=0x%04x[Private=%u PubInfo=%u KeyType=%u] locked=%u",
                 i, sc, sc & 0xFu, (sc >> 4) & 1u, (sc >> 5) & 1u,
                 (sc >> 6) & 1u, (sc >> 7) & 1u, (sc >> 8) & 0xFu,
                 (sc >> 12) & 0xFu, kc, kc & 1u, (kc >> 1) & 1u,
                 (kc >> 2) & 0x7u,
                 // SlotLocked bit 1 means unlocked; locked is the inverse
                 // (calib_is_slot_locked).
                 ((c.SlotLocked >> i) & 1u) == 0u ? 1u : 0u);
    }

    uint8_t serial[ATCA_SERIAL_NUM_SIZE] = {};
    st = atcab_read_serial_number(serial);
    ESP_LOGI(kAteccDiagTag, "serial status=%d", st);
    if (st == ATCA_SUCCESS) logHex("serial", serial, sizeof(serial));

    uint32_t counter = 0;
    st = atcab_counter_read(0, &counter);
    ESP_LOGI(kAteccDiagTag, "counter0 status=%d value=%lu", st,
             (unsigned long)counter);

    uint8_t rng1[32] = {};
    uint8_t rng2[32] = {};
    const ATCA_STATUS r1st = atcab_random(rng1);
    const ATCA_STATUS r2st = atcab_random(rng2);
    const bool fixed1 = r1st == ATCA_SUCCESS && isFixedTestRandom(rng1);
    const bool fixed2 = r2st == ATCA_SUCCESS && isFixedTestRandom(rng2);
    const bool differ = r1st == ATCA_SUCCESS && r2st == ATCA_SUCCESS &&
                        memcmp(rng1, rng2, sizeof(rng1)) != 0;
    ESP_LOGI(kAteccDiagTag,
             "random status=%d,%d fixed_test_pattern=%u,%u differ=%u",
             r1st, r2st, fixed1 ? 1u : 0u, fixed2 ? 1u : 0u,
             differ ? 1u : 0u);
    if (r1st == ATCA_SUCCESS) logHex("rng1", rng1, sizeof(rng1));
    if (r2st == ATCA_SUCCESS) logHex("rng2", rng2, sizeof(rng2));
}

}  // namespace

#endif  // CONFIG_TOOTHPASTE_ATECC_DIAG && !USE_SOFTWARE_CRYPTO

void ateccRunBootDiagnostics()
{
#if defined(CONFIG_TOOTHPASTE_ATECC_DIAG) && !defined(USE_SOFTWARE_CRYPTO)
    ateccConfigDiagnostic();
#endif
}
