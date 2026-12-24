// PQClean's vendored sign.c references randombytes() for ML-DSA keygen and
// randomized signing. It expects bytes from the build's RNG and ignores the
// return value, so a failure is recorded here and checked by the wrapper in
// pqc_mldsa65.cpp. The wrapper holds a mutex across clear/call/check, which
// makes this process-wide flag safe under concurrent wrapper calls.
#include "randombytes.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pqc_randombytes.h"
#include "toothRng.h"

static volatile int s_randombytes_error = 0;

void pqcRandombytesClearError(void)
{
    s_randombytes_error = 0;
}

int pqcRandombytesHadError(void)
{
    return s_randombytes_error != 0;
}

int randombytes(uint8_t* output, size_t n)
{
    if (output == NULL && n != 0) {
        s_randombytes_error = 1;
        return -1;
    }
    if (toothRngFill(output, n) != TOOTH_RNG_OK) {
        if (output != NULL && n != 0) {
            volatile uint8_t* p = (volatile uint8_t*)output;
            size_t i = n;
            while (i--) *p++ = 0;
        }
        s_randombytes_error = 1;
        return -1;
    }
    return 0;
}
