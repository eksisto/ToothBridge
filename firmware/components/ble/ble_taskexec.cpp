#include "ble.h"
#include "StateManager.h"
#include "mscSpike.h"
#include "esp_system.h"

#include <cstring>

#include "host/ble_att.h"
#include "host/ble_gap.h"

#include "pb_decode.h"
#include "pb_encode.h"
#include "pb_common.h"

static const char* TAG = "BLE_TASK";

// File transfer ACK pacing: one notify per 8 chunks (or on the final chunk).
static uint32_t s_fileAckCount = 0;
static uint32_t s_fileExpected = 0;

// Drop the ACK pacing state. Called on BLE disconnect so the next connection
// does not inherit this one's chunk cadence.
void fileTransferReset()
{
  s_fileAckCount = 0;
  s_fileExpected = 0;
}

static void put32le(uint8_t* p, uint32_t v)
{
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff);
  p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void sendResponse(toothpaste_ResponsePacket_ResponseType responseType,
                         const uint8_t* challengeData, size_t challengeDataLen,
                         const uint8_t* fileData, size_t fileDataLen)
{
  uint8_t buffer[320];
  pb_ostream_t stream = pb_ostream_from_buffer(buffer, sizeof(buffer));

  toothpaste_ResponsePacket responsePacket = toothpaste_ResponsePacket_init_default;
  strncpy(responsePacket.firmwareVersion, FIRMWARE_VERSION, sizeof(responsePacket.firmwareVersion) - 1);
  responsePacket.firmwareVersion[sizeof(responsePacket.firmwareVersion) - 1] = '\0';
  responsePacket.responseType = responseType;

  if (challengeData != nullptr && challengeDataLen > 0) {
    size_t copyLen = (challengeDataLen < sizeof(responsePacket.challengeData.bytes))
                         ? challengeDataLen
                         : sizeof(responsePacket.challengeData.bytes);
    memcpy(responsePacket.challengeData.bytes, challengeData, copyLen);
    responsePacket.challengeData.size = copyLen;
  }

  if (fileData != nullptr && fileDataLen > 0) {
    size_t copyLen = (fileDataLen < sizeof(responsePacket.fileData.bytes))
                         ? fileDataLen
                         : sizeof(responsePacket.fileData.bytes);
    memcpy(responsePacket.fileData.bytes, fileData, copyLen);
    responsePacket.fileData.size = copyLen;
  }

  if (!pb_encode(&stream, toothpaste_ResponsePacket_fields, &responsePacket)) {
    ESP_LOGE(TAG, "Encoding response packet failed: %s", PB_GET_ERROR(&stream));
    return;
  }

  responseCharacteristic->setValue(buffer, stream.bytes_written);
  responseCharacteristic->notify();
}

void notifyResponsePacket(toothpaste_ResponsePacket_ResponseType responseType,
                          const uint8_t* challengeData, size_t challengeDataLen)
{
  sendResponse(responseType, challengeData, challengeDataLen, nullptr, 0);
}

void notifyFileResponse(toothpaste_ResponsePacket_ResponseType responseType,
                        const uint8_t* fileData, size_t fileDataLen)
{
  sendResponse(responseType, nullptr, 0, fileData, fileDataLen);
}

static void sendFileAck(uint32_t transferId, uint32_t received, uint8_t status)
{
  uint8_t d[9];
  put32le(d, transferId);
  put32le(d + 4, received);
  d[8] = status;
  notifyFileResponse(toothpaste_ResponsePacket_ResponseType_FILE_ACK, d, sizeof(d));
}

static void sendFileError(uint32_t transferId, uint8_t code, const char* message)
{
  uint8_t d[64] = {};
  put32le(d, transferId);
  d[4] = code;
  size_t len = message ? strlen(message) : 0;
  if (len > sizeof(d) - 6) len = sizeof(d) - 6;
  d[5] = (uint8_t)len;
  if (len > 0) memcpy(d + 6, message, len);
  notifyFileResponse(toothpaste_ResponsePacket_ResponseType_FILE_ERROR, d, 6 + len);
}

static void sendFileCaps()
{
  MscSpikeCaps caps = {};
  mscSpikeGetCaps(&caps);

  uint16_t mtu = (bleConnId != 0) ? ble_att_mtu(bleConnId) : 0;
  uint8_t txPhy = 0;
  uint8_t rxPhy = 0;
  if (bleConnId != 0) {
    if (ble_gap_read_le_phy(bleConnId, &txPhy, &rxPhy) != 0) {
      txPhy = 0;
      rxPhy = 0;
    }
  }
  (void)rxPhy;
  if (mtu == 0) mtu = 256;

  // A full FileChunk DataPacket adds ~76 B of protobuf/IV/GCM overhead on
  // top of the payload. The ATT payload is mtu - 3, so keep ~20 B of extra
  // headroom for varint growth: mtu - 96. At MTU 256 this gives 160 B; the
  // old mtu - 64 value produced 268 B packets that could not be written.
  uint16_t maxChunk = 0;
  if (mtu >= 160) {
    int chunk = (int)mtu - 96;
    if (chunk > 420) chunk = 420;
    maxChunk = (uint16_t)chunk;
  }

  uint8_t d[22] = {};
  d[0] = 1; // file protocol version
  d[1] = (txPhy == BLE_GAP_LE_PHY_2M) ? 2 : (txPhy != 0 ? 1 : 0);
  d[2] = (uint8_t)(mtu & 0xff);
  d[3] = (uint8_t)(mtu >> 8);
  d[4] = (uint8_t)(maxChunk & 0xff);
  d[5] = (uint8_t)(maxChunk >> 8);
  put32le(d + 6, caps.free_bytes);
  put32le(d + 10, caps.max_file);
  put32le(d + 14, caps.buffer_bytes);
  put32le(d + 18, caps.total_bytes);

  ESP_LOGI(TAG, "FILE_CAPS mtu=%u phy=%u maxChunk=%u free=%lu maxFile=%lu buffer=%lu",
           mtu, d[1], maxChunk, (unsigned long)caps.free_bytes,
           (unsigned long)caps.max_file, (unsigned long)caps.buffer_bytes);
  notifyFileResponse(toothpaste_ResponsePacket_ResponseType_FILE_CAPS, d, sizeof(d));
}

// Decrypt a data packet and dispatch its payload to the appropriate HID function
void decryptSendString(toothpaste_DataPacket* packet, SecureSession* session)
{
  int64_t t0 = esp_timer_get_time();

  // Max encryptedData is 460 B at MTU 517; keep a little headroom.
  uint8_t decrypted_bytes[480];
  toothpaste_EncryptedData decrypted = toothpaste_EncryptedData_init_default;

  int ret = session->decrypt(packet, decrypted_bytes, clientPubKey);
  int64_t decryptUs = esp_timer_get_time() - t0;

  if (ret != 0) {
    ESP_LOGE(TAG, "Decryption failed (err %d)", ret);
    // Tell the client its key doesn't match ours; only notify once per
    // connection, key-mismatch traffic comes in bursts when keys disagree
    if (!decryptFailedNotified) {
      decryptFailedNotified = true;
      notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_DECRYPT_FAILED, nullptr, 0);
    }
    stateManager->setState(DROP);
    return;
  }

  pb_istream_t stream = pb_istream_from_buffer(decrypted_bytes, packet->dataLen);
  if (!pb_decode(&stream, toothpaste_EncryptedData_fields, &decrypted)) {
    ESP_LOGE(TAG, "Protobuf decode failed: %s", PB_GET_ERROR(&stream));
    return;
  }

  stateManager->setState(READY);

  switch (decrypted.which_packetData) {
    case toothpaste_EncryptedData_keyboardPacket_tag:
    {
      auto& kp = decrypted.packetData.keyboardPacket;
      ESP_LOGD(TAG, "KEYBOARD  decrypt=%lldus  len=%lu  slow=%d  msg=\"%.*s\"",
        decryptUs, packet->dataLen, packet->slowMode,
        (int)kp.length, kp.message);
      sendString(kp.message, kp.length, packet->slowMode);
      break;
    }

    case toothpaste_EncryptedData_keycodePacket_tag:
    {
      auto& kc = decrypted.packetData.keycodePacket;
      char hexbuf[19];
      for (int i = 0; i < 6; i++) snprintf(hexbuf + i*3, 4, "%02X ", kc.code.bytes[i]);
      ESP_LOGD(TAG, "KEYCODE   decrypt=%lldus  slow=%d  codes=%s", decryptUs, packet->slowMode, hexbuf);
      sendKeycode(kc.code.bytes, packet->slowMode, true);
      break;
    }

    case toothpaste_EncryptedData_mousePacket_tag:
    {
      auto& mp = decrypted.packetData.mousePacket;
      ESP_LOGD(TAG, "MOUSE     decrypt=%lldus  frames=%lu  L=%ld R=%ld M=%ld wheel=%ld",
        decryptUs, mp.num_frames, mp.l_click, mp.r_click, mp.m_click, mp.wheel);
      moveMouse(mp);
      break;
    }

    case toothpaste_EncryptedData_consumerControlPacket_tag:
    {
      auto& cp = decrypted.packetData.consumerControlPacket;
      char codebuf[64] = {};
      int cpos = 0;
      for (size_t i = 0; i < cp.length && cpos < (int)sizeof(codebuf) - 7; i++)
        cpos += snprintf(codebuf + cpos, sizeof(codebuf) - cpos, "0x%04lX ", (unsigned long)cp.code[i]);
      ESP_LOGD(TAG, "CONSUMER  decrypt=%lldus  count=%lu  codes=%s", decryptUs, cp.length, codebuf);
      consumerControlPress(cp);
      break;
    }

    case toothpaste_EncryptedData_mouseJigglePacket_tag:
    {
      bool enable = decrypted.packetData.mouseJigglePacket.enable;
      ESP_LOGD(TAG, "JIGGLE    decrypt=%lldus  state=%s", decryptUs, enable ? "ON" : "OFF");
      enable ? startJiggle() : stopJiggle();
      break;
    }

    case toothpaste_EncryptedData_verifyPacket_tag:
    {
      auto& vp = decrypted.packetData.verifyPacket;
      ESP_LOGD(TAG, "VERIFY    decrypt=%lldus  nonce=%ub", decryptUs, vp.nonce.size);
      // GCM success already proves both sides derived the same key, so the
      // nonce is echoed in the clear — it only signals "decryption works"
      notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PONG, vp.nonce.bytes, vp.nonce.size);
      break;
    }

    case toothpaste_EncryptedData_renamePacket_tag:
    {
      auto& rp = decrypted.packetData.renamePacket;
      ESP_LOGD(TAG, "RENAME    decrypt=%lldus  name=\"%s\"", decryptUs, rp.message);
      int renameRet = session->setDeviceName(rp.message);
      ESP_LOGI(TAG, "Rename status=%d, rebooting", renameRet);
      esp_restart();
      break;
    }

    case toothpaste_EncryptedData_fileBeginPacket_tag:
    {
      auto& fp = decrypted.packetData.fileBeginPacket;
      char err[64] = {};
      if (fp.sha256.size != 32) {
        sendFileError(fp.transferId, 1, "sha256 required");
        break;
      }
      if (!mscSpikeBeginTransfer(fp.transferId, fp.name, fp.size, fp.sha256.bytes,
                                 err, sizeof(err))) {
        sendFileError(fp.transferId, 2, err);
        break;
      }
      s_fileAckCount = 0;
      s_fileExpected = fp.size;
      ESP_LOGI(TAG, "FILE_BEGIN id=%lu name='%s' size=%lu",
               (unsigned long)fp.transferId, fp.name, (unsigned long)fp.size);
      sendFileAck(fp.transferId, 0, 1);
      break;
    }

    case toothpaste_EncryptedData_fileChunkPacket_tag:
    {
      auto& fc = decrypted.packetData.fileChunkPacket;
      char err[64] = {};
      uint32_t received = 0;
      if (!mscSpikeWriteChunk(fc.transferId, fc.offset, fc.data.bytes,
                              fc.data.size, &received, err, sizeof(err))) {
        sendFileError(fc.transferId, 3, err);
        break;
      }
      s_fileAckCount++;
      if (s_fileAckCount >= 8 || received == s_fileExpected) {
        s_fileAckCount = 0;
        sendFileAck(fc.transferId, received, 0);
      }
      break;
    }

    case toothpaste_EncryptedData_fileEndPacket_tag:
    {
      auto& fe = decrypted.packetData.fileEndPacket;
      char err[64] = {};
      s_fileAckCount = 0;
      s_fileExpected = 0;
      if (!mscSpikeEndTransfer(fe.transferId, err, sizeof(err))) {
        sendFileError(fe.transferId, 4, err);
        break;
      }
      uint8_t d[4];
      put32le(d, fe.transferId);
      notifyFileResponse(toothpaste_ResponsePacket_ResponseType_FILE_OK, d, sizeof(d));
      break;
    }

    case toothpaste_EncryptedData_fileAbortPacket_tag:
    {
      auto& fa = decrypted.packetData.fileAbortPacket;
      mscSpikeAbortTransfer(fa.transferId);
      s_fileAckCount = 0;
      s_fileExpected = 0;
      sendFileError(fa.transferId, 0x10, "aborted");
      break;
    }

    case toothpaste_EncryptedData_fileCapsRequest_tag:
      sendFileCaps();
      break;

    case toothpaste_EncryptedData_fileClearRequest_tag:
    {
      char err[64] = {};
      uint8_t status = mscSpikeClearUploads(err, sizeof(err));
      uint8_t d[1] = {status};
      notifyFileResponse(toothpaste_ResponsePacket_ResponseType_FILE_CLEARED, d, sizeof(d));
      break;
    }

    default:
      ESP_LOGW(TAG, "UNKNOWN   decrypt=%lldus  tag=%d", decryptUs, decrypted.which_packetData);
      break;
  }
}

// Persistent RTOS task: receives raw BLE packets, decodes protobuf, routes to auth or data path
void packetTask(void* params)
{
  SecureSession* session = static_cast<SecureSession*>(params);
  RawPacket pkt;

  while (true) {
    if (xQueueReceive(packetQueue, &pkt, portMAX_DELAY) == pdTRUE) {
      int64_t t0 = esp_timer_get_time();

      toothpaste_DataPacket toothPacket = toothpaste_DataPacket_init_default;
      pb_istream_t istream = pb_istream_from_buffer(pkt.data, pkt.len);
      if (!pb_decode(&istream, toothpaste_DataPacket_fields, &toothPacket)) {
        ESP_LOGE(TAG, "Outer decode failed: %s", PB_GET_ERROR(&istream));
      }

      if (toothPacket.packetID == toothpaste_DataPacket_PacketID_DATA_PACKET) {
        ESP_LOGD(TAG, "DATA  raw=%uB  payload=%luB  slow=%d  pkt=%ld/%ld",
          pkt.len, toothPacket.dataLen, toothPacket.slowMode,
          toothPacket.packetNumber, toothPacket.totalPackets);
        decryptSendString(&toothPacket, session);
      }
      else if (toothPacket.packetID == toothpaste_DataPacket_PacketID_AUTH_PACKET) {
        bool pairing = (stateManager->getState() == PAIRING);
        ESP_LOGD(TAG, "AUTH  raw=%uB  mode=%s", pkt.len, pairing ? "PAIRING" : "RECONNECT");
        if (pairing) {
          generateSharedSecret(&toothPacket, session);
        }
        else {
          authenticateClient(&toothPacket, session);
        }
      }

      ESP_LOGD(TAG, "Task cycle: %lld us", esp_timer_get_time() - t0);
    }
  }
}
