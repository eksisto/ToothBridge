#ifndef TOOTHPASTE_PQC_RANDOMBYTES_H
#define TOOTHPASTE_PQC_RANDOMBYTES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// PQClean's sign.c ignores randombytes()'s return value. pqc_randombytes.c
// records a failure flag and zeroes the output buffer; the pqc_mldsa65.cpp
// wrappers clear the flag before an operation, reject the result when it was
// set, and hold a mutex across clear/call/check so concurrent calls cannot
// clear each other's failure flag.
void pqcRandombytesClearError(void);
int pqcRandombytesHadError(void);

#ifdef __cplusplus
}
#endif

#endif  // TOOTHPASTE_PQC_RANDOMBYTES_H
