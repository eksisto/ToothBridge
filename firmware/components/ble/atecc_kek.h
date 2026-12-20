#ifndef ATECC_KEK_H
#define ATECC_KEK_H

#include <cstddef>
#include <cstdint>

// ATECC608B data-slot KEK for the suite-2 identity wrap.
//
// Only compiled into ATECC builds that enable TOOTHPASTE_ATECC_IDENTITY_WRAP.
// Provisioning writes a random KEK into a readable data slot (slots 8-15)
// while the data zone is still unlocked, then locks the data zone and the KEK
// slot individually. This module only reads that provisioned KEK at runtime:
// it requires both zones locked, a usable lockable slot configuration, and a
// non-empty slot. An unlocked KEK slot is reported as a warning (the KEK is
// still read). It never generates or overwrites a KEK.
namespace toothpaste {

constexpr size_t kAteccSerialBytes = 9;
constexpr size_t kAteccKekBytes = 32;

struct AteccKek {
    uint8_t key[kAteccKekBytes] = {};
    uint8_t serial[kAteccSerialBytes] = {};
};

enum class AteccKekStatus : uint8_t {
    kOk,
    kNoSlot,          // slot not usable for this build or empty
    kConfigUnlocked,  // configuration zone is not locked; RNG is the test pattern
    kDataUnlocked,    // data zone is not locked; slot contents cannot be read
    kIoError,         // ATECC not initialized or an atcab call failed
};

// Load the provisioned KEK and chip serial number. On failure `out` is zeroed.
AteccKekStatus ateccKekLoad(AteccKek& out);

const char* ateccKekStatusName(AteccKekStatus status);

}  // namespace toothpaste

#endif  // ATECC_KEK_H
