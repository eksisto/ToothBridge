#pragma once
// Host-test stub for the esp_timer API used by SecureSession's pairing timer.
// The tests do not schedule timers; the declarations only let the real source
// compile.

#include <cstdint>

typedef struct esp_timer* esp_timer_handle_t;
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 0x103

typedef enum {
    ESP_TIMER_TASK = 0,
    ESP_TIMER_ISR = 1,
} esp_timer_dispatch_t;

typedef void (*esp_timer_cb_t)(void* arg);

typedef struct {
    esp_timer_cb_t callback;
    void* arg;
    esp_timer_dispatch_t dispatch_method;
    const char* name;
} esp_timer_create_args_t;

inline esp_err_t esp_timer_create(const esp_timer_create_args_t* args,
                                  esp_timer_handle_t* out)
{
    (void)args;
    static int dummy = 0;
    if (out != nullptr) *out = reinterpret_cast<esp_timer_handle_t>(&dummy);
    return ESP_OK;
}

inline esp_err_t esp_timer_start_once(esp_timer_handle_t, uint64_t)
{
    return ESP_OK;
}

inline esp_err_t esp_timer_stop(esp_timer_handle_t) { return ESP_OK; }

inline int64_t esp_timer_get_time() { return 0; }
