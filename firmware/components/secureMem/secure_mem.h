#ifndef SECURE_MEM_H
#define SECURE_MEM_H

#include <cstddef>
#include <cstdint>

namespace toothpaste {

// Shared by the components that handle key material (ble, pqc, storage) so the
// wiping and constant-time comparison helpers have one implementation.

// Zero a buffer in a way the compiler cannot optimize away.
inline void secureZero(void* p, size_t n)
{
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--) *v++ = 0;
}

// Constant-time byte comparison to avoid timing side channels on digests/MACs.
inline bool secureEqual(const void* a, const void* b, size_t n)
{
    const volatile uint8_t* pa = static_cast<const volatile uint8_t*>(a);
    const volatile uint8_t* pb = static_cast<const volatile uint8_t*>(b);
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) {
        diff |= static_cast<uint8_t>(pa[i] ^ pb[i]);
    }
    return diff == 0;
}

struct ScopedZero {
    void* ptr;
    size_t len;

    ScopedZero(void* p, size_t n) : ptr(p), len(n) {}
    ScopedZero(const ScopedZero&) = delete;
    ScopedZero& operator=(const ScopedZero&) = delete;
    ScopedZero(ScopedZero&&) = delete;
    ScopedZero& operator=(ScopedZero&&) = delete;
    ~ScopedZero() { secureZero(ptr, len); }
};

}  // namespace toothpaste

#endif  // SECURE_MEM_H
