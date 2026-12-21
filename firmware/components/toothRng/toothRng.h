#ifndef TOOTH_RNG_H
#define TOOTH_RNG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TOOTH_RNG_OK = 0,
    TOOTH_RNG_NOT_INITIALIZED,
    TOOTH_RNG_INVALID_ARGUMENT,
    TOOTH_RNG_CONFIG_UNLOCKED,
    TOOTH_RNG_TEST_PATTERN,
    TOOTH_RNG_ALL_ZERO,
    TOOTH_RNG_IO_ERROR,
} tooth_rng_status_t;

// Initialize the build's RNG. On ATECC builds this runs the hardware RNG
// self-test and leaves the RNG unready on any failure; on software builds it
// is a no-op that always succeeds.
tooth_rng_status_t toothRngInit(void);

// Fill `out` with `len` random bytes. On ATECC builds, a failure while
// sampling from the chip zeroes the whole output buffer. NOT_INITIALIZED and
// INVALID_ARGUMENT return without touching `out`.
tooth_rng_status_t toothRngFill(void* out, size_t len);

const char* toothRngStatusName(tooth_rng_status_t status);

// Serialize ATECC commands. ATECC commands share a global device handle and
// TempKey/AltKeyBuf state, so every first-party atcab_* call must be held
// under this lock. No-ops on software builds.
void toothAteccLock(void);
void toothAteccUnlock(void);

#ifdef __cplusplus
}

// RAII helper for C++ call sites. The ATECC lock is recursive, so a call that
// already holds it (for example a chip sequence that calls toothRngFill()) can
// take it again without deadlocking.
class AteccGuard {
public:
    AteccGuard() { toothAteccLock(); }
    ~AteccGuard() { toothAteccUnlock(); }
    AteccGuard(const AteccGuard&) = delete;
    AteccGuard& operator=(const AteccGuard&) = delete;
};

#endif  // __cplusplus

#endif  // TOOTH_RNG_H
