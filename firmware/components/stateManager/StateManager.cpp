#include "StateManager.h"
#include "NeoPixelRMT.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <mutex>

static const char* TAG = "STATE";

// ToothPaste's led + button state manager

static void changeLed(DeviceState state); // Forward declaration
StateManager* stateManager = nullptr;

// On instantiation register the led driver as a callback
void StateManager::registerLedCallbacks() {
    // Register callback(s) here
    onChange(changeLed);
}

// If setState() is called, trigger the respective state's callbacks
void StateManager::setState(DeviceState newState) {
    if (newState != currentState) {
        currentState = newState;
        // Call all registered callbacks
        if (callback) {
            callback(currentState);
        }
    }
}

// Add a callback function to the list of callbacks
void StateManager::onChange(StateCallback cb) {
    callback = cb;
    ESP_LOGD(TAG, "Device state: %d", currentState);
}

// Get the current device state
DeviceState StateManager::getState() const {
    return currentState;
}

// Set the device state to NOT_CONNECTED
static void setNotConnected(void* args) {
    stateManager->setState(NOT_CONNECTED);
}

// One timer reused for every ERROR transition. Creating a fresh esp_timer each
// time leaked one per unauthenticated ERROR/DROP cycle, and a failed create
// must not latch: the next ERROR transition retries creation.
static esp_timer_handle_t delayedResetTimer() {
    static std::mutex timerMutex;
    static esp_timer_handle_t timer = nullptr;
    std::lock_guard<std::mutex> lock(timerMutex);
    if (timer == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback = &setNotConnected,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "delayedReset",
        };
        esp_timer_handle_t handle = nullptr;
        if (esp_timer_create(&timer_args, &handle) != ESP_OK) {
            return nullptr;
        }
        timer = handle;
    }
    return timer;
}

// Each state has its own led color / mode
static void changeLed(DeviceState state) {
    switch (state) {
    case NOT_CONNECTED:
        led.blinkEnd();
        led.set(Colors::Orange);
        break;

    case UNPAIRED:
        led.blinkEnd();
        led.set(Colors::Yellow);
        break;

    case PAIRING:
        led.blinkStart(1000, Colors::Purple);
        break;

    case READY:
        led.blinkEnd();
        led.set(Colors::Cyan);
        break;

    case DISCONNECTED:
        led.blinkStart(500, Colors::Red);
        break;
    
    case DROP:
        led.blinkStart(500, Colors::Blue);
        break;

    case ERROR:
    {
        led.set(Colors::Red);

        // Reuse the one-shot timer that resets the state after an error.
        esp_timer_handle_t timer = delayedResetTimer();
        if (timer == nullptr) {
            ESP_LOGE(TAG, "delayedReset timer unavailable");
            break;
        }
        esp_timer_stop(timer);
        if (esp_timer_start_once(timer, 3000000) != ESP_OK) { // 3 seconds
            ESP_LOGE(TAG, "delayedReset timer start failed");
        }
        break;
    }

    default:
        break;

    }
}