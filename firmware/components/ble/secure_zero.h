#ifndef BLE_SECURE_ZERO_H
#define BLE_SECURE_ZERO_H

#include <cstddef>
#include <cstdint>

namespace toothpaste {

// Zero a buffer in a way the compiler cannot optimize away.
inline void secureZero(void* p, size_t n)
{
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--) *v++ = 0;
}

}  // namespace toothpaste

#endif  // BLE_SECURE_ZERO_H
