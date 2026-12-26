#include "ble.h"
#include "ble_v2.h"
#include "ble_v3.h"
#include "ble_handshake_policy.h"
#include "packet_gate.h"
#include "secure_mem.h"
#include "StateManager.h"
#include "mscSpike.h"
#include "handshake_reassembly.h"
#include "esp_system.h"
#include "storage/StorageError.h"

#include <atomic>
#include <cstring>

#include "host/ble_att.h"
#include "host/ble_gap.h"

#include "pb_decode.h"
#include "pb_encode.h"
#include "pb_common.h"

static const char* TAG = "BLE_TASK";

// packet_gate.h duplicates the frames[] capacity because it must compile on the
// host without the generated schema. Pin the two together here: changing
// shared/toothpacket.options without updating the gate then fails the build.
static_assert(sizeof(((toothpaste_MousePacket*)nullptr)->frames) /
                      sizeof(((toothpaste_MousePacket*)nullptr)->frames[0]) ==
                  toothpaste::kMouseFrameCapacity,
              "kMouseFrameCapacity must match MousePacket.frames max_count");
static_assert(sizeof(((toothpaste_ConsumerControlPacket*)nullptr)->code) /
                      sizeof(((toothpaste_ConsumerControlPacket*)nullptr)->code[0]) ==
                  toothpaste::kConsumerControlCodeCapacity,
              "kConsumerControlCodeCapacity must match ConsumerControlPacket.code max_count");

// Handshake reassembly state (docs/PQC.md "协议字段"). One message at a time per
// connection; the mutex serializes packetTask (feed/poll) against the BLE
// callbacks (reset on connect/disconnect).
static toothpaste::HandshakeReassembler s_handshake;
static SemaphoreHandle_t s_handshakeLock = nullptr;
// sendResponse() is called from the packet task and, since phase 3, from the
// storage task (volume changes and format results). setValue()/notify() are not
// safe to interleave: the second task would replace the first packet's bytes
// before NimBLE sent them. Everything that notifies the response characteristic
// takes this lock.
static SemaphoreHandle_t s_responseLock = nullptr;

static uint32_t handshakeNowMs()
{
  return (uint32_t)(esp_timer_get_time() / 1000);
}

size_t handshakeFragmentPayloadForMtu(uint16_t mtu)
{
  constexpr size_t kFragmentOverhead = 96;
  constexpr size_t kMinFragmentPayload = 50;
  constexpr size_t kPreferredFragmentPayload = 420;
  if (mtu < kFragmentOverhead + kMinFragmentPayload) return 0;
  size_t payload = static_cast<size_t>(mtu) - kFragmentOverhead;
  if (payload > kPreferredFragmentPayload) payload = kPreferredFragmentPayload;
  return payload;
}

// One DEBUG line per accepted handshake fragment was the only log volume that
// grew with the message: one suite-2 handshake (1964 B identity + 1568 B
// KEM_PUB + 3309 B signature at 104 B per fragment) wrote 64 progress lines,
// 0.61 s of the handshake window's UART time at 115200. The completion and
// rejection lines already report the total; what a partial message needs is
// "how far did it get". Keep the first fragment of each message and every 8th
// after it, so a stall still shows a position without the per-fragment wall.
// docs/FIRMWARE.md, "日志级别".
static constexpr uint32_t kFragmentLogStride = 8;
static_assert(kFragmentLogStride > 0, "fragment log stride must be non-zero");

static bool shouldLogFragment(uint32_t fragIndex)
{
  return fragIndex % kFragmentLogStride == 0;
}

static bool lockHandshake()
{
  return s_handshakeLock != nullptr &&
         xSemaphoreTake(s_handshakeLock, portMAX_DELAY) == pdTRUE;
}

static void unlockHandshake()
{
  if (s_handshakeLock != nullptr) xSemaphoreGive(s_handshakeLock);
}

void handshakeTransportInit()
{
  if (s_responseLock == nullptr) {
    s_responseLock = xSemaphoreCreateMutex();
    if (s_responseLock == nullptr) {
      BLE_LOGE(TAG, "Response mutex allocation failed");
    }
  }
  if (s_handshakeLock == nullptr) {
    s_handshakeLock = xSemaphoreCreateMutex();
    if (s_handshakeLock == nullptr) {
      BLE_LOGE(TAG, "Handshake mutex allocation failed");
    }
  }
  if (lockHandshake()) {
    s_handshake.reset();
    unlockHandshake();
  }
}

// Connect/disconnect run on the NimBLE host task while v2/v3 state is owned by
// packetTask. They request a reset instead of clearing the state under the
// packet task's feet; packetTask applies it before decoding the next packet.
static std::atomic<bool> s_resetRequested{false};

void requestHandshakeReset()
{
  s_resetRequested.store(true, std::memory_order_release);
}

// onDisconnect runs on the NimBLE host task; the file-transfer ACK pacing
// state belongs to packetTask, so the reset is applied there between packets.
static std::atomic<bool> s_fileResetRequested{false};

void requestFileTransferReset()
{
  s_fileResetRequested.store(true, std::memory_order_release);
}

static void applyPendingFileTransferReset()
{
  if (s_fileResetRequested.exchange(false, std::memory_order_acq_rel)) {
    fileTransferReset();
  }
}

static void applyPendingHandshakeReset(SecureSession* session)
{
  if (!s_resetRequested.exchange(false, std::memory_order_acq_rel)) return;
  // The session key belongs to the connection that ended. Clearing it here,
  // on packetTask, keeps all key-state mutation on one task; onDisconnect used
  // to clear it from the NimBLE task while a handshake could still install one.
  if (session != nullptr) session->clearSessionKey();
  toothpaste::v2Reset();
  toothpaste::v3Reset();
  handshakeTransportReset();
}

// A rejected suite-2 message during PAIRING must leave the window open so the
// peer can retry without another long-press; elsewhere it drops the link.
static void rejectSuite2Handshake()
{
  const bool dropped = toothpaste::applySuite2Reject(
      stateManager->getState(),
      [] { toothpaste::v3Reset(); },
      [] { stateManager->setState(DROP); });
  if (!dropped) {
    BLE_LOGW(TAG, "Suite-2 handshake rejected; staying in PAIRING for retry");
  }
}

void handshakeTransportReset()
{
  if (s_handshakeLock == nullptr) {
    // Not initialized yet: nobody can be feeding fragments either.
    s_handshake.reset();
    return;
  }
  // A feed holds the lock only for a bounded memcpy; 50 ms is generous. If it
  // is still busy, skip the reset rather than racing the packet task — the
  // next fragment 0 (or the timeout poll) will clear the state.
  if (xSemaphoreTake(s_handshakeLock, pdMS_TO_TICKS(50)) == pdTRUE) {
    s_handshake.reset();
    xSemaphoreGive(s_handshakeLock);
  }
  else {
    BLE_LOGW(TAG, "Handshake reset skipped: reassembly lock busy");
  }
}

// File transfer ACK pacing: one notify per 8 chunks (or on the final chunk).
static uint32_t s_fileAckCount = 0;
static uint32_t s_fileExpected = 0;
// Whether this connection asked for staged transfers. A client without the
// flag gets the PSRAM-sized maxFile it was built for, even when the card could
// stage much more; its fixed store timeout cannot wait for a large copy.
static bool s_clientStreaming = false;

// Drop the ACK pacing state. Applied by packetTask after a BLE disconnect so
// the next connection does not inherit this one's chunk cadence.
void fileTransferReset()
{
  s_fileAckCount = 0;
  s_fileExpected = 0;
  s_clientStreaming = false;
}

static void put32le(uint8_t* p, uint32_t v)
{
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff);
  p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void put64le(uint8_t* p, uint64_t v)
{
  put32le(p, (uint32_t)(v & 0xffffffffu));
  put32le(p + 4, (uint32_t)(v >> 32));
}

// FILE_CAPS v1 carries 32-bit byte counts. Saturating instead of truncating
// turns "this card is bigger than the field" into the documented UINT32_MAX
// sentinel rather than a wrapped number the App would believe.
static uint32_t saturate32(uint64_t value)
{
  return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
}

// Returns false when the packet never reached a subscriber. notify() itself is
// void; ResponseCharacteristicCallbacks::onStatus() runs synchronously inside
// it and records the failure in responseNotifyFailed.
namespace {
class ResponseLock {
 public:
  ResponseLock()
  {
    if (s_responseLock != nullptr) {
      xSemaphoreTake(s_responseLock, portMAX_DELAY);
    }
  }
  ~ResponseLock()
  {
    if (s_responseLock != nullptr) {
      xSemaphoreGive(s_responseLock);
    }
  }
  ResponseLock(const ResponseLock&) = delete;
  ResponseLock& operator=(const ResponseLock&) = delete;
};
}  // namespace

static bool sendResponse(toothpaste_ResponsePacket_ResponseType responseType,
                         const uint8_t* challengeData, size_t challengeDataLen,
                         const uint8_t* fileData, size_t fileDataLen,
                         const uint8_t* handshakeData, size_t handshakeDataLen)
{
  ResponseLock response_lock;
  // Worst case if every field were set at once: challengeData (150) +
  // firmwareVersion (50) + fileData (64) + handshakeData (480) plus protobuf
  // framing. 800 keeps headroom and still fits the packet task stack.
  uint8_t buffer[800];
  pb_ostream_t stream = pb_ostream_from_buffer(buffer, sizeof(buffer));

  toothpaste_ResponsePacket responsePacket = toothpaste_ResponsePacket_init_default;
  strncpy(responsePacket.firmwareVersion, FIRMWARE_VERSION, sizeof(responsePacket.firmwareVersion) - 1);
  responsePacket.firmwareVersion[sizeof(responsePacket.firmwareVersion) - 1] = '\0';
  responsePacket.responseType = responseType;
  // Capability bitfield: 0 would mean v1 firmware. Old transmitters ignore
  // unknown fields; new ones read this from CHALLENGE. Read at runtime so a
  // failed identity load clears PQC_IDENTITY.
  responsePacket.caps = deviceCaps();
  if (responseType == toothpaste_ResponsePacket_ResponseType_CHALLENGE) {
    const uint16_t mtu = bleLinkConnected ? ble_att_mtu(bleConnId) : 0;
    const size_t fragmentBytes = handshakeFragmentPayloadForMtu(mtu);
    responsePacket.maxHandshakeFragmentBytes = static_cast<uint32_t>(fragmentBytes);
    BLE_LOGI(TAG, "CHALLENGE mtu=%u handshakeFragment=%u",
             (unsigned)mtu, (unsigned)fragmentBytes);
  }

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

  if (handshakeData != nullptr && handshakeDataLen > 0) {
    size_t copyLen = (handshakeDataLen < sizeof(responsePacket.handshakeData.bytes))
                         ? handshakeDataLen
                         : sizeof(responsePacket.handshakeData.bytes);
    memcpy(responsePacket.handshakeData.bytes, handshakeData, copyLen);
    responsePacket.handshakeData.size = copyLen;
  }

  if (!pb_encode(&stream, toothpaste_ResponsePacket_fields, &responsePacket)) {
    BLE_LOGE(TAG, "Encoding response packet failed: %s", PB_GET_ERROR(&stream));
    return false;
  }

  if (responseCharacteristic == nullptr) {
    BLE_LOGE(TAG, "Response characteristic not initialized");
    return false;
  }

  responseNotifyFailed = false;
  responseNotifyRetryable = false;
  responseNotifyErrorCode = 0;
  responseCharacteristic->setValue(buffer, stream.bytes_written);
  constexpr int64_t kNotifyRetryBudgetUs = 40 * 1000;
  const int64_t notifyDeadline = esp_timer_get_time() + kNotifyRetryBudgetUs;
  while (true) {
    responseCharacteristic->notify();
    if (!responseNotifyFailed) return true;
    if (!responseNotifyRetryable || esp_timer_get_time() >= notifyDeadline) break;
    // The controller has not drained the previous notifications yet. Wait
    // briefly and retry the same value; bounded so a permanently broken link
    // still fails explicitly.
    vTaskDelay(pdMS_TO_TICKS(2));
    responseNotifyFailed = false;
    responseNotifyRetryable = false;
    responseNotifyErrorCode = 0;
  }
  if (responseNotifyErrorCode != 0) {
    BLE_LOGE(TAG, "Response notify failed: type=%d len=%u gatt_rc=%lu",
             (int)responseType, (unsigned)stream.bytes_written,
             (unsigned long)responseNotifyErrorCode);
  } else {
    BLE_LOGE(TAG, "Response notify failed: type=%d len=%u", (int)responseType,
             (unsigned)stream.bytes_written);
  }
  return false;
}

void notifyResponsePacket(toothpaste_ResponsePacket_ResponseType responseType,
                          const uint8_t* challengeData, size_t challengeDataLen)
{
  (void)sendResponse(responseType, challengeData, challengeDataLen, nullptr, 0, nullptr, 0);
}

void notifyFileResponse(toothpaste_ResponsePacket_ResponseType responseType,
                        const uint8_t* fileData, size_t fileDataLen)
{
  (void)sendResponse(responseType, nullptr, 0, fileData, fileDataLen, nullptr, 0);
}

static bool notifyMtuTooSmall(uint16_t mtu)
{
  // The error itself is tiny, so it still fits a link that cannot carry a
  // handshake: u16le ATT MTU + u8 fragment budget.
  uint8_t detail[3] = {
    static_cast<uint8_t>(mtu & 0xff),
    static_cast<uint8_t>((mtu >> 8) & 0xff),
    static_cast<uint8_t>(toothpaste::kMaxHandshakeFragments),
  };
  return sendResponse(toothpaste_ResponsePacket_ResponseType_HANDSHAKE_MTU_TOO_SMALL,
                      nullptr, 0, nullptr, 0, detail, sizeof(detail));
}

void reportMtuTooSmall(uint16_t mtu)
{
  BLE_LOGE(TAG, "Handshake cannot fit the link (MTU %u, max %u fragments)",
           (unsigned)mtu, (unsigned)toothpaste::kMaxHandshakeFragments);
  notifyMtuTooSmall(mtu);
  stateManager->setState(DROP);
}

bool notifyHandshakeFragment(const uint8_t* iv, const uint8_t* ciphertext,
                             size_t ciphertextLen, const uint8_t* tag)
{
  if (iv == nullptr || ciphertext == nullptr || tag == nullptr) return false;
  if (ciphertextLen > 430) {
    BLE_LOGE(TAG, "Handshake fragment ciphertext too large: %u", (unsigned)ciphertextLen);
    return false;
  }

  // ResponsePacket has no separate iv/tag fields, so the blob is
  // iv(12) || ciphertext || tag(16). 12 + 430 + 16 = 458 <= 480.
  uint8_t blob[480];
  memcpy(blob, iv, SecureSession::IV_SIZE);
  memcpy(blob + SecureSession::IV_SIZE, ciphertext, ciphertextLen);
  memcpy(blob + SecureSession::IV_SIZE + ciphertextLen, tag, SecureSession::TAG_SIZE);
  size_t blobLen = SecureSession::IV_SIZE + ciphertextLen + SecureSession::TAG_SIZE;

  return sendResponse(toothpaste_ResponsePacket_ResponseType_HANDSHAKE_FRAGMENT,
                      nullptr, 0, nullptr, 0, blob, blobLen);
}

// Suite 2 carries a plaintext HandshakePacket fragment: the messages are
// covered by the handshake signatures and salt, not by a pre-shared key.
bool notifyHandshakePlain(const uint8_t* fragment, size_t fragmentLen)
{
  if (fragment == nullptr || fragmentLen == 0) return false;
  if (fragmentLen > 480) {
    BLE_LOGE(TAG, "Plain handshake fragment too large: %u", (unsigned)fragmentLen);
    return false;
  }
  return sendResponse(toothpaste_ResponsePacket_ResponseType_HANDSHAKE_FRAGMENT,
                      nullptr, 0, nullptr, 0, fragment, fragmentLen);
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

static void sendFileCaps(bool streaming_client)
{
  MscSpikeCaps caps = {};
  mscSpikeGetCaps(&caps);

  uint16_t mtu = bleLinkConnected ? ble_att_mtu(bleConnId) : 0;
  uint8_t txPhy = 0;
  uint8_t rxPhy = 0;
  if (bleLinkConnected) {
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

  // v1 prefix (22 B) is unchanged for old clients. v2 appends the real 64-bit
  // values plus the backend and flags; a client that only reads 22 bytes sees
  // saturated counts, which docs/PROTOCOL.md defines as "at least 4 GiB".
  uint8_t d[48] = {};
  d[0] = 2; // file protocol version
  d[1] = (txPhy == BLE_GAP_LE_PHY_2M) ? 2 : (txPhy != 0 ? 1 : 0);
  d[2] = (uint8_t)(mtu & 0xff);
  d[3] = (uint8_t)(mtu >> 8);
  d[4] = (uint8_t)(maxChunk & 0xff);
  d[5] = (uint8_t)(maxChunk >> 8);
  // A pre-0.17.0 client stages the whole file in memory and has a fixed 30 s
  // store timeout, so it must not be told about a staging-sized limit. The
  // honest ceiling is the PSRAM buffer; when that allocation failed there is no
  // number to give a legacy client, and 0 makes the App report the transfer as
  // unavailable instead of letting it run into that timeout.
  uint64_t reported_max = caps.max_file;
  if (!streaming_client) {
    if (caps.buffer_bytes == 0) {
      reported_max = 0;
    } else if (reported_max > caps.buffer_bytes) {
      reported_max = caps.buffer_bytes;
    }
  }
  put32le(d + 6, saturate32(caps.free_bytes));
  put32le(d + 10, saturate32(reported_max));
  put32le(d + 14, caps.buffer_bytes);
  put32le(d + 18, saturate32(caps.total_bytes));
  // v2 extension, offset 22: free u64, max_file u64, total u64, backend u8,
  // flags u8. 26 bytes, total 48, still below the 64-byte fileData cap.
  put64le(d + 22, caps.free_bytes);
  put64le(d + 30, reported_max);
  put64le(d + 38, caps.total_bytes);
  d[46] = caps.backend;
  d[47] = caps.flags;

  BLE_LOGI(TAG, "FILE_CAPS v2 mtu=%u phy=%u maxChunk=%u free=%llu maxFile=%llu "
           "buffer=%lu backend=%u flags=0x%02x",
           mtu, d[1], maxChunk, (unsigned long long)caps.free_bytes,
           (unsigned long long)reported_max, (unsigned long)caps.buffer_bytes,
           (unsigned)caps.backend, (unsigned)caps.flags);
  notifyFileResponse(toothpaste_ResponsePacket_ResponseType_FILE_CAPS, d, sizeof(d));
}

static uint8_t fileFormatErrorCode(int err)
{
  switch (err) {
    case storage::kStorageOk:
      return 0;
    case storage::kStorageErrNotReady:
      return 1;  // busy, no storage task, or the format permission is off
    case storage::kStorageErrNoMedium:
      return 2;
    case storage::kStorageErrIo:
      return 3;
    case storage::kStorageErrCrypto:
      return 4;
    case storage::kStorageErrUnsupported:
      return 5;
    case storage::kStorageErrNeedsFormat:
      return 6;
    case storage::kStorageErrForeign:
      return 7;
    case storage::kStorageErrNoVolume:
      return 8;
    case storage::kStorageErrInvalid:
      return 9;
    case storage::kStorageErrRange:
      return 10;
    default:
      return 0xff;
  }
}

// Local copy of the storage error names. The storage component compiles no
// sources in HID-only builds, so StorageErrorName() is not linkable there, and
// this response still has to be compiled into the shared packet path.
static const char* fileFormatErrorMessage(int err)
{
  switch (err) {
    case storage::kStorageOk:
      return "formatted";
    case storage::kStorageErrInvalid:
      return "invalid argument";
    case storage::kStorageErrNoMedium:
      return "no medium";
    case storage::kStorageErrNoVolume:
      return "no volume";
    case storage::kStorageErrForeign:
      return "foreign volume";
    case storage::kStorageErrNeedsFormat:
      return "needs format";
    case storage::kStorageErrIo:
      return "medium i/o failed";
    case storage::kStorageErrCrypto:
      return "crypto failed";
    case storage::kStorageErrUnsupported:
      return "unsupported";
    case storage::kStorageErrNotReady:
      return "not ready";
    case storage::kStorageErrRange:
      return "sector range outside the volume";
    default:
      return "unknown storage error";
  }
}

// FILE_FORMATTED fileData: status u8 (0 = ok), code u8, len u8, message. The
// message duplicates the code in words; the App shows it when it has no
// translation. Called from the storage task, so it must be safe to notify from
// a task that is not the packet task - NimBLE's notify is.
static void sendFileFormatted(int err)
{
  uint8_t d[64] = {};
  d[0] = err == storage::kStorageOk ? 0 : 1;
  d[1] = fileFormatErrorCode(err);
  const char* msg = fileFormatErrorMessage(err);
  size_t len = strlen(msg);
  if (len > sizeof(d) - 3) len = sizeof(d) - 3;
  d[2] = (uint8_t)len;
  memcpy(d + 3, msg, len);
  notifyFileResponse(toothpaste_ResponsePacket_ResponseType_FILE_FORMATTED, d,
                     3 + len);
}

// Storage task -> BLE. A card switch can happen with nobody connected; the
// notify then fails harmlessly and the next FILE_CAPS request re-synchronises.
static void storageEvent(void*, int event, int error)
{
  if (event == kMscSpikeVolumeChanged) {
    // Unsolicited: reuse what this connection asked for.
    sendFileCaps(s_clientStreaming);
  } else if (event == kMscSpikeFormatFinished) {
    sendFileFormatted(error);
  }
}

void fileTransferInit()
{
  mscSpikeSetEventSink(&storageEvent, nullptr);
}

// A packet arrived with a cryptoSuite this firmware does not implement.
// Notify once per connection and drop the packet — never downgrade silently.
static void reportUnsupportedSuite(uint32_t suite)
{
  BLE_LOGE(TAG, "Unsupported cryptoSuite=%lu, packet dropped",
           (unsigned long)suite);
  if (!unsupportedSuiteNotified) {
    unsupportedSuiteNotified = true;
    notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_UNSUPPORTED_SUITE,
                         nullptr, 0);
  }
  stateManager->setState(DROP);
}

// A fragment that cannot be accepted voids the whole message. docs/PROTOCOL.md
// requires a dropped message to be cleared and never resumed, and both client
// implementations reset their reassembler on any error. Every rejection path
// before feed() must call this; feed() itself already resets on kError.
static void discardPartialHandshake()
{
  if (!lockHandshake()) {
    // Only possible when the mutex was never created; feed() cannot have run
    // either, so there is no partial message to clear.
    BLE_LOGE(TAG, "HANDSHAKE reassembly lock unavailable; partial message kept");
    return;
  }
  if (s_handshake.active()) {
    BLE_LOGW(TAG, "HANDSHAKE partial message discarded");
  }
  s_handshake.reset();
  unlockHandshake();
}

// Decrypt one HANDSHAKE_PACKET fragment and feed the reassembler. Only
// accepted while a v2 handshake is in progress; fragments are protected with
// K0, not the session key. A completed KEM_CT installs K_sess.
static void handleHandshakeFragment(toothpaste_DataPacket* packet, SecureSession* session)
{
  if (!toothpaste::v2Offered()) {
    BLE_LOGW(TAG, "HANDSHAKE_PACKET ignored: no v2 handshake in progress");
    return;
  }
  if (packet->cryptoSuite != 0) {
    discardPartialHandshake();
    reportUnsupportedSuite(packet->cryptoSuite);
    return;
  }

  // dataLen is sender-controlled. Decryption uses encryptedData.size, so a
  // larger dataLen would make pb_decode read past the decrypted bytes.
  if (packet->dataLen > packet->encryptedData.size) {
    BLE_LOGW(TAG, "HANDSHAKE dataLen=%lu exceeds ciphertext=%u, dropped",
             (unsigned long)packet->dataLen, (unsigned)packet->encryptedData.size);
    discardPartialHandshake();
    return;
  }

  // encryptedData is at most 460 B; the plaintext is exactly that long, so
  // 480 B leaves headroom for the largest allowed ciphertext.
  uint8_t plaintext[480];
  if (!toothpaste::v2DecryptFragment(session, packet, plaintext, sizeof(plaintext))) {
    BLE_LOGE(TAG, "HANDSHAKE fragment decryption failed");
    discardPartialHandshake();
    if (!decryptFailedNotified) {
      decryptFailedNotified = true;
      notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_DECRYPT_FAILED,
                           nullptr, 0);
    }
    stateManager->setState(DROP);
    return;
  }

  toothpaste_HandshakePacket fragment = toothpaste_HandshakePacket_init_default;
  // encryptedData.size, not dataLen: decryption output length is fixed by the
  // ciphertext length, and dataLen is sender-controlled.
  pb_istream_t stream = pb_istream_from_buffer(plaintext,
                                               packet->encryptedData.size);
  if (!pb_decode(&stream, toothpaste_HandshakePacket_fields, &fragment)) {
    BLE_LOGE(TAG, "HANDSHAKE protobuf decode failed: %s", PB_GET_ERROR(&stream));
    discardPartialHandshake();
    return;
  }

  if (fragment.type > 0xFF) {
    BLE_LOGW(TAG, "HANDSHAKE type=%lu out of range, dropped",
             (unsigned long)fragment.type);
    discardPartialHandshake();
    return;
  }

  uint32_t now = handshakeNowMs();
  if (!lockHandshake()) {
    BLE_LOGE(TAG, "HANDSHAKE reassembly lock unavailable, fragment dropped");
    return;
  }

  auto result = s_handshake.feed(
    (uint8_t)fragment.type, fragment.fragIndex, fragment.fragCount,
    fragment.data.bytes, fragment.data.size, now);

  if (result == toothpaste::HandshakeReassembler::Result::kComplete) {
    BLE_LOGI(TAG, "HANDSHAKE complete type=%u bytes=%u fragments=%u",
             (unsigned)fragment.type, (unsigned)s_handshake.messageSize(),
             (unsigned)fragment.fragCount);
    if (!toothpaste::v2HandleMessage(session, (uint8_t)fragment.type,
                                     s_handshake.messageData(),
                                     s_handshake.messageSize())) {
      BLE_LOGE(TAG, "v2 handshake message rejected");
      stateManager->setState(DROP);
    }
    s_handshake.reset();
  }
  else if (result == toothpaste::HandshakeReassembler::Result::kError) {
    BLE_LOGW(TAG, "HANDSHAKE fragment rejected type=%u frag=%lu/%lu len=%u",
             (unsigned)fragment.type, (unsigned long)fragment.fragIndex,
             (unsigned long)fragment.fragCount, (unsigned)fragment.data.size);
  }
  else {
    if (shouldLogFragment(fragment.fragIndex)) {
      BLE_LOGD(TAG, "HANDSHAKE fragment type=%u frag=%lu/%lu len=%u buffered=%u",
               (unsigned)fragment.type, (unsigned long)fragment.fragIndex,
               (unsigned long)fragment.fragCount, (unsigned)fragment.data.size,
               (unsigned)s_handshake.messageSize());
    }
  }

  unlockHandshake();
}

// Suite 2 fragments are plaintext HandshakePackets: the handshake signatures
// and salt cover them, and no key exists yet to encrypt them with.
static void handleV3Fragment(toothpaste_DataPacket* packet, SecureSession* session)
{
  if (packet->cryptoSuite != 2) {
    BLE_LOGW(TAG, "Suite-2 handshake fragment with cryptoSuite=%lu dropped",
             (unsigned long)packet->cryptoSuite);
    discardPartialHandshake();
    rejectSuite2Handshake();
    return;
  }

  if (packet->dataLen > packet->encryptedData.size) {
    BLE_LOGW(TAG, "Suite-2 dataLen=%lu exceeds payload=%u, dropped",
             (unsigned long)packet->dataLen, (unsigned)packet->encryptedData.size);
    discardPartialHandshake();
    return;
  }

  toothpaste_HandshakePacket fragment = toothpaste_HandshakePacket_init_default;
  pb_istream_t stream = pb_istream_from_buffer(packet->encryptedData.bytes,
                                               packet->encryptedData.size);
  if (!pb_decode(&stream, toothpaste_HandshakePacket_fields, &fragment)) {
    BLE_LOGE(TAG, "Suite-2 handshake decode failed: %s", PB_GET_ERROR(&stream));
    discardPartialHandshake();
    return;
  }

  if (fragment.type > 0xFF) {
    BLE_LOGW(TAG, "Suite-2 handshake type=%lu out of range, dropped",
             (unsigned long)fragment.type);
    discardPartialHandshake();
    return;
  }

  uint32_t now = handshakeNowMs();
  if (!lockHandshake()) {
    BLE_LOGE(TAG, "Suite-2 reassembly lock unavailable, fragment dropped");
    return;
  }

  auto result = s_handshake.feed(
    (uint8_t)fragment.type, fragment.fragIndex, fragment.fragCount,
    fragment.data.bytes, fragment.data.size, now);

  if (result == toothpaste::HandshakeReassembler::Result::kComplete) {
    // Copy the message out before releasing the reassembly lock: v3HandleMessage
    // notifies the response characteristic (KEM_PUB/BOARD_SIG) and can block
    // for a few hundred milliseconds. Keep the lock out of that path.
    //
    // The copy is bounded by the largest legitimate suite-2 message (3309 B
    // signature); the transport itself accepts up to 8192 B, so an oversized
    // message is rejected here instead of overflowing the buffer.
    static uint8_t s_v3Message[toothpaste::kV3MaxMessageBytes];
    const size_t messageLen = s_handshake.messageSize();
    if (messageLen > sizeof(s_v3Message)) {
      BLE_LOGE(TAG, "Suite-2 message %u B exceeds %u B copy buffer, dropped",
               (unsigned)messageLen, (unsigned)sizeof(s_v3Message));
      s_handshake.reset();
      unlockHandshake();
      rejectSuite2Handshake();
      return;
    }
    memcpy(s_v3Message, s_handshake.messageData(), messageLen);
    s_handshake.reset();
    unlockHandshake();

    BLE_LOGI(TAG, "Suite-2 handshake complete type=%u bytes=%u fragments=%u",
             (unsigned)fragment.type, (unsigned)messageLen,
             (unsigned)fragment.fragCount);
    if (!toothpaste::v3HandleMessage(session, (uint8_t)fragment.type,
                                     s_v3Message, messageLen)) {
      BLE_LOGE(TAG, "Suite-2 handshake message rejected");
      rejectSuite2Handshake();
    }
    else if (toothpaste::v3ActiveCurrent(session)) {
      // CLIENT_SIG completed: a deferred pairing has been committed and the
      // session key installed. Leave the PAIRING state only now.
      stateManager->setState(READY);
    }
    return;
  }
  else if (result == toothpaste::HandshakeReassembler::Result::kError) {
    BLE_LOGW(TAG, "Suite-2 fragment rejected type=%u frag=%lu/%lu len=%u",
             (unsigned)fragment.type, (unsigned long)fragment.fragIndex,
             (unsigned long)fragment.fragCount, (unsigned)fragment.data.size);
  }
  else {
    if (shouldLogFragment(fragment.fragIndex)) {
      BLE_LOGD(TAG, "Suite-2 fragment type=%u frag=%lu/%lu len=%u buffered=%u",
               (unsigned)fragment.type, (unsigned long)fragment.fragIndex,
               (unsigned long)fragment.fragCount, (unsigned)fragment.data.size,
               (unsigned)s_handshake.messageSize());
    }
  }

  unlockHandshake();
}

// Current session as the data gate sees it. v2/v3 "active" means K_sess is
// installed; "blocks" covers an in-progress or failed handshake.
static toothpaste::SessionSuite currentSessionSuite(SecureSession* session)
{
  if (session != nullptr && session->pairingCommitDeferred()) {
    return toothpaste::SessionSuite::kBlocked;
  }
  if (toothpaste::v3Active()) return toothpaste::SessionSuite::kV3;
  if (toothpaste::v2Active()) return toothpaste::SessionSuite::kV2;
  // v3BlocksData/v2BlocksData already cover "in progress" and "failed".
  if (toothpaste::v3BlocksData() || toothpaste::v2BlocksData()) {
    return toothpaste::SessionSuite::kBlocked;
  }
  return toothpaste::SessionSuite::kNone;
}

// Decrypt a data packet and dispatch its payload to the appropriate HID function
void decryptSendString(toothpaste_DataPacket* packet, SecureSession* session)
{
  int64_t t0 = esp_timer_get_time();

  // Max encryptedData is 460 B at MTU 517; keep a little headroom.
  uint8_t decrypted_bytes[480];
  toothpaste::ScopedZero wipeDecryptedBytes{decrypted_bytes, sizeof(decrypted_bytes)};
  toothpaste_EncryptedData decrypted = toothpaste_EncryptedData_init_default;
  toothpaste::ScopedZero wipeDecryptedStruct{&decrypted, sizeof(decrypted)};

  int ret = session->decrypt(packet, decrypted_bytes, sizeof(decrypted_bytes),
                             clientPubKey);
  int64_t decryptUs = esp_timer_get_time() - t0;

  if (ret != 0) {
    BLE_LOGE(TAG, "Decryption failed (err %d)", ret);
    // Tell the client its key doesn't match ours; only notify once per
    // connection, key-mismatch traffic comes in bursts when keys disagree
    if (!decryptFailedNotified) {
      decryptFailedNotified = true;
      notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_DECRYPT_FAILED, nullptr, 0);
    }
    stateManager->setState(DROP);
    return;
  }

  // The plaintext length is encryptedData.size (decrypt() writes exactly that
  // many bytes). dataLen is a sender-controlled proto field and must not be
  // used as a readable length, or pb_decode walks off the buffer.
  pb_istream_t stream = pb_istream_from_buffer(decrypted_bytes,
                                               packet->encryptedData.size);
  if (!pb_decode(&stream, toothpaste_EncryptedData_fields, &decrypted)) {
    BLE_LOGE(TAG, "Protobuf decode failed: %s", PB_GET_ERROR(&stream));
    return;
  }

  // Second gate, per payload: VERIFY is always allowed (it is what sets the
  // flag); everything that can move the host needs a verified v2/suite-2
  // session. v1 sessions are exempt — pre-0.10.0 clients never send VERIFY.
  toothpaste::PayloadClass payloadClass = toothpaste::PayloadClass::kHid;
  switch (decrypted.which_packetData) {
    case toothpaste_EncryptedData_verifyPacket_tag:
      payloadClass = toothpaste::PayloadClass::kVerify;
      break;
    case toothpaste_EncryptedData_fileBeginPacket_tag:
    case toothpaste_EncryptedData_fileChunkPacket_tag:
    case toothpaste_EncryptedData_fileEndPacket_tag:
    case toothpaste_EncryptedData_fileAbortPacket_tag:
    case toothpaste_EncryptedData_fileCapsRequest_tag:
    case toothpaste_EncryptedData_fileClearRequest_tag:
    case toothpaste_EncryptedData_fileFormatRequest_tag:
      payloadClass = toothpaste::PayloadClass::kFile;
      break;
    case toothpaste_EncryptedData_renamePacket_tag:
      payloadClass = toothpaste::PayloadClass::kDeviceControl;
      break;
    default:
      payloadClass = toothpaste::PayloadClass::kHid;
      break;
  }
  const toothpaste::SessionSuite sessionSuite = currentSessionSuite(session);
  if (toothpaste::payloadGate(session->sessionVerified(), sessionSuite,
                              payloadClass) != toothpaste::DataGate::kAccept) {
    BLE_LOGW(TAG, "Payload dropped: session key not verified (tag=%d)",
             (int)decrypted.which_packetData);
    stateManager->setState(DROP);
    return;
  }
  if (sessionSuite == toothpaste::SessionSuite::kNone) {
    // v1 sessions have no VERIFY packet; a packet that decrypted with the
    // stored-key session proves the peer, so refresh the LRU once here.
    session->touchSessionLabel();
  }

  stateManager->setState(READY);

  switch (decrypted.which_packetData) {
    case toothpaste_EncryptedData_keyboardPacket_tag:
    {
      auto& kp = decrypted.packetData.keyboardPacket;
      // The message is user input. Keep its length for flow checks; the
      // contents never belong in a log that may be handed to an assistant.
      BLE_LOGD(TAG, "KEYBOARD  decrypt=%lldus  len=%lu  slow=%d",
        decryptUs, (unsigned long)kp.length, packet->slowMode);
      sendString(kp.message, kp.length, packet->slowMode);
      break;
    }

    case toothpaste_EncryptedData_keycodePacket_tag:
    {
      auto& kc = decrypted.packetData.keycodePacket;
      // Same rule as KEYBOARD: the codes are the user's keystrokes.
      BLE_LOGD(TAG, "KEYCODE   decrypt=%lldus  slow=%d", decryptUs, packet->slowMode);
      sendKeycode(kc.code.bytes, packet->slowMode, true);
      break;
    }

    case toothpaste_EncryptedData_mousePacket_tag:
    {
      auto& mp = decrypted.packetData.mousePacket;
      size_t frames = 0;
      // num_frames is a uint32 field with no relation to frames[20]; acting on
      // it indexes past the array (HIGH bound) and, at >= 256, keeps an 8-bit
      // loop counter inside the array forever. Reject inconsistent packets.
      if (!toothpaste::mouseFramesUsable(mp.num_frames, mp.frames_count, &frames)) {
        BLE_LOGW(TAG, "MOUSE     rejected: num_frames=%lu frames_count=%u",
                 (unsigned long)mp.num_frames, (unsigned)mp.frames_count);
        stateManager->setState(DROP);
        break;
      }
      BLE_LOGD(TAG, "MOUSE     decrypt=%lldus  frames=%u  L=%ld R=%ld M=%ld wheel=%ld",
        decryptUs, (unsigned)frames, mp.l_click, mp.r_click, mp.m_click, mp.wheel);
      moveMouse(mp);
      break;
    }

    case toothpaste_EncryptedData_consumerControlPacket_tag:
    {
      auto& cp = decrypted.packetData.consumerControlPacket;
      size_t codes = 0;
      // length is a peer-controlled field with no relation to code[10];
      // acting on it indexed past the array and blocked the packet task for a
      // delay per bogus entry. Reject inconsistent packets.
      if (!toothpaste::consumerControlCodesUsable(cp.length, cp.code_count, &codes)) {
        BLE_LOGW(TAG, "CONSUMER  rejected: length=%lu code_count=%u",
                 (unsigned long)cp.length, (unsigned)cp.code_count);
        stateManager->setState(DROP);
        break;
      }
      char codebuf[64] = {};
      int cpos = 0;
      for (size_t i = 0; i < codes && cpos < (int)sizeof(codebuf) - 7; i++)
        cpos += snprintf(codebuf + cpos, sizeof(codebuf) - cpos, "0x%04lX ", (unsigned long)cp.code[i]);
      BLE_LOGD(TAG, "CONSUMER  decrypt=%lldus  count=%u  codes=%s", decryptUs, (unsigned)codes, codebuf);
      consumerControlPress(cp);
      break;
    }

    case toothpaste_EncryptedData_mouseJigglePacket_tag:
    {
      bool enable = decrypted.packetData.mouseJigglePacket.enable;
      BLE_LOGD(TAG, "JIGGLE    decrypt=%lldus  state=%s", decryptUs, enable ? "ON" : "OFF");
      enable ? startJiggle() : stopJiggle();
      break;
    }

    case toothpaste_EncryptedData_verifyPacket_tag:
    {
      auto& vp = decrypted.packetData.verifyPacket;
      BLE_LOGD(TAG, "VERIFY    decrypt=%lldus  nonce=%ub  transcript=%ub",
               decryptUs, (unsigned)vp.nonce.size, (unsigned)vp.transcriptHash.size);
      // v3/v2 bind VERIFY to the handshake transcript; a mismatch means the
      // two sides saw different messages. Stay silent: the client's VERIFY
      // timeout reports the failure.
      if (toothpaste::v3Active()) {
        if (!toothpaste::v3VerifyTranscript(vp.transcriptHash.bytes,
                                           vp.transcriptHash.size)) {
          BLE_LOGE(TAG, "VERIFY suite-2 transcript mismatch (len=%u)",
                   (unsigned)vp.transcriptHash.size);
          stateManager->setState(DROP);
          break;
        }
      }
      else if (toothpaste::v2Active()) {
        if (!toothpaste::v2VerifyTranscript(vp.transcriptHash.bytes,
                                            vp.transcriptHash.size)) {
          BLE_LOGE(TAG, "VERIFY transcript mismatch (len=%u)",
                   (unsigned)vp.transcriptHash.size);
          stateManager->setState(DROP);
          break;
        }
      }
      else if (vp.transcriptHash.size != 0) {
        BLE_LOGW(TAG, "VERIFY carries a transcript hash without an active v2/v3 session");
        stateManager->setState(DROP);
        break;
      }
      // GCM success already proves both sides derived the same key, so the
      // nonce is echoed in the clear — it only signals "decryption works".
      // Reaching here means this connection proved possession of K_sess; that
      // is what unlocks the HID/file branches for the rest of the session.
      session->markSessionVerified();
      notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PONG, vp.nonce.bytes, vp.nonce.size);
      break;
    }

    case toothpaste_EncryptedData_renamePacket_tag:
    {
      auto& rp = decrypted.packetData.renamePacket;
      BLE_LOGD(TAG, "RENAME    decrypt=%lldus", decryptUs);
      String oldName;
      if (!session->getDeviceName(oldName) || oldName.length() == 0) {
        oldName = BLE_DEVICE_DEFAULT_NAME;
      }
      int renameRet = session->setDeviceName(rp.message);
      BLE_LOGI(TAG, "RENAME old=\"%s\" new=\"%s\" status=%d",
               oldName.c_str(), rp.message, renameRet);
      BLE_LOGI(TAG, "restart reason=rename");
      esp_restart();
      break;
    }

    case toothpaste_EncryptedData_fileBeginPacket_tag:
    {
      auto& fp = decrypted.packetData.fileBeginPacket;
      char err[64] = {};
      // Since 0.17.0 the digest may arrive with FILE_END instead, so a
      // streaming client does not have to read the file twice. Any other
      // length is a malformed packet, not the other shape.
      if (fp.sha256.size != 0 && fp.sha256.size != 32) {
        sendFileError(fp.transferId, 1, "sha256 must be 32 bytes");
        break;
      }
      const uint8_t* sha = fp.sha256.size == 32 ? fp.sha256.bytes : nullptr;
      if (!mscSpikeBeginTransfer(fp.transferId, fp.name, fp.size, sha, fp.offset,
                                 err, sizeof(err))) {
        sendFileError(fp.transferId, 2, err);
        break;
      }
      s_fileAckCount = 0;
      s_fileExpected = fp.size;
      // The name is user data, so it stays out of the log. id, size and resume
      // offset already let the client's record be matched to this line.
      BLE_LOGI(TAG, "FILE_BEGIN id=%lu name_len=%u size=%lu offset=%lu",
               (unsigned long)fp.transferId, (unsigned)strlen(fp.name),
               (unsigned long)fp.size, (unsigned long)fp.offset);
      // The ACK echoes the offset the firmware will continue from, which is 0
      // for a new transfer and the staged offset for a resume.
      sendFileAck(fp.transferId, fp.offset, 1);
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
        // The offset the client may resume from has to be backed by staged
        // bytes, so the journal is written before the ACK leaves. On the PSRAM
        // path this is a no-op and the ACK is pure progress.
        uint32_t resumable = received;
        char cp_err[64] = {};
        if (!mscSpikeCheckpointTransfer(fc.transferId, &resumable, cp_err,
                                        sizeof(cp_err))) {
          sendFileError(fc.transferId, 3, cp_err);
          break;
        }
        sendFileAck(fc.transferId, resumable, 0);
      }
      break;
    }

    case toothpaste_EncryptedData_fileEndPacket_tag:
    {
      auto& fe = decrypted.packetData.fileEndPacket;
      char err[64] = {};
      s_fileAckCount = 0;
      s_fileExpected = 0;
      if (fe.sha256.size != 0 && fe.sha256.size != 32) {
        sendFileError(fe.transferId, 4, "sha256 must be 32 bytes");
        break;
      }
      const uint8_t* sha = fe.sha256.size == 32 ? fe.sha256.bytes : nullptr;
      if (!mscSpikeEndTransfer(fe.transferId, sha, err, sizeof(err))) {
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
      // Only report an abort for a transfer that was actually cancelled. A
      // late ABORT (client timeout fired after the store already finished, or
      // a batch of leftover chunks from the previous transfer) must not turn a
      // success into "aborted": the file is on the volume either way.
      const bool cancelled = mscSpikeAbortTransfer(fa.transferId);
      // The ACK counters are unrelated to whether anything was cancelled.
      s_fileAckCount = 0;
      s_fileExpected = 0;
      sendFileError(fa.transferId, cancelled ? 0x10 : 0x11,
                    cancelled ? "aborted" : "no active transfer");
      break;
    }

    case toothpaste_EncryptedData_fileCapsRequest_tag:
      s_clientStreaming = decrypted.packetData.fileCapsRequest.streaming;
      sendFileCaps(s_clientStreaming);
      break;

    case toothpaste_EncryptedData_fileClearRequest_tag:
    {
      char err[64] = {};
      uint8_t status = mscSpikeClearUploads(err, sizeof(err));
      uint8_t d[1] = {status};
      notifyFileResponse(toothpaste_ResponsePacket_ResponseType_FILE_CLEARED, d, sizeof(d));
      break;
    }

    case toothpaste_EncryptedData_fileFormatRequest_tag:
    {
      auto& ff = decrypted.packetData.fileFormatRequest;
      if (!ff.confirm) {
        // A request without the explicit confirmation is not a user decision.
        // Refuse it before the storage task ever sees it.
        BLE_LOGW(TAG, "FILE_FORMAT refused: confirm=false");
        sendFileFormatted(storage::kStorageErrInvalid);
        break;
      }
      // Queued; FILE_FORMATTED arrives from the storage task when the card and
      // the USB volume are done. A queue full or a build without the feature
      // answers immediately so the App does not wait for its long timeout.
      if (!mscSpikeRequestFormatSd(ff.secureErase)) {
        BLE_LOGW(TAG, "FILE_FORMAT refused: storage task unavailable or busy");
        sendFileFormatted(storage::kStorageErrNotReady);
        break;
      }
      BLE_LOGI(TAG, "FILE_FORMAT queued secure=%d", ff.secureErase ? 1 : 0);
      break;
    }

    default:
      BLE_LOGW(TAG, "UNKNOWN   decrypt=%lldus  tag=%d", decryptUs, decrypted.which_packetData);
      break;
  }
}

// Persistent RTOS task: receives raw BLE packets, decodes protobuf, routes to auth or data path
void packetTask(void* params)
{
  SecureSession* session = static_cast<SecureSession*>(params);
  RawPacket pkt;

  while (true) {
    // Apply a reset requested by onConnect/onDisconnect before touching any
    // packet, including one that arrived while the task was blocked here.
    applyPendingHandshakeReset(session);
    mscSpikeApplyPendingAbort();
    applyPendingFileTransferReset();

    // Bounded wait instead of portMAX_DELAY so a half-reassembled handshake
    // message is released once its deadline passes even if no more fragments
    // arrive. Waking 10x/s costs nothing measurable.
    if (xQueueReceive(packetQueue, &pkt, pdMS_TO_TICKS(100)) == pdTRUE) {
      // A reset can land between the check above and this receive.
      applyPendingHandshakeReset(session);
      mscSpikeApplyPendingAbort();
      applyPendingFileTransferReset();
      int64_t t0 = esp_timer_get_time();

      toothpaste_DataPacket toothPacket = toothpaste_DataPacket_init_default;
      pb_istream_t istream = pb_istream_from_buffer(pkt.data, pkt.len);
      if (!pb_decode(&istream, toothpaste_DataPacket_fields, &toothPacket)) {
        BLE_LOGE(TAG, "Outer decode failed: %s", PB_GET_ERROR(&istream));
        stateManager->setState(DROP);
      }
      else if (toothPacket.packetID == toothpaste_DataPacket_PacketID_DATA_PACKET) {
        BLE_LOGD(TAG, "DATA  raw=%uB  payload=%luB  slow=%d  suite=%lu  pkt=%ld/%ld",
          pkt.len, (unsigned long)toothPacket.dataLen, toothPacket.slowMode,
          (unsigned long)toothPacket.cryptoSuite,
          toothPacket.packetNumber, toothPacket.totalPackets);
        // One gate for all three session states. Before this, every path reached
        // decryptSendString() without asking whether a key existed, so a packet
        // sealed with the zero-filled aesKey passed GCM and drove HID.
        switch (toothpaste::dataGate(session->hasSessionKey(),
                                     toothPacket.cryptoSuite,
                                     currentSessionSuite(session))) {
          case toothpaste::DataGate::kAccept:
            decryptSendString(&toothPacket, session);
            break;
          case toothpaste::DataGate::kNoSessionKey:
            BLE_LOGW(TAG, "DATA dropped: no session key on this connection");
            stateManager->setState(DROP);
            break;
          case toothpaste::DataGate::kSessionUnverified:
            // Only reachable from payloadGate(); kept for exhaustiveness.
            BLE_LOGW(TAG, "DATA dropped: session key not verified");
            stateManager->setState(DROP);
            break;
          case toothpaste::DataGate::kHandshakeBlocked:
            BLE_LOGW(TAG, "PQC handshake incomplete: data packet dropped");
            stateManager->setState(DROP);
            break;
          case toothpaste::DataGate::kDowngrade:
            BLE_LOGW(TAG, "Suite session: suite=%lu data dropped (downgrade attempt)",
                     (unsigned long)toothPacket.cryptoSuite);
            stateManager->setState(DROP);
            break;
          case toothpaste::DataGate::kUnsupportedSuite:
            reportUnsupportedSuite(toothPacket.cryptoSuite);
            break;
        }
      }
      else if (toothPacket.packetID == toothpaste_DataPacket_PacketID_AUTH_PACKET) {
        // Log correlation only: the client's `s<n>` id for this connection,
        // printed on every first-party line from here to the disconnect line.
        // It is not authenticated and no branch below may read it
        // (docs/OBSERVABILITY.md). 0 means the client sent none -> `s=-`.
        bleSetLogSession(toothPacket.clientSessionId);
        // cryptoSuite on AUTH is the client's handshake intent:
        //   0 = legacy session, 1 = request the v2 hybrid handshake,
        //   2 = request the suite-2 pure-PQC handshake.
        if (toothPacket.cryptoSuite > 2) {
          reportUnsupportedSuite(toothPacket.cryptoSuite);
        }
        else if (toothPacket.cryptoSuite == 2) {
          session->clearSessionKey();
          toothpaste::v2Reset();
          toothpaste::v3Reset();
          handshakeTransportReset();
          BLE_LOGD(TAG, "AUTH  raw=%uB  mode=suite-2  pairing=%d",
                   pkt.len, stateManager->getState() == PAIRING);
          beginSuite2Auth(&toothPacket, session);
        }
        else {
          session->clearSessionKey();
          toothpaste::v3Reset();
          toothpaste::v2Reset();
          bool pairing = (stateManager->getState() == PAIRING);
          bool wantV2 = (toothPacket.cryptoSuite == 1);
          if (pairing) {
            // Batch 5 retires ECDH pairing: new registrations require suite 2.
            // Existing v1/v2 registrations still reconnect through the other
            // branch below.
            BLE_LOGW(TAG, "v1/v2 pairing retired; re-pair with a suite-2 client");
            notifyResponsePacket(toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN,
                                 nullptr, 0);
            stateManager->setState(UNPAIRED);
          }
          else {
            BLE_LOGD(TAG, "AUTH  raw=%uB  mode=RECONNECT  wantV2=%d",
                     pkt.len, wantV2);
            bool ok = authenticateClient(&toothPacket, session);
            if (ok && wantV2) {
              if (!toothpaste::v2Offer(session)) {
                BLE_LOGE(TAG, "v2 handshake offer failed; this connection will not accept data");
              }
            }
          }
        }
      }
      else if (toothPacket.packetID == toothpaste_DataPacket_PacketID_HANDSHAKE_PACKET) {
        BLE_LOGD(TAG, "HANDSHAKE raw=%uB frag=%lu/%lu suite=%lu",
          pkt.len, (unsigned long)toothPacket.packetNumber,
          (unsigned long)toothPacket.totalPackets,
          (unsigned long)toothPacket.cryptoSuite);
        if (toothpaste::v3HandshakeActive()) {
          handleV3Fragment(&toothPacket, session);
        }
        else if (toothpaste::v3Active()) {
          BLE_LOGW(TAG, "HANDSHAKE_PACKET after suite-2 completion, dropped");
          discardPartialHandshake();
          stateManager->setState(DROP);
        }
        else {
          handleHandshakeFragment(&toothPacket, session);
        }
      }
      else {
        // Future packet IDs are expected to be ignored, matching old firmware.
        BLE_LOGD(TAG, "UNKNOWN packetID=%d, ignored", (int)toothPacket.packetID);
      }

      BLE_LOGD(TAG, "Task cycle: %lld us", esp_timer_get_time() - t0);
    }

    // Release a handshake message that never completed within the deadline.
    if (lockHandshake()) {
      if (s_handshake.poll(handshakeNowMs())) {
        BLE_LOGW(TAG, "HANDSHAKE reassembly timeout (%u ms), partial message dropped",
                 (unsigned)toothpaste::HandshakeReassembler::kTimeoutMs);
      }
      unlockHandshake();
    }

    // Overall suite-2 stall guard. Individual messages still use the 5 s
    // reassembly timeout above; this stops a peer from holding the connection
    // in a half-finished handshake indefinitely.
    toothpaste::v3Poll(handshakeNowMs());

    // Same overall guard for the v2 hybrid: KEM_CT must arrive within 15 s.
    toothpaste::v2Poll(session, handshakeNowMs());
  }
}
