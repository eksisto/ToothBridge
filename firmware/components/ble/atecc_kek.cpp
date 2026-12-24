#include "atecc_kek.h"

#include <cstring>

#include "SecureSession.h"
#include "cryptoauthlib.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "secure_zero.h"
#include "toothRng.h"

namespace toothpaste {

namespace {

constexpr char TAG[] = "ATECC_KEK";

#ifndef CONFIG_TOOTHPASTE_ATECC_KEK_SLOT
#error "TOOTHPASTE_ATECC_KEK_SLOT must be defined by Kconfig"
#endif

constexpr uint8_t kKekSlot = CONFIG_TOOTHPASTE_ATECC_KEK_SLOT;
static_assert(kKekSlot >= 8 && kKekSlot <= 15,
              "the KEK slot must be one of the data slots 8..15");

bool allZero(const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (data[i] != 0) return false;
    }
    return true;
}

AteccKekStatus fail(AteccKek& out, AteccKekStatus status)
{
    secureZero(out.key, sizeof(out.key));
    secureZero(out.serial, sizeof(out.serial));
    return status;
}

bool slotUsable(const atecc608_config_t& cfg, uint8_t slot)
{
    const uint16_t sc = cfg.SlotConfig[slot];
    const uint16_t kc = cfg.KeyConfig[slot];
    if ((kc & ATCA_KEY_CONFIG_PRIVATE_MASK) != 0) return false;  // ECC slot
    if ((sc & ATCA_SLOT_CONFIG_IS_SECRET_MASK) != 0) return false;
    if ((sc & ATCA_SLOT_CONFIG_ENC_READ_MASK) != 0) return false;
    // WriteConfig.Encrypt (bit 15) requires a write MAC; the provisioning
    // flow writes plaintext and cannot produce one.
    if ((sc & 0x8000u) != 0) return false;
    if ((kc & ATCA_KEY_CONFIG_LOCKABLE_MASK) == 0) return false;
    return true;
}

}  // namespace

const char* ateccKekStatusName(AteccKekStatus status)
{
    switch (status) {
    case AteccKekStatus::kOk:
        return "ok";
    case AteccKekStatus::kNoSlot:
        return "no usable KEK slot";
    case AteccKekStatus::kConfigUnlocked:
        return "ATECC configuration zone unlocked";
    case AteccKekStatus::kDataUnlocked:
        return "ATECC data zone unlocked";
    case AteccKekStatus::kIoError:
        return "ATECC I/O error";
    }
    return "unknown";
}

AteccKekStatus ateccKekLoad(AteccKek& out)
{
    memset(out.key, 0, sizeof(out.key));
    memset(out.serial, 0, sizeof(out.serial));

    if (!ateccInitialized()) {
        ESP_LOGE(TAG, "ATECC not initialized; SecureSession::init() must run first");
        return AteccKekStatus::kIoError;
    }

    AteccGuard guard;
    uint8_t config[ATCA_ECC_CONFIG_SIZE] = {};
    ATCA_STATUS st = atcab_read_config_zone(config);
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "atcab_read_config_zone failed: %d", st);
        return fail(out, AteccKekStatus::kIoError);
    }
    atecc608_config_t cfg;
    memcpy(&cfg, config, sizeof(cfg));

    bool cfgLocked = false;
    bool dataLocked = false;
    st = atcab_is_locked(LOCK_ZONE_CONFIG, &cfgLocked);
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "atcab_is_locked(config) failed: %d", st);
        return fail(out, AteccKekStatus::kIoError);
    }
    if (!cfgLocked) {
        ESP_LOGE(TAG, "ATECC configuration zone is unlocked; KEK unavailable");
        return fail(out, AteccKekStatus::kConfigUnlocked);
    }
    st = atcab_is_locked(LOCK_ZONE_DATA, &dataLocked);
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "atcab_is_locked(data) failed: %d", st);
        return fail(out, AteccKekStatus::kIoError);
    }
    if (!dataLocked) {
        // The Read command on a data slot only works after the data zone is
        // locked. Refuse to guess whether the slot is empty: writing over a
        // provisioned KEK would make existing wrapped identities unreadable.
        ESP_LOGE(TAG,
                 "ATECC data zone is unlocked; provision the KEK and lock the "
                 "data zone before flashing the identity-wrap build");
        return fail(out, AteccKekStatus::kDataUnlocked);
    }

    if (!slotUsable(cfg, kKekSlot)) {
        ESP_LOGW(TAG,
                 "slot %u is not configured as a readable data KEK slot "
                 "(SlotConfig=0x%04x KeyConfig=0x%04x)",
                 (unsigned)kKekSlot, cfg.SlotConfig[kKekSlot],
                 cfg.KeyConfig[kKekSlot]);
        return fail(out, AteccKekStatus::kNoSlot);
    }

    st = atcab_read_serial_number(out.serial);
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "atcab_read_serial_number failed: %d", st);
        return fail(out, AteccKekStatus::kIoError);
    }

    bool slotLocked = false;
    st = atcab_is_slot_locked(kKekSlot, &slotLocked);
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "atcab_is_slot_locked(%u) failed: %d",
                 (unsigned)kKekSlot, st);
        return fail(out, AteccKekStatus::kIoError);
    }
    if (!slotLocked) {
        // LockData alone does not prevent writes to an unlocked slot with
        // WriteConfig allowing them; refuse an unlocked KEK slot.
        ESP_LOGE(TAG, "KEK slot %u is not locked; refusing to use unlocked KEK slot", (unsigned)kKekSlot);
        return fail(out, AteccKekStatus::kNoSlot);
    }

    uint8_t slotData[32] = {};
    st = atcab_read_zone(ATCA_ZONE_DATA, kKekSlot, 0, 0, slotData, sizeof(slotData));
    if (st != ATCA_SUCCESS) {
        ESP_LOGE(TAG, "read slot %u failed: %d", (unsigned)kKekSlot, st);
        return fail(out, AteccKekStatus::kIoError);
    }
    if (allZero(slotData, sizeof(slotData))) {
        secureZero(slotData, sizeof(slotData));
        ESP_LOGW(TAG, "KEK slot %u is empty", (unsigned)kKekSlot);
        return fail(out, AteccKekStatus::kNoSlot);
    }

    memcpy(out.key, slotData, sizeof(out.key));
    secureZero(slotData, sizeof(slotData));
    return AteccKekStatus::kOk;
}

}  // namespace toothpaste
