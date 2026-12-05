#include "ble.h"
#include "ble_v2.h"
#include "StateManager.h"

static const char* TAG = "BLE_AUTH";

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
    ESP_LOGE(TAG, "Base64 decode failed, err %d", ret);
    stateManager->setState(ERROR);
    return false;
  }
  ESP_LOGD(TAG, "Base64 decoded, peer public key, length: %d", peerKeyLen);

  // A new pairing over v2 is enrolled only after KEM_CT is accepted (batch 3).
  // v1-only clients and ATECC builds keep the immediate-commit behavior.
  const bool deferCommit = (packet->cryptoSuite == 1) && toothpaste::v2Supported();
  if (session->computeSharedSecret(peerKeyArray, peerKeyLen, base64Input,
                                   deferCommit) != 0) {
    ESP_LOGE(TAG, "Shared secret computation failed");
    stateManager->setState(ERROR);
    return false;
  }

  ESP_LOGI(TAG, "Shared secret computed, AES key derived");
  memcpy(clientPubKey, base64Input, copyLen + 1);
  clientPubKeyLen = copyLen;
  notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_CHALLENGE,
                       session->sessionSalt, sizeof(session->sessionSalt));

  stateManager->setState(READY);
  ESP_LOGI(TAG, "Pairing mode disabled");
  return true;
}

// Check whether a reconnecting client is enrolled; compute the session key if so.
// Returns true when CHALLENGE was sent and the session is ready for data.
bool authenticateClient(toothpaste_DataPacket* packet, SecureSession* session)
{
  ESP_LOGD(TAG, "Entered authenticateClient");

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
    ESP_LOGE(TAG, "Base64 decode failed, err %d", ret);
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN, nullptr, 0);
    stateManager->setState(ERROR);
    return false;
  }
  ESP_LOGD(TAG, "Base64 decoded peer public key, length: %zu", peerKeyLen);

  // Store the base64 key for reference
  clientPubKeyLen = (packet->encryptedData.size < sizeof(clientPubKey) - 1)
                    ? packet->encryptedData.size : sizeof(clientPubKey) - 1;
  memcpy(clientPubKey, packet->encryptedData.bytes, clientPubKeyLen);
  clientPubKey[clientPubKeyLen] = '\0';

  // Load the enrolled client and compute shared secret on-the-fly
  if (!session->loadIfEnrolled(peerKeyArray, peerKeyLen, clientPubKey)) {
    ESP_LOGW(TAG, "Client not enrolled or shared secret computation failed");
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN, nullptr, 0);
    stateManager->setState(UNPAIRED);
    return false;
  }

  ESP_LOGI(TAG, "Client authenticated and shared secret computed");

  notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_CHALLENGE,
                       session->sessionSalt, sizeof(session->sessionSalt));
  stateManager->setState(READY);
  return true;
}
