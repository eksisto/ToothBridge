#ifndef BLE_V3_H
#define BLE_V3_H

#include <cstddef>
#include <cstdint>

class SecureSession;

// Suite 2: pure-PQC identity and key exchange (docs/PQC.md "Suite 2").
//
// Flow after AUTH (cryptoSuite=2, payload = 32-hex identity label):
//
//   board  -> CHALLENGE(salt0), caps
//   client -> CLIENT_IDENTITY   (type 3, plaintext, ML-DSA-65 package)
//   board  -> KEM_PUB           (type 1, plaintext, ML-KEM-1024 pk)
//   board  -> BOARD_SIG         (type 4, ML-DSA-65 signature)
//   client -> KEM_CT            (type 2, plaintext, ML-KEM-1024 ciphertext)
//   client -> CLIENT_SIG        (type 5, ML-DSA-65 signature)
//   board installs K_sess, enrolls a new pairing, then expects VERIFY
//   (cryptoSuite=2) and answers PONG.
//
// Handshake messages are not encrypted before K_sess exists; every one is
// covered by salt0 plus a signature, so an active attacker cannot substitute
// an ephemeral key. After the handshake, DATA_PACKET uses cryptoSuite=2.
//
// The board identity package is read over the read-only identity GATT chunks;
// the client compares it with the commitment typed over HID.
namespace toothpaste {

enum class V3State : uint8_t {
    kIdle,           // no suite-2 handshake on this connection
    kWaitIdentity,   // CHALLENGE sent, waiting for CLIENT_IDENTITY
    kWaitKemCt,      // KEM_PUB + BOARD_SIG sent, waiting for KEM_CT
    kWaitClientSig,  // KEM_CT accepted, waiting for CLIENT_SIG
    kActive,         // K_sess installed; DATA_PACKET must use suite 2
    kFailed,         // suite-2 handshake failed; data is refused
};

// Largest suite-2 handshake message carried over the fragment transport.
// BOARD_SIG / CLIENT_SIG are ML-DSA-65 signatures (3309 B); the identity
// package is 12 + 1952 B and the KEM halves are 1568 B each. 3328 leaves
// 19 B headroom and replaces the 8192 B transport maximum, which suite 2
// never needs.
constexpr size_t kV3MaxMessageBytes = 3328;

bool v3Supported();
V3State v3State();
bool v3Active();
// True when the active suite-2 session belongs to the current connection epoch.
bool v3ActiveCurrent(SecureSession* session);
// True while fragments for a suite-2 handshake are expected. The transport
// carries these messages as plaintext HandshakePackets.
bool v3HandshakeActive();
// True while the connection declared suite 2 but has not completed it.
bool v3BlocksData();

void v3Reset();

// Start the handshake after AUTH has supplied the transmitter's label.
// Sends CHALLENGE with a fresh 32-byte salt and moves to kWaitIdentity.
bool v3Begin(SecureSession* session, const char* authLabel, bool pairing);

// Handle one complete decrypted/plaintext HandshakePacket.
bool v3HandleMessage(SecureSession* session, uint8_t type,
                     const uint8_t* data, size_t len);

// True when a VERIFY packet carried the transcript hash we expect.
bool v3VerifyTranscript(const uint8_t* hash, size_t len);

// True when a message of this size fits the link's fragment budget (32
// fragments at the negotiated MTU). AUTH uses it to refuse early instead of
// letting the client time out waiting for KEM_PUB.
bool v3FragmentsFitLink(size_t messageBytes);

// Send HANDSHAKE_MTU_TOO_SMALL (detail: u16le ATT MTU, u8 max fragments) and
// move to DROP. Called when a board message cannot be fragmented to fit.
void v3ReportMtuTooSmall();

// Release a suite-2 handshake that has not completed within the deadline.
// Returns true when the state was moved to kFailed.
bool v3Poll(uint32_t nowMs);

}  // namespace toothpaste

#endif  // BLE_V3_H
