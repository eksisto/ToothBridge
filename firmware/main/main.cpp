//Framework libraries
#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <nvs_flash.h>
#include <bootloader_random.h>
#include <cstring>

// ClipBoard libraries
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "log_config.h"
#include "espHID.h"
#include "main.h"
#include "ble.h"
#include "mscSpike.h"
#include "sdkconfig.h"
#include "soc/apb_saradc_reg.h"
#include "soc/system_reg.h"

//#define ATCA_NO_POLL
static const char* TAG = "MAIN";

SecureSession sec; // Global Secure Session

extern "C" void app_main() {
    // A partition-table change can move the NVS partition onto flash that still
    // holds an old image. nvs_flash_init() then reports no free pages or an
    // unknown version. The standard recovery is to erase and retry. NVS holds
    // the pairing identity, the device name, and - with the NVS key store - the
    // storage master key. It holds no user files, but on that key source the
    // erase also makes existing SD volumes unreadable, so recover them first.
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS init failed (%s); erasing and retrying",
                 esp_err_to_name(nvs_err));
#ifdef CONFIG_TOOTHBRIDGE_KEYSTORE_NVS
        ESP_LOGW(TAG,
                 "NVS key store source: the erase also discards the storage "
                 "master key. Existing SD volumes will need a format. The "
                 "internal volume will be rebuilt");
#endif
        const esp_err_t erase_err = nvs_flash_erase();
        if (erase_err == ESP_OK) {
            nvs_err = nvs_flash_init();
        } else {
            ESP_LOGE(TAG, "NVS erase failed: %s", esp_err_to_name(erase_err));
        }
    }
    ESP_LOGI(TAG, "NVS init status: %s", esp_err_to_name(nvs_err));
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS unavailable (%s); pairing and device name will fail",
                 esp_err_to_name(nvs_err));
    }

    // The ESP32 RNG still needs a main entropy source for the platform layers
    // (ESP-IDF, NimBLE, flash/NVS encryption) and for every firmware random
    // consumer in software-crypto builds: the SAR ADC, or the RF high-speed ADC
    // once Bluetooth is enabled. ATECC builds take firmware-level random bytes
    // from the ATECC608B RNG instead, but the platform layers still use this
    // source. The bootloader disables it before starting the application and
    // hidSetup() below can mint long-term keys (storage master and volume keys)
    // while the Bluetooth controller is still off. Keep the SAR ADC source on
    // across that window; bleSetup() disables it again before the RF subsystem
    // starts, because the two sources must not run together.
    //
    // The bootloader holds the SAR ADC digital part in reset when it disables the
    // boot-time entropy source, and bootloader_random_enable() does not
    // de-assert that reset, so clear it first. Otherwise the ADC never samples
    // and only the RC_FAST_CLK secondary source runs.
    //
    // Must stay after nvs_flash_init(): with CONFIG_NVS_ENCRYPTION and the HMAC
    // scheme, the first boot generates its key through nvs_sec_provider, which
    // calls bootloader_random_enable()/disable() itself and would leave this
    // source off before the keys below are minted.
    CLEAR_PERI_REG_MASK(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_APB_SARADC_RST);
    bootloader_random_enable();

    // Read the state once so a missing reset or a future IDF change shows up in
    // the boot log instead of silently leaving only the secondary entropy
    // source.
    const uint32_t saradc_rst =
        REG_READ(SYSTEM_PERIP_RST_EN0_REG) & SYSTEM_APB_SARADC_RST;
    const uint32_t saradc_timer =
        REG_READ(APB_SARADC_CTRL2_REG) & APB_SARADC_TIMER_EN;
    ESP_LOGI(TAG, "SAR ADC entropy source: rst=%u timer=%u",
             (unsigned)(saradc_rst != 0), (unsigned)(saradc_timer != 0));
    if (saradc_rst != 0 || saradc_timer == 0) {
        ESP_LOGE(TAG, "boot-time key generation has no SAR ADC entropy source");
    }

    // initArduino() resets log levels back to CONFIG_LOG_DEFAULT_LEVEL internally,
    // so configure_log_levels() must run after it to take effect for all components.
    initArduino();
    configure_log_levels();
    ESP_LOGI(TAG, "Arduino initialized");
    // Initialize the LED driver
    led.begin();

    // Initialize the global device state manager
    stateManager = new StateManager();
    stateManager->registerLedCallbacks();
    stateManager->setState(NOT_CONNECTED);

    // SecureSession::init() initializes the ATECC608B and its RNG gate on
    // hardware builds. It must run before hidSetup(): mscSpikeInit() may mint
    // the storage master key and volume header, and those random bytes have to
    // come from the initialized chip RNG. Identity loading also runs in
    // bleSetup() and needs the chip up. A failed session init (no chip, an
    // unlocked configuration zone or a failed RNG self-test) must leave the
    // board without HID and without BLE.
    if (sec.init() != 0) {
        ESP_LOGE(TAG, "Secure session init failed; HID and BLE not started");
        bootloader_random_disable();
        led.blinkEnd();
        led.set(Colors::Red);
        return;
    }

    // Initialize devices
    hidSetup();          // HID device
    bleSetup(&sec);      // BLE device with secure session

    // Register button callbacks — any component can call registerButtonCallback() to hook in

    // Single press callback
    registerButtonCallback(ButtonEvent::SINGLE_PRESS, []() {
        if (stateManager->getState() == PAIRING) {
            sendString(sec.base64pubKey, strlen(sec.base64pubKey), true); // Resend pairing code
        }
    });

    // Hold callback to enter pairing mode (suite 2: identity commitment only)
    registerButtonCallback(ButtonEvent::HOLD, []() {
        toothpaste::enterPqcPairingMode(&sec);
    });

    // Button input is a core function. If the task cannot be started the device
    // still runs, so say so out loud instead of leaving a dead BOOT key.
    if (!hwUIBegin()) {
        ESP_LOGE(TAG, "no hwUI task: BOOT key will not work");
        led.blinkEnd();
        led.set(Colors::Red);
    }

    // The internal heap is tight enough that a failed task creation is a
    // realistic regression. Keep the post-boot numbers in the log so the margin
    // is visible without re-instrumenting. See docs/FIRMWARE.md
    // "hwUI 任务与内部 RAM 预算".
    ESP_LOGI(TAG, "internal heap after boot: free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    // Main loop: LED blink updates plus the storage poll. A format request can
    // hold the poll for minutes; BLE, USB and hwUI run on their own tasks.
    while (true) {
#if CONFIG_TOOTHPASTE_MSC_SPIKE
        mscSpikeStoragePoll();
#endif
        led.blinkUpdate(); // Update LED blink state

        // Delay to allow FreeRTOS task switching
        vTaskDelay(10 / portTICK_PERIOD_MS); // ~10ms loop
    }
}
