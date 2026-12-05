#include "v3_transcript.h"

#include <cstring>

namespace toothpaste {

namespace {

bool valid(const uint8_t* p, size_t len)
{
    return p != nullptr || len == 0;
}

size_t putBytes(uint8_t* out, size_t pos, const uint8_t* data, size_t len)
{
    if (len > 0) memcpy(out + pos, data, len);
    return pos + len;
}

size_t putU16le(uint8_t* out, size_t pos, size_t value)
{
    if (value > 0xffff) return 0;
    out[pos] = static_cast<uint8_t>(value & 0xff);
    out[pos + 1] = static_cast<uint8_t>((value >> 8) & 0xff);
    return pos + 2;
}

size_t putU32le(uint8_t* out, size_t pos, size_t value)
{
    if (value > 0xffffffffu) return 0;
    out[pos] = static_cast<uint8_t>(value & 0xff);
    out[pos + 1] = static_cast<uint8_t>((value >> 8) & 0xff);
    out[pos + 2] = static_cast<uint8_t>((value >> 16) & 0xff);
    out[pos + 3] = static_cast<uint8_t>((value >> 24) & 0xff);
    return pos + 4;
}

// label || salt0 || u16le(id_t) || id_t || u16le(id_b) || id_b ||
// u32le(kem_pub) || kem_pub [|| u32le(kem_ct) || kem_ct]
size_t encodeMessage(const char* label,
                     const uint8_t* idT, size_t idTLen,
                     const uint8_t* idB, size_t idBLen,
                     const uint8_t* salt, size_t saltLen,
                     const uint8_t* kemPub, size_t kemPubLen,
                     const uint8_t* kemCt, size_t kemCtLen,
                     bool withCt,
                     uint8_t* out, size_t outCap)
{
    if (label == nullptr || out == nullptr) return 0;
    if (!valid(idT, idTLen) || !valid(idB, idBLen) ||
        !valid(salt, saltLen) || !valid(kemPub, kemPubLen) ||
        !valid(kemCt, kemCtLen)) {
        return 0;
    }
    if (idTLen > 0xffff || idBLen > 0xffff || saltLen != kV3SaltBytes ||
        kemPubLen > 0xffffffffu || kemCtLen > 0xffffffffu) {
        return 0;
    }

    const size_t labelLen = strlen(label);
    size_t need = labelLen + saltLen + 2 + idTLen + 2 + idBLen +
                  4 + kemPubLen;
    if (withCt) need += 4 + kemCtLen;
    if (need > outCap) return 0;

    size_t pos = 0;
    pos = putBytes(out, pos, reinterpret_cast<const uint8_t*>(label), labelLen);
    pos = putBytes(out, pos, salt, saltLen);
    pos = putU16le(out, pos, idTLen);
    pos = putBytes(out, pos, idT, idTLen);
    pos = putU16le(out, pos, idBLen);
    pos = putBytes(out, pos, idB, idBLen);
    pos = putU32le(out, pos, kemPubLen);
    pos = putBytes(out, pos, kemPub, kemPubLen);
    if (withCt) {
        pos = putU32le(out, pos, kemCtLen);
        pos = putBytes(out, pos, kemCt, kemCtLen);
    }
    return pos;
}

}  // namespace

size_t v3EncodeBoardSigData(const uint8_t* idT, size_t idTLen,
                            const uint8_t* idB, size_t idBLen,
                            const uint8_t* salt, size_t saltLen,
                            const uint8_t* kemPub, size_t kemPubLen,
                            uint8_t* out, size_t outCap)
{
    return encodeMessage(kV3BoardSigLabel, idT, idTLen, idB, idBLen,
                         salt, saltLen, kemPub, kemPubLen,
                         nullptr, 0, false, out, outCap);
}

size_t v3EncodeClientSigData(const uint8_t* idT, size_t idTLen,
                             const uint8_t* idB, size_t idBLen,
                             const uint8_t* salt, size_t saltLen,
                             const uint8_t* kemPub, size_t kemPubLen,
                             const uint8_t* kemCt, size_t kemCtLen,
                             uint8_t* out, size_t outCap)
{
    return encodeMessage(kV3ClientSigLabel, idT, idTLen, idB, idBLen,
                         salt, saltLen, kemPub, kemPubLen,
                         kemCt, kemCtLen, true, out, outCap);
}

size_t v3EncodeTranscript(const uint8_t* idT, size_t idTLen,
                          const uint8_t* idB, size_t idBLen,
                          const uint8_t* salt, size_t saltLen,
                          const uint8_t* kemPub, size_t kemPubLen,
                          const uint8_t* kemCt, size_t kemCtLen,
                          uint8_t* out, size_t outCap)
{
    return encodeMessage(kV3TranscriptLabel, idT, idTLen, idB, idBLen,
                         salt, saltLen, kemPub, kemPubLen,
                         kemCt, kemCtLen, true, out, outCap);
}

}  // namespace toothpaste
