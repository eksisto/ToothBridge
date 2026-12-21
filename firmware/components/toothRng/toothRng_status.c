#include "toothRng.h"

const char* toothRngStatusName(tooth_rng_status_t status)
{
    switch (status) {
    case TOOTH_RNG_OK:
        return "ok";
    case TOOTH_RNG_NOT_INITIALIZED:
        return "RNG not initialized";
    case TOOTH_RNG_INVALID_ARGUMENT:
        return "invalid RNG argument";
    case TOOTH_RNG_CONFIG_UNLOCKED:
        return "ATECC configuration zone unlocked";
    case TOOTH_RNG_TEST_PATTERN:
        return "ATECC RNG test pattern or repeated sample";
    case TOOTH_RNG_ALL_ZERO:
        return "ATECC RNG returned all zero";
    case TOOTH_RNG_IO_ERROR:
        return "ATECC RNG I/O error";
    }
    return "unknown RNG status";
}
