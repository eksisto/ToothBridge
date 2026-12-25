#ifndef PAIRING_LABEL_H
#define PAIRING_LABEL_H

#include <cstddef>
#include <cstdint>

// Pairing identity labels (docs/PQC.md "配对身份标签").
//
// A transmitter is registered under the first 128 bits of
// SHA-256(base64(static P-256 public key)), rendered as 32 lowercase hex
// characters. The previous scheme was a 48-bit legacy hash (12 chars).
//
// The full 32-character label lives in the SlotManager NVS table. Software
// private keys are stored under a slot-indexed NVS name instead, because
// ESP-IDF limits NVS key names to 15 characters.
namespace toothpaste {

constexpr size_t kPairingLabelBytes = 16;                       // 128-bit truncation
constexpr size_t kPairingLabelHexLen = kPairingLabelBytes * 2;  // 32 hex chars

// Format digest[0..15] as lowercase hex and NUL-terminate `out`.
// `out` must have room for kPairingLabelHexLen + 1 characters.
void pairingLabelHex(const uint8_t digest[32], char out[kPairingLabelHexLen + 1]);

}  // namespace toothpaste

#endif  // PAIRING_LABEL_H
