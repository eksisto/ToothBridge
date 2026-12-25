#ifndef IDENTITY_PACKAGE_H
#define IDENTITY_PACKAGE_H

#include <cstddef>
#include <cstdint>

// Suite-2 identity package (docs/PQC.md "Suite 2").
//
// The package is the out-of-band-authenticated object: the board prints
// base64(SHA-256(package)) over HID, and the transmitter compares it with the
// bytes read from the read-only GATT chunks. The pairing label is
// SHA-256(package) truncated to 128 bits and rendered as 32 lowercase hex
// characters (same SlotManager format as the ECDH pairing label).
//
// Wire layout (little-endian):
//   0..3    magic "TPQ1"
//   4       version (1)
//   5       signature algorithm (1 = ML-DSA-65)
//   6       KEM algorithm (2 = ML-KEM-1024)
//   7       flags (0)
//   8..9    public key length (u16le)
//   10..11  reserved (0)
//   12..    public key bytes
namespace toothpaste {

constexpr uint8_t kV3IdentityMagic[4] = {'T', 'P', 'Q', '1'};
constexpr uint8_t kV3IdentityVersion = 1;
constexpr uint8_t kV3IdentitySigAlgMldsa65 = 1;
constexpr uint8_t kV3IdentityKemAlgMlkem1024 = 2;
constexpr size_t kV3IdentityHeaderBytes = 12;
constexpr size_t kV3IdentityMaxPackageBytes = 2048;

struct IdentityPackageView {
    const uint8_t* publicKey = nullptr;
    size_t publicKeyLen = 0;
    uint8_t sigAlg = 0;
    uint8_t kemAlg = 0;
};

// Encode a package around `publicKey`. Returns bytes written, or 0 when the
// key does not fit or `out` is too small.
size_t identityPackageEncode(const uint8_t* publicKey, size_t publicKeyLen,
                             uint8_t* out, size_t outCap);

// Validate magic/version/algorithms and return a view into `data`.
bool identityPackageParse(const uint8_t* data, size_t len,
                          IdentityPackageView& out);

}  // namespace toothpaste

#endif  // IDENTITY_PACKAGE_H
