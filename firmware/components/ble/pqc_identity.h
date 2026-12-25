#ifndef PQC_IDENTITY_H
#define PQC_IDENTITY_H

#include <cstddef>
#include <cstdint>

#include "pairing_label.h"

// Board ML-DSA-65 identity (docs/PQC.md "Suite 2").
//
// The keypair is generated once and kept in NVS; the package is rebuilt at
// boot and exposed through 13 read-only GATT chunks of 160 B each (not the
// 512 B attribute maximum: a 160 B chunk fits one read response at MTU 185).
// The HID pairing output is the SHA-256 commitment over that package, so the
// out-of-band comparison is independent of how many bytes the key occupies.
namespace toothpaste {

// Chunk size for the read-only identity characteristics. 160 B keeps a
// single ATT read response inside the common minimum MTUs (185/256) and
// matches the fragment size the web client uses for the suite-2 handshake.
constexpr size_t kIdentityChunkBytes = 160;
// ceil(kV3IdentityMaxPackageBytes / kIdentityChunkBytes)
constexpr uint8_t kIdentityChunkCount = 13;

// Load or generate the board identity. Call once before BLE advertising.
bool pqcIdentityInit();
bool pqcIdentityReady();

// Full package and its derived values. Valid after pqcIdentityInit().
const uint8_t* pqcIdentityPackage(size_t& outLen);
const char* pqcIdentityLabel();
const char* pqcIdentityCommitment();

// One chunk of the package for a read-only characteristic. Returns false for
// an out-of-range index. `outLen` is 0 past the end of the package.
bool pqcIdentityChunk(uint8_t index, const uint8_t*& outData, size_t& outLen);

// Sign with the board identity key. Keeps the secret key inside this module.
bool pqcIdentitySign(const uint8_t* msg, size_t msgLen,
                     uint8_t* sig, size_t* sigLen);

// SHA-256(package) truncated to 128 bits, lowercase hex, NUL-terminated.
// Works for any validated identity package (board or transmitter).
bool identityPackageLabel(const uint8_t* package, size_t len,
                          char out[kPairingLabelHexLen + 1]);

}  // namespace toothpaste

#endif  // PQC_IDENTITY_H
