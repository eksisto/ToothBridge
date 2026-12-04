#ifndef V2_TRANSCRIPT_H
#define V2_TRANSCRIPT_H

#include <cstddef>
#include <cstdint>

// Transcript encoding for the v2 hybrid handshake.
//
// Layout (must match web/src/services/packetService/v2.ts and
// tools/ble_probe.py):
//
//   "toothpaste-v2 transcript" ||
//   u16le(len(authPub)) || authPub ||
//   salt0 ||
//   u32le(len(kemPub)) || kemPub ||
//   u32le(len(kemCt)) || kemCt
//
// Pure function so the encoding can be tested on the host. The caller hashes
// the returned bytes with SHA-256.
namespace toothpaste {

constexpr size_t kV2TranscriptMaxBytes = 2432;

// Returns the encoded length, or 0 on invalid lengths / insufficient capacity.
size_t v2TranscriptEncode(const uint8_t* authPub, size_t authLen,
                          const uint8_t* salt, size_t saltLen,
                          const uint8_t* kemPub, size_t kemPubLen,
                          const uint8_t* kemCt, size_t kemCtLen,
                          uint8_t* out, size_t outCapacity);

}  // namespace toothpaste

#endif  // V2_TRANSCRIPT_H
