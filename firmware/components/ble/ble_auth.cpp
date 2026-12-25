#include "ble.h"
#include "ble_v2.h"
#include "ble_v3.h"
#include "StateManager.h"

static const char* TAG = "BLE_AUTH";

static bool isLowerHex(const char* s, size_t len)
{
  for (size_t i = 0; i < len; i++) {
    const char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

// Suite 2 AUTH: the payload is the transmitter's 32-hex identity label, not a
// P-256 key. The full ML-DSA package arrives in the CLIENT_IDENTITY handshake
// message, where it is checked against this label and against the enrollment.
bool beginSuite2Auth(toothpaste_DataPacket* packet, SecureSession* session)
{
  if (packet == nullptr || session == nullptr) return false;
  // A suite-2 AUTH supersedes any registration left behind by an interrupted
  // v1/v2 pairing on this connection. Otherwise its ephemeral key and NVS
  // reservation would survive into a session that never completes.
  session->abortDeferredPairing();
  if (packet->dataLen != 32 || packet->encryptedData.size < 32) {
    BLE_LOGE(TAG, "Suite-2 AUTH payload must be a 32-byte label (dataLen=%lu size=%u)",
             (unsigned long)packet->dataLen, (unsigned)packet->encryptedData.size);
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN, nullptr, 0);
    return false;
  }

  char label[33];
  memcpy(label, packet->encryptedData.bytes, 32);
  label[32] = '\0';
  if (!isLowerHex(label, 32)) {
    BLE_LOGE(TAG, "Suite-2 AUTH label is not lowercase hex");
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN, nullptr, 0);
    return false;
  }

  const bool pairing = (stateManager->getState() == PAIRING);
  if (!pairing && !session->isLabelEnrolled(label)) {
    BLE_LOGW(TAG, "Suite-2 label is not enrolled: %s", label);
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN, nullptr, 0);
    stateManager->setState(UNPAIRED);
    return false;
  }

  // Refuse a link that cannot carry the largest handshake message the suite-2
  // transport defines (the ML-DSA-65 signature is the biggest real one, and
  // kV3MaxMessageBytes is the ceiling every message is checked against).
  // Without this the board sends nothing and the client waits out its 20 s
  // timeout with a generic "handshake failed".
  if (!toothpaste::v3FragmentsFitLink(toothpaste::kV3MaxMessageBytes)) {
    BLE_LOGE(TAG, "Suite-2 signature does not fit the link; refusing AUTH");
    toothpaste::v3ReportMtuTooSmall();
    return false;
  }

  if (!toothpaste::v3Begin(session, label, pairing)) {
    BLE_LOGE(TAG, "Suite-2 handshake start failed");
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN, nullptr, 0);
    stateManager->setState(ERROR);
    return false;
  }

  if (!pairing) {
    // A new pairing stays in PAIRING until CLIENT_SIG is verified, so a failed
    // attempt can be retried without another long-press.
    stateManager->setState(READY);
  }
  BLE_LOGI(TAG, "Suite-2 AUTH accepted (%s), waiting for identity",
           pairing ? "PAIRING" : "RECONNECT");
  return true;
}

// Derive a new ECDH shared secret and session AES key from a pairing AUTH packet.
// Returns true when CHALLENGE was sent and the session is ready for data.
bool generateSharedSecret(toothpaste_DataPacket* packet, SecureSession* session)
{
  uint8_t peerKeyArray[65];
  size_t peerKeyLen = 0;

  // Copy the base64 key bytes into a null-terminated char array
  size_t base64InputLen = packet->dataLen;
  char base64Input[BLE_CLIENT_PUBKEY_B64_SIZE];
  size_t copyLen = (base64InputLen < sizeof(base64Input) - 1) ? base64InputLen : sizeof(base64Input) - 1;
  memcpy(base64Input, packet->encryptedData.bytes, copyLen);
  base64Input[copyLen] = '\0';
  
  // Decode the base64 public key from the packet 
  int ret = mbedtls_base64_decode(
    peerKeyArray,
    sizeof(peerKeyArray),
    &peerKeyLen,
    packet->encryptedData.bytes,
    base64InputLen);

  if (ret != 0) {
    BLE_LOGE(TAG, "Base64 decode failed, err %d", ret);
    stateManager->setState(ERROR);
    return false;
  }
  BLE_LOGD(TAG, "Base64 decoded, peer public key, length: %d", peerKeyLen);

  // A new pairing over v2 is enrolled only after KEM_CT is accepted (docs/PQC.md "旧套件（兼容窗口）").
  // v1-only clients and ATECC builds keep the immediate-commit behavior.
  const bool deferCommit = (packet->cryptoSuite == 1) && toothpaste::v2Supported();
  if (session->computeSharedSecret(peerKeyArray, peerKeyLen, base64Input,
                                   deferCommit) != 0) {
    BLE_LOGE(TAG, "Shared secret computation failed");
    stateManager->setState(ERROR);
    return false;
  }

  BLE_LOGI(TAG, "Shared secret computed, AES key derived");
  memcpy(clientPubKey, base64Input, copyLen + 1);
  clientPubKeyLen = copyLen;
  notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_CHALLENGE,
                       session->sessionSalt, sizeof(session->sessionSalt));

  stateManager->setState(READY);
  BLE_LOGI(TAG, "Pairing mode disabled");
  return true;
}

// Check whether a reconnecting client is enrolled; compute the session key if so.
// Returns true when CHALLENGE was sent and the session is ready for data.
bool authenticateClient(toothpaste_DataPacket* packet, SecureSession* session)
{
  BLE_LOGD(TAG, "Entered authenticateClient");

  // Reconnecting supersedes any pairing that never completed v2. Its
  // registration and ephemeral key must not survive into this session.
  session->abortDeferredPairing();

  // Decode the base64 peer public key from the packet
  uint8_t peerKeyArray[65];
  size_t peerKeyLen = 0;
  int ret = mbedtls_base64_decode(
    peerKeyArray,
    sizeof(peerKeyArray),
    &peerKeyLen,
    packet->encryptedData.bytes,
    packet->encryptedData.size);

  if (ret != 0) {
    BLE_LOGE(TAG, "Base64 decode failed, err %d", ret);
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN, nullptr, 0);
    stateManager->setState(ERROR);
    return false;
  }
  BLE_LOGD(TAG, "Base64 decoded peer public key, length: %zu", peerKeyLen);

  // Store the base64 key for reference
  clientPubKeyLen = (packet->encryptedData.size < sizeof(clientPubKey) - 1)
                    ? packet->encryptedData.size : sizeof(clientPubKey) - 1;
  memcpy(clientPubKey, packet->encryptedData.bytes, clientPubKeyLen);
  clientPubKey[clientPubKeyLen] = '\0';

  // Load the enrolled client and compute shared secret on-the-fly
  if (!session->loadIfEnrolled(peerKeyArray, peerKeyLen, clientPubKey)) {
    BLE_LOGW(TAG, "Client not enrolled or shared secret computation failed");
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN, nullptr, 0);
    stateManager->setState(UNPAIRED);
    return false;
  }

  BLE_LOGI(TAG, "Client authenticated and shared secret computed");

  notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_CHALLENGE,
                       session->sessionSalt, sizeof(session->sessionSalt));
  stateManager->setState(READY);
  return true;
}
