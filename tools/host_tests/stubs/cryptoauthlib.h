#pragma once
// Host-test stub for the small part of cryptoauthlib that toothRng uses.
// The test provides the fake atcab_is_locked() and atcab_random() bodies.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int ATCA_STATUS;

#define ATCA_SUCCESS 0
#define LOCK_ZONE_CONFIG ((uint8_t)0x00)

ATCA_STATUS atcab_is_locked(uint8_t zone, bool* is_locked);
ATCA_STATUS atcab_random(uint8_t* rand_out);

#ifdef __cplusplus
}
#endif
