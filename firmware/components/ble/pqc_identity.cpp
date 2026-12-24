#include "pqc_identity.h"

#include <Preferences.h>
#include <esp_log.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

#include <cstring>

#include "identity_package.h"
#include "pqc.h"
#include "pqc_worker.h"
#include "sdkconfig.h"
#include "secure_zero.h"

#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
#include "SecureSession.h"
#include "atecc_kek.h"
#include "identity_wrap.h"
#endif

namespace toothpaste {

namespace {

constexpr char TAG[] = "PQC_ID";

// NVS layout. Key names must stay <= 15 characters (ESP-IDF limit).
constexpr char kNamespace[] = "pqcident";
constexpr char kKeyVersion[] = "ver";
constexpr char kKeySecret[] = "sk";
constexpr char kKeyPublic[] = "pk";
#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
constexpr char kKeyWrapped[] = "skw";
#endif
constexpr uint32_t kIdentityVersionPlain = 1;
constexpr uint32_t kIdentityVersionWrapped = 2;

bool s_ready = false;
uint8_t s_publicKey[PQC_MLDSA65_PUBLICKEYBYTES];
uint8_t s_secretKey[PQC_MLDSA65_SECRETKEYBYTES];
uint8_t s_package[kV3IdentityMaxPackageBytes];
size_t s_packageLen = 0;
char s_label[kPairingLabelHexLen + 1];
char s_commitment[64];  // base64(32) = 44 chars + NUL

enum class NvsLoadState {
    kMissing,       // no identity stored: generate a new one
    kLoaded,        // identity loaded into s_publicKey/s_secretKey
    kWrappedOther,  // ver=2 entry this build cannot unwrap (software build)
    kCorrupt,       // stored identity is present but unreadable/unauthenticated
};

#if !defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
bool savePlainV1()
{
    Preferences prefs;
    if (!prefs.begin(kNamespace, false)) return false;
    const bool ok =
        prefs.putBytes(kKeyPublic, s_publicKey, sizeof(s_publicKey)) == sizeof(s_publicKey) &&
        prefs.putBytes(kKeySecret, s_secretKey, sizeof(s_secretKey)) == sizeof(s_secretKey) &&
        prefs.putUInt(kKeyVersion, kIdentityVersionPlain) == 4;
    prefs.end();
    return ok;
}
#endif

#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
constexpr size_t kWrappedBlobBytes =
    kIdentityWrapOverhead + PQC_MLDSA65_SECRETKEYBYTES;

// Wrap s_secretKey and persist pk/skw/ver=2. Reads skw back and compares its
// digest before advancing the version. On any failure returns false and leaves
// ver=1 (and its sk) intact for a retry on the next boot.
bool saveWrappedV2(const AteccKek& kek)
{
    uint8_t blob[kWrappedBlobBytes];
    size_t blobLen = 0;
    if (!identityWrap(kek.key, kek.serial, sizeof(kek.serial),
                      s_secretKey, sizeof(s_secretKey),
                      blob, sizeof(blob), &blobLen) ||
        blobLen != sizeof(blob)) {
        ESP_LOGE(TAG, "identityWrap failed");
        secureZero(blob, sizeof(blob));
        return false;
    }

    uint8_t digest[32];
    if (mbedtls_sha256(blob, blobLen, digest, 0) != 0) {
        ESP_LOGE(TAG, "digest of wrapped identity failed");
        secureZero(blob, sizeof(blob));
        return false;
    }

    Preferences prefs;
    if (!prefs.begin(kNamespace, false)) {
        ESP_LOGE(TAG, "cannot open NVS namespace for wrapped identity");
        secureZero(blob, sizeof(blob));
        secureZero(digest, sizeof(digest));
        return false;
    }

    bool ok = prefs.putBytes(kKeyPublic, s_publicKey, sizeof(s_publicKey)) ==
              sizeof(s_publicKey);
    if (ok) {
        ok = prefs.putBytes(kKeyWrapped, blob, blobLen) == blobLen;
    }
    if (ok) {
        // Read back into the same buffer and compare digests: a write that
        // silently dropped must not advance ver to 2.
        secureZero(blob, sizeof(blob));
        const size_t readBackLen =
            prefs.getBytesLength(kKeyWrapped) == blobLen
                ? prefs.getBytes(kKeyWrapped, blob, sizeof(blob))
                : 0;
        uint8_t readBackDigest[32];
        if (readBackLen == blobLen &&
            mbedtls_sha256(blob, blobLen, readBackDigest, 0) == 0) {
            ok = memcmp(digest, readBackDigest, sizeof(digest)) == 0;
        } else {
            ok = false;
        }
        secureZero(readBackDigest, sizeof(readBackDigest));
    }
    if (ok) {
        ok = prefs.putUInt(kKeyVersion, kIdentityVersionWrapped) == 4;
    }
    if (ok) {
        ok = prefs.getUInt(kKeyVersion, 0) == kIdentityVersionWrapped;
    }
    prefs.end();
    secureZero(blob, sizeof(blob));
    secureZero(digest, sizeof(digest));

    if (!ok) {
        ESP_LOGE(TAG, "Failed to persist wrapped ML-DSA-65 identity (ver=2)");
        return false;
    }
    return true;
}

// A crash between writing ver=2 and deleting sk leaves the plaintext key in
// NVS. Remove it once ver=2 is known good; failure is logged and retried on
// the next boot.
bool cleanupPlainV1Secret()
{
    Preferences prefs;
    if (!prefs.begin(kNamespace, false)) {
        ESP_LOGE(TAG, "Cannot open NVS namespace to remove plaintext identity key (sk)");
        return false;
    }
    bool ok = true;
    if (prefs.isKey(kKeySecret)) {
        if (prefs.remove(kKeySecret)) {
            ESP_LOGI(TAG, "Removed leftover plaintext identity key (sk)");
        } else {
            ESP_LOGE(TAG, "Failed to remove plaintext identity key (sk)");
            ok = false;
        }
    }
    prefs.end();
    return ok;
}

// Migrate a loaded v1 identity to ver=2. A missing/unusable KEK leaves v1
// usable and logs a warning; a failed migration also keeps v1 for retry.
void migrateV1ToWrapped()
{
    AteccKek kek;
    const AteccKekStatus status = ateccKekLoad(kek);
    if (status != AteccKekStatus::kOk) {
        ESP_LOGW(TAG,
                 "ATECC KEK unavailable (%s); keeping ML-DSA-65 identity "
                 "plaintext (ver=1), not bound to chip",
                 ateccKekStatusName(status));
        secureZero(&kek, sizeof(kek));
        return;
    }

    if (saveWrappedV2(kek)) {
        if (cleanupPlainV1Secret()) {
            ESP_LOGI(TAG, "ML-DSA-65 identity wrapped (ver=2); plaintext sk removed");
        } else {
            ESP_LOGW(TAG,
                     "ML-DSA-65 identity wrapped (ver=2); plaintext sk cleanup "
                     "failed and will retry on the next boot");
        }
    } else {
        ESP_LOGW(TAG,
                 "Identity wrap migration failed; keeping ver=1 plaintext for retry");
    }
    secureZero(&kek, sizeof(kek));
}
#endif  // CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP

NvsLoadState loadFromNvs()
{
    Preferences prefs;
    if (!prefs.begin(kNamespace, true)) {
        return NvsLoadState::kMissing;
    }

    const uint32_t version = prefs.getUInt(kKeyVersion, 0);
    const size_t pkLen = prefs.getBytesLength(kKeyPublic);
    const size_t skLen = prefs.getBytesLength(kKeySecret);
#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
    const size_t skwLen = prefs.getBytesLength(kKeyWrapped);
#endif

    if (version == kIdentityVersionWrapped) {
        if (pkLen != sizeof(s_publicKey) ||
            prefs.getBytes(kKeyPublic, s_publicKey, sizeof(s_publicKey)) !=
                sizeof(s_publicKey)) {
            prefs.end();
            ESP_LOGE(TAG, "NVS ver=2 identity has an invalid public key");
            return NvsLoadState::kCorrupt;
        }
#if !defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
        prefs.end();
        ESP_LOGW(TAG,
                 "Identity wrapped by an ATECC board (ver=2); this firmware "
                 "cannot unwrap it and leaves NVS untouched");
        return NvsLoadState::kWrappedOther;
#else
        if (skwLen != kWrappedBlobBytes) {
            prefs.end();
            ESP_LOGE(TAG, "NVS ver=2 wrapped key length %u != %u",
                     (unsigned)skwLen, (unsigned)kWrappedBlobBytes);
            return NvsLoadState::kCorrupt;
        }
        uint8_t blob[kWrappedBlobBytes];
        if (prefs.getBytes(kKeyWrapped, blob, sizeof(blob)) != sizeof(blob)) {
            prefs.end();
            ESP_LOGE(TAG, "NVS ver=2 wrapped key read failed");
            return NvsLoadState::kCorrupt;
        }
        prefs.end();

        AteccKek kek;
        const AteccKekStatus status = ateccKekLoad(kek);
        if (status != AteccKekStatus::kOk) {
            secureZero(blob, sizeof(blob));
            secureZero(&kek, sizeof(kek));
            ESP_LOGE(TAG,
                     "Identity is wrapped (ver=2) but ATECC KEK is unavailable: %s",
                     ateccKekStatusName(status));
            return NvsLoadState::kCorrupt;
        }
        size_t plainLen = 0;
        const bool unwrapped =
            identityUnwrap(kek.key, kek.serial, sizeof(kek.serial),
                           blob, sizeof(blob),
                           s_secretKey, sizeof(s_secretKey), &plainLen);
        secureZero(&kek, sizeof(kek));
        secureZero(blob, sizeof(blob));
        if (!unwrapped || plainLen != sizeof(s_secretKey)) {
            secureZero(s_secretKey, sizeof(s_secretKey));
            ESP_LOGE(TAG, "Identity corrupt: wrapped key failed authentication");
            return NvsLoadState::kCorrupt;
        }
        if (pqc_mldsa65_public_key_matches(s_publicKey, s_secretKey) != 1) {
            secureZero(s_secretKey, sizeof(s_secretKey));
            ESP_LOGE(TAG, "Identity corrupt: public key does not match secret key");
            return NvsLoadState::kCorrupt;
        }
        cleanupPlainV1Secret();
        ESP_LOGI(TAG, "Loaded wrapped ML-DSA-65 identity (ver=2) from NVS");
        return NvsLoadState::kLoaded;
#endif
    }

    if (version == kIdentityVersionPlain) {
        const bool ok =
            pkLen == sizeof(s_publicKey) &&
            skLen == sizeof(s_secretKey) &&
            prefs.getBytes(kKeyPublic, s_publicKey, sizeof(s_publicKey)) ==
                sizeof(s_publicKey) &&
            prefs.getBytes(kKeySecret, s_secretKey, sizeof(s_secretKey)) ==
                sizeof(s_secretKey);
        prefs.end();
        if (!ok) {
            secureZero(s_secretKey, sizeof(s_secretKey));
            ESP_LOGE(TAG, "NVS ver=1 identity is incomplete or malformed");
            return NvsLoadState::kCorrupt;
        }
#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
        migrateV1ToWrapped();
#else
        ESP_LOGI(TAG, "Loaded ML-DSA-65 identity from NVS (ver=1)");
#endif
        return NvsLoadState::kLoaded;
    }

    prefs.end();
    if (version == 0) {
        // Empty namespace or an interrupted first write before ver was set.
        return NvsLoadState::kMissing;
    }
    ESP_LOGE(TAG, "Unknown NVS identity version %lu; refusing to overwrite",
             (unsigned long)version);
    return NvsLoadState::kCorrupt;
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

#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
    // The ATECC608B must be initialized by SecureSession::init() before the
    // identity load reads the KEK. main.cpp calls sec.init() before bleSetup();
    // this check makes a future reordering fail loudly instead of silently
    // falling back to plaintext.
    if (!ateccInitialized()) {
        ESP_LOGE(TAG, "ATECC not initialized before identity load; suite 2 unavailable");
        return false;
    }
#endif

    const NvsLoadState state = loadFromNvs();
    if (state == NvsLoadState::kLoaded) {
        // loadFromNvs() logged the version and any migration result.
    } else if (state == NvsLoadState::kWrappedOther) {
        ESP_LOGE(TAG,
                 "Stored identity belongs to an ATECC identity-wrap build; "
                 "suite 2 unavailable on this firmware");
        secureZero(s_secretKey, sizeof(s_secretKey));
        secureZero(s_publicKey, sizeof(s_publicKey));
        return false;
    } else if (state == NvsLoadState::kCorrupt) {
        ESP_LOGE(TAG,
                 "Stored ML-DSA-65 identity is damaged or unavailable; "
                 "refusing to generate a new identity; suite 2 unavailable");
        secureZero(s_secretKey, sizeof(s_secretKey));
        secureZero(s_publicKey, sizeof(s_publicKey));
        return false;
    } else {
        ESP_LOGW(TAG, "Generating a new ML-DSA-65 identity keypair");
        if (pqcWorkerMldsaKeypair(s_publicKey, s_secretKey) != 0) {
            ESP_LOGE(TAG, "ML-DSA-65 key generation failed");
            secureZero(s_secretKey, sizeof(s_secretKey));
            secureZero(s_publicKey, sizeof(s_publicKey));
            return false;
        }
        bool saved = false;
#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
        AteccKek kek;
        const AteccKekStatus status = ateccKekLoad(kek);
        if (status == AteccKekStatus::kOk) {
            saved = saveWrappedV2(kek);
            if (!saved) {
                ESP_LOGE(TAG, "Failed to persist wrapped ML-DSA-65 identity");
            }
        } else {
            ESP_LOGE(TAG,
                     "ATECC KEK unavailable (%s); refusing plaintext identity fallback",
                     ateccKekStatusName(status));
            secureZero(&kek, sizeof(kek));
            secureZero(s_secretKey, sizeof(s_secretKey));
            secureZero(s_publicKey, sizeof(s_publicKey));
            return false;
        }
        secureZero(&kek, sizeof(kek));
#else
        saved = savePlainV1();
        if (!saved) {
            // Keep running with the in-RAM key so pairing is still possible;
            // the next boot will generate a different identity and existing
            // pairings will be rejected.
            ESP_LOGE(TAG, "Failed to persist the ML-DSA-65 identity");
        }
#endif
        (void)saved;
    }

    if (!buildDerived()) {
        secureZero(s_secretKey, sizeof(s_secretKey));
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
