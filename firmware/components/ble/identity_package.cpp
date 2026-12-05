#include "identity_package.h"

#include <cstring>

namespace toothpaste {

namespace {

void putU16le(uint8_t* out, size_t pos, uint16_t value)
{
    out[pos] = static_cast<uint8_t>(value & 0xff);
    out[pos + 1] = static_cast<uint8_t>((value >> 8) & 0xff);
}

uint16_t getU16le(const uint8_t* in, size_t pos)
{
    return static_cast<uint16_t>(in[pos]) |
           static_cast<uint16_t>(in[pos + 1]) << 8;
}

}  // namespace

size_t identityPackageEncode(const uint8_t* publicKey, size_t publicKeyLen,
                             uint8_t* out, size_t outCap)
{
    if (out == nullptr || (publicKey == nullptr && publicKeyLen != 0)) return 0;
    if (publicKeyLen > 0xffff) return 0;

    const size_t total = kV3IdentityHeaderBytes + publicKeyLen;
    if (total > outCap || total > kV3IdentityMaxPackageBytes) return 0;

    memcpy(out, kV3IdentityMagic, sizeof(kV3IdentityMagic));
    out[4] = kV3IdentityVersion;
    out[5] = kV3IdentitySigAlgMldsa65;
    out[6] = kV3IdentityKemAlgMlkem1024;
    out[7] = 0;
    putU16le(out, 8, static_cast<uint16_t>(publicKeyLen));
    putU16le(out, 10, 0);
    if (publicKeyLen > 0) {
        memcpy(out + kV3IdentityHeaderBytes, publicKey, publicKeyLen);
    }
    return total;
}

bool identityPackageParse(const uint8_t* data, size_t len,
                          IdentityPackageView& out)
{
    out = IdentityPackageView{};
    if (data == nullptr || len < kV3IdentityHeaderBytes) return false;
    if (memcmp(data, kV3IdentityMagic, sizeof(kV3IdentityMagic)) != 0) return false;
    if (data[4] != kV3IdentityVersion) return false;
    if (data[5] != kV3IdentitySigAlgMldsa65) return false;
    if (data[6] != kV3IdentityKemAlgMlkem1024) return false;

    const uint16_t pkLen = getU16le(data, 8);
    if (pkLen == 0 || kV3IdentityHeaderBytes + pkLen != len) return false;

    out.publicKey = data + kV3IdentityHeaderBytes;
    out.publicKeyLen = pkLen;
    out.sigAlg = data[5];
    out.kemAlg = data[6];
    return true;
}

}  // namespace toothpaste
