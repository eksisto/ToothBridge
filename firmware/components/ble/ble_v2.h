#ifndef BLE_V2_H
#define BLE_V2_H

#include <cstddef>
#include <cstdint>

#include "toothpacket.pb.h"

class SecureSession;

// v2 hybrid key exchange state (docs/PQC.md "旧套件（兼容窗口）").
//
// Flow, after AUTH (cryptoSuite=1) and CHALLENGE:
//   board  -> KEM_PUB (HandshakePacket type 1, fragmented, K0-encrypted)
//   client -> KEM_CT  (HandshakePacket type 2, fragmented, K0-encrypted)
//   board decapsulates, derives K_sess, installs it, waits for VERIFY.
//
// The state machine is connection-scoped: v2Reset() on connect/disconnect and
// before every AUTH. In ATECC builds v2 is disabled because ss_static never
// reaches RAM (see docs/PQC.md "硬件与平台约束").
namespace toothpaste {

enum class V2State : uint8_t {
    kIdle,     // v1 session
    kOffered,  // KEM_PUB sent, waiting for KEM_CT
    kActive,   // K_sess installed; DATA_PACKET must use cryptoSuite=1
    kFailed,   // v2 requested but could not complete; v1 data is refused
};

bool v2Supported();
V2State v2State();
bool v2Active();
bool v2Offered();
// True while the connection declared v2 but has not finished it; data packets
// must be refused in this window (downgrade protection).
bool v2BlocksData();

void v2Reset();

// Called after a successful AUTH+CHALLENGE when AUTH.cryptoSuite requested v2.
// Generates the ephemeral ML-KEM keypair, derives K0, and notifies the
// KEM_PUB fragments. Returns false and moves to kFailed on error.
bool v2Offer(SecureSession* session);

// Decrypt one HANDSHAKE_PACKET fragment with K0. Only valid in kOffered.
// `plaintext_capacity` must cover encryptedData.size; the callee has no way to
// know how large the caller's buffer is, so the caller passes it explicitly.
bool v2DecryptFragment(SecureSession* session, toothpaste_DataPacket* packet,
                       uint8_t* plaintext_out, size_t plaintext_capacity);

// Handle a complete decrypted HandshakePacket. Only KEM_CT is accepted.
bool v2HandleMessage(SecureSession* session, uint8_t type,
                     const uint8_t* data, size_t len);

// Release an offer that never received KEM_CT within the deadline (15 s).
// Returns true when the state was moved to kFailed.
bool v2Poll(SecureSession* session, uint32_t nowMs);

// True when the v2 VERIFY packet carried the transcript hash we expect.
bool v2VerifyTranscript(const uint8_t* hash, size_t len);

}  // namespace toothpaste

#endif  // BLE_V2_H
