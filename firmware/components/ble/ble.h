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

#define FIRMWARE_VERSION            "0.14.0"
#define BLE_DEVICE_DEFAULT_NAME     "Toothpaste"
#define SERVICE_UUID                "19b10000-e8f2-537e-4f6c-d104768a1214"
#define TX_TO_TOOTHPASTE_CHARACTERISTIC "6856e119-2c7b-455a-bf42-cf7ddd2c5907"
#define RESPONSE_CHARACTERISTIC     "6856e119-2c7b-455a-bf42-cf7ddd2c5908"
#define MAC_CHARACTERISTIC_UUID     "19b10002-e8f2-537e-4f6c-d104768a1214"

// ResponsePacket.caps bits. Bit assignments are specified in
// docs/PROTOCOL.md, "Capability bitfield"; keep this in sync with the TS
// packetService/handshake.ts constants.
#define TOOTHPASTE_CAP_HANDSHAKE_FRAGMENT   (1u << 0)   // HANDSHAKE_PACKET transport
#define TOOTHPASTE_CAP_HANDSHAKE_V2         (1u << 1)   // hybrid ML-KEM-768 handshake
#define TOOTHPASTE_CAP_PAIRING_LABEL_SHA256 (1u << 2)   // 128-bit SHA-256 pairing labels
#define TOOTHPASTE_CAP_SUITE_HYBRID_MLKEM768 (1u << 8)  // suite 1 support
// v2 needs the static ECDH secret in RAM, which only software-crypto builds
// have; ATECC builds keep it in TempKey and advertise the transport bit only.
// The label-scheme bit applies to both builds: batch 3 changed SlotManager
// labels regardless of where the ECDH private key lives.
#ifdef USE_SOFTWARE_CRYPTO
#define TOOTHPASTE_CAPS (TOOTHPASTE_CAP_HANDSHAKE_FRAGMENT | \
                         TOOTHPASTE_CAP_HANDSHAKE_V2 | \
                         TOOTHPASTE_CAP_PAIRING_LABEL_SHA256 | \
                         TOOTHPASTE_CAP_SUITE_HYBRID_MLKEM768)
#else
#define TOOTHPASTE_CAPS (TOOTHPASTE_CAP_HANDSHAKE_FRAGMENT | \
                         TOOTHPASTE_CAP_PAIRING_LABEL_SHA256)
#endif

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
extern uint16_t           bleConnId;              // NimBLE connection handle, 0 when disconnected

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
    void onConnect(BLEServer* bluServer);
    void onDisconnect(BLEServer* bluServer);
};

class InputCharacteristicCallbacks : public BLECharacteristicCallbacks {
public:
    InputCharacteristicCallbacks(SecureSession* session);
    void onWrite(BLECharacteristic* inputCharacteristic);
private:
    SecureSession* session;
};

void bleSetup(SecureSession* session);
void packetTask(void* params);
bool generateSharedSecret(toothpaste_DataPacket* packet, SecureSession* session);
bool authenticateClient(toothpaste_DataPacket* packet, SecureSession* session);
void decryptSendString(toothpaste_DataPacket* packet, SecureSession* session);
void notifyResponsePacket(toothpaste_ResponsePacket_ResponseType responseType, const uint8_t* challengeData, size_t challengeDataLen);
void notifyFileResponse(toothpaste_ResponsePacket_ResponseType responseType, const uint8_t* fileData, size_t fileDataLen);
// One encrypted HandshakePacket fragment on the response characteristic
// (iv || ciphertext || tag, all produced by the caller).
void notifyHandshakeFragment(const uint8_t* iv, const uint8_t* ciphertext, size_t ciphertextLen, const uint8_t* tag);
void fileTransferReset();

// Handshake fragment reassembly (PQC_PLAN.md batch 1). Init before the packet
// task can receive fragments; reset on connect/disconnect so no partial
// message (or its buffer) survives a connection.
void handshakeTransportInit();
void handshakeTransportReset();

#endif // BLE_H
