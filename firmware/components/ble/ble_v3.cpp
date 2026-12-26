#include "ble_v3.h"

#include <cstring>

#include "ble.h"
#include "SecureSession.h"
#include "StateManager.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "host/ble_att.h"
#include "handshake_reassembly.h"
#include "identity_package.h"
#include "mbedtls/sha256.h"
#include "pb_encode.h"
#include "pqc.h"
#include "pqc_identity.h"
#include "pqc_worker.h"
#include "toothRng.h"
#include "secure_zero.h"
#include "v3_transcript.h"

namespace toothpaste {

namespace {

constexpr char TAG[] = "BLE_V3";

constexpr uint8_t kTypeKemPub = 1;
constexpr uint8_t kTypeKemCt = 2;
constexpr uint8_t kTypeClientIdentity = 3;
constexpr uint8_t kTypeBoardSig = 4;
constexpr uint8_t kTypeClientSig = 5;

constexpr size_t kKemPkLen = PQC_MLKEM1024_PUBLICKEYBYTES;
constexpr size_t kKemSkLen = PQC_MLKEM1024_SECRETKEYBYTES;
constexpr size_t kKemCtLen = PQC_MLKEM1024_CIPHERTEXTBYTES;
constexpr size_t kSsLen = PQC_MLKEM1024_SHAREDSECRETBYTES;
constexpr size_t kSigLen = PQC_MLDSA65_SIGNATUREBYTES;
constexpr size_t kIdPkLen = PQC_MLDSA65_PUBLICKEYBYTES;

constexpr size_t kMaxFragmentPayload = 430;
constexpr size_t kMinFragmentPayload = 50;
// Protobuf/IV/tag headroom reserved on top of the payload, same value the
// file-chunk path uses (mtu - 96).
constexpr size_t kFragmentOverhead = 96;

// The fragment-copy buffer in ble_taskexec.cpp is sized from this constant;
// keep it above every message the suite-2 flow can legitimately produce.
static_assert(kV3MaxMessageBytes >= kSigLen, "copy buffer must fit a signature");
static_assert(kV3MaxMessageBytes >= kV3IdentityHeaderBytes + kIdPkLen,
              "copy buffer must fit an identity package");
static_assert(kV3MaxMessageBytes >= kKemCtLen, "copy buffer must fit a KEM ciphertext");

// The signature-payload buffer must hold the largest transcript:
// label + salt + two length-prefixed identity packages + both length-prefixed
// KEM halves. Pinned to the field sizes instead of a magic 8 KiB, so changing
// any of them fails the build rather than truncating a signature.
constexpr size_t kIdentityPackageBytes = kV3IdentityHeaderBytes + kIdPkLen;
constexpr size_t kMaxTranscriptBytes =
    sizeof(kV3TranscriptLabel) - 1 + kV3SaltBytes +
    2 + kIdentityPackageBytes + 2 + kIdentityPackageBytes +
    4 + kKemPkLen + 4 + kKemCtLen;
static_assert(kV3TranscriptMaxBytes >= kMaxTranscriptBytes,
              "signature buffer must fit the largest transcript");

V3State s_state = V3State::kIdle;
bool s_pairing = false;
char s_authLabel[kPairingLabelHexLen + 1];
// Connection epoch captured by v3Begin(); completeHandshake() only installs
// K_sess while it is still current, so a disconnect during ML-DSA verify
// cannot leave a key from the old connection in the session.
uint32_t s_connectionGeneration = 0;
uint8_t s_salt[kV3SaltBytes];
uint8_t s_clientPackage[kV3IdentityMaxPackageBytes];
size_t s_clientPackageLen = 0;
uint8_t s_kemPk[kKemPkLen];
uint8_t s_kemSk[kKemSkLen];
uint8_t s_kemCt[kKemCtLen];
uint8_t s_ss[kSsLen];
uint8_t s_transcript[32];
uint32_t s_startedMs = 0;

// A suite-2 handshake gets 15 s for all five messages. Each individual
// fragment message already has the 5 s reassembly timeout; this is the
// overall stall guard between messages.
constexpr uint32_t kHandshakeTimeoutMs = 15000;

// 7168 B is the largest signature payload (two ~1.9 KiB identity packages +
// both KEM halves, 7132 B in total). Kept static so the packet task's stack is
// not consumed by temporary buffers.
uint8_t s_sigData[kV3TranscriptMaxBytes];

bool failV3(SecureSession* session)
{
    (void)session;
    secureZero(s_kemSk, sizeof(s_kemSk));
    secureZero(s_ss, sizeof(s_ss));
    s_state = V3State::kFailed;
    return false;
}

// Board -> client: one plaintext HandshakePacket fragment per notification.
bool sendBoardMessage(SecureSession* session, uint8_t type, const uint8_t* payload,
                      size_t len)
{
    if (session == nullptr || (payload == nullptr && len != 0)) return false;

    const uint16_t mtu = bleLinkConnected ? ble_att_mtu(bleConnId) : 0;
    const size_t fragmentSize = handshakeFragmentPayloadForMtu(mtu);
    if (fragmentSize < kMinFragmentPayload) {
        BLE_LOGE(TAG, "ATT MTU %u too small for suite-2 fragments (need >= %u)",
                 static_cast<unsigned>(mtu),
                 static_cast<unsigned>(kFragmentOverhead + kMinFragmentPayload));
        v3ReportMtuTooSmall();
        return false;
    }
    const uint32_t fragCount = handshakeFragmentCount(len, fragmentSize);
    if (fragCount > kMaxHandshakeFragments) {
        BLE_LOGE(TAG, "Message needs %lu fragments at %u B (MTU %u, max %u)",
                 static_cast<unsigned long>(fragCount),
                 static_cast<unsigned>(fragmentSize),
                 static_cast<unsigned>(mtu),
                 static_cast<unsigned>(kMaxHandshakeFragments));
        // The peer is waiting for this message and will not get it. Tell it
        // why instead of letting the 20 s handshake timeout report a generic
        // failure (the MTU is a host-side setting the user can act on).
        v3ReportMtuTooSmall();
        return false;
    }

    for (uint32_t i = 0; i < fragCount; i++) {
        if (!session->isConnectionGenerationCurrent(s_connectionGeneration)) {
            BLE_LOGW(TAG, "Suite-2 handshake interrupted by disconnect, dropped");
            return false;
        }
        const size_t offset = static_cast<size_t>(i) * fragmentSize;
        size_t chunkLen = (len > offset) ? len - offset : 0;
        if (chunkLen > fragmentSize) chunkLen = fragmentSize;
        if (chunkLen > kMaxFragmentPayload) {
            BLE_LOGE(TAG, "Fragment payload %u exceeds protocol cap",
                     static_cast<unsigned>(chunkLen));
            return false;
        }

        toothpaste_HandshakePacket fragment = toothpaste_HandshakePacket_init_default;
        fragment.type = type;
        fragment.fragIndex = i;
        fragment.fragCount = fragCount;
        if (chunkLen > 0) memcpy(fragment.data.bytes, payload + offset, chunkLen);
        fragment.data.size = static_cast<pb_size_t>(chunkLen);

        // 430 B data + ~10 B protobuf header fits ResponsePacket.handshakeData
        // (480 B) with no encryption envelope.
        uint8_t encoded[480];
        pb_ostream_t stream = pb_ostream_from_buffer(encoded, sizeof(encoded));
        if (!pb_encode(&stream, toothpaste_HandshakePacket_fields, &fragment)) {
            BLE_LOGE(TAG, "Handshake encode failed: %s", PB_GET_ERROR(&stream));
            return false;
        }
        if (!notifyHandshakePlain(encoded, stream.bytes_written)) {
            // The peer never received this fragment: it cannot reply, so
            // waiting for the next handshake message would only burn the 15 s
            // timeout. Failing here makes the cause visible in the log.
            BLE_LOGE(TAG, "Fragment %lu/%lu (type %u) not delivered",
                     static_cast<unsigned long>(i + 1),
                     static_cast<unsigned long>(fragCount),
                     static_cast<unsigned>(type));
            return false;
        }
        // Queue-full retries live in sendResponse() (bounded, no fixed delay).
    }
    return true;
}

bool verifyClientIdentity(SecureSession* session, const uint8_t* data, size_t len)
{
    IdentityPackageView view;
    if (!identityPackageParse(data, len, view)) {
        BLE_LOGE(TAG, "CLIENT_IDENTITY package malformed");
        return false;
    }
    if (view.publicKeyLen != kIdPkLen) {
        BLE_LOGE(TAG, "CLIENT_IDENTITY key length %u != %u",
                 static_cast<unsigned>(view.publicKeyLen),
                 static_cast<unsigned>(kIdPkLen));
        return false;
    }

    char label[kPairingLabelHexLen + 1];
    if (!identityPackageLabel(data, len, label)) {
        BLE_LOGE(TAG, "CLIENT_IDENTITY label derivation failed");
        return false;
    }
    if (strncmp(label, s_authLabel, kPairingLabelHexLen) != 0) {
        BLE_LOGE(TAG, "CLIENT_IDENTITY label does not match AUTH");
        return false;
    }
    if (!s_pairing && !session->isLabelEnrolled(label)) {
        BLE_LOGE(TAG, "CLIENT_IDENTITY label is not enrolled");
        return false;
    }

    if (len > sizeof(s_clientPackage)) return false;
    memcpy(s_clientPackage, data, len);
    s_clientPackageLen = len;
    return true;
}

bool sendKemPubAndSignature(SecureSession* session)
{
    int64_t t0 = esp_timer_get_time();
    if (pqc_kem1024_keypair(s_kemPk, s_kemSk) != 0) {
        BLE_LOGE(TAG, "ML-KEM-1024 key generation failed");
        return false;
    }
    if (!session->isConnectionGenerationCurrent(s_connectionGeneration)) {
        BLE_LOGW(TAG, "Suite-2 handshake interrupted by disconnect, dropped");
        return false;
    }
    const int64_t keygenUs = esp_timer_get_time() - t0;

    size_t boardPackageLen = 0;
    const uint8_t* boardPackage = pqcIdentityPackage(boardPackageLen);
    if (boardPackage == nullptr || boardPackageLen == 0) {
        BLE_LOGE(TAG, "Board identity package unavailable");
        return false;
    }

    t0 = esp_timer_get_time();
    if (!sendBoardMessage(session, kTypeKemPub, s_kemPk, sizeof(s_kemPk))) {
        return false;
    }

    // BOARD_SIG binds the client identity, the board identity, the fresh salt
    // and the ephemeral KEM public key. Without it an active attacker could
    // substitute its own KEM_PUB and strip the PQC properties.
    const size_t dataLen = v3EncodeBoardSigData(
        s_clientPackage, s_clientPackageLen,
        boardPackage, boardPackageLen,
        s_salt, sizeof(s_salt),
        s_kemPk, sizeof(s_kemPk),
        s_sigData, sizeof(s_sigData));
    if (dataLen == 0) {
        BLE_LOGE(TAG, "BOARD_SIG payload encoding failed");
        return false;
    }
    uint8_t sig[kSigLen];
    size_t sigLen = 0;
    if (!pqcIdentitySign(s_sigData, dataLen, sig, &sigLen) || sigLen != kSigLen) {
        BLE_LOGE(TAG, "BOARD_SIG signing failed");
        return false;
    }
    if (!session->isConnectionGenerationCurrent(s_connectionGeneration)) {
        BLE_LOGW(TAG, "Suite-2 handshake interrupted by disconnect, dropped");
        secureZero(sig, sizeof(sig));
        return false;
    }
    const bool sent = sendBoardMessage(session, kTypeBoardSig, sig, sigLen);
    secureZero(sig, sizeof(sig));
    if (!sent) return false;

    BLE_LOGI(TAG,
             "Suite-2 offer: keygen=%lldus send=%lldus (MTU fragments), waiting KEM_CT",
             keygenUs, esp_timer_get_time() - t0);
    return true;
}

bool completeHandshake(SecureSession* session, const uint8_t* sig, size_t sigLen)
{
    size_t boardPackageLen = 0;
    const uint8_t* boardPackage = pqcIdentityPackage(boardPackageLen);
    if (boardPackage == nullptr || boardPackageLen == 0) return false;

    const size_t dataLen = v3EncodeClientSigData(
        s_clientPackage, s_clientPackageLen,
        boardPackage, boardPackageLen,
        s_salt, sizeof(s_salt),
        s_kemPk, sizeof(s_kemPk),
        s_kemCt, sizeof(s_kemCt),
        s_sigData, sizeof(s_sigData));
    if (dataLen == 0) {
        BLE_LOGE(TAG, "CLIENT_SIG payload encoding failed");
        return false;
    }

    IdentityPackageView view;
    if (!identityPackageParse(s_clientPackage, s_clientPackageLen, view)) {
        return false;
    }

    int64_t t0 = esp_timer_get_time();
    if (pqcWorkerMldsaVerify(sig, sigLen, s_sigData, dataLen, view.publicKey) != 0) {
        BLE_LOGE(TAG, "CLIENT_SIG verification failed");
        return false;
    }
    const int64_t verifyUs = esp_timer_get_time() - t0;

    if (!session->isConnectionGenerationCurrent(s_connectionGeneration)) {
        BLE_LOGW(TAG, "Suite-2 handshake finished after disconnect, dropped");
        return false;
    }

    // Transcript hash binds both identities, both KEM halves and the salt.
    const size_t transcriptLen = v3EncodeTranscript(
        s_clientPackage, s_clientPackageLen,
        boardPackage, boardPackageLen,
        s_salt, sizeof(s_salt),
        s_kemPk, sizeof(s_kemPk),
        s_kemCt, sizeof(s_kemCt),
        s_sigData, sizeof(s_sigData));
    if (transcriptLen == 0) {
        BLE_LOGE(TAG, "Transcript encoding failed");
        return false;
    }

    uint8_t transcriptHash[32];
    if (mbedtls_sha256(s_sigData, transcriptLen, transcriptHash, 0) != 0) {
        return false;
    }

    uint8_t salt[64];
    memcpy(salt, s_salt, sizeof(s_salt));
    memcpy(salt + sizeof(s_salt), transcriptHash, sizeof(transcriptHash));

    uint8_t kSess[SecureSession::ENC_KEYSIZE];
    if (session->hkdfSha256(salt, sizeof(salt), s_ss, sizeof(s_ss),
                            kV3AeadInfo, kSess, sizeof(kSess)) != 0) {
        BLE_LOGE(TAG, "Suite-2 session key derivation failed");
        secureZero(salt, sizeof(salt));
        return false;
    }
    secureZero(salt, sizeof(salt));

    if (s_pairing) {
        // Enrollment happens only after the transmitter proved possession of
        // its ML-DSA key. A stripped or interrupted handshake leaves nothing.
        if (session->enrollPeerLabelForConnection(s_connectionGeneration, s_authLabel) != 0) {
            BLE_LOGE(TAG, "Suite-2 enrollment failed");
            secureZero(kSess, sizeof(kSess));
            return false;
        }
    } else if (!session->isLabelEnrolled(s_authLabel)) {
        BLE_LOGE(TAG, "Suite-2 label vanished during the handshake");
        secureZero(kSess, sizeof(kSess));
        return false;
    }

    if (!session->isConnectionGenerationCurrent(s_connectionGeneration)) {
        BLE_LOGW(TAG, "Suite-2 handshake finished after disconnect, dropped");
        if (s_pairing) session->removeEnrolledLabel(s_authLabel);
        secureZero(kSess, sizeof(kSess));
        return false;
    }
    if (session->setSessionKeyForConnection(s_connectionGeneration, kSess) != 0) {
        BLE_LOGE(TAG, "Suite-2 setSessionKey failed");
        if (s_pairing) session->removeEnrolledLabel(s_authLabel);
        secureZero(kSess, sizeof(kSess));
        return false;
    }
    secureZero(kSess, sizeof(kSess));
    if (!session->isConnectionGenerationCurrent(s_connectionGeneration)) {
        BLE_LOGW(TAG, "Suite-2 handshake finished after disconnect, dropped");
        session->clearSessionKey();
        if (s_pairing) session->removeEnrolledLabel(s_authLabel);
        return false;
    }
    if (!s_pairing) {
        // CLIENT_SIG verified: this peer is authenticated. Bump its LRU entry
        // now; pre-auth lookups left the NVS table untouched.
        session->touchEnrolledLabel(s_authLabel);
    }
    memcpy(s_transcript, transcriptHash, sizeof(s_transcript));

    secureZero(s_kemSk, sizeof(s_kemSk));
    secureZero(s_ss, sizeof(s_ss));
    s_state = V3State::kActive;

    BLE_LOGI(TAG,
             "Suite-2 active: verify=%lldus total=%lldus, K_sess installed",
             verifyUs, esp_timer_get_time() - t0);
    return true;
}

}  // namespace

// Report a link that cannot carry a suite-2 message at all. Without this the
// board sends nothing and the transmitter waits for a message that was never
// sent, then reports a generic handshake timeout.
void v3ReportMtuTooSmall()
{
    reportMtuTooSmall(bleLinkConnected ? ble_att_mtu(bleConnId) : 0);
}

bool v3FragmentsFitLink(size_t messageBytes)
{
    const uint16_t mtu = bleLinkConnected ? ble_att_mtu(bleConnId) : 0;
    const size_t fragmentSize = handshakeFragmentPayloadForMtu(mtu);
    if (fragmentSize < kMinFragmentPayload) return false;
    return handshakeFragmentCount(messageBytes, fragmentSize) <= kMaxHandshakeFragments;
}

void enterPqcPairingMode(SecureSession* session)
{
    if (session == nullptr) return;
    if (!pqcIdentityReady()) {
        BLE_LOGE(TAG, "PQC identity unavailable; cannot start suite-2 pairing");
        return;
    }
    session->enterPairingMode(pqcIdentityCommitment());
}

bool v3Supported()
{
    // Suite 2 needs the board identity package; everything else is ephemeral.
    return pqcIdentityReady();
}

V3State v3State() { return s_state; }
bool v3Active() { return s_state == V3State::kActive; }
bool v3ActiveCurrent(SecureSession* session)
{
    return s_state == V3State::kActive && session != nullptr &&
           session->isConnectionGenerationCurrent(s_connectionGeneration);
}
bool v3HandshakeActive()
{
    return s_state == V3State::kWaitIdentity ||
           s_state == V3State::kWaitKemCt ||
           s_state == V3State::kWaitClientSig;
}
bool v3BlocksData()
{
    return v3HandshakeActive() || s_state == V3State::kFailed;
}

void v3Reset()
{
    secureZero(s_kemSk, sizeof(s_kemSk));
    secureZero(s_ss, sizeof(s_ss));
    secureZero(s_salt, sizeof(s_salt));
    secureZero(s_transcript, sizeof(s_transcript));
    secureZero(s_clientPackage, sizeof(s_clientPackage));
    secureZero(s_kemCt, sizeof(s_kemCt));
    secureZero(s_kemPk, sizeof(s_kemPk));
    s_clientPackageLen = 0;
    s_pairing = false;
    s_authLabel[0] = '\0';
    s_startedMs = 0;
    s_connectionGeneration = 0;
    s_state = V3State::kIdle;
}

bool v3Begin(SecureSession* session, const char* authLabel, bool pairing)
{
    if (!v3Supported() || session == nullptr || authLabel == nullptr) return false;
    if (strlen(authLabel) != kPairingLabelHexLen) {
        BLE_LOGE(TAG, "Suite-2 AUTH label must be 32 hex characters");
        return false;
    }

    v3Reset();
    s_connectionGeneration = session->connectionGeneration();
    strncpy(s_authLabel, authLabel, sizeof(s_authLabel) - 1);
    s_authLabel[sizeof(s_authLabel) - 1] = '\0';
    s_pairing = pairing;

    const tooth_rng_status_t rng = toothRngFill(s_salt, sizeof(s_salt));
    if (rng != TOOTH_RNG_OK) {
        BLE_LOGE(TAG, "Suite-2 CHALLENGE salt generation failed: %s",
                 toothRngStatusName(rng));
        return false;
    }
    memcpy(session->sessionSalt, s_salt, sizeof(s_salt));

    if (!session->isConnectionGenerationCurrent(s_connectionGeneration)) {
        BLE_LOGW(TAG, "Suite-2 begin after disconnect, dropped");
        return false;
    }
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_CHALLENGE,
                         s_salt, sizeof(s_salt));
    s_startedMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    s_state = V3State::kWaitIdentity;
    BLE_LOGI(TAG, "Suite-2 begin: pairing=%d label=%s", pairing ? 1 : 0, s_authLabel);
    return true;
}

bool v3HandleMessage(SecureSession* session, uint8_t type,
                     const uint8_t* data, size_t len)
{
    if (session == nullptr || (data == nullptr && len != 0)) return false;

    switch (s_state) {
    case V3State::kWaitIdentity:
        if (type != kTypeClientIdentity) {
            BLE_LOGW(TAG, "Expected CLIENT_IDENTITY, got type=%u", type);
            return failV3(session);
        }
        if (!verifyClientIdentity(session, data, len)) return failV3(session);
        if (!sendKemPubAndSignature(session)) return failV3(session);
        s_state = V3State::kWaitKemCt;
        return true;

    case V3State::kWaitKemCt:
        if (type != kTypeKemCt || len != kKemCtLen) {
            BLE_LOGW(TAG, "Expected KEM_CT (%u B), got type=%u len=%u",
                     static_cast<unsigned>(kKemCtLen), type,
                     static_cast<unsigned>(len));
            return failV3(session);
        }
        if (pqc_kem1024_decaps(s_ss, data, s_kemSk) != 0) {
            BLE_LOGE(TAG, "ML-KEM-1024 decapsulation failed");
            return failV3(session);
        }
        memcpy(s_kemCt, data, sizeof(s_kemCt));
        s_state = V3State::kWaitClientSig;
        BLE_LOGI(TAG, "KEM_CT accepted, waiting CLIENT_SIG");
        return true;

    case V3State::kWaitClientSig:
        if (type != kTypeClientSig || len != kSigLen) {
            BLE_LOGW(TAG, "Expected CLIENT_SIG (%u B), got type=%u len=%u",
                     static_cast<unsigned>(kSigLen), type,
                     static_cast<unsigned>(len));
            return failV3(session);
        }
        if (!completeHandshake(session, data, len)) return failV3(session);
        return true;

    case V3State::kIdle:
    case V3State::kActive:
    case V3State::kFailed:
    default:
        BLE_LOGW(TAG, "Suite-2 message type=%u ignored in state %u", type,
                 static_cast<unsigned>(s_state));
        return false;
    }
}

bool v3VerifyTranscript(const uint8_t* hash, size_t len)
{
    return s_state == V3State::kActive && hash != nullptr && len == 32 &&
           secureEqual(hash, s_transcript, 32);
}

bool v3Poll(uint32_t nowMs)
{
    if (!v3HandshakeActive()) return false;
    if (nowMs - s_startedMs <= kHandshakeTimeoutMs) return false;

    BLE_LOGW(TAG, "Suite-2 handshake timeout (%u ms), aborting",
             static_cast<unsigned>(kHandshakeTimeoutMs));
    failV3(nullptr);
    return true;
}

}  // namespace toothpaste
