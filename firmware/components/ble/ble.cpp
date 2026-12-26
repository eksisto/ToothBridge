#include "ble.h"
#include "ble_v2.h"
#include "ble_v3.h"
#include "NeoPixelRMT.h"
#include "StateManager.h"
#include "espHID.h"
#include "mscSpike.h"
#include "pqc_identity.h"
#include "pqc_worker.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <bootloader_random.h>
#include <cstdio>

#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "services/gap/ble_svc_gap.h"

// Global definitions — declared extern in ble.h for use by ble_auth.cpp and ble_dispatch.cpp
BLEServer*         bluServer              = NULL;
BLECharacteristic* inputCharacteristic    = NULL;
BLECharacteristic* responseCharacteristic = NULL;
BLECharacteristic* macCharacteristic      = NULL;

QueueHandle_t packetQueue  = xQueueCreate(32, sizeof(RawPacket));
bool          manualDisconnect = false;

char   clientPubKey[BLE_CLIENT_PUBKEY_B64_SIZE];
size_t clientPubKeyLen = 0;
uint16_t bleConnId = 0;
// NimBLE assigns connection handles from 0 upwards, so a handle cannot double
// as the "no connection" sentinel. Every guard that needs "is a link up?"
// asks this flag; bleConnId is only valid while it is true.
bool bleLinkConnected = false;

// Set when a DECRYPT_FAILED notification has been sent for the current
// connection; reset on disconnect so the next connection can report again
bool decryptFailedNotified = false;

// Same throttle for UNSUPPORTED_SUITE: a client stuck on an unknown suite
// would otherwise trigger one notify per packet.
bool unsupportedSuiteNotified = false;

// Set by ResponseCharacteristicCallbacks::onStatus() when notify() could not
// deliver the packet. Read by sendResponse() right after notify() returns.
bool responseNotifyFailed = false;
// True when the failure is transient mbuf exhaustion (BLE_HS_ENOMEM) worth a
// bounded retry. Other GATT errors are permanent and fail immediately.
bool responseNotifyRetryable = false;
// NimBLE GATT status code from the last failed notify, for the final log line.
uint32_t responseNotifyErrorCode = 0;

// Text form of the client's `s<n>` log id. Written only when a connection starts
// (none), when AUTH carries one, and when the connection ends; every first-party
// line reads it. The buffer always holds a terminated string, so a reader never
// runs past the NUL. A line printed while one of those transitions is being
// written can show a mix of the old and new digits. Only the connect and
// disconnect callbacks and packetTask write it, so that touches the boundary
// lines of a connection and nothing in the middle of a session.
static char bleLogSessionValue[24] = "-";

const char* bleLogSession()
{
  return bleLogSessionValue;
}

void bleSetLogSession(uint64_t id)
{
  if (id == 0) {
    bleLogSessionValue[0] = '-';
    bleLogSessionValue[1] = '\0';
  } else {
    snprintf(bleLogSessionValue, sizeof(bleLogSessionValue), "%llu",
             (unsigned long long)id);
  }
  // The file-transfer lines are part of the same session.
  mscSpikeSetLogSession(id);
}

uint32_t deviceCaps()
{
  uint32_t caps = TOOTHPASTE_CAPS;
  if (!toothpaste::pqcIdentityReady()) {
    // Both the identity bit and the suite-2 support bit depend on the board
    // identity: without it the firmware cannot complete suite 2.
    caps &= ~(TOOTHPASTE_CAP_PQC_IDENTITY |
              TOOTHPASTE_CAP_SUITE_PQC_MLKEM1024);
  }
  return caps;
}

static const char* TAG = "BLE";

// The BLEServer callback has no disconnect reason. A GAP listener is the only
// place event->disconnect.reason is available: it tells whether the peer
// terminated the link, the supervision timeout fired, or the local host ended
// it. The same handler logs the interval a connection actually runs with,
// because that value - not anything the firmware measures - decides
// file-transfer throughput. NimBLE calls every registered listener.
// Connection-parameter pacing. The request cannot be sent from onConnect: the
// central is still running the MTU exchange and service discovery there, and
// the controller rejects the update with HCI 0x2A ("different transaction
// collision", NimBLE reports 554). A short delay plus a bounded retry is what
// actually moves the link from the common 45 ms to 7.5-15 ms.
static esp_timer_handle_t s_conn_param_timer = nullptr;
static uint8_t s_conn_param_attempts = 0;
constexpr uint8_t kConnParamMaxAttempts = 3;
constexpr uint64_t kConnParamDelayUs = 1500 * 1000;

static void requestFastConnParams()
{
  if (!bleLinkConnected || s_conn_param_attempts >= kConnParamMaxAttempts) {
    return;
  }
  s_conn_param_attempts++;
  ble_gap_upd_params params = {};
  params.itvl_min = 6;               // 7.5 ms
  params.itvl_max = 12;              // 15 ms
  params.latency = 0;
  params.supervision_timeout = 400;  // 4 s
  const int rc = ble_gap_update_params(bleConnId, &params);
  BLE_LOGI(TAG, "interval request conn=%u attempt=%u rc=%d", bleConnId,
           (unsigned)s_conn_param_attempts, rc);
  if (rc != 0 && s_conn_param_timer != nullptr &&
      s_conn_param_attempts < kConnParamMaxAttempts) {
    esp_timer_start_once(s_conn_param_timer, kConnParamDelayUs);
  }
}

static void connParamTimerCb(void*)
{
  requestFastConnParams();
}

// Prints the parameters the link actually runs with. They decide file-transfer
// throughput more than anything the firmware measures: with one
// write-without-response per connection event, a 30 ms interval caps a 420 B
// chunk at ~14 KiB/s, while 7.5 ms lifts the same stream past 50 KiB/s.
// The handle is printed as a handle, never as a session id: this line can run
// before AUTH has assigned one.
static void logConnParams(const char* what, uint16_t conn)
{
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(conn, &desc) != 0) {
    BLE_LOGI(TAG, "%s conn=%u (parameters unavailable)", what, conn);
    return;
  }
  // conn_itvl is in 1.25 ms units; print whole milliseconds.
  BLE_LOGI(TAG, "%s conn=%u interval=%u ms latency=%u timeout=%u ms",
           what, conn, (unsigned)((unsigned)desc.conn_itvl * 5 / 4),
           (unsigned)desc.conn_latency,
           (unsigned)((unsigned)desc.supervision_timeout * 10));
}

static int logGapEvents(struct ble_gap_event* event, void* arg)
{
  (void)arg;
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
      if (event->connect.status == 0) {
        logConnParams("connected", event->connect.conn_handle);
      }
      break;
    case BLE_GAP_EVENT_CONN_UPDATE:
      if (event->conn_update.status == 0) {
        logConnParams("interval updated", event->conn_update.conn_handle);
      } else {
        BLE_LOGW(TAG, "interval update conn=%u rejected: %d",
                 event->conn_update.conn_handle, event->conn_update.status);
        // The central may have been busy with MTU exchange or discovery; retry
        // after the same delay, bounded by the attempt counter.
        if (s_conn_param_timer != nullptr &&
            s_conn_param_attempts < kConnParamMaxAttempts) {
          esp_timer_start_once(s_conn_param_timer, kConnParamDelayUs);
        }
      }
      break;
    case BLE_GAP_EVENT_MTU:
      BLE_LOGI(TAG, "mtu updated conn=%u mtu=%u handshakeFragment=%u",
               event->mtu.conn_handle, (unsigned)event->mtu.value,
               (unsigned)handshakeFragmentPayloadForMtu(event->mtu.value));
      break;
    case BLE_GAP_EVENT_DISCONNECT:
      BLE_LOGI(TAG, "disconnect conn=%u reason=%d",
               event->disconnect.conn.conn_handle,
               event->disconnect.reason);
      break;
    default:
      break;
  }
  return 0;
}

static void createPacketTask(SecureSession* sec) {
  // ML-DSA sign/verify run on the PqcWorker (PSRAM stack). This task keeps
  // its stack in internal RAM because it performs NVS and FatFS/flash work,
  // which must not run on a PSRAM stack.
  xTaskCreatePinnedToCore(
    packetTask,
    "PacketWorker",
    32768,
    sec, // persistent task shares 1 ECDH session
    1,
    nullptr,
    1
  );
}

// Identity setup does NVS reads/writes, so its stack must stay in internal
// RAM. The expensive ML-DSA keygen is delegated to the PSRAM PqcWorker.
struct IdentityInitCtx {
  SemaphoreHandle_t done;
  bool ok;
};

static void identityInitTask(void* arg) {
  auto* ctx = static_cast<IdentityInitCtx*>(arg);
  ctx->ok = toothpaste::pqcIdentityInit();
  xSemaphoreGive(ctx->done);
  vTaskDelete(nullptr);
}

static bool initPqcIdentity() {
  if (!toothpaste::pqcWorkerInit()) {
    BLE_LOGE(TAG, "PQC worker task creation failed");
    return false;
  }

  IdentityInitCtx ctx = {xSemaphoreCreateBinary(), false};
  if (ctx.done == nullptr) return false;
  if (xTaskCreate(identityInitTask, "PqcIdentity", 24576, &ctx, 2, nullptr) != pdPASS) {
    BLE_LOGE(TAG, "PqcIdentity task creation failed");
    vSemaphoreDelete(ctx.done);
    return false;
  }
  xSemaphoreTake(ctx.done, portMAX_DELAY);
  vSemaphoreDelete(ctx.done);
  return ctx.ok;
}

// Handle Connect
void DeviceServerCallbacks::onConnect(BLEServer* bluServer)
{
  int connectedCount = bluServer->getConnectedCount();

  if (connectedCount == 0) {
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_CONN_HDL0, ESP_PWR_LVL_P9); // max power once connected
    bleConnId = bluServer->getConnId();
    bleLinkConnected = true;
    int phyRc = ble_gap_set_prefered_le_phy(bleConnId, BLE_GAP_LE_PHY_2M_MASK,
                                            BLE_GAP_LE_PHY_2M_MASK, 0);
    // Ask for 7.5-15 ms once the link settles. This is the throughput lever
    // the file-transfer plan calls "in-flight window": a write-without-response
    // is paced by the connection interval, so a 45 ms interval caps a 420 B
    // chunk at ~14 KiB/s while a shorter one carries much more. The peer
    // decides and may counter or reject; the request is retried a bounded
    // number of times and the session continues at whatever interval it has.
    s_conn_param_attempts = 0;
    if (s_conn_param_timer != nullptr) {
      esp_timer_start_once(s_conn_param_timer, kConnParamDelayUs);
    }
    // No AUTH has arrived yet, so the id is unknown and the lines of this
    // connection print `s=-` until it does. Cleared before the first line so it
    // can never inherit the id of the connection that just ended.
    bleSetLogSession(0);
    // ble_att_mtu() is the local maximum until the peer completes the MTU
    // exchange, so this line is the preference, not the negotiated value. The
    // figures that matter (fragment size, fragment count) are logged by the
    // handshake itself once the exchange has finished.
    BLE_LOGI(TAG, "conn=%u connected, local MTU max=%u (exchange pending), 2M PHY request rc=%d",
             bleConnId, ble_att_mtu(bleConnId), phyRc);
    // A fresh connection starts with no in-flight handshake and no throttles.
    // packetTask applies the reset before it decodes the next packet. The
    // generation bump invalidates any handshake still finishing on packetTask.
    if (session != nullptr) session->bumpConnectionGeneration();
    requestHandshakeReset();
    decryptFailedNotified = false;
    unsupportedSuiteNotified = false;
    stateManager->setState(UNPAIRED);
  }
  // TODO: improve multi-client rejection strategy
  else {
    uint16_t newClient = bluServer->getConnId();
    bluServer->disconnect(newClient);
  }
}

// Handle Disconnect
void DeviceServerCallbacks::onDisconnect(BLEServer* bluServer)
{
  // A pending interval request belongs to the link that is ending. Leaving the
  // timer armed would let it fire against the next connection as "attempt 2".
  if (s_conn_param_timer != nullptr) {
    esp_timer_stop(s_conn_param_timer);
  }
  // getConnectedCount() hasn't decremented yet when this fires, so still shows 1 at true disconnect
  const uint16_t closingConn = bleConnId;
  if (bluServer->getConnectedCount() <= 1) {
    BLE_LOGI(TAG, "conn=%u disconnected", closingConn);
    bleLinkConnected = false;
    bleConnId = 0;
    decryptFailedNotified = false; // re-arm the per-connection DECRYPT_FAILED throttle
    unsupportedSuiteNotified = false;
    // Drop any half-reassembled handshake so the next connection cannot
    // inherit fragments or a half-finished v2/suite-2 state from this one.
    // The generation bump also makes a handshake that is still verifying on
    // packetTask drop its key instead of installing it after disconnect.
    if (session != nullptr) session->bumpConnectionGeneration();
    requestHandshakeReset();
    // The session key belongs to this connection. packetTask clears it in
    // applyPendingHandshakeReset(): key state is owned by that task, and
    // clearing it here would race a handshake finishing on the other core.
    // A session that ends mid-input leaves the host holding keys or a mouse
    // button: HID reports are stateful and the host never sees an implicit
    // release. Clear keyboard/mouse state with the rest of the session.
    espHIDReleaseAll();
    // A client that disconnects mid-transfer can never finish it; drop the
    // staging state so the next connection is not stuck on "already active".
    mscSpikeAbortActive();
    requestFileTransferReset();
    if (manualDisconnect) {
      manualDisconnect = false;
      // Both disconnect lines are already out (the GAP reason line runs from a
      // NimBLE listener before this callback), so the id may leave the log now:
      // it belongs to the link that just ended.
      bleSetLogSession(0);
      stateManager->setState(NOT_CONNECTED);
      return;
    }
    stateManager->setState(DISCONNECTED);
    bluServer->startAdvertising();
    bleSetLogSession(0);
  }
}

// Callback constructor for BLE Input Characteristic events
InputCharacteristicCallbacks::InputCharacteristicCallbacks(SecureSession* session) : session(session) {}

// Receive an incoming BLE write, validate length, and push raw bytes onto the packet queue
void InputCharacteristicCallbacks::onWrite(BLECharacteristic* inputCharacteristic)
{
  int64_t t0 = esp_timer_get_time();
  const uint8_t* bleData = inputCharacteristic->getData();
  size_t bleLen = inputCharacteristic->getLength();

  if (bleLen == 0 || session == nullptr) return;

  if (bleLen < SecureSession::IV_SIZE + SecureSession::TAG_SIZE + SecureSession::HEADER_SIZE) {
    BLE_LOGW(TAG, "Characteristic too short! Received length: %d", bleLen);
    stateManager->setState(DROP);
    return;
  }

  BLE_LOGD(TAG, "Received %d bytes on input characteristic", bleLen);

  RawPacket pkt;
  pkt.len = (bleLen < BLE_MAX_RAW_PACKET) ? (uint16_t)bleLen : (uint16_t)BLE_MAX_RAW_PACKET;
  memcpy(pkt.data, bleData, pkt.len);

  BLE_LOGD(TAG, "Packet queuing took %lld us", esp_timer_get_time() - t0);

  if (xQueueSend(packetQueue, &pkt, 0) != pdTRUE) {
    BLE_LOGW(TAG, "Packet queue full, dropping packet");
    stateManager->setState(DROP);
  }
}

void ResponseCharacteristicCallbacks::onStatus(BLECharacteristic* characteristic,
                                              Status status, uint32_t code)
{
  (void)characteristic;
  responseNotifyRetryable = false;
  responseNotifyErrorCode = 0;
  switch (status) {
  case SUCCESS_INDICATE:
  case SUCCESS_NOTIFY:
    return;
  case ERROR_NO_CLIENT:
    // A notify that races with disconnect is expected; the connection
    // callbacks reset the session, so this is not worth a line per packet.
    responseNotifyFailed = true;
    return;
  case ERROR_NO_SUBSCRIBER:
    BLE_LOGW(TAG, "Response notify dropped: client has not subscribed");
    responseNotifyFailed = true;
    return;
  case ERROR_NOTIFY_DISABLED:
    BLE_LOGW(TAG, "Response notify dropped: notification not enabled");
    responseNotifyFailed = true;
    return;
  case ERROR_GATT:
    responseNotifyFailed = true;
    responseNotifyErrorCode = code;
    // NimBLE returns BLE_HS_ENOMEM when the controller has not drained the
    // previous notifications or the mbuf pool is exhausted. Only that error is
    // transient; sendResponse() retries it with a bounded deadline. Logging
    // happens once in sendResponse() so a burst does not flood the UART.
    responseNotifyRetryable = (code == BLE_HS_ENOMEM);
    return;
  default:
    BLE_LOGW(TAG, "Response notify status %d code=%lu", (int)status, (unsigned long)code);
    responseNotifyFailed = true;
    return;
  }
}

// Initialise BLE server, characteristics, and advertising
void bleSetup(SecureSession* session)
{
  handshakeTransportInit();
  createPacketTask(session);
  startKeyboardTask();

  // Suite-2 identity package must exist before advertising: clients read it
  // from the read-only identity chunks during pairing.
  if (!initPqcIdentity()) {
    BLE_LOGE(TAG, "PQC identity initialization failed; suite 2 pairing unavailable");
  }

  String deviceName;
  session->getDeviceName(deviceName);
  BLE_LOGI(TAG, "Device name: %s", deviceName.c_str());

  const char* gapName = deviceName.length() > 0 ? deviceName.c_str()
                                                : BLE_DEVICE_DEFAULT_NAME;

  // app_main() enabled the SAR ADC entropy source for the platform layers and
  // software-crypto key material minted above. ATECC builds take firmware-level
  // random bytes from the chip RNG, but NimBLE, ESP-IDF and software builds
  // still draw on the ESP32 RNG. The SAR ADC source must be off before the
  // controller starts the RF subsystem, which then provides the ESP32 RNG's
  // main entropy source (the high-speed ADC). Both sources must not run at the
  // same time. Everything from here on - including volume formats later
  // triggered from app_main's loop on software builds - draws on the RF source.
  bootloader_random_disable();

  BLEDevice::init(gapName);
  // Must run after init(). Registered before advertising so every link that
  // ends gets a reason line, including the one lost while the board restarts.
  BLEDevice::setCustomGapHandler(logGapEvents);
  if (s_conn_param_timer == nullptr) {
    esp_timer_create_args_t args = {};
    args.callback = &connParamTimerCb;
    args.name = "conn_params";
    if (esp_timer_create(&args, &s_conn_param_timer) != ESP_OK) {
      BLE_LOGW(TAG, "connection-parameter timer unavailable");
      s_conn_param_timer = nullptr;
    }
  }
  // Preferred ATT MTU comes from Kconfig (default 517) so low-MTU test builds
  // can override it without source changes.
  constexpr uint16_t kPreferredAttMtu = CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU;
  esp_err_t mtuErr = BLEDevice::setMTU(kPreferredAttMtu);
  BLE_LOGI(TAG, "preferred ATT MTU %u (setMTU rc=%d)",
           (unsigned)kPreferredAttMtu, mtuErr);

  bluServer = BLEDevice::createServer();
  // createServer() runs ble_gatts_reset() and ble_svc_gap_init(), and this IDF
  // is built with CONFIG_BT_NIMBLE_STATIC_TO_DYNAMIC=1, so ble_svc_gap_init()
  // re-applies CONFIG_BT_NIMBLE_SVC_GAP_DEVICE_NAME ("nimble") and discards
  // the name BLEDevice::init() just set. Advertising still uses m_deviceName,
  // so without this the broadcast says ToothBridge and GAP 0x2A00 says nimble;
  // BlueZ then reports whichever it read last. Re-apply the name after the
  // reset so both sources agree, including after a rename + reboot.
  int nameRc = ble_svc_gap_device_name_set(gapName);
  if (nameRc != 0) {
    BLE_LOGW(TAG, "ble_svc_gap_device_name_set rc=%d", nameRc);
  }
  bluServer->setCallbacks(new DeviceServerCallbacks(session));

  BLEService* pService = bluServer->createService(SERVICE_UUID);

  inputCharacteristic = pService->createCharacteristic(
    TX_TO_TOOTHPASTE_CHARACTERISTIC,
    BLECharacteristic::PROPERTY_READ     |
    BLECharacteristic::PROPERTY_WRITE_NR |
    BLECharacteristic::PROPERTY_NOTIFY   |
    BLECharacteristic::PROPERTY_INDICATE);
  inputCharacteristic->setCallbacks(new InputCharacteristicCallbacks(session));

  responseCharacteristic = pService->createCharacteristic(
    RESPONSE_CHARACTERISTIC,
    BLECharacteristic::PROPERTY_NOTIFY);
  // notify() is void and swallows every failure; this callback is the only
  // place the error surfaces (B02-O5).
  responseCharacteristic->setCallbacks(new ResponseCharacteristicCallbacks());
  // The storage task may report a card switch or a finished format at any time
  // after this point. Registering here keeps mscSpike ignorant of NimBLE.
  fileTransferInit();

  macCharacteristic = pService->createCharacteristic(
    MAC_CHARACTERISTIC_UUID,
    BLECharacteristic::PROPERTY_READ |
    BLECharacteristic::PROPERTY_NOTIFY);

  uint64_t mac = ESP.getEfuseMac();
  uint8_t initialValue[6];
  for (int i = 0; i < 6; i++) {
    initialValue[i] = (mac >> (8 * (5 - i))) & 0xFF;
  }
  macCharacteristic->setValue(initialValue, 6);

  // Suite-2 identity package: 13 read-only chunks, 160 B each. Clients
  // concatenate them and compare the SHA-256 commitment with the 44
  // characters typed over HID.
  static const char* kIdentityChunkUuids[toothpaste::kIdentityChunkCount] = {
      IDENTITY_CHUNK0_UUID, IDENTITY_CHUNK1_UUID,
      IDENTITY_CHUNK2_UUID, IDENTITY_CHUNK3_UUID,
      IDENTITY_CHUNK4_UUID, IDENTITY_CHUNK5_UUID,
      IDENTITY_CHUNK6_UUID, IDENTITY_CHUNK7_UUID,
      IDENTITY_CHUNK8_UUID, IDENTITY_CHUNK9_UUID,
      IDENTITY_CHUNK10_UUID, IDENTITY_CHUNK11_UUID,
      IDENTITY_CHUNK12_UUID};
  for (uint8_t i = 0; i < toothpaste::kIdentityChunkCount; i++) {
    BLECharacteristic* identityChunk = pService->createCharacteristic(
        kIdentityChunkUuids[i],
        BLECharacteristic::PROPERTY_READ);
    const uint8_t* chunkData = nullptr;
    size_t chunkLen = 0;
    if (toothpaste::pqcIdentityChunk(i, chunkData, chunkLen) &&
        chunkData != nullptr && chunkLen > 0) {
      identityChunk->setValue(chunkData, chunkLen);
    }
  }

  pService->start();

  BLEAdvertising* pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(SERVICE_UUID);
  pAdvertising->setScanResponse(true);
  pAdvertising->setMinPreferred(0x0);
  BLEDevice::startAdvertising();
}
