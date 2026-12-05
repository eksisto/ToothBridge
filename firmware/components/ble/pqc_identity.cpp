#include "pqc_identity.h"

#include <Preferences.h>
#include <esp_log.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

#include <cstring>

#include "identity_package.h"
#include "pqc.h"
#include "pqc_worker.h"

namespace toothpaste {

namespace {

constexpr char TAG[] = "PQC_ID";

// NVS layout. Key names must stay <= 15 characters (ESP-IDF limit).
constexpr char kNamespace[] = "pqcident";
constexpr char kKeyVersion[] = "ver";
constexpr char kKeySecret[] = "sk";
constexpr char kKeyPublic[] = "pk";
constexpr uint32_t kIdentityVersion = 1;

bool s_ready = false;
uint8_t s_publicKey[PQC_MLDSA65_PUBLICKEYBYTES];
uint8_t s_secretKey[PQC_MLDSA65_SECRETKEYBYTES];
uint8_t s_package[kV3IdentityMaxPackageBytes];
size_t s_packageLen = 0;
char s_label[kPairingLabelHexLen + 1];
char s_commitment[64];  // base64(32) = 44 chars + NUL

bool loadFromNvs()
{
    Preferences prefs;
    if (!prefs.begin(kNamespace, true)) return false;

    const uint32_t version = prefs.getUInt(kKeyVersion, 0);
    const size_t pkLen = prefs.getBytesLength(kKeyPublic);
    const size_t skLen = prefs.getBytesLength(kKeySecret);
    bool ok = version == kIdentityVersion &&
              pkLen == sizeof(s_publicKey) &&
              skLen == sizeof(s_secretKey) &&
              prefs.getBytes(kKeyPublic, s_publicKey, sizeof(s_publicKey)) == sizeof(s_publicKey) &&
              prefs.getBytes(kKeySecret, s_secretKey, sizeof(s_secretKey)) == sizeof(s_secretKey);
    prefs.end();
    return ok;
}

bool saveToNvs()
{
    Preferences prefs;
    if (!prefs.begin(kNamespace, false)) return false;
    bool ok = prefs.putBytes(kKeyPublic, s_publicKey, sizeof(s_publicKey)) == sizeof(s_publicKey) &&
              prefs.putBytes(kKeySecret, s_secretKey, sizeof(s_secretKey)) == sizeof(s_secretKey) &&
              prefs.putUInt(kKeyVersion, kIdentityVersion) == 4;
    prefs.end();
    return ok;
}

bool buildDerived()
{
    s_packageLen = identityPackageEncode(s_publicKey, sizeof(s_publicKey),
                                         s_package, sizeof(s_package));
    if (s_packageLen == 0) {
        ESP_LOGE(TAG, "Identity package encoding failed");
        return false;
    }
    if (!identityPackageLabel(s_package, s_packageLen, s_label)) {
        ESP_LOGE(TAG, "Identity label derivation failed");
        return false;
    }

    uint8_t digest[32];
    if (mbedtls_sha256(s_package, s_packageLen, digest, 0) != 0) return false;
    size_t written = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(s_commitment),
                              sizeof(s_commitment), &written,
                              digest, sizeof(digest)) != 0) {
        return false;
    }
    s_commitment[written] = '\0';
    return true;
}

}  // namespace

bool identityPackageLabel(const uint8_t* package, size_t len,
                          char out[kPairingLabelHexLen + 1])
{
    if (package == nullptr || out == nullptr || len == 0) return false;

    uint8_t digest[32];
    if (mbedtls_sha256(package, len, digest, 0) != 0) return false;
    pairingLabelHex(digest, out);
    return true;
}

bool pqcIdentityInit()
{
    if (s_ready) return true;

    if (loadFromNvs()) {
        ESP_LOGI(TAG, "Loaded ML-DSA-65 identity from NVS");
    } else {
        ESP_LOGW(TAG, "Generating a new ML-DSA-65 identity keypair");
        if (pqcWorkerMldsaKeypair(s_publicKey, s_secretKey) != 0) {
            ESP_LOGE(TAG, "ML-DSA-65 key generation failed");
            return false;
        }
        if (!saveToNvs()) {
            // Keep running with the in-RAM key so pairing is still possible;
            // the next boot will generate a different identity and existing
            // pairings will be rejected.
            ESP_LOGE(TAG, "Failed to persist the ML-DSA-65 identity");
        }
    }

    if (!buildDerived()) {
        memset(s_secretKey, 0, sizeof(s_secretKey));
        return false;
    }
    s_ready = true;
    ESP_LOGI(TAG, "Identity package %u B, label=%s, commitment=%s",
             static_cast<unsigned>(s_packageLen), s_label, s_commitment);
    return true;
}

const uint8_t* pqcIdentityPackage(size_t& outLen)
{
    outLen = s_ready ? s_packageLen : 0;
    return s_ready ? s_package : nullptr;
}

bool pqcIdentityReady()
{
    return s_ready;
}

const char* pqcIdentityLabel()
{
    return s_ready ? s_label : "";
}

const char* pqcIdentityCommitment()
{
    return s_ready ? s_commitment : "";
}

bool pqcIdentityChunk(uint8_t index, const uint8_t*& outData, size_t& outLen)
{
    outData = nullptr;
    outLen = 0;
    if (!s_ready || index >= kIdentityChunkCount) return false;

    const size_t offset = static_cast<size_t>(index) * kIdentityChunkBytes;
    if (offset >= s_packageLen) return true;  // valid index, empty chunk

    size_t len = s_packageLen - offset;
    if (len > kIdentityChunkBytes) len = kIdentityChunkBytes;
    outData = s_package + offset;
    outLen = len;
    return true;
}

bool pqcIdentitySign(const uint8_t* msg, size_t msgLen,
                     uint8_t* sig, size_t* sigLen)
{
    if (!s_ready || sig == nullptr || sigLen == nullptr) return false;
    return pqcWorkerMldsaSign(sig, sigLen, msg, msgLen, s_secretKey) == 0;
}

}  // namespace toothpaste
