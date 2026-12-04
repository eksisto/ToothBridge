#include "ble_v2.h"

#include <cstring>

#include "ble.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "pb_encode.h"
#include "pqc.h"
#include "v2_transcript.h"

namespace toothpaste {

namespace {

constexpr char TAG[] = "BLE_V2";

// Domain separators. These strings and the transcript layout are part of the
// wire protocol; the TypeScript and Python implementations must use exactly
// the same bytes (docs/PROTOCOL.md, "v2 key exchange").
constexpr char kKexInfo[] = "toothpaste-v2-kex";
constexpr char kAeadInfo[] = "toothpaste-v2 aead";
constexpr char kTranscriptLabel[] = "toothpaste-v2 transcript";

constexpr uint8_t kHandshakeKemPub = 1;  // board -> transmitter
constexpr uint8_t kHandshakeKemCt = 2;   // transmitter -> board

constexpr size_t kKemPkLen = PQC_MLKEM768_PUBLICKEYBYTES;
constexpr size_t kKemSkLen = PQC_MLKEM768_SECRETKEYBYTES;
constexpr size_t kKemCtLen = PQC_MLKEM768_CIPHERTEXTBYTES;
constexpr size_t kSsLen = PQC_MLKEM768_SHAREDSECRETBYTES;

// KEM_PUB travels in ResponsePacket.handshakeData (max 480 B incl. iv/tag),
// the same budget as the client->board direction.
constexpr size_t kMaxFragmentPayload = 430;
constexpr size_t kPreferredFragmentPayload = 420;  // MTU 517
constexpr size_t kMinFragmentPayload = 50;

V2State s_state = V2State::kIdle;
uint8_t s_kemPk[kKemPkLen];
uint8_t s_kemSk[kKemSkLen];
uint8_t s_k0[kSsLen];
uint8_t s_transcript[32];

void secureZero(void* p, size_t n)
{
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--) *v++ = 0;
}

size_t fragmentPayloadForMtu(uint16_t mtu)
{
    if (mtu <= 96) return 0;
    size_t payload = static_cast<size_t>(mtu) - 96;
    if (payload > kPreferredFragmentPayload) payload = kPreferredFragmentPayload;
    return payload;
}

// transcript_hash = SHA-256(
//     "toothpaste-v2 transcript" ||
//     u16le(len(auth_pub)) || auth_pub ||
//     salt0 (32) ||
//     u32le(len(kem_pub)) || kem_pub ||
//     u32le(len(kem_ct)) || kem_ct )
bool buildTranscript(SecureSession* session, const uint8_t* kemCt, size_t kemCtLen,
                     uint8_t out[32])
{
    size_t authLen = 0;
    const uint8_t* authPub = session->peerPublicKeyBytes(authLen);
    if (authPub == nullptr || authLen != 65) {
        ESP_LOGE(TAG, "Transcript: peer public key unavailable (len=%u)",
                 static_cast<unsigned>(authLen));
        return false;
    }
    if (kemCtLen != kKemCtLen) {
        ESP_LOGE(TAG, "Transcript: KEM ciphertext length %u != %u",
                 static_cast<unsigned>(kemCtLen), static_cast<unsigned>(kKemCtLen));
        return false;
    }

    uint8_t encoded[kV2TranscriptMaxBytes];
    const size_t len = v2TranscriptEncode(
        authPub, authLen,
        session->sessionSalt, sizeof(session->sessionSalt),
        s_kemPk, kKemPkLen,
        kemCt, kemCtLen,
        encoded, sizeof(encoded));
    if (len == 0) {
        ESP_LOGE(TAG, "Transcript encoding failed");
        return false;
    }
    return mbedtls_sha256(encoded, len, out, 0) == 0;
}

}  // namespace

bool v2Supported()
{
#ifdef USE_SOFTWARE_CRYPTO
    return true;
#else
    // ATECC keeps ss_static in TempKey; the combiner needs it in RAM.
    return false;
#endif
}

V2State v2State() { return s_state; }
bool v2Active() { return s_state == V2State::kActive; }
bool v2Offered() { return s_state == V2State::kOffered; }
bool v2BlocksData()
{
    return s_state == V2State::kOffered || s_state == V2State::kFailed;
}

void v2Reset()
{
    secureZero(s_kemSk, sizeof(s_kemSk));
    secureZero(s_k0, sizeof(s_k0));
    secureZero(s_transcript, sizeof(s_transcript));
    secureZero(s_kemPk, sizeof(s_kemPk));  // public, but keeps state deterministic
    s_state = V2State::kIdle;
}

bool v2Offer(SecureSession* session)
{
    if (!v2Supported() || session == nullptr) {
        ESP_LOGW(TAG, "v2 not supported on this build");
        return false;
    }
    if (!session->sharedSecretInRam()) {
        ESP_LOGE(TAG, "v2 requires the ECDH shared secret in RAM");
        s_state = V2State::kFailed;
        return false;
    }
    if (!session->isSharedSecretReady()) {
        ESP_LOGE(TAG, "v2 offered before the shared secret is ready");
        s_state = V2State::kFailed;
        return false;
    }

    v2Reset();

    int64_t t0 = esp_timer_get_time();
    if (pqc_keypair(s_kemPk, s_kemSk) != 0) {
        ESP_LOGE(TAG, "ML-KEM keygen failed");
        secureZero(s_kemSk, sizeof(s_kemSk));
        s_state = V2State::kFailed;
        return false;
    }
    int64_t keygenUs = esp_timer_get_time() - t0;

    if (session->hkdfSha256(session->sessionSalt, sizeof(session->sessionSalt),
                            session->sharedSecretBytes(), SecureSession::ENC_KEYSIZE,
                            kKexInfo, s_k0, sizeof(s_k0)) != 0) {
        ESP_LOGE(TAG, "K0 derivation failed");
        secureZero(s_kemSk, sizeof(s_kemSk));
        secureZero(s_k0, sizeof(s_k0));
        s_state = V2State::kFailed;
        return false;
    }

    uint16_t mtu = (bleConnId != 0) ? ble_att_mtu(bleConnId) : 0;
    const size_t payload = fragmentPayloadForMtu(mtu);
    if (payload < kMinFragmentPayload) {
        ESP_LOGE(TAG, "ATT MTU %u too small for KEM_PUB fragments", mtu);
        secureZero(s_kemSk, sizeof(s_kemSk));
        secureZero(s_k0, sizeof(s_k0));
        s_state = V2State::kFailed;
        return false;
    }
    const uint32_t fragCount =
        static_cast<uint32_t>((kKemPkLen + payload - 1) / payload);
    if (fragCount > 32) {
        ESP_LOGE(TAG, "KEM_PUB needs %lu fragments (max 32)",
                 static_cast<unsigned long>(fragCount));
        secureZero(s_kemSk, sizeof(s_kemSk));
        secureZero(s_k0, sizeof(s_k0));
        s_state = V2State::kFailed;
        return false;
    }

    t0 = esp_timer_get_time();
    for (uint32_t i = 0; i < fragCount; i++) {
        const size_t offset = static_cast<size_t>(i) * payload;
        size_t len = kKemPkLen - offset;
        if (len > payload) len = payload;

        toothpaste_HandshakePacket fragment = toothpaste_HandshakePacket_init_default;
        fragment.type = kHandshakeKemPub;
        fragment.fragIndex = i;
        fragment.fragCount = fragCount;
        memcpy(fragment.data.bytes, s_kemPk + offset, len);
        fragment.data.size = static_cast<pb_size_t>(len);

        uint8_t plaintext[480];
        pb_ostream_t stream = pb_ostream_from_buffer(plaintext, sizeof(plaintext));
        if (!pb_encode(&stream, toothpaste_HandshakePacket_fields, &fragment)) {
            ESP_LOGE(TAG, "KEM_PUB fragment encode failed: %s", PB_GET_ERROR(&stream));
            secureZero(s_kemSk, sizeof(s_kemSk));
            secureZero(s_k0, sizeof(s_k0));
            s_state = V2State::kFailed;
            return false;
        }

        uint8_t iv[SecureSession::IV_SIZE];
        uint8_t ciphertext[480];
        uint8_t tag[SecureSession::TAG_SIZE];
        if (session->encryptWithKey(s_k0, plaintext, stream.bytes_written,
                                    ciphertext, iv, tag) != 0) {
            ESP_LOGE(TAG, "KEM_PUB fragment encryption failed");
            secureZero(s_kemSk, sizeof(s_kemSk));
            secureZero(s_k0, sizeof(s_k0));
            s_state = V2State::kFailed;
            return false;
        }

        notifyHandshakeFragment(iv, ciphertext, stream.bytes_written, tag);
        // Let NimBLE drain its notify buffer; 3-19 fragments depending on MTU.
        // 20 ms is well under the 500 ms connection-time budget.
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    int64_t sendUs = esp_timer_get_time() - t0;

    s_state = V2State::kOffered;
    ESP_LOGI(TAG,
             "v2 offered: keygen=%lldus send=%lldus frag=%uB x %lu (MTU=%u), waiting KEM_CT",
             keygenUs, sendUs, static_cast<unsigned>(payload),
             static_cast<unsigned long>(fragCount), mtu);
    ESP_LOGI(TAG, "v2 stack headroom after keygen: %u bytes",
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    return true;
}

bool v2DecryptFragment(SecureSession* session, toothpaste_DataPacket* packet,
                       uint8_t* plaintext_out)
{
    if (s_state != V2State::kOffered || session == nullptr) {
        return false;
    }
    if (packet->cryptoSuite != 0) {
        ESP_LOGW(TAG, "KEM_CT fragment with cryptoSuite=%lu (expected 0)",
                 static_cast<unsigned long>(packet->cryptoSuite));
        return false;
    }
    return session->decryptWithKey(s_k0, packet, plaintext_out) == 0;
}

bool v2HandleMessage(SecureSession* session, uint8_t type,
                     const uint8_t* data, size_t len)
{
    if (s_state != V2State::kOffered || session == nullptr) {
        return false;
    }
    if (type != kHandshakeKemCt || len != kKemCtLen) {
        ESP_LOGW(TAG, "unexpected v2 message type=%u len=%u",
                 static_cast<unsigned>(type), static_cast<unsigned>(len));
        s_state = V2State::kFailed;
        secureZero(s_kemSk, sizeof(s_kemSk));
        secureZero(s_k0, sizeof(s_k0));
        return false;
    }

    int64_t t0 = esp_timer_get_time();
    uint8_t ssKem[kSsLen];
    if (pqc_decaps(ssKem, data, s_kemSk) != 0) {
        ESP_LOGE(TAG, "ML-KEM decapsulation failed");
        secureZero(s_kemSk, sizeof(s_kemSk));
        secureZero(s_k0, sizeof(s_k0));
        s_state = V2State::kFailed;
        return false;
    }
    int64_t decapsUs = esp_timer_get_time() - t0;
    // The ephemeral secret is single-use; erase it before any further work.
    secureZero(s_kemSk, sizeof(s_kemSk));

    uint8_t transcript[32];
    bool ok = buildTranscript(session, data, len, transcript);

    uint8_t salt[64];
    uint8_t ikm[64];
    uint8_t kSess[SecureSession::ENC_KEYSIZE];
    if (ok) {
        memcpy(salt, session->sessionSalt, sizeof(session->sessionSalt));
        memcpy(salt + 32, transcript, 32);
        memcpy(ikm, session->sharedSecretBytes(), SecureSession::ENC_KEYSIZE);
        memcpy(ikm + 32, ssKem, kSsLen);
        ok = session->hkdfSha256(salt, sizeof(salt), ikm, sizeof(ikm),
                                 kAeadInfo, kSess, sizeof(kSess)) == 0;
    }
    secureZero(ssKem, sizeof(ssKem));
    secureZero(ikm, sizeof(ikm));
    secureZero(salt, sizeof(salt));

    if (!ok) {
        ESP_LOGE(TAG, "v2 session key derivation failed");
        secureZero(kSess, sizeof(kSess));
        secureZero(s_k0, sizeof(s_k0));
        s_state = V2State::kFailed;
        return false;
    }

    if (session->setSessionKey(kSess) != 0) {
        ESP_LOGE(TAG, "v2 setSessionKey failed");
        secureZero(kSess, sizeof(kSess));
        secureZero(s_k0, sizeof(s_k0));
        s_state = V2State::kFailed;
        return false;
    }
    secureZero(kSess, sizeof(kSess));
    secureZero(s_k0, sizeof(s_k0));
    memcpy(s_transcript, transcript, sizeof(s_transcript));
    s_state = V2State::kActive;

    ESP_LOGI(TAG,
             "v2 active: decaps=%lldus total=%lldus, K_sess installed (stack headroom %u B)",
             decapsUs, esp_timer_get_time() - t0,
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    return true;
}

bool v2VerifyTranscript(const uint8_t* hash, size_t len)
{
    return s_state == V2State::kActive && hash != nullptr && len == 32 &&
           memcmp(hash, s_transcript, 32) == 0;
}

}  // namespace toothpaste
