// ATECC608B provisioning firmware for the suite-2 identity wrap.
//
// One-shot, idempotent provisioning for a fresh or half-provisioned chip:
//   1. verify chip identity and the configuration template;
//   2. write the template and lock the configuration zone;
//   3. generate a per-chip KEK with atcab_random();
//   4. write the KEK to the configured data slot while the data zone is still
//      unlocked, then lock the data zone;
//   5. read the KEK back, lock the KEK slot individually, and verify again.
//
// The KEK is never printed. Re-running the probe on a fully provisioned chip
// is read-only and reports the existing state.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cryptoauthlib.h"

static const char* TAG = "ATECC_PROV";

// Verified 2026-12-20 on ATECC608B; see docs/ATECC_TEST.md.
static constexpr uint16_t kEccSlotConfig = 0x2187;   // ExtSig|IntSig|ECDH|IsSecret|GenKey|WriteCfg=2
static constexpr uint16_t kEccKeyConfig = 0x0033;    // Private|PubInfo|P256|Lockable
static constexpr uint16_t kKekSlotConfig = 0x0000;   // readable data slot
static constexpr uint16_t kKekKeyConfig = 0x003c;    // KeyType=7, Lockable=1
// Must match CONFIG_TOOTHPASTE_ATECC_KEK_SLOT in the main firmware.
static constexpr uint8_t kKekSlot = 15;
static_assert(kKekSlot >= 8 && kKekSlot <= 15,
              "the KEK slot must be one of the data slots 8..15");

static ATCAIfaceCfg s_cfg;

static bool is_fixed_random(const uint8_t rng[32])
{
    for (size_t i = 0; i < 32; i += 4) {
        if (rng[i] != 0xff || rng[i + 1] != 0xff ||
            rng[i + 2] != 0x00 || rng[i + 3] != 0x00) {
            return false;
        }
    }
    return true;
}

static bool all_zero(const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (data[i] != 0) return false;
    }
    return true;
}

static void secure_zero(uint8_t* data, size_t len)
{
    volatile uint8_t* p = data;
    while (len--) *p++ = 0;
}

[[noreturn]] static void halt(const char* message)
{
    ESP_LOGE(TAG, "PROVISIONING FAILED: %s", message);
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}

static const char* device_kind(const uint8_t info[4])
{
    if (info[2] == 0x60 && info[3] >= 0x03) return "ATECC608B";
    if (info[2] == 0x60) return "ATECC608A";
    return "unknown";
}

static bool template_matches(const atecc608_config_t& c)
{
    for (unsigned i = 0; i < 8; ++i) {
        if (c.SlotConfig[i] != kEccSlotConfig || c.KeyConfig[i] != kEccKeyConfig) {
            ESP_LOGE(TAG, "slot %u does not match template: SlotConfig=0x%04x KeyConfig=0x%04x",
                     i, c.SlotConfig[i], c.KeyConfig[i]);
            return false;
        }
    }
    if (c.SlotConfig[kKekSlot] != kKekSlotConfig ||
        c.KeyConfig[kKekSlot] != kKekKeyConfig) {
        ESP_LOGE(TAG, "slot %u does not match template: SlotConfig=0x%04x KeyConfig=0x%04x",
                 (unsigned)kKekSlot, c.SlotConfig[kKekSlot], c.KeyConfig[kKekSlot]);
        return false;
    }
    return true;
}

static bool kek_slot_usable(const atecc608_config_t& c)
{
    const uint16_t sc = c.SlotConfig[kKekSlot];
    const uint16_t kc = c.KeyConfig[kKekSlot];
    if ((kc & ATCA_KEY_CONFIG_PRIVATE_MASK) != 0) return false;
    if ((sc & ATCA_SLOT_CONFIG_IS_SECRET_MASK) != 0) return false;
    if ((sc & ATCA_SLOT_CONFIG_ENC_READ_MASK) != 0) return false;
    if ((sc & 0x8000u) != 0) return false;  // WriteConfig.Encrypt
    if ((kc & ATCA_KEY_CONFIG_LOCKABLE_MASK) == 0) return false;
    return true;
}

static bool read_config(uint8_t config[ATCA_ECC_CONFIG_SIZE],
                        atecc608_config_t& out)
{
    memset(config, 0, ATCA_ECC_CONFIG_SIZE);
    ATCA_STATUS st = atcab_read_config_zone(config);
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "atcab_read_config_zone failed: %d", st);
        return false;
    }
    memcpy(&out, config, sizeof(out));
    return true;
}

static bool get_locks(bool& config_locked, bool& data_locked, bool& slot_locked)
{
    ATCA_STATUS st = atcab_is_locked(LOCK_ZONE_CONFIG, &config_locked);
    if (st != ATCA_SUCCESS) return false;
    st = atcab_is_locked(LOCK_ZONE_DATA, &data_locked);
    if (st != ATCA_SUCCESS) return false;
    st = atcab_is_slot_locked(kKekSlot, &slot_locked);
    if (st != ATCA_SUCCESS) return false;
    return true;
}

static bool generate_kek(uint8_t kek[32])
{
    uint8_t second[32] = {};
    ATCA_STATUS r1 = atcab_random(kek);
    ATCA_STATUS r2 = atcab_random(second);
    const bool fixed1 = is_fixed_random(kek);
    const bool fixed2 = is_fixed_random(second);
    const bool differ = memcmp(kek, second, 32) != 0;
    const bool zero1 = all_zero(kek, 32);
    const bool zero2 = all_zero(second, 32);
    secure_zero(second, sizeof(second));
    const bool ok = r1 == ATCA_SUCCESS && r2 == ATCA_SUCCESS &&
                    !fixed1 && !fixed2 && differ && !zero1 && !zero2;
    ESP_LOGI(TAG, "atcab_random: status=%d,%d fixed=%d,%d differ=%d zero=%d,%d usable=%d",
             r1, r2, fixed1 ? 1 : 0, fixed2 ? 1 : 0, differ ? 1 : 0,
             zero1 ? 1 : 0, zero2 ? 1 : 0, ok ? 1 : 0);
    if (!ok) secure_zero(kek, 32);
    return ok;
}

static bool lock_kek_slot_and_verify(bool& locked)
{
    ATCA_STATUS st = atcab_lock_data_slot(kKekSlot);
    ESP_LOGI(TAG, "atcab_lock_data_slot(%u): status=%d",
             (unsigned)kKekSlot, st);
    if (st != ATCA_SUCCESS) return false;
    st = atcab_is_slot_locked(kKekSlot, &locked);
    return st == ATCA_SUCCESS && locked;
}

static bool read_kek_slot(uint8_t out[32])
{
    memset(out, 0, 32);
    ATCA_STATUS st = atcab_read_zone(ATCA_ZONE_DATA, kKekSlot, 0, 0, out, 32);
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "read slot %u failed: %d", (unsigned)kKekSlot, st);
        return false;
    }
    return true;
}

static bool write_kek_slot(const uint8_t kek[32])
{
    ATCA_STATUS st = atcab_write_zone(ATCA_ZONE_DATA, kKekSlot, 0, 0, kek, 32);
    ESP_LOGI(TAG, "write KEK to slot %u: status=%d", (unsigned)kKekSlot, st);
    return st == ATCA_SUCCESS;
}

static bool verify_kek_slot(const uint8_t expected[32], const char* phase)
{
    uint8_t readback[32] = {};
    if (!read_kek_slot(readback)) return false;
    const bool match = memcmp(readback, expected, sizeof(readback)) == 0;
    ESP_LOGI(TAG, "KEK read-back %s: match=%d", phase, match ? 1 : 0);
    secure_zero(readback, sizeof(readback));
    return match;
}

static void provision_kek_and_lock_zones()
{
    bool config_locked = false;
    bool data_locked = false;
    bool slot_locked = false;
    if (!get_locks(config_locked, data_locked, slot_locked)) {
        halt("cannot read lock state");
    }
    ESP_LOGI(TAG, "locks: config=%d data=%d slot%u=%d",
             config_locked ? 1 : 0, data_locked ? 1 : 0,
             (unsigned)kKekSlot, slot_locked ? 1 : 0);

    uint8_t kek[32] = {};

    if (data_locked) {
        uint8_t current[32] = {};
        if (!read_kek_slot(current)) {
            secure_zero(current, sizeof(current));
            halt("cannot read KEK slot with data zone locked");
        }
        const bool empty = all_zero(current, sizeof(current));
        secure_zero(current, sizeof(current));
        if (empty) {
            if (slot_locked) {
                halt("KEK slot is locked and empty; this chip cannot be repaired");
            }
            ESP_LOGW(TAG, "data zone is locked and KEK slot is empty; provisioning KEK now");
            if (!generate_kek(kek)) halt("atcab_random did not produce a usable KEK");
            if (!write_kek_slot(kek)) {
                secure_zero(kek, sizeof(kek));
                halt("cannot write KEK after data zone lock");
            }
            if (!verify_kek_slot(kek, "after data-locked write")) {
                secure_zero(kek, sizeof(kek));
                halt("KEK read-back mismatch");
            }
            bool locked = false;
            if (!lock_kek_slot_and_verify(locked)) {
                secure_zero(kek, sizeof(kek));
                halt("failed to lock KEK slot");
            }
            slot_locked = locked;
            if (!verify_kek_slot(kek, "after slot lock")) {
                secure_zero(kek, sizeof(kek));
                halt("KEK read-back mismatch after slot lock");
            }
        } else if (!slot_locked) {
            ESP_LOGW(TAG, "KEK slot has data but is not locked; locking it without overwriting");
            bool locked = false;
            if (!lock_kek_slot_and_verify(locked)) {
                halt("failed to lock KEK slot");
            }
            slot_locked = locked;
        } else {
            ESP_LOGI(TAG, "KEK slot already provisioned and locked; no changes");
        }
        secure_zero(kek, sizeof(kek));
        return;
    }

    // Data zone is still unlocked. A locked slot here cannot be read or
    // written safely, so stop rather than guessing.
    if (slot_locked) {
        halt("data zone is unlocked but KEK slot is locked; cannot verify it");
    }
    if (!generate_kek(kek)) halt("atcab_random did not produce a usable KEK");
    if (!write_kek_slot(kek)) {
        secure_zero(kek, sizeof(kek));
        halt("failed to write KEK before locking data zone");
    }

    ATCA_STATUS st = atcab_lock_data_zone();
    ESP_LOGI(TAG, "atcab_lock_data_zone: status=%d", st);
    if (st != ATCA_SUCCESS) {
        secure_zero(kek, sizeof(kek));
        halt("failed to lock data zone");
    }

    if (!verify_kek_slot(kek, "after data zone lock")) {
        secure_zero(kek, sizeof(kek));
        halt("KEK read-back mismatch after data zone lock");
    }

    bool locked = false;
    if (!lock_kek_slot_and_verify(locked)) {
        secure_zero(kek, sizeof(kek));
        halt("failed to lock KEK slot");
    }
    slot_locked = locked;
    if (!verify_kek_slot(kek, "after slot lock")) {
        secure_zero(kek, sizeof(kek));
        halt("KEK read-back mismatch after slot lock");
    }

    secure_zero(kek, sizeof(kek));
}

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "ATECC608B provisioning probe for the identity-wrap KEK slot");
    s_cfg = cfg_ateccx08a_i2c_default;
    ATCA_STATUS st = atcab_init(&s_cfg);
    ESP_LOGI(TAG, "atcab_init: %d", st);
    if (st != ATCA_SUCCESS) {
        halt("atcab_init failed");
    }

    uint8_t info[4] = {};
    st = atcab_info(info);
    ESP_LOGI(TAG, "atcab_info: status=%d bytes=%02x %02x %02x %02x kind=%s",
             st, info[0], info[1], info[2], info[3], device_kind(info));
    if (st != ATCA_SUCCESS || info[2] != 0x60) {
        halt("ATECC608B not found at the configured I2C address");
    }

    uint8_t serial[ATCA_SERIAL_NUM_SIZE] = {};
    st = atcab_read_serial_number(serial);
    if (st == ATCA_SUCCESS) {
        ESP_LOGI(TAG, "serial: %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                 serial[0], serial[1], serial[2], serial[3], serial[4],
                 serial[5], serial[6], serial[7], serial[8]);
    }

    bool config_locked = false;
    bool data_locked = false;
    bool slot_locked = false;
    if (!get_locks(config_locked, data_locked, slot_locked)) {
        halt("cannot read lock state");
    }
    ESP_LOGI(TAG, "initial locks: config=%d data=%d slot%u=%d",
             config_locked ? 1 : 0, data_locked ? 1 : 0,
             (unsigned)kKekSlot, slot_locked ? 1 : 0);

    uint8_t config[ATCA_ECC_CONFIG_SIZE] = {};
    atecc608_config_t c;
    if (!read_config(config, c)) {
        halt("cannot read configuration zone");
    }
    ESP_LOGI(TAG, "config: LockConfig=0x%02x LockValue=0x%02x SlotLocked=0x%04x",
             c.LockConfig, c.LockValue, c.SlotLocked);

    if (config_locked) {
        if (!template_matches(c)) {
            halt("configuration zone is locked with a different template");
        }
        ESP_LOGI(TAG, "configuration zone already locked with the expected template");
    } else {
        uint8_t templ[ATCA_ECC_CONFIG_SIZE] = {};
        memcpy(templ, config, sizeof(templ));
        atecc608_config_t* tc = reinterpret_cast<atecc608_config_t*>(templ);
        for (unsigned i = 0; i < 8; ++i) {
            tc->SlotConfig[i] = kEccSlotConfig;
            tc->KeyConfig[i] = kEccKeyConfig;
        }
        tc->SlotConfig[kKekSlot] = kKekSlotConfig;
        tc->KeyConfig[kKekSlot] = kKekKeyConfig;

        st = atcab_write_config_zone(templ);
        ESP_LOGI(TAG, "write configuration template: status=%d", st);
        if (st != ATCA_SUCCESS) {
            secure_zero(templ, sizeof(templ));
            halt("failed to write configuration template");
        }
        uint8_t readback[ATCA_ECC_CONFIG_SIZE] = {};
        atecc608_config_t rc;
        if (!read_config(readback, rc) || memcmp(readback, templ, sizeof(templ)) != 0) {
            secure_zero(templ, sizeof(templ));
            halt("configuration template read-back mismatch");
        }
        size_t mismatches = 0;
        for (size_t i = 0; i < sizeof(templ); ++i) {
            if (readback[i] != templ[i]) ++mismatches;
        }
        secure_zero(templ, sizeof(templ));
        if (mismatches != 0) {
            halt("configuration template read-back mismatch");
        }
        ESP_LOGI(TAG, "configuration template read-back matches");

        st = atcab_lock_config_zone();
        ESP_LOGI(TAG, "atcab_lock_config_zone: status=%d", st);
        if (st != ATCA_SUCCESS) {
            halt("failed to lock configuration zone");
        }
        config_locked = false;
        if (!get_locks(config_locked, data_locked, slot_locked) || !config_locked) {
            halt("configuration zone lock verification failed");
        }
        if (!read_config(config, c) || !template_matches(c)) {
            halt("template disappeared after locking configuration zone");
        }
        ESP_LOGI(TAG, "configuration zone locked");
    }

    if (!kek_slot_usable(c)) {
        ESP_LOGE(TAG, "KEK slot %u config: SlotConfig=0x%04x KeyConfig=0x%04x",
                 (unsigned)kKekSlot, c.SlotConfig[kKekSlot], c.KeyConfig[kKekSlot]);
        halt("KEK slot is not a readable lockable data slot");
    }

    provision_kek_and_lock_zones();

    if (!read_config(config, c)) {
        halt("final configuration read failed");
    }
    if (!get_locks(config_locked, data_locked, slot_locked)) {
        halt("final lock-state read failed");
    }
    ESP_LOGI(TAG, "final state: LockConfig=0x%02x LockValue=0x%02x SlotLocked=0x%04x "
                  "config_locked=%d data_locked=%d slot%u_locked=%d",
             c.LockConfig, c.LockValue, c.SlotLocked,
             config_locked ? 1 : 0, data_locked ? 1 : 0,
             (unsigned)kKekSlot, slot_locked ? 1 : 0);
    ESP_LOGI(TAG, "PROVISIONING COMPLETE: KEK slot %u is populated and locked",
             (unsigned)kKekSlot);
    vTaskDelay(portMAX_DELAY);
}
