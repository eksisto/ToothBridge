#pragma once
// Host-test stub for toothRng.h.
//
// Storage host tests only need the RNG fill surface. The stub maps the fill to
// the deterministic esp_fill_random() stub so tests that do not install their
// own KeyStore filler still get reproducible bytes and no linkage to the
// ATECC backend.

#include <stddef.h>
#include <stdint.h>

#include "esp_random.h"

typedef enum {
    TOOTH_RNG_OK = 0,
    TOOTH_RNG_NOT_INITIALIZED,
    TOOTH_RNG_INVALID_ARGUMENT,
    TOOTH_RNG_CONFIG_UNLOCKED,
    TOOTH_RNG_TEST_PATTERN,
    TOOTH_RNG_ALL_ZERO,
    TOOTH_RNG_IO_ERROR,
} tooth_rng_status_t;

inline tooth_rng_status_t toothRngInit(void)
{
    return TOOTH_RNG_OK;
}

inline tooth_rng_status_t toothRngFill(void* out, size_t len)
{
    if (len == 0) return TOOTH_RNG_OK;
    if (out == NULL) return TOOTH_RNG_INVALID_ARGUMENT;
    esp_fill_random(out, len);
    return TOOTH_RNG_OK;
}

inline const char* toothRngStatusName(tooth_rng_status_t status)
{
    switch (status) {
    case TOOTH_RNG_OK: return "ok";
    case TOOTH_RNG_NOT_INITIALIZED: return "RNG not initialized";
    case TOOTH_RNG_INVALID_ARGUMENT: return "invalid RNG argument";
    case TOOTH_RNG_CONFIG_UNLOCKED: return "ATECC configuration zone unlocked";
    case TOOTH_RNG_TEST_PATTERN: return "ATECC RNG test pattern or repeated sample";
    case TOOTH_RNG_ALL_ZERO: return "ATECC RNG returned all zero";
    case TOOTH_RNG_IO_ERROR: return "ATECC RNG I/O error";
    }
    return "unknown RNG status";
}

inline void toothAteccLock(void) {}
inline void toothAteccUnlock(void) {}

#ifdef __cplusplus
class AteccGuard {
public:
    AteccGuard() { toothAteccLock(); }
    ~AteccGuard() { toothAteccUnlock(); }
    AteccGuard(const AteccGuard&) = delete;
    AteccGuard& operator=(const AteccGuard&) = delete;
};
#endif
