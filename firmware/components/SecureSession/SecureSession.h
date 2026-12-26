#include <Arduino.h>
#include <atomic>
#include <string>
#include <esp_log.h>
#include <psa/crypto.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include <mbedtls/base64.h>

#ifndef USE_SOFTWARE_CRYPTO
#include "cryptoauthlib.h"
#endif

#include "toothpacket.pb.h"
#include "SlotManager.h"


#ifndef SECURESESSION_H
#define SECURESESSION_H

// True after SecureSession::init() successfully initialized the ATECC608B.
// Always false on software-crypto builds.
bool ateccInitialized();

class SecureSession {
public:
    static constexpr size_t ENC_KEYSIZE = 32;    // 256-bit (32 byte) AES and ECDH keys
    static constexpr size_t PUBKEY_SIZE = 33;    // Uncompressed point size for secp256r1
    
    static constexpr size_t IV_SIZE = 12;        // Recommended IV size for AES-GCM
    static constexpr size_t TAG_SIZE = 16;       // AES-GCM authentication tag size
    static constexpr size_t HEADER_SIZE = 4;     // Size of the header  [packetId(0), slowmode(1), packetNumber(2), totalPackets(3)]
    
    static constexpr size_t MAX_PAIRED_DEVICES = 5; // Number of devices that can be registered as 'transmitters' at once

    SecureSession();
    ~SecureSession();


    unsigned char sessionSalt[32] = {0}; // Salt for the current session
    char base64pubKey[45] = {0};         // Pairing code (suite-2 identity commitment), populated by enterPairingMode()


    // Initialize PSA Crypto subsystem; must be called before other operations
    int init();

    // Legacy ECDH keygen. Batch 5 retired new ECDH pairings; suite 2 never
    // calls this. Kept for code that still needs an ephemeral P-256 pair.
    int generateKeypair(uint8_t outPublicKey[PUBKEY_SIZE], size_t& outPubLen);

    // Enter pairing: set the device state and type `displayCode` over HID
    // after a short delay. Batch 5 pairing is suite 2 only, so the code is the
    // base64 SHA-256 commitment over the board identity package; no ECDH
    // keypair is generated for new pairings anymore.
    void enterPairingMode(const char* displayCode);

    // Compute shared secret given peer public key bytes.
    // deferCommit: do not persist the pairing registration yet. Batch 3 uses
    // this for new pairings that requested v2; commitDeferredPairing() runs
    // after the hybrid handshake completes.
    int computeSharedSecret(const uint8_t peerPublicKey[PUBKEY_SIZE], size_t peerPubLen,
                            const char* base64pubKey, bool deferCommit = false);

    // Finalize a pairing whose registration was deferred. Returns true when
    // there was nothing pending or the commit succeeded. A stale connection
    // generation aborts or rolls back the registration instead of committing.
    bool commitDeferredPairing(uint32_t generation);

    // Drop a deferred pairing (v2 failed, AUTH restarted, or the connection
    // never completed). Also releases the reserved slot and the ephemeral
    // ECDH key so a half-finished v2 pairing cannot be used over v1.
    void abortDeferredPairing();

    // True while a new registration is withheld until the hybrid handshake
    // completes. Data packets must be refused in this window: accepting a v1
    // packet here is exactly the downgrade the deferral exists to prevent.
    bool pairingCommitDeferred() const { return pairingCommitDeferred_; }

    // Encrypt plaintext buffer, outputs ciphertext and auth tag
    int encrypt(
        const uint8_t* plaintext, size_t plaintext_len,
        uint8_t* ciphertext,
        uint8_t IV[IV_SIZE],
        uint8_t TAG[TAG_SIZE],
        const char* base64pubKey);

    // Decrypt ciphertext buffer using IV and auth tag. The caller owns the
    // output buffer and must pass its capacity: no implicit NUL terminator is
    // written, because the decrypted length is exactly ciphertext_len and a
    // caller-sized buffer is the only thing that can bound it.
    int decrypt(
        const uint8_t IV[IV_SIZE],
        size_t ciphertext_len,
        const uint8_t* ciphertext, 
        const uint8_t TAG[TAG_SIZE],
        uint8_t* plaintext_out,
        size_t out_capacity,
        const char* base64pubKey
    );
    
    int decrypt(toothpaste_DataPacket* packet, uint8_t* decrypted_out,
                size_t out_capacity, const char* base64pubKey);

    bool isSharedSecretReady() const { return sharedReady; }

    // Session key gate. aesKey is a zeroed array until a handshake installs a
    // key, so "can decrypt" alone never meant "this peer is authenticated":
    // any centre could seal a packet with 32 zero bytes. The data path checks
    // hasSessionKey() before it touches aesKey at all.
    bool hasSessionKey() const { return aesKeyReady; }

    // Set once the peer proved it derives the same key (VERIFY/PONG with a
    // matching transcript). A fresh key is unverified: setSessionKey() and
    // deriveAESKeyFromSecret() clear it, the VERIFY branch sets it. Touching
    // the LRU here is what makes the slot table reflect verified sessions only.
    bool sessionVerified() const { return sessionVerified_; }
    void markSessionVerified();
    // Refresh the LRU for the label of an authenticated session, at most once
    // per session. v1 clients have no VERIFY packet, so a successful v1
    // decryption calls this; v2/suite-2 reach it through markSessionVerified()
    // or touchEnrolledLabel().
    void touchSessionLabel();

    // Connection epoch. Connect/disconnect run on the NimBLE host task while
    // handshake verification runs on packetTask. A handshake captures the
    // epoch when it starts and may only install its key while that epoch is
    // still current; a disconnect/reconnect invalidates the stale result.
    uint32_t connectionGeneration() const
    {
        return connectionGeneration_.load(std::memory_order_acquire);
    }
    uint32_t bumpConnectionGeneration()
    {
        return connectionGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    bool isConnectionGenerationCurrent(uint32_t generation) const
    {
        return generation != 0 && connectionGeneration() == generation;
    }

    // Drop the session key. Called on disconnect so the next connection starts
    // without a usable key instead of inheriting this session's one.
    void clearSessionKey();

    // Check if an AUTH packet is known and compute shared secret on-the-fly
    bool loadIfEnrolled(const uint8_t* peerPublicKey, size_t peerPubLen, const char* base64pubKey);

    // --- suite 2: pure-PQC identity (docs/PQC.md "Suite 2") ---
    // The label is SHA-256(identity package) truncated to 128 bits, in the
    // same 32-hex format as the docs/PQC.md "配对身份标签" ECDH label. Suite 2 never does ECDH,
    // so enrollment only records the label; the transmitter's identity
    // package travels in the handshake and is verified against this label.
    bool isLabelEnrolled(const char* label);
    int enrollPeerLabel(const char* label);
    // Enroll only while the connection that negotiated the pairing is current;
    // rolls back the enrollment if the epoch changes during the NVS write.
    int enrollPeerLabelForConnection(uint32_t generation, const char* label);
    // Remove a label enrolled by a stale handshake (rollback helper).
    void removeEnrolledLabel(const char* label);
    // Bumps the LRU after the peer proved its identity (CLIENT_SIG verified).
    void touchEnrolledLabel(const char* label);

    // Device name functions 
    bool getDeviceName(String &deviceName);
    bool setDeviceName(const char* deviceName);

    // Derive AES key from stored shared secret on-demand
    int deriveAESKeyFromSecret(const char* base64pubKey);

    // --- v2 hybrid handshake support (docs/PQC.md "旧套件（兼容窗口）") ---
    // The v2 combiner needs the raw static ECDH secret in RAM. In ATECC
    // builds it stays in TempKey and this returns false; v2 is disabled
    // there (see docs/PQC.md "硬件与平台约束").
    bool sharedSecretInRam() const;
    const uint8_t* sharedSecretBytes() const { return sharedSecret; }

    // Raw 65-byte uncompressed peer public key from the last AUTH packet.
    const uint8_t* peerPublicKeyBytes(size_t& outLen) const;

    // HKDF-SHA256 with a NUL-terminated info string.
    int hkdfSha256(const uint8_t *salt, size_t salt_len,
                   const uint8_t *ikm, size_t ikm_len,
                   const char *info, uint8_t *okm, size_t okm_len);

    // Replace the active AES-256-GCM key (used when v2 completes).
    int setSessionKey(const uint8_t key[ENC_KEYSIZE]);
    // Install a handshake's key only if the connection that negotiated it is
    // still current. Leaves the session untouched on a stale generation.
    int setSessionKeyForConnection(uint32_t generation,
                                   const uint8_t key[ENC_KEYSIZE]);
#ifdef SECURE_SESSION_TEST_HOOKS
    // Host tests only: runs between the epoch check and the state mutation so
    // a test can bump the epoch and exercise the rollback path.
    static void (*connectionMutationHook)(SecureSession*);
#endif

    // Encrypt/decrypt with an explicit key (K0 during the v2 handshake).
    int encryptWithKey(const uint8_t key[ENC_KEYSIZE],
                       const uint8_t *plaintext, size_t plaintext_len,
                       uint8_t *ciphertext,
                       uint8_t IV[IV_SIZE],
                       uint8_t TAG[TAG_SIZE]);
    int decryptWithKey(const uint8_t key[ENC_KEYSIZE],
                       toothpaste_DataPacket* packet,
                       uint8_t* decrypted_out,
                       size_t out_capacity);
    int decryptWithKey(const uint8_t key[ENC_KEYSIZE],
                       const uint8_t iv[IV_SIZE],
                       size_t ciphertext_len,
                       const uint8_t* ciphertext,
                       const uint8_t tag[TAG_SIZE],
                       uint8_t* plaintext_out,
                       size_t out_capacity);

private:

    // The gcm context 
    mbedtls_gcm_context gcm;
    uint8_t sharedSecret[ENC_KEYSIZE]; // Shared secret buffer (RAM in software mode; stays in ATECC TempKey on hardware)

#ifndef USE_SOFTWARE_CRYPTO
    ATCAIfaceCfg cfg;
#endif

    // Shared secret and session key management
    String hashKey(const char* longKey);
    bool sharedReady;

    // Pairing registration waiting for the v2 handshake to finish.
    char deferredLabel_[SlotManager::LABEL_LEN + 1];
    bool pairingCommitDeferred_;

    // Raw peer public key from the AUTH packet; part of the v2 transcript.
    uint8_t peerPublicKeyRaw[65];
    size_t peerPublicKeyLen;
    
    // Session AES key - generated once per session from shared secret, used for all packets
    uint8_t aesKey[ENC_KEYSIZE];
    bool aesKeyReady;
    bool sessionVerified_ = false;
    // Label enrolled for the current session; touched after authentication.
    char sessionLabel_[SlotManager::LABEL_LEN + 1];
    bool sessionLabelTouched_;
    // Monotonic connection epoch, bumped on every connect and disconnect.
    std::atomic<uint32_t> connectionGeneration_{0};


    SlotManager slotManager_;

    // Internal helper functions

    // Persist peer key mapping (and private key in software mode) to NVS after ECDH
    int commitPeerKey(const char* label);
    // Write one label into the table without touching private-key material.
    // Returns the assigned slot (0..CAPACITY-1) or -1 on failure.
    int assignPeerLabel(const char* label, char* evicted, uint8_t* evictedSlot);
    

    
    // HKDF key derivation using SHA-256
    int hkdf_sha256(const uint8_t *salt, size_t salt_len,
                const uint8_t *ikm, size_t ikm_len,
                const uint8_t *info, size_t info_len,
                uint8_t *okm, size_t okm_len);
    
    // Debug helper to print bytes as base64
    void printBase64(const uint8_t * data, size_t dataLen);

};

#endif