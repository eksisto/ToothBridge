#ifndef V3_TRANSCRIPT_H
#define V3_TRANSCRIPT_H

#include <cstddef>
#include <cstdint>

// Transcript and signature-payload encoding for the suite-2 pure-PQC
// handshake (docs/PQC.md "Suite 2").
//
// All integers are little-endian. The same layout is implemented in
// web/src/services/packetService/v3.ts, tools/ble_probe.py and
// docs/PROTOCOL.md. Keep the four in sync.
//
//   id_t        client identity package (TPQ1 header + ML-DSA-65 public key)
//   id_b        board identity package (same format)
//   salt0       32-byte CHALLENGE salt
//   kem_pub     board ephemeral ML-KEM-1024 public key (1568 B)
//   kem_ct      client ML-KEM-1024 ciphertext (1568 B)
//
//   board_sig_data  = "toothpaste-v3 board" || salt0 ||
//                     u16le(len(id_t)) || id_t ||
//                     u16le(len(id_b)) || id_b ||
//                     u32le(len(kem_pub)) || kem_pub
//
//   client_sig_data = "toothpaste-v3 client" || salt0 ||
//                     u16le(len(id_t)) || id_t ||
//                     u16le(len(id_b)) || id_b ||
//                     u32le(len(kem_pub)) || kem_pub ||
//                     u32le(len(kem_ct)) || kem_ct
//
//   transcript      = "toothpaste-v3 transcript" || salt0 ||
//                     u16le(len(id_t)) || id_t ||
//                     u16le(len(id_b)) || id_b ||
//                     u32le(len(kem_pub)) || kem_pub ||
//                     u32le(len(kem_ct)) || kem_ct
//
//   K_sess = HKDF-SHA256(salt = salt0 || SHA-256(transcript),
//                        ikm  = ss_kem,
//                        info = "toothpaste-v3 aead",
//                        len  = 32)
namespace toothpaste {

constexpr char kV3BoardSigLabel[] = "toothpaste-v3 board";
constexpr char kV3ClientSigLabel[] = "toothpaste-v3 client";
constexpr char kV3TranscriptLabel[] = "toothpaste-v3 transcript";
constexpr char kV3AeadInfo[] = "toothpaste-v3 aead";

constexpr size_t kV3SaltBytes = 32;

// Largest encoded payload the three functions below can produce: the transcript
// with two full identity packages and both KEM halves.
//
//   24 label + 32 salt + 2 + 1964 id_t + 2 + 1964 id_b
//     + 4 + 1568 kem_pub + 4 + 1568 kem_ct = 7132
//
// client_sig_data is 4 bytes shorter (7108) and board_sig_data much shorter
// (5555). 7168 leaves 36 B headroom; the static_assert in ble_v3.cpp pins the
// buffer to these constants, so growing a field fails the build instead of
// silently truncating a signature payload.
constexpr size_t kV3TranscriptMaxBytes = 7168;

// Each encoder returns the number of bytes written, or 0 when an input is
// invalid (null, oversized) or `out` is too small.
size_t v3EncodeBoardSigData(const uint8_t* idT, size_t idTLen,
                            const uint8_t* idB, size_t idBLen,
                            const uint8_t* salt, size_t saltLen,
                            const uint8_t* kemPub, size_t kemPubLen,
                            uint8_t* out, size_t outCap);

size_t v3EncodeClientSigData(const uint8_t* idT, size_t idTLen,
                             const uint8_t* idB, size_t idBLen,
                             const uint8_t* salt, size_t saltLen,
                             const uint8_t* kemPub, size_t kemPubLen,
                             const uint8_t* kemCt, size_t kemCtLen,
                             uint8_t* out, size_t outCap);

size_t v3EncodeTranscript(const uint8_t* idT, size_t idTLen,
                          const uint8_t* idB, size_t idBLen,
                          const uint8_t* salt, size_t saltLen,
                          const uint8_t* kemPub, size_t kemPubLen,
                          const uint8_t* kemCt, size_t kemCtLen,
                          uint8_t* out, size_t outCap);

}  // namespace toothpaste

#endif  // V3_TRANSCRIPT_H
