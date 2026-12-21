#include "identity_wrap.h"

#include <cstring>
#include <limits>

#include "identity_wrap_crypto.h"
#include "secure_zero.h"

namespace toothpaste {

namespace {

constexpr uint8_t kAadMagic[4] = {'T', 'P', 'Q', '1'};
constexpr char kHkdfInfo[] = "toothpaste/pqc-ident/v1";

constexpr size_t kVersionOffset = 0;
constexpr size_t kNonceOffset = 1;
constexpr size_t kCipherOffset = kNonceOffset + kIdentityWrapNonceBytes;

bool buildAad(uint8_t version, const uint8_t* serial, size_t serialLen,
              uint8_t* aad, size_t aadCap, size_t& aadLen)
{
    if (serialLen == 0 || serialLen > kIdentityWrapMaxSerialBytes) return false;
    if (aadCap < sizeof(kAadMagic) + 1 + serialLen) return false;

    memcpy(aad, kAadMagic, sizeof(kAadMagic));
    aad[sizeof(kAadMagic)] = version;
    memcpy(aad + sizeof(kAadMagic) + 1, serial, serialLen);
    aadLen = sizeof(kAadMagic) + 1 + serialLen;
    return true;
}

bool deriveWrapKey(const uint8_t kek[32], const uint8_t* serial, size_t serialLen,
                   uint8_t wrapKey[32])
{
    return identityWrapHkdfSha256(
        kek, 32, serial, serialLen,
        reinterpret_cast<const uint8_t*>(kHkdfInfo), sizeof(kHkdfInfo) - 1,
        wrapKey);
}

}  // namespace

bool identityWrap(const uint8_t kek[32], const uint8_t* chipSerial, size_t serialLen,
                  const uint8_t* plain, size_t plainLen,
                  uint8_t* out, size_t outCap, size_t* outLen)
{
    if (outLen != nullptr) *outLen = 0;
    if (kek == nullptr || chipSerial == nullptr || plain == nullptr ||
        out == nullptr || outLen == nullptr) {
        return false;
    }
    if (serialLen == 0 || serialLen > kIdentityWrapMaxSerialBytes) return false;
    if (plainLen == 0 || plainLen > std::numeric_limits<size_t>::max() - kIdentityWrapOverhead) {
        return false;
    }
    const size_t blobLen = plainLen + kIdentityWrapOverhead;
    if (outCap < blobLen) return false;

    uint8_t wrapKey[32];
    if (!deriveWrapKey(kek, chipSerial, serialLen, wrapKey)) {
        secureZero(wrapKey, sizeof(wrapKey));
        return false;
    }

    uint8_t aad[sizeof(kAadMagic) + 1 + kIdentityWrapMaxSerialBytes];
    size_t aadLen = 0;
    if (!buildAad(kIdentityWrapVersion, chipSerial, serialLen,
                  aad, sizeof(aad), aadLen)) {
        secureZero(wrapKey, sizeof(wrapKey));
        return false;
    }

    uint8_t* nonce = out + kNonceOffset;
    uint8_t* cipher = out + kCipherOffset;
    uint8_t* tag = out + kCipherOffset + plainLen;
    if (!identityWrapRandom(nonce)) {
        secureZero(wrapKey, sizeof(wrapKey));
        secureZero(out, blobLen);
        return false;
    }

    out[kVersionOffset] = kIdentityWrapVersion;
    const bool ok = identityWrapGcmEncrypt(wrapKey, nonce, aad, aadLen,
                                           plain, plainLen, cipher, tag);
    secureZero(wrapKey, sizeof(wrapKey));
    if (!ok) {
        // Do not leave a half-written blob that looks valid to a caller.
        secureZero(out, blobLen);
        return false;
    }

    *outLen = blobLen;
    return true;
}

bool identityUnwrap(const uint8_t kek[32], const uint8_t* chipSerial, size_t serialLen,
                    const uint8_t* blob, size_t blobLen,
                    uint8_t* out, size_t outCap, size_t* outLen)
{
    if (outLen != nullptr) *outLen = 0;
    if (kek == nullptr || chipSerial == nullptr || blob == nullptr ||
        out == nullptr || outLen == nullptr) {
        return false;
    }
    if (serialLen == 0 || serialLen > kIdentityWrapMaxSerialBytes) return false;
    // At least one plaintext byte is required; empty plaintext is not a key.
    if (blobLen <= kIdentityWrapOverhead) return false;

    const uint8_t version = blob[kVersionOffset];
    if (version != kIdentityWrapVersion) return false;

    const size_t plainLen = blobLen - kIdentityWrapOverhead;
    if (outCap < plainLen) return false;

    uint8_t wrapKey[32];
    if (!deriveWrapKey(kek, chipSerial, serialLen, wrapKey)) {
        secureZero(wrapKey, sizeof(wrapKey));
        return false;
    }

    uint8_t aad[sizeof(kAadMagic) + 1 + kIdentityWrapMaxSerialBytes];
    size_t aadLen = 0;
    if (!buildAad(version, chipSerial, serialLen, aad, sizeof(aad), aadLen)) {
        secureZero(wrapKey, sizeof(wrapKey));
        return false;
    }

    const uint8_t* nonce = blob + kNonceOffset;
    const uint8_t* cipher = blob + kCipherOffset;
    const uint8_t* tag = blob + kCipherOffset + plainLen;
    const bool ok = identityWrapGcmDecrypt(wrapKey, nonce, aad, aadLen,
                                           cipher, plainLen, tag, out);
    secureZero(wrapKey, sizeof(wrapKey));
    if (!ok) {
        secureZero(out, plainLen);
        return false;
    }

    *outLen = plainLen;
    return true;
}

}  // namespace toothpaste
