#pragma once
// Host-test stub for ESP-IDF's RNG header.
//
// Deterministic on purpose: KeyStore tests install their own filler through
// KeyStore::setRandomFillerForTest(), and any test that forgets to gets a
// counter instead of real entropy, so "the key came from the RNG" is easy to
// tell apart from "the key came from somewhere else".
//
// esp_random() is here only because the header defines it; the stub toothRng.h
// maps toothRngFill() to esp_fill_random(), matching the software device
// build.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace host_random {
inline uint32_t& counter()
{
    static uint32_t c = 0;
    return c;
}
}  // namespace host_random

inline uint32_t esp_random()
{
    // xorshift32: cheap, never zero after seeding, and reproducible.
    uint32_t& x = host_random::counter();
    if (x == 0) x = 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

inline void esp_fill_random(void* buf, size_t len)
{
    auto* p = static_cast<uint8_t*>(buf);
    for (size_t i = 0; i < len; i++) {
        p[i] = static_cast<uint8_t>(esp_random() >> (8 * (i % 4)));
    }
}
