#ifndef BLE_H
#define BLE_H
#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLE2902.h>

#include "esp_log.h"
#include "espHID.h"
#include "SecureSession.h"
#include "toothpacket.pb.h"

#define FIRMWARE_VERSION            "0.18.0"
#define BLE_DEVICE_DEFAULT_NAME     "ToothBridge"
#define SERVICE_UUID                "19b10000-e8f2-537e-4f6c-d104768a1214"
#define TX_TO_TOOTHPASTE_CHARACTERISTIC "6856e119-2c7b-455a-bf42-cf7ddd2c5907"
#define RESPONSE_CHARACTERISTIC     "6856e119-2c7b-455a-bf42-cf7ddd2c5908"
#define MAC_CHARACTERISTIC_UUID     "19b10002-e8f2-537e-4f6c-d104768a1214"
// Suite-2 identity package, split into 160-byte read-only chunks so one ATT
// read response fits the common minimum MTUs (185/256). The 44-char HID
// output is the SHA-256 commitment over the concatenation of these chunks.
#define IDENTITY_CHUNK0_UUID        "19b10003-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK1_UUID        "19b10004-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK2_UUID        "19b10005-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK3_UUID        "19b10006-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK4_UUID        "19b10007-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK5_UUID        "19b10008-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK6_UUID        "19b10009-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK7_UUID        "19b1000a-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK8_UUID        "19b1000b-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK9_UUID        "19b1000c-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK10_UUID       "19b1000d-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK11_UUID       "19b1000e-e8f2-537e-4f6c-d104768a1214"
#define IDENTITY_CHUNK12_UUID       "19b1000f-e8f2-537e-4f6c-d104768a1214"

// ResponsePacket.caps bits. Bit assignments are specified in
// docs/PROTOCOL.md, "Capability bitfield"; keep this in sync with the TS
// packetService/handshake.ts constants.
#define TOOTHPASTE_CAP_HANDSHAKE_FRAGMENT   (1u << 0)   // HANDSHAKE_PACKET transport
#define TOOTHPASTE_CAP_HANDSHAKE_V2         (1u << 1)   // hybrid ML-KEM-768 handshake
#define TOOTHPASTE_CAP_PAIRING_LABEL_SHA256 (1u << 2)   // 128-bit SHA-256 pairing labels
#define TOOTHPASTE_CAP_PQC_IDENTITY         (1u << 3)   // suite 2 (ML-DSA-65 identity)
#define TOOTHPASTE_CAP_SUITE_HYBRID_MLKEM768 (1u << 8)  // suite 1 support
#define TOOTHPASTE_CAP_SUITE_PQC_MLKEM1024   (1u << 9)  // suite 2 support
// v2 needs the static ECDH secret in RAM, which only software-crypto builds
// have; ATECC builds keep it in TempKey and advertise the transport bit only.
// Suite 2 is pure PQC (ML-KEM-1024 + ML-DSA-65) and works on both builds: the
// board identity lives in NVS and the session key is installed in RAM.
#ifdef USE_SOFTWARE_CRYPTO
#define TOOTHPASTE_CAPS (TOOTHPASTE_CAP_HANDSHAKE_FRAGMENT | \
                         TOOTHPASTE_CAP_HANDSHAKE_V2 | \
                         TOOTHPASTE_CAP_PAIRING_LABEL_SHA256 | \
                         TOOTHPASTE_CAP_PQC_IDENTITY | \
                         TOOTHPASTE_CAP_SUITE_HYBRID_MLKEM768 | \
                         TOOTHPASTE_CAP_SUITE_PQC_MLKEM1024)
#else
#define TOOTHPASTE_CAPS (TOOTHPASTE_CAP_HANDSHAKE_FRAGMENT | \
                         TOOTHPASTE_CAP_PAIRING_LABEL_SHA256 | \
                         TOOTHPASTE_CAP_PQC_IDENTITY | \
                         TOOTHPASTE_CAP_SUITE_PQC_MLKEM1024)
#endif

// Runtime capability bitfield: same as TOOTHPASTE_CAPS but drops PQC_IDENTITY
// and the suite-2 support bit when the board identity failed to load (corrupt,
// wrapped by another firmware variant, or keygen failure). A compile-time
// macro cannot express that runtime state.
uint32_t deviceCaps();

// Max serialized DataPacket at ATT MTU 517: ~503 bytes. Keep headroom.
#define BLE_MAX_RAW_PACKET 600

// Base64 of the transmitter's 65-byte uncompressed P-256 key is 88 chars.
// The pairing label must hash the whole string, not a truncated copy.
#define BLE_CLIENT_PUBKEY_B64_SIZE 96

struct RawPacket {
    uint8_t  data[BLE_MAX_RAW_PACKET];
    uint16_t len;
};

// Shared globals — defined in ble.cpp, used across ble_auth.cpp and ble_dispatch.cpp
extern BLECharacteristic* responseCharacteristic;
extern QueueHandle_t      packetQueue;
extern char               clientPubKey[BLE_CLIENT_PUBKEY_B64_SIZE];
extern size_t             clientPubKeyLen;
extern bool               decryptFailedNotified; // DECRYPT_FAILED notify throttle: one per connection
extern bool               unsupportedSuiteNotified; // UNSUPPORTED_SUITE throttle: one per connection
extern uint16_t           bleConnId;              // NimBLE connection handle, valid while bleLinkConnected
extern bool               bleLinkConnected;       // a central is connected (handles start at 0)

// ------------------------------------------------------------ log scope ---
// The transmitter assigns its `s<n>` log id to this connection and sends it in
// DataPacket.clientSessionId on AUTH. Every first-party line of this component
// then prints it as `s=<id>`, so a UART capture can be filtered by the same key
// as the WebView and Rust logs (docs/OBSERVABILITY.md). The value is only a
// correlation key: it is not authenticated and no code path may branch on it.
// 0 means the client sent none (before AUTH, or a client that predates the
// field); those lines print `s=-`.
void bleSetLogSession(uint64_t id);
// Current id as text for the log prefix; `-` when the client sent none.
const char* bleLogSession();

// First-party log macros: same as ESP_LOGx with the session id in front. The
// NimBLE host logs its own lines; those stay unprefixed.
#define BLE_LOGE(tag, fmt, ...) ESP_LOGE(tag, "s=%s " fmt, bleLogSession(), ##__VA_ARGS__)
#define BLE_LOGW(tag, fmt, ...) ESP_LOGW(tag, "s=%s " fmt, bleLogSession(), ##__VA_ARGS__)
#define BLE_LOGI(tag, fmt, ...) ESP_LOGI(tag, "s=%s " fmt, bleLogSession(), ##__VA_ARGS__)
#define BLE_LOGD(tag, fmt, ...) ESP_LOGD(tag, "s=%s " fmt, bleLogSession(), ##__VA_ARGS__)

enum NotificationType : uint8_t {
    KEEPALIVE,
    RECV_READY,
    RECV_NOT_READY
};

enum AuthStatus : uint8_t {
    AUTH_FAILED,
    AUTH_SUCCESS
};

struct NotificationPacket {
    NotificationType packetType;
    AuthStatus authStatus;
};

class DeviceServerCallbacks : public BLEServerCallbacks {
public:
    explicit DeviceServerCallbacks(SecureSession* session) : session(session) {}
    void onConnect(BLEServer* bluServer);
    void onDisconnect(BLEServer* bluServer);
private:
    // Used on disconnect to drop the session key of the connection that just
    // ended, so the next one cannot inherit it.
    SecureSession* session;
};

class InputCharacteristicCallbacks : public BLECharacteristicCallbacks {
public:
    InputCharacteristicCallbacks(SecureSession* session);
    void onWrite(BLECharacteristic* inputCharacteristic);
private:
    SecureSession* session;
};

// Surfaces notification failures. BLECharacteristic::notify() returns void and
// swallows every error path (no client, no subscriber, GATT error, packet
// larger than the negotiated MTU), so a handshake fragment that never left the
// device used to look exactly like one that arrived: the client waited out the
// 5 s reassembly / 15 s handshake timeout with no diagnostic. The status
// callback is invoked synchronously from notify(), so sendResponse() can read
// this flag right after the call (B02-O5).
extern bool responseNotifyFailed;
// True when the last notify() failure was transient mbuf exhaustion
// (BLE_HS_ENOMEM) that can clear once NimBLE drains its buffers.
// sendResponse() retries these with a bounded deadline instead of failing the
// handshake immediately.
extern bool responseNotifyRetryable;
// NimBLE GATT status code from the last failed notify, for the final log line.
extern uint32_t responseNotifyErrorCode;

// Payload bytes per transmitter -> board handshake fragment for an ATT MTU:
// min(420, mtu - 96). Returns 0 while the MTU exchange is pending or when the
// link is below the 146 B minimum that still carries a 50 B fragment.
size_t handshakeFragmentPayloadForMtu(uint16_t mtu);

class ResponseCharacteristicCallbacks : public BLECharacteristicCallbacks {
public:
    void onStatus(BLECharacteristic* characteristic, Status status, uint32_t code) override;
};

void bleSetup(SecureSession* session);
// Suite-2 pairing: print the identity commitment over HID and wait for a
// transmitter. Replaces the P-256 public-key pairing flow.
namespace toothpaste {
void enterPqcPairingMode(SecureSession* session);
}
void packetTask(void* params);
bool generateSharedSecret(toothpaste_DataPacket* packet, SecureSession* session);
bool authenticateClient(toothpaste_DataPacket* packet, SecureSession* session);
// Suite 2: AUTH carries a 32-hex identity label instead of an ECDH key.
bool beginSuite2Auth(toothpaste_DataPacket* packet, SecureSession* session);
void decryptSendString(toothpaste_DataPacket* packet, SecureSession* session);
void notifyResponsePacket(toothpaste_ResponsePacket_ResponseType responseType, const uint8_t* challengeData, size_t challengeDataLen);
void notifyFileResponse(toothpaste_ResponsePacket_ResponseType responseType, const uint8_t* fileData, size_t fileDataLen);
// Registers the storage task's event sink. Called once after the response
// characteristic exists, so a card switch or a finished format can report
// FILE_CAPS / FILE_FORMATTED without mscSpike depending on the BLE layer.
void fileTransferInit();
// One encrypted HandshakePacket fragment on the response characteristic
// (iv || ciphertext || tag, all produced by the caller). Returns false when the
// notification did not reach a subscriber; the caller must fail the handshake
// instead of waiting for a reply to a message the peer never saw.
bool notifyHandshakeFragment(const uint8_t* iv, const uint8_t* ciphertext, size_t ciphertextLen, const uint8_t* tag);

// Report that the negotiated ATT MTU cannot carry the handshake: sends
// HANDSHAKE_MTU_TOO_SMALL (detail = u16le MTU + u8 fragment budget), logs the
// MTU, and moves the board to DROP. The response is small enough to fit any
// link. Every caller that gives up because of the link budget uses this.
void reportMtuTooSmall(uint16_t mtu);

// One plaintext HandshakePacket fragment (suite 2, docs/PQC.md "Suite 2").
bool notifyHandshakePlain(const uint8_t* fragment, size_t fragmentLen);
void fileTransferReset();
// Ask packetTask to apply fileTransferReset(). Safe to call from the NimBLE
// host task; the ACK pacing state is owned by packetTask.
void requestFileTransferReset();

// Handshake fragment reassembly (docs/PQC.md "协议字段"). Init before the packet
// task can receive fragments; reset on connect/disconnect so no partial
// message (or its buffer) survives a connection.
void handshakeTransportInit();
void handshakeTransportReset();
// Ask packetTask to drop v2/v3 handshake state. Safe to call from the NimBLE
// host task; the reset runs in packetTask, which owns that state.
void requestHandshakeReset();

#endif // BLE_H
