#include <Preferences.h>
#include <nvs_flash.h>
#include <psa/crypto.h>
#include <esp_timer.h>

#include "esp_log.h"
#include "AteccDiag.h"
#include "SecureSession.h"
#include "StateManager.h"
#include "NeoPixelRMT.h"
#include "espHID.h"
#include "pairing_label.h"
#include "toothRng.h"

#include <cstdio>
#include <mutex>

// USE_SOFTWARE_CRYPTO is injected by CMakeLists.txt based on CONFIG_TOOTHPASTE_SOFTWARE_CRYPTO
// LOG_UNSAFE_CRYPTO_SECRETS likewise, from CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS.
static const char* TAG = "SESSION";

#ifdef SECURE_SESSION_TEST_HOOKS
void (*SecureSession::connectionMutationHook)(SecureSession*) = nullptr;
#endif

// Session the reusable pairing-code timer currently belongs to.
static std::atomic<SecureSession*> s_pairingCodeSession{nullptr};

static void secureZeroBuf(void* p, size_t n)
{
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--) *v++ = 0;
}

psa_key_id_t private_key_id = 0;  // Stores the ECDH private key ID
Preferences preferences; // Preferences for storing data

#ifndef USE_SOFTWARE_CRYPTO
static bool s_ateccInitialized = false;
#endif  // !USE_SOFTWARE_CRYPTO

bool ateccInitialized()
{
#ifndef USE_SOFTWARE_CRYPTO
    return s_ateccInitialized;
#else
    return false;
#endif
}

#ifdef USE_SOFTWARE_CRYPTO
// Software-mode private keys are addressed by physical slot, not by the
// 32-char pairing label: ESP-IDF caps NVS key names at 15 characters.
static void swPrivateKeyName(uint8_t slot, char out[8])
{
    snprintf(out, 8, "pk%u", (unsigned)slot);
}

// Snapshot of the persisted per-slot private keys, used to roll a staged
// pairing back without losing the keys commitPeerKey() may have replaced.
struct SoftwareKeyBackup {
    uint8_t bytes[SlotManager::CAPACITY][SecureSession::ENC_KEYSIZE];
    size_t len[SlotManager::CAPACITY];
};

static void backupSoftwareKeys(SoftwareKeyBackup& backup)
{
    memset(&backup, 0, sizeof(backup));
    Preferences prefs;
    if (!prefs.begin("swpkeys", true)) return;
    for (uint8_t slot = 0; slot < SlotManager::CAPACITY; ++slot) {
        char name[8];
        swPrivateKeyName(slot, name);
        if (!prefs.isKey(name)) continue;
        const size_t len = prefs.getBytesLength(name);
        if (len > sizeof(backup.bytes[slot])) continue;
        if (prefs.getBytes(name, backup.bytes[slot], sizeof(backup.bytes[slot])) == len) {
            backup.len[slot] = len;
        }
    }
    prefs.end();
}

static void restoreSoftwareKeys(const SoftwareKeyBackup& backup)
{
    Preferences prefs;
    if (!prefs.begin("swpkeys", false)) return;
    for (uint8_t slot = 0; slot < SlotManager::CAPACITY; ++slot) {
        char name[8];
        swPrivateKeyName(slot, name);
        if (backup.len[slot] == 0) {
            prefs.remove(name);
        } else {
            prefs.putBytes(name, backup.bytes[slot], backup.len[slot]);
        }
    }
    prefs.end();
}
#endif

// Class constructor
SecureSession::SecureSession() : sharedReady(false), pairingCommitDeferred_(false), aesKeyReady(false), sessionVerified_(false), sessionLabelTouched_(false)
{
    // PSA Crypto initialization handled in init() method
    private_key_id = 0;
    mbedtls_gcm_init(&gcm);
    memset(sharedSecret, 0, ENC_KEYSIZE);
    memset(aesKey, 0, ENC_KEYSIZE);
    memset(peerPublicKeyRaw, 0, sizeof(peerPublicKeyRaw));
    memset(deferredLabel_, 0, sizeof(deferredLabel_));
    memset(sessionLabel_, 0, sizeof(sessionLabel_));
    peerPublicKeyLen = 0;
}

// Class destructor
SecureSession::~SecureSession()
{
    SecureSession* expected = this;
    s_pairingCodeSession.compare_exchange_strong(expected, nullptr);

    // Destroy the PSA key if it exists
#ifdef USE_SOFTWARE_CRYPTO
    if (private_key_id != 0) {
        psa_destroy_key(private_key_id);
        private_key_id = 0;
    }
#endif

    // Clear secrets from RAM
    memset(sharedSecret, 0, ENC_KEYSIZE);
    memset(aesKey, 0, ENC_KEYSIZE);
    memset(sessionLabel_, 0, sizeof(sessionLabel_));
    sessionLabelTouched_ = false;
    aesKeyReady = false;
    sessionVerified_ = false;

    mbedtls_gcm_free(&gcm);
}

// Initialize the crypto backend and the RNG gate.
int SecureSession::init()
{
#ifdef USE_SOFTWARE_CRYPTO
    // Software builds use PSA Crypto for ECDH and the session salt.
    psa_status_t status = psa_crypto_init();
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "PSA Crypto init failed: %ld", (long)status);
        return -1;
    }
#else
    // ATECC builds do not use PSA Crypto. Only the ATECC hardware RNG is
    // initialized here; its self-test must pass before any firmware code can
    // take random bytes. Diagnostics run before the RNG gate so an unlocked
    // chip still reports its configuration and random samples on UART.
    {
        AteccGuard guard;
        cfg = cfg_ateccx08a_i2c_default;
        int ret = atcab_init(&cfg);
        if (ret != 0) {
            ESP_LOGE(TAG, "ATECC608B initialization failed %d", ret);
            return -1;
        }

        ESP_LOGI(TAG, "ATECC608B initialized successfully");

        uint8_t buf[ATCA_ECC_CONFIG_SIZE];
        ret = atcab_info(buf);
        if (ret != 0) {
            ESP_LOGE(TAG, "atcab_info failed: %02x", ret);
            return -1;
        }
        ESP_LOGI(TAG, " ok: %02x %02x", buf[2], buf[3]);

        ateccRunBootDiagnostics();

        const tooth_rng_status_t rng = toothRngInit();
        if (rng != TOOTH_RNG_OK) {
            ESP_LOGE(TAG, "ATECC608B RNG self-test failed: %s",
                     toothRngStatusName(rng));
            return -1;
        }
        s_ateccInitialized = true;
    }
#endif

    // Initialize the LRU slot manager (used by both hardware and software paths)
    slotManager_.load();

    if (slotManager_.tookLegacyLabelMigration()) {
        // The pre-v2 table used 12-char legacy labels. Their private keys are
        // unreachable now; drop them so flash is not held by dead material.
        // ATECC slots cannot be bulk-erased safely; new pairings overwrite
        // them when the slot is reused.
#ifdef USE_SOFTWARE_CRYPTO
        preferences.begin("swpkeys", false);
        preferences.clear();
        preferences.end();
        ESP_LOGW(TAG, "Cleared orphaned software private keys (label migration)");
#endif
        ESP_LOGW(TAG, "Peer registrations were reset by the pairing-label migration; transmitters must re-pair");
    }

#ifdef USE_SOFTWARE_CRYPTO
    ESP_LOGI(TAG, "Crypto mode: SOFTWARE (mbedtls/PSA)");
    ESP_LOGI(TAG, "PSA Crypto initialized");
#else
    ESP_LOGI(TAG, "Crypto mode: HARDWARE (ATECC608B)");
#endif
    return 0;
}

int SecureSession::generateKeypair(uint8_t outPublicKey[PUBKEY_SIZE], size_t& outPubLen)
{
#ifdef USE_SOFTWARE_CRYPTO
    // Destroy any existing PSA key
    if (private_key_id != 0) {
        psa_destroy_key(private_key_id);
        private_key_id = 0;
    }

    // Reserve LRU slot now; label is unknown until peer public key arrives
    uint8_t slot = slotManager_.reserve();
    if (slot == SlotManager::INVALID_SLOT) {
        ESP_LOGE(TAG, "No LRU slot available for keypair");
        return -1;
    }

    // Generate ECDH keypair via PSA with export flag so private key can be persisted to NVS
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attributes, 256);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECDH);
    psa_status_t status = psa_generate_key(&attributes, &private_key_id);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "PSA key generation failed: %ld", (long)status);
        slotManager_.release();
        private_key_id = 0;
        return -1;
    }

    // Export uncompressed public key (65 bytes: 0x04 || X || Y), then compress to 33 bytes
    uint8_t public_key_uncompressed[65];
    size_t public_key_len = 0;
    status = psa_export_public_key(private_key_id, public_key_uncompressed, 65, &public_key_len);
    if (status != PSA_SUCCESS || public_key_len != 65) {
        ESP_LOGE(TAG, "PSA public key export failed: %ld", (long)status);
        slotManager_.release();
        return -1;
    }

    outPublicKey[0] = (public_key_uncompressed[64] & 0x01) ? 0x03 : 0x02;
    memcpy(&outPublicKey[1], &public_key_uncompressed[1], 32);
    outPubLen = PUBKEY_SIZE;

#else
    // Reserve an ATECC slot now; label is unknown until peer public key arrives.
    // If key exchange fails, call slotManager_.release() to free it.
    uint8_t slot = slotManager_.reserve();
    if (slot == SlotManager::INVALID_SLOT) {
        ESP_LOGE(TAG, "No ATECC slot available for keypair");
        return -1;
    }
    ESP_LOGD(TAG, "Reserved ATECC slot %u for keypair generation", slot);

    // Generate the keypair
    uint8_t public_key_uncompressed[64];

    int ret;
    {
        AteccGuard guard;
        ret = atcab_genkey(slot, public_key_uncompressed);
    }
    if (ret != 0) {
        ESP_LOGE(TAG, "ATECC key generation failed: %d", ret);
        slotManager_.release();
        return -1;
    }
    printBase64(public_key_uncompressed, sizeof(public_key_uncompressed));

    // Compress the public key: take prefix byte and X coordinate
    outPublicKey[0] = (public_key_uncompressed[63] & 0x01) ? 0x03 : 0x02;  // 0x03 if Y is odd, 0x02 if even
    memcpy(&outPublicKey[1], &public_key_uncompressed[0], 32);  // Copy X coordinate
    outPubLen = PUBKEY_SIZE;  // 33 bytes
#endif

    ESP_LOGI(TAG, "Keypair generated");
    return 0;
}

// Send the pairing code over HID and mark the device as waiting for a
// transmitter. The code is the SHA-256 commitment over the suite-2 identity
// package (docs/PQC.md "Suite 2").
static void sendPublicKey(void* arg) {
  (void)arg;
  SecureSession* session = s_pairingCodeSession.load(std::memory_order_acquire);
  if (session == nullptr) return;
  ESP_LOGI("SESSION", "Sending pairing commitment: %s", session->base64pubKey);
  sendString(session->base64pubKey); // Send the pairing code to the client over HID
  sendString("\n");
  led.blinkEnd(); // Stop blinking

  // Finish the handshake here
  led.set(Colors::Purple); // Set purple to indicate waiting for the transmitter
  //enablePairingMode(); // Set ble to interpret the next write as a peer public key
}

// Enter pairing mode and type the suite-2 identity commitment over HID.
// New pairings no longer generate a static ECDH keypair: the transmitter
// proves an ML-DSA identity on every connection, and existing v1/v2 pairings
// keep working until the user re-pairs.
void SecureSession::enterPairingMode(const char* displayCode) {
  ESP_LOGI(TAG, "Entering pairing mode");
  // A new pairing supersedes any registration left pending by an interrupted
  // v2 handshake, and the old ephemeral key must not be reused.
  abortDeferredPairing();
  stateManager->setState(PAIRING);

  if (displayCode == nullptr || displayCode[0] == '\0') {
    ESP_LOGE(TAG, "Pairing code unavailable; PQC identity not initialized");
    stateManager->setState(ERROR);
    return;
  }

  strncpy(base64pubKey, displayCode, sizeof(base64pubKey) - 1);
  base64pubKey[sizeof(base64pubKey) - 1] = '\0';
  ESP_LOGI(TAG, "Pairing commitment: %s", base64pubKey);

  // Reuse one timer: creating a fresh esp_timer per press leaked an object on
  // every hold, and a failed create left an uninitialised handle. Creation is
  // serialized because pairing mode can be entered from different tasks.
  static std::mutex timerMutex;
  static esp_timer_handle_t s_pairingCodeTimer = nullptr;
  {
    std::lock_guard<std::mutex> lock(timerMutex);
    if (s_pairingCodeTimer == nullptr) {
      esp_timer_create_args_t timer_args = {
        .callback = &sendPublicKey,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "delayedFn"
      };
      esp_timer_handle_t handle = nullptr;
      if (esp_timer_create(&timer_args, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create pairing code timer");
        stateManager->setState(ERROR);
        return;
      }
      s_pairingCodeTimer = handle;
    }
  }
  s_pairingCodeSession.store(this, std::memory_order_release);
  esp_timer_stop(s_pairingCodeTimer);
  if (esp_timer_start_once(s_pairingCodeTimer, 5000000) != ESP_OK) {
    ESP_LOGE(TAG, "Failed to schedule pairing code timer");
  }
}

// Compute shared secret given the peer's public key.
// Stores the peer key mapping to NVS and derives the session AES key.
int SecureSession::computeSharedSecret(const uint8_t peerPublicKey[PUBKEY_SIZE * 2],
                                       size_t peerPubLen, const char* base64pubKey,
                                       bool deferCommit)
{
    ESP_LOGD(TAG, "Computing shared secret, peer key len=%u", (unsigned)peerPubLen);

    if (peerPubLen != 65) {
        ESP_LOGE(TAG, "Peer key must be 65 bytes (uncompressed), got %u", (unsigned)peerPubLen);
        return -1;
    }

    // Verify peer public key starts with 0x04 (uncompressed format marker)
    if (peerPublicKey[0] != 0x04) {
        ESP_LOGE(TAG, "Invalid peer key format: expected 0x04, got 0x%02x", peerPublicKey[0]);
        return -1;
    }

    // Keep the raw key for the v2 transcript hash (peerPublicKey is exactly
    // 65 bytes here).
    memcpy(peerPublicKeyRaw, peerPublicKey, sizeof(peerPublicKeyRaw));
    peerPublicKeyLen = sizeof(peerPublicKeyRaw);

#ifndef USE_SOFTWARE_CRYPTO
    // TempKey holds the ECDH result between atcab_ecdh_base() and the HKDF
    // commands in deriveAESKeyFromSecret(); hold the ATECC lock across the
    // whole sequence so another task cannot overwrite it.
    AteccGuard ateccGuard;
#endif

#ifdef USE_SOFTWARE_CRYPTO
    // Software: compute ECDH via PSA; shared secret written to sharedSecret buffer in RAM
    size_t output_len = 0;
    psa_status_t status = psa_raw_key_agreement(PSA_ALG_ECDH, private_key_id,
                                                 peerPublicKey, peerPubLen,
                                                 sharedSecret, ENC_KEYSIZE, &output_len);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ECDH key agreement failed: %ld", (long)status);
        return -1;
    }
    ESP_LOGI(TAG, "Shared secret computed");
#ifdef LOG_UNSAFE_CRYPTO_SECRETS
    printBase64(sharedSecret, sizeof(sharedSecret));
#endif

#else
    // ATECC: shared secret goes directly to TempKey, never touches RAM
    // atcab_ecdh expects raw X||Y (64 bytes); skip the 0x04 uncompressed-point prefix
    uint8_t trimmedKey[64];
    memcpy(trimmedKey, peerPublicKey + 1, 64);

    // Generate shared secret — result goes directly to TempKey, never touches RAM
    uint8_t current_slot = slotManager_.reserve();
    ESP_LOGD(TAG, "Using private key in ATECC slot %u for ECDH computation", current_slot);

    int ecdh_ret = atcab_ecdh_base(
        ECDH_MODE_SOURCE_EEPROM_SLOT | ECDH_MODE_COPY_TEMP_KEY,
        current_slot, trimmedKey, nullptr, nullptr);
    if (ecdh_ret != 0) {
        ESP_LOGE(TAG, "ECDH key agreement failed: %d", ecdh_ret);
        slotManager_.release(); // Free the reserved slot on failure
        return -1;
    }
    ESP_LOGI(TAG, "Shared secret computed");
#endif

    sharedReady = true;

    String label = hashKey(base64pubKey);
    if (label.length() != SlotManager::LABEL_LEN) {
        ESP_LOGE(TAG, "Pairing label derivation failed");
        return -1;
    }

    if (deferCommit) {
        // New pairing over v2: do not enroll until KEM_CT has been accepted.
        // An interrupted or v2-stripped pairing must not leave a v1-usable
        // registration behind.
        memcpy(deferredLabel_, label.c_str(), SlotManager::LABEL_LEN);
        deferredLabel_[SlotManager::LABEL_LEN] = '\0';
        pairingCommitDeferred_ = true;
        ESP_LOGI(TAG, "Pairing registration deferred until v2 completes");
    } else {
        // Store PeerPubKey : Slot mapping in NVS for later retrieval
        int ret = commitPeerKey(label.c_str());
        if (ret != 0) {
            ESP_LOGE(TAG, "Failed to save peer key to NVS: %d", ret);
            return ret;
        }
    }

    // Derive the session AES key from the shared secret using HKDF. This also
    // generates sessionSalt, which CHALLENGE and the v2 combiner need.
    int ret = deriveAESKeyFromSecret(base64pubKey);
    if (ret != 0) {
        ESP_LOGE(TAG, "Failed to derive AES key from shared secret: %d", ret);
        if (deferCommit) abortDeferredPairing();
        return ret;
    }
    memcpy(sessionLabel_, label.c_str(), SlotManager::LABEL_LEN);
    sessionLabel_[SlotManager::LABEL_LEN] = '\0';
    sessionLabelTouched_ = false;

    return 0;
}

// Store peer key mapping to NVS for persistence across reboots.
// Software mode also persists the raw private key bytes, addressed by slot.
//
// Order matters: the slot's key is written first and the label is published in
// the table second, with the key rolled back if the table write fails. The
// reverse order (table, then key) leaves a label that points at a slot with no
// credential behind it whenever NVS fills up mid-commit, and that transmitter
// can never reconnect.
int SecureSession::commitPeerKey(const char* label)
{
    if (!sharedReady){
        ESP_LOGD(TAG, "commitPeerKey called but shared secret is not ready");
        return -1;
    }
    if (label == nullptr || strlen(label) != SlotManager::LABEL_LEN) {
        ESP_LOGE(TAG, "commitPeerKey: invalid label");
        return -1;
    }

    // Re-pairing with the same transmitter key must replace the old
    // registration instead of adding a duplicate.
    uint8_t previousSlot = slotManager_.findSlot(label);
    if (previousSlot != SlotManager::INVALID_SLOT) {
        ESP_LOGW(TAG, "Re-pair replaces registration in slot %u", (unsigned)previousSlot);
        slotManager_.remove(label);
#ifdef USE_SOFTWARE_CRYPTO
        char previousName[8];
        swPrivateKeyName(previousSlot, previousName);
        preferences.begin("swpkeys", false);
        preferences.remove(previousName);
        preferences.end();
#endif
    }

#ifdef USE_SOFTWARE_CRYPTO
    // Export first: the only step that can fail before NVS is touched.
    uint8_t privKeyBytes[ENC_KEYSIZE];
    size_t privKeyLen = 0;
    psa_status_t status = psa_export_key(private_key_id, privKeyBytes, sizeof(privKeyBytes), &privKeyLen);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "Failed to export private key for NVS storage: %ld", (long)status);
        return -1;
    }
#endif

    // Reserve first so the key is written under the slot the table will point
    // at. reserve() is idempotent: ECDH already reserved this slot.
    char evicted[SlotManager::LABEL_LEN + 1];
    evicted[0] = '\0';
    uint8_t evictedSlot = SlotManager::INVALID_SLOT;
    uint8_t slot = slotManager_.reserve();
    if (slot == SlotManager::INVALID_SLOT) {
        ESP_LOGE(TAG, "No slot available for the new registration");
#ifdef USE_SOFTWARE_CRYPTO
        secureZeroBuf(privKeyBytes, sizeof(privKeyBytes));
#endif
        return -1;
    }

#ifdef USE_SOFTWARE_CRYPTO
    char name[8];
    swPrivateKeyName(slot, name);

    // The pending slot may be the LRU victim, so capture whatever is stored
    // there before overwriting it: a failed table commit must restore it.
    uint8_t backup[ENC_KEYSIZE];
    size_t backupLen = 0;
    preferences.begin("swpkeys", false);
    backupLen = preferences.getBytes(name, backup, sizeof(backup));
    const bool keyStored =
        preferences.putBytes(name, privKeyBytes, privKeyLen) == privKeyLen;
    preferences.end();
    secureZeroBuf(privKeyBytes, sizeof(privKeyBytes));
    if (!keyStored) {
        ESP_LOGE(TAG, "Failed to persist the private key for slot %u", (unsigned)slot);
        slotManager_.release();
        return -1;
    }
#endif

    slot = slotManager_.commit(label, evicted, &evictedSlot);
    if (slot == SlotManager::INVALID_SLOT) {
        ESP_LOGE(TAG, "SlotManager commit failed; rolling back the key");
#ifdef USE_SOFTWARE_CRYPTO
        preferences.begin("swpkeys", false);
        if (backupLen > 0) {
            preferences.putBytes(name, backup, backupLen);
        } else {
            preferences.remove(name);
        }
        preferences.end();
#endif
        slotManager_.release();
        return -1;
    }

    if (evicted[0] != '\0') {
        ESP_LOGW(TAG, "Evicted label '%s' from slot %u", evicted, (unsigned)evictedSlot);
    }

#ifdef USE_SOFTWARE_CRYPTO
    // Remove the evicted peer's private key after the new registration is
    // durable. A full table makes commit() report the slot it just moved this
    // label into as the evicted slot; that name belongs to the key written
    // above, so deleting it would leave a label with no credential.
    if (evictedSlot != SlotManager::INVALID_SLOT && evictedSlot != slot) {
        char evictedName[8];
        swPrivateKeyName(evictedSlot, evictedName);
        preferences.begin("swpkeys", false);
        preferences.remove(evictedName);
        preferences.end();
    }
#else
    // ATECC: the private key lives in EEPROM. A new pairing overwrites the
    // slot on atcab_genkey(); there is no NVS secret to clean up here.
    (void)slot;
#endif

    return 0;
}

bool SecureSession::commitDeferredPairing(uint32_t generation)
{
    if (!isConnectionGenerationCurrent(generation)) {
        if (pairingCommitDeferred_) abortDeferredPairing();
        return false;
    }
    if (!pairingCommitDeferred_) return true;

    char label[SlotManager::LABEL_LEN + 1];
    memcpy(label, deferredLabel_, sizeof(label));
    label[SlotManager::LABEL_LEN] = '\0';
#ifdef SECURE_SESSION_TEST_HOOKS
    if (connectionMutationHook != nullptr) connectionMutationHook(this);
#endif
    pairingCommitDeferred_ = false;

    SlotManager tableBackup = slotManager_;
#ifdef USE_SOFTWARE_CRYPTO
    SoftwareKeyBackup keyBackup;
    backupSoftwareKeys(keyBackup);
#endif
    auto rollback = [&]() {
        slotManager_ = tableBackup;
        slotManager_.save();
#ifdef USE_SOFTWARE_CRYPTO
        restoreSoftwareKeys(keyBackup);
#endif
    };

    if (commitPeerKey(label) != 0) {
        ESP_LOGE(TAG, "Deferred pairing commit failed");
        rollback();
        memset(deferredLabel_, 0, sizeof(deferredLabel_));
        return false;
    }

    memset(deferredLabel_, 0, sizeof(deferredLabel_));
    if (!isConnectionGenerationCurrent(generation)) {
        rollback();
        return false;
    }
    ESP_LOGI(TAG, "Deferred pairing committed after v2");
    return true;
}

void SecureSession::clearSessionKey()
{
    secureZeroBuf(aesKey, sizeof(aesKey));
    aesKeyReady = false;
    sessionVerified_ = false;
    memset(sessionLabel_, 0, sizeof(sessionLabel_));
    sessionLabelTouched_ = false;
}

void SecureSession::touchSessionLabel()
{
    if (sessionLabelTouched_ || sessionLabel_[0] == '\0') return;
    if (slotManager_.findSlot(sessionLabel_) == SlotManager::INVALID_SLOT) return;
    slotManager_.touch(sessionLabel_);
    sessionLabelTouched_ = true;
}

void SecureSession::markSessionVerified()
{
    sessionVerified_ = true;
    touchSessionLabel();
}

void SecureSession::abortDeferredPairing()
{
    // A new AUTH (or an aborted pairing) always starts a new session, so a
    // verified flag from the previous one must not survive.
    sessionVerified_ = false;
    memset(sessionLabel_, 0, sizeof(sessionLabel_));
    sessionLabelTouched_ = false;

    if (!pairingCommitDeferred_) return;

    pairingCommitDeferred_ = false;
    memset(deferredLabel_, 0, sizeof(deferredLabel_));
    slotManager_.release();

#ifdef USE_SOFTWARE_CRYPTO
    // The key was generated for the abandoned pairing; it must not survive as
    // a usable v1 credential.
    if (private_key_id != 0) {
        psa_destroy_key(private_key_id);
        private_key_id = 0;
    }
#endif
    secureZeroBuf(sharedSecret, sizeof(sharedSecret));
    sharedReady = false;
    secureZeroBuf(aesKey, sizeof(aesKey));
    aesKeyReady = false;
    ESP_LOGW(TAG, "Deferred pairing aborted; key material discarded");
}

// Derive AES key from the session's shared secret
int SecureSession::deriveAESKeyFromSecret(const char* base64pubKey)
{
#ifdef USE_SOFTWARE_CRYPTO
    // Software: HKDF-SHA256 from sharedSecret held in RAM
    const uint8_t info[] = "aes-gcm-256"; // Must match peer implementation
    size_t info_len = sizeof(info) - 1;

    psa_status_t status = psa_generate_random(sessionSalt, sizeof(sessionSalt));
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "Failed to generate HKDF salt: %ld", (long)status);
        return -1;
    }

#ifdef LOG_UNSAFE_CRYPTO_SECRETS
    ESP_LOGD(TAG, "Session salt:");
    printBase64(sessionSalt, sizeof(sessionSalt));
#endif

    int ret = hkdf_sha256(
        sessionSalt, sizeof(sessionSalt),        // random salt for this session
        sharedSecret, sizeof(sharedSecret),      // session's shared secret
        info, info_len,                          // context info
        aesKey, ENC_KEYSIZE                      // output directly to member variable
    );

    if (ret == 0) {
        ESP_LOGI(TAG, "AES key derived");
        aesKeyReady = true;
        sessionVerified_ = false;  // a freshly derived key proves nothing yet
    } else {
        ESP_LOGE(TAG, "AES key derivation failed: %d", ret);
    }
    return ret;

#else
    // ATECC: HKDF via on-chip KDF; shared secret stays in TempKey, never touches RAM
    AteccGuard guard;
    static const uint8_t expand_msg[] = "aes-gcm-256\x01"; // info + HKDF counter T(1)

    // Generate a random salt for this session from the chip RNG.
    const tooth_rng_status_t rng =
        toothRngFill(sessionSalt, sizeof(sessionSalt));
    if (rng != TOOTH_RNG_OK) {
        ESP_LOGE(TAG, "HKDF: failed to generate session salt: %s",
                 toothRngStatusName(rng));
        return -1;
    }

    // HKDF Extract: PRK = HMAC-SHA256(salt=AltKeyBuf, IKM=TempKey)
    // Load sessionSalt into AltKeyBuf (HMAC key = salt); ECDH result stays in TempKey (HMAC data = IKM)
    int ret = atcab_nonce_load(NONCE_MODE_TARGET_ALTKEYBUF, sessionSalt, ATCA_KEY_SIZE);
    if (ret != 0) {
        ESP_LOGE(TAG, "HKDF: failed to load salt into AltKeyBuf: %d", ret);
        return ret;
    }

    // source key = AltKeyBuf (salt), message = TempKey (IKM, ECDH result), PRK → TempKey
    // sessionSalt passed as dummy non-null message ptr; chip reads IKM from TempKey via MSG_LOC_TEMPKEY
    ret = atcab_kdf(
        KDF_MODE_ALG_HKDF | KDF_MODE_SOURCE_ALTKEYBUF | KDF_MODE_TARGET_TEMPKEY,
        0,
        ((uint32_t)ATCA_KEY_SIZE << 24) | KDF_DETAILS_HKDF_MSG_LOC_TEMPKEY,
        sessionSalt,
        nullptr,
        nullptr);

    if (ret != 0) {
        ESP_LOGE(TAG, "HKDF Extract failed: %d", ret);
        return ret;
    }

    // HKDF Expand: OKM = HMAC-SHA256(PRK=TempKey, info || 0x01)
    ret = atcab_kdf(
        KDF_MODE_ALG_HKDF | KDF_MODE_SOURCE_TEMPKEY | KDF_MODE_TARGET_OUTPUT,
        0, ((uint32_t)(sizeof(expand_msg) - 1) << 24) | KDF_DETAILS_HKDF_MSG_LOC_INPUT,
        expand_msg,
        aesKey,
        nullptr);

    if (ret == 0) {
        ESP_LOGI(TAG, "AES key derived");
        aesKeyReady = true;
        sessionVerified_ = false;  // a freshly derived key proves nothing yet
    } else {
        ESP_LOGE(TAG, "HKDF Expand failed: %d", ret);
    }

    return ret;
#endif
}

// Encrypt a given text string using gcm
int SecureSession::encrypt(
    const uint8_t* plaintext, // Text data to be encrypted
    size_t plaintext_len,     // Len of plaintext
    uint8_t* ciphertext,      // Pointer to store the encrypted data
    uint8_t iv[IV_SIZE],      // prng initialization vector
    uint8_t tag[TAG_SIZE],    // Tag for GCM to ensure data integrity
    const char* base64pubKey)

{
    return encryptWithKey(aesKey, plaintext, plaintext_len, ciphertext, iv, tag);
}

// Encrypt with an explicit key (K0 for the v2 handshake, session key otherwise)
int SecureSession::encryptWithKey(
    const uint8_t key[ENC_KEYSIZE],
    const uint8_t* plaintext,
    size_t plaintext_len,
    uint8_t* ciphertext,
    uint8_t iv[IV_SIZE],
    uint8_t tag[TAG_SIZE])
{
    // Generate the initialization vector from the build's RNG.
#ifdef USE_SOFTWARE_CRYPTO
    psa_status_t status = psa_generate_random(iv, IV_SIZE);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(TAG, "Failed to generate random IV: %ld", (long)status);
        return -1;
    }
#else
    const tooth_rng_status_t rng = toothRngFill(iv, IV_SIZE);
    if (rng != TOOTH_RNG_OK) {
        ESP_LOGE(TAG, "Failed to generate random IV: %s",
                 toothRngStatusName(rng));
        return -1;
    }
#endif

    mbedtls_gcm_init(&gcm);
    int ret = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, ENC_KEYSIZE * 8);
    if (ret != 0) {
        mbedtls_gcm_free(&gcm);
        return ret;
    }

    ret = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT,
        plaintext_len,
        iv, IV_SIZE,
        nullptr, 0, // no additional data
        plaintext,
        ciphertext,
        TAG_SIZE,
        tag);
    mbedtls_gcm_free(&gcm);
    return ret;
}

// Decrypt an encrypted string
int SecureSession::decrypt(
    const uint8_t iv[IV_SIZE],
    size_t ciphertext_len,
    const uint8_t* ciphertext,
    const uint8_t tag[TAG_SIZE],
    uint8_t* plaintext_out,
    size_t out_capacity,
    const char* base64pubKey)
{
    return decryptWithKey(aesKey, iv, ciphertext_len, ciphertext, tag,
                          plaintext_out, out_capacity);
}

// Decrypt with an explicit key
int SecureSession::decryptWithKey(
    const uint8_t key[ENC_KEYSIZE],
    const uint8_t iv[IV_SIZE],
    size_t ciphertext_len,
    const uint8_t* ciphertext,
    const uint8_t tag[TAG_SIZE],
    uint8_t* plaintext_out,
    size_t out_capacity)
{
    // The output is exactly ciphertext_len bytes. There is no NUL terminator:
    // pb_decode() does not need one, and writing at [ciphertext_len] would be
    // an out-of-bounds store for any caller whose buffer is exactly sized.
    if (ciphertext_len > out_capacity) {
        ESP_LOGE(TAG, "Decrypt output buffer too small: %u > %u",
                 (unsigned)ciphertext_len, (unsigned)out_capacity);
        return -1;
    }

    mbedtls_gcm_init(&gcm);
    int ret = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, ENC_KEYSIZE * 8);
    if (ret != 0) {
        mbedtls_gcm_free(&gcm);
        return ret;
    }

    ret = mbedtls_gcm_auth_decrypt(&gcm,
        ciphertext_len,
        iv, IV_SIZE,
        nullptr, 0,
        tag,
        TAG_SIZE,
        ciphertext,
        plaintext_out
    );
    mbedtls_gcm_free(&gcm);
    return ret;
}

// Decrypt a toothPaste_DataPacket and return the plaintext bytes in decrypted_out
int SecureSession::decrypt(toothpaste_DataPacket* packet, uint8_t* decrypted_out,
                           size_t out_capacity, const char* base64pubKey)
{
    if (packet == nullptr || packet->iv.size != IV_SIZE || packet->tag.size != TAG_SIZE) {
        ESP_LOGE(TAG, "Invalid GCM IV/tag size: iv=%u tag=%u",
                 packet ? (unsigned)packet->iv.size : 0u,
                 packet ? (unsigned)packet->tag.size : 0u);
        return -1;
    }
    // Decrypt the packet data. The plaintext length is encryptedData.size, not
    // dataLen: dataLen is a sender-controlled field with no bound of its own.
    int ret = decrypt(
        packet->iv.bytes,
        packet->encryptedData.size,
        packet->encryptedData.bytes,
        packet->tag.bytes,
        decrypted_out,
        out_capacity,
        base64pubKey
    );
    return ret;
}

// Decrypt a DataPacket with an explicit key (v2 handshake fragments use K0)
int SecureSession::decryptWithKey(const uint8_t key[ENC_KEYSIZE],
                                  toothpaste_DataPacket* packet,
                                  uint8_t* decrypted_out,
                                  size_t out_capacity)
{
    if (packet == nullptr || packet->iv.size != IV_SIZE || packet->tag.size != TAG_SIZE) {
        ESP_LOGE(TAG, "Invalid GCM IV/tag size: iv=%u tag=%u",
                 packet ? (unsigned)packet->iv.size : 0u,
                 packet ? (unsigned)packet->tag.size : 0u);
        return -1;
    }
    return decryptWithKey(key,
                          packet->iv.bytes,
                          packet->encryptedData.size,
                          packet->encryptedData.bytes,
                          packet->tag.bytes,
                          decrypted_out,
                          out_capacity);
}

int SecureSession::setSessionKey(const uint8_t key[ENC_KEYSIZE])
{
    if (key == nullptr) return -1;
    secureZeroBuf(aesKey, sizeof(aesKey));
    memcpy(aesKey, key, sizeof(aesKey));
    aesKeyReady = true;
    sessionVerified_ = false;  // the peer has not proved the key yet
    return 0;
}

int SecureSession::setSessionKeyForConnection(uint32_t generation,
                                              const uint8_t key[ENC_KEYSIZE])
{
    if (!isConnectionGenerationCurrent(generation)) return -1;
#ifdef SECURE_SESSION_TEST_HOOKS
    if (connectionMutationHook != nullptr) connectionMutationHook(this);
#endif
    int ret = setSessionKey(key);
    if (ret != 0) return ret;
    if (!isConnectionGenerationCurrent(generation)) {
        clearSessionKey();
        return -1;
    }
    return 0;
}

bool SecureSession::sharedSecretInRam() const
{
#ifdef USE_SOFTWARE_CRYPTO
    return sharedReady;
#else
    // ATECC builds keep ss_static in TempKey; the v2 combiner needs it in RAM.
    return false;
#endif
}

const uint8_t* SecureSession::peerPublicKeyBytes(size_t& outLen) const
{
    outLen = peerPublicKeyLen;
    return (peerPublicKeyLen == sizeof(peerPublicKeyRaw)) ? peerPublicKeyRaw : nullptr;
}

int SecureSession::hkdfSha256(const uint8_t *salt, size_t salt_len,
                              const uint8_t *ikm, size_t ikm_len,
                              const char *info, uint8_t *okm, size_t okm_len)
{
    if (info == nullptr) return -1;
    return hkdf_sha256(salt, salt_len, ikm, ikm_len,
                       reinterpret_cast<const uint8_t*>(info), strlen(info),
                       okm, okm_len);
}


// Check if a peer is enrolled and, if so, compute the shared secret on-the-fly using ECDH
bool SecureSession::loadIfEnrolled(const uint8_t* peerPublicKey, size_t peerPubLen, const char* base64pubKey)
{
    String label = hashKey(base64pubKey);
    if (label.length() != SlotManager::LABEL_LEN) {
        ESP_LOGE(TAG, "Pairing label derivation failed");
        return false;
    }

    // Verify enrollment via LRU slot manager (both hardware and software paths)
    uint8_t slot = slotManager_.findSlot(label.c_str());
    if (slot == SlotManager::INVALID_SLOT){
        ESP_LOGE(TAG, "Slot not found for label: %s", label.c_str());
        return false;
    }

    // Verify peer public key format and length
    if (peerPubLen != 65) {
        ESP_LOGE(TAG, "Peer key must be 65 bytes (uncompressed), got %u", (unsigned)peerPubLen);
        return false;
    }

    if (peerPublicKey[0] != 0x04) {
        ESP_LOGE(TAG, "Invalid peer key format: expected 0x04, got 0x%02x", peerPublicKey[0]);
        return false;
    }

    memcpy(peerPublicKeyRaw, peerPublicKey, sizeof(peerPublicKeyRaw));
    peerPublicKeyLen = sizeof(peerPublicKeyRaw);

#ifndef USE_SOFTWARE_CRYPTO
    // Hold the chip lock from ECDH through the HKDF commands that consume the
    // TempKey result in deriveAESKeyFromSecret().
    AteccGuard ateccGuard;
#endif

#ifdef USE_SOFTWARE_CRYPTO
    // Software: load stored private key from NVS, import into PSA, compute ECDH into RAM
    char swName[8];
    swPrivateKeyName(slot, swName);
    preferences.begin("swpkeys", true);
    bool exists = preferences.isKey(swName);
    size_t storedLen = exists ? preferences.getBytesLength(swName) : 0;
    uint8_t privKeyBytes[ENC_KEYSIZE] = {0};
    if (exists && storedLen == ENC_KEYSIZE) {
        preferences.getBytes(swName, privKeyBytes, ENC_KEYSIZE);
    }
    preferences.end();

    if (!exists || storedLen != ENC_KEYSIZE) {
        ESP_LOGE(TAG, "Private key not found or wrong size for label: %s", label.c_str());
        return false;
    }

    // Import private key scalar into PSA for ECDH
    if (private_key_id != 0) {
        psa_destroy_key(private_key_id);
        private_key_id = 0;
    }
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attributes, 256);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECDH);
    psa_status_t psa_ret = psa_import_key(&attributes, privKeyBytes, ENC_KEYSIZE, &private_key_id);
    secureZeroBuf(privKeyBytes, sizeof(privKeyBytes));
    if (psa_ret != PSA_SUCCESS) {
        ESP_LOGE(TAG, "Failed to import private key: %ld", (long)psa_ret);
        return false;
    }

    // Compute shared secret into sharedSecret buffer in RAM
    size_t output_len = 0;
    psa_ret = psa_raw_key_agreement(PSA_ALG_ECDH, private_key_id,
                                     peerPublicKey, peerPubLen,
                                     sharedSecret, ENC_KEYSIZE, &output_len);
    if (psa_ret != PSA_SUCCESS) {
        ESP_LOGE(TAG, "ECDH key agreement failed: %ld", (long)psa_ret);
        return false;
    }
    sharedReady = true;
    ESP_LOGD(TAG, "Computed shared secret for label=%s", label.c_str());

#else
    // ATECC: compute shared secret — result goes directly to TempKey, never touches RAM
    uint8_t trimmedKey[64];
    memcpy(trimmedKey, peerPublicKey + 1, 64);

    int ecdh_ret = atcab_ecdh_base(
        ECDH_MODE_SOURCE_EEPROM_SLOT | ECDH_MODE_COPY_TEMP_KEY,
        slot, trimmedKey, nullptr, nullptr);
    if (ecdh_ret != 0) {
        ESP_LOGE(TAG, "ECDH key agreement failed: %d", ecdh_ret);
        return false;
    }
    sharedReady = true;
    ESP_LOGD(TAG, "Computed shared secret for label=%s slot=%u", label.c_str(), slot);
#endif

    // Derive AES key from the computed shared secret
    int ret = deriveAESKeyFromSecret(base64pubKey);
    if (ret != 0) {
        ESP_LOGE(TAG, "Failed to derive AES key from shared secret: %d", ret);
        return false;
    }
    memcpy(sessionLabel_, label.c_str(), SlotManager::LABEL_LEN);
    sessionLabel_[SlotManager::LABEL_LEN] = '\0';
    sessionLabelTouched_ = false;

    return true;
}

// Suite 2: lookup an identity-package label without touching ECDH material.
bool SecureSession::isLabelEnrolled(const char* label)
{
    if (label == nullptr || strlen(label) != SlotManager::LABEL_LEN) return false;
    return slotManager_.findSlot(label) != SlotManager::INVALID_SLOT;
}

void SecureSession::touchEnrolledLabel(const char* label)
{
    if (label == nullptr || strlen(label) != SlotManager::LABEL_LEN) return;
    slotManager_.touch(label);
}

void SecureSession::removeEnrolledLabel(const char* label)
{
    if (label == nullptr || strlen(label) != SlotManager::LABEL_LEN) return;
    uint8_t slot = slotManager_.findSlot(label);
    if (slot == SlotManager::INVALID_SLOT) return;
#ifdef USE_SOFTWARE_CRYPTO
    char name[8];
    swPrivateKeyName(slot, name);
    preferences.begin("swpkeys", false);
    preferences.remove(name);
    preferences.end();
#else
    (void)slot;
#endif
    slotManager_.remove(label);
}

int SecureSession::enrollPeerLabelForConnection(uint32_t generation, const char* label)
{
    if (!isConnectionGenerationCurrent(generation)) return -1;
#ifdef SECURE_SESSION_TEST_HOOKS
    if (connectionMutationHook != nullptr) connectionMutationHook(this);
#endif
    // Snapshot the table so a stale generation restores the exact prior LRU
    // order, including an entry this enrollment may have evicted. Private-key
    // cleanup for an evicted legacy entry is deferred until after the check,
    // so rollback leaves its key intact too.
    SlotManager backup = slotManager_;
    char evicted[SlotManager::LABEL_LEN + 1] = {0};
    uint8_t evictedSlot = SlotManager::INVALID_SLOT;
    int slot = assignPeerLabel(label, evicted, &evictedSlot);
    if (slot < 0) return -1;
    if (!isConnectionGenerationCurrent(generation)) {
        slotManager_ = backup;
        slotManager_.save();
        return -1;
    }

#ifdef USE_SOFTWARE_CRYPTO
    // If the evicted entry was a legacy ECDH pairing, drop its private key so
    // flash does not retain unreachable secrets.
    if (evictedSlot != SlotManager::INVALID_SLOT) {
        char evictedName[8];
        swPrivateKeyName(evictedSlot, evictedName);
        preferences.begin("swpkeys", false);
        preferences.remove(evictedName);
        preferences.end();
    }
#else
    (void)evictedSlot;
#endif

    ESP_LOGI(TAG, "Suite-2 pairing enrolled in slot %u (label=%s)",
             static_cast<unsigned>(slot), label);
    return 0;
}

// Suite 2 enrolls a transmitter by label only. There is no private ECDH key
// to persist: the peer proves possession of its ML-DSA key on every connect.
int SecureSession::enrollPeerLabel(const char* label)
{
    char evicted[SlotManager::LABEL_LEN + 1] = {0};
    uint8_t evictedSlot = SlotManager::INVALID_SLOT;
    int slot = assignPeerLabel(label, evicted, &evictedSlot);
    if (slot < 0) return -1;

#ifdef USE_SOFTWARE_CRYPTO
    if (evictedSlot != SlotManager::INVALID_SLOT) {
        char evictedName[8];
        swPrivateKeyName(evictedSlot, evictedName);
        preferences.begin("swpkeys", false);
        preferences.remove(evictedName);
        preferences.end();
    }
#else
    (void)evictedSlot;
#endif

    ESP_LOGI(TAG, "Suite-2 pairing enrolled in slot %u (label=%s)",
             static_cast<unsigned>(slot), label);
    return 0;
}

int SecureSession::assignPeerLabel(const char* label, char* evicted,
                                   uint8_t* evictedSlotOut)
{
    if (label == nullptr || strlen(label) != SlotManager::LABEL_LEN) {
        ESP_LOGE(TAG, "enrollPeerLabel: invalid label");
        return -1;
    }

    uint8_t evictedSlot = SlotManager::INVALID_SLOT;
    bool isNew = false;
    uint8_t slot = slotManager_.assign(label, &isNew, evicted, &evictedSlot);
    (void)isNew;
    if (slot == SlotManager::INVALID_SLOT) {
        ESP_LOGE(TAG, "enrollPeerLabel: no slot available");
        return -1;
    }
    if (evicted[0] != '\0') {
        ESP_LOGW(TAG, "Evicted label '%s' from slot %u", evicted,
                 static_cast<unsigned>(evictedSlot));
    }
    if (evictedSlotOut != nullptr) *evictedSlotOut = evictedSlot;
    return static_cast<int>(slot);
}

// Debugging helper to print uint8_t arrays as base64 strings via esp_log
void SecureSession::printBase64(const uint8_t* data, size_t dataLen)
{
    // Calculate the output length: base64 output is ~1.37x input, so (4 * ceil(dataLen / 3))
    size_t outputLen = 4 * ((dataLen + 2) / 3);
    unsigned char encoded[outputLen + 1]; // +1 for null-terminator
    size_t actualLen = 0;

    int ret = mbedtls_base64_encode(
        encoded,
        sizeof(encoded),
        &actualLen,
        data,
        dataLen);

    if (ret == 0) {
        encoded[actualLen] = '\0';
        ESP_LOGD(TAG, "%s", (const char*)encoded);
    } else {
        ESP_LOGE(TAG, "Base64 encoding failed, err %d", ret);
    }
}

// Helper: HKDF-Extract and Expand using SHA-256 [TODO: Move to cryptoauthlib]
int SecureSession::hkdf_sha256(const uint8_t* salt, size_t salt_len,
    const uint8_t* ikm, size_t ikm_len,
    const uint8_t* info, size_t info_len,
    uint8_t* okm, size_t okm_len)
{
    if ((salt == nullptr && salt_len != 0) ||
        (ikm == nullptr && ikm_len != 0) ||
        (info == nullptr && info_len != 0) ||
        (okm == nullptr && okm_len != 0)) {
        return -1;
    }

    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md) {
        if (okm != nullptr && okm_len != 0) secureZeroBuf(okm, okm_len);
        return -1;
    }

    const size_t hash_len = 32;
    // RFC 5869: the block counter is one byte, so at most 255 blocks.
    if (okm_len > 255 * hash_len) {
        if (okm != nullptr && okm_len != 0) secureZeroBuf(okm, okm_len);
        return -1;
    }
    const size_t n = (okm_len + hash_len - 1) / hash_len;

    uint8_t pre_key[32] = {};
    uint8_t t[32] = {};
    int ret = 0;

    // HKDF-Extract: pre_key = HMAC(salt, IKM)
    ret = mbedtls_md_hmac(md, salt, salt_len, ikm, ikm_len, pre_key);
    if (ret == 0) {
        size_t t_len = 0;
        uint8_t counter = 1;
        size_t pos = 0;

        for (size_t i = 0; i < n; i++) {
            mbedtls_md_context_t ctx;
            mbedtls_md_init(&ctx);
            ret = mbedtls_md_setup(&ctx, md, 1);
            if (ret == 0) ret = mbedtls_md_hmac_starts(&ctx, pre_key, hash_len);
            if (ret == 0 && i != 0) ret = mbedtls_md_hmac_update(&ctx, t, t_len);
            if (ret == 0 && info_len != 0) ret = mbedtls_md_hmac_update(&ctx, info, info_len);
            if (ret == 0) ret = mbedtls_md_hmac_update(&ctx, &counter, 1);
            if (ret == 0) ret = mbedtls_md_hmac_finish(&ctx, t);
            mbedtls_md_free(&ctx);
            if (ret != 0) break;

            const size_t to_copy = (pos + hash_len > okm_len) ? (okm_len - pos) : hash_len;
            memcpy(okm + pos, t, to_copy);
            pos += to_copy;
            t_len = hash_len;
            counter++;
        }
    }

    secureZeroBuf(pre_key, sizeof(pre_key));
    secureZeroBuf(t, sizeof(t));
    if (ret != 0) {
        if (okm != nullptr && okm_len != 0) secureZeroBuf(okm, okm_len);
        return ret;
    }
    return 0;
}

// Pairing identity label: SHA-256(base64 public key), truncated to 128 bits.
// Matches pairing_label.h and docs/PQC.md "配对身份标签". The previous 48-bit
// label is retired; old registrations require re-pairing.
String SecureSession::hashKey(const char* longKey) {
  if (longKey == nullptr) return "";

  unsigned char digest[32];
  int ret = mbedtls_sha256((const unsigned char*)longKey, strlen(longKey), digest, 0);
  if (ret != 0) return "";

  char hex[toothpaste::kPairingLabelHexLen + 1];
  toothpaste::pairingLabelHex(digest, hex);
  return String(hex);
}

// Get the device name from storage
bool SecureSession::getDeviceName(String &deviceNameBuffer){
    preferences.begin("identity", true);
    bool ret = preferences.isKey("blename"); // Check if the AES key for the given public key exists
    // If the name string exists return it
    if(ret){
        deviceNameBuffer = preferences.getString("blename");
    }

    preferences.end();
    return ret;
}

// Set the device name
bool SecureSession::setDeviceName(const char* deviceName){
    preferences.begin("identity", false);

    bool ret = preferences.isKey("blename"); // Check if the name key exists
    
    // If the name string exists remove it before setting the new name to prevent stale data
    if(ret){
        preferences.remove("blename");
    }

    ESP_LOGD(TAG, "Key deletion status: %d", ret);
    ESP_LOGI(TAG, "Saving device name: %s", deviceName);

    ret = preferences.putString("blename", deviceName);
    preferences.end();
    return ret;
}
