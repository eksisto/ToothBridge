#pragma once
// Host-test stub for NeoPixelRMT.h: SecureSession's pairing timer callback
// references the LED, which the SecureSession host tests do not drive.

#include <cstdint>

struct RGB {
    uint8_t r;
    uint8_t g;
    uint8_t b;
};

namespace Colors {
inline constexpr RGB Purple{128, 0, 128};
inline constexpr RGB Red{255, 0, 0};
inline constexpr RGB Orange{255, 128, 0};
inline constexpr RGB Yellow{255, 255, 0};
inline constexpr RGB Cyan{0, 255, 255};
inline constexpr RGB Blue{0, 0, 255};
}  // namespace Colors

class NeoPixelRMT {
public:
    void begin() {}
    void show() {}
    void setColor(uint8_t, uint8_t, uint8_t) {}
    void setColor(const RGB&) {}
    void set(uint8_t, uint8_t, uint8_t) {}
    void set(const RGB&) {}
    void blinkStart(int, uint8_t, uint8_t, uint8_t) {}
    void blinkStart(int, const RGB&) {}
    void blinkEnd() {}
    void blinkUpdate() {}
};

extern NeoPixelRMT led;
