#include "pairing_label.h"

namespace toothpaste {

void pairingLabelHex(const uint8_t digest[32], char out[kPairingLabelHexLen + 1])
{
    static const char kHex[] = "0123456789abcdef";
    if (digest == nullptr || out == nullptr) return;

    for (size_t i = 0; i < kPairingLabelBytes; i++) {
        out[i * 2]     = kHex[(digest[i] >> 4) & 0x0f];
        out[i * 2 + 1] = kHex[digest[i] & 0x0f];
    }
    out[kPairingLabelHexLen] = '\0';
}

}  // namespace toothpaste
