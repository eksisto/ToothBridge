// Software-crypto RNG backend: the platform ESP32 RNG, unchanged from the
// pre-ATECC behaviour.

#include "toothRng.h"

#include <esp_random.h>

tooth_rng_status_t toothRngInit(void)
{
    return TOOTH_RNG_OK;
}

tooth_rng_status_t toothRngFill(void* out, size_t len)
{
    if (len == 0) return TOOTH_RNG_OK;
    if (out == nullptr) return TOOTH_RNG_INVALID_ARGUMENT;
    esp_fill_random(out, len);
    return TOOTH_RNG_OK;
}

void toothAteccLock(void) {}
void toothAteccUnlock(void) {}
