//Framework libraries
#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <nvs_flash.h>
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

    // Initialize devices
    hidSetup();          // HID device
    bleSetup(&sec);      // BLE device with secure session
    sec.init();          // Secure session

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
