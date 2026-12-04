// PQClean's vendored kem.c still references randombytes() in its non-derand
// entry points. The firmware never calls those (pqc.cpp uses the derand
// variants with esp_fill_random), but the symbols must resolve at link time.
#include "randombytes.h"

#include <stddef.h>
#include <stdint.h>

#include "esp_random.h"

int randombytes(uint8_t* output, size_t n)
{
    esp_fill_random(output, n);
    return 0;
}
