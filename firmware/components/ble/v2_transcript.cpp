#include "v2_transcript.h"

#include <cstring>

namespace toothpaste {

namespace {
constexpr char kTranscriptLabel[] = "toothpaste-v2 transcript";

void put16le(uint8_t* out, uint16_t v)
{
    out[0] = static_cast<uint8_t>(v & 0xff);
    out[1] = static_cast<uint8_t>((v >> 8) & 0xff);
}

void put32le(uint8_t* out, uint32_t v)
{
    out[0] = static_cast<uint8_t>(v & 0xff);
    out[1] = static_cast<uint8_t>((v >> 8) & 0xff);
    out[2] = static_cast<uint8_t>((v >> 16) & 0xff);
    out[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}
}  // namespace

size_t v2TranscriptEncode(const uint8_t* authPub, size_t authLen,
                          const uint8_t* salt, size_t saltLen,
                          const uint8_t* kemPub, size_t kemPubLen,
                          const uint8_t* kemCt, size_t kemCtLen,
                          uint8_t* out, size_t outCapacity)
{
    if (authPub == nullptr || salt == nullptr || kemPub == nullptr ||
        kemCt == nullptr || out == nullptr) {
        return 0;
    }
    if (authLen > 0xffff || kemPubLen > 0xffffffffULL || kemCtLen > 0xffffffffULL) {
        return 0;
    }

    const size_t labelLen = sizeof(kTranscriptLabel) - 1;
    const size_t total = labelLen + 2 + authLen + saltLen +
                         4 + kemPubLen + 4 + kemCtLen;
    if (total > outCapacity) {
        return 0;
    }

    size_t offset = 0;
    memcpy(out + offset, kTranscriptLabel, labelLen);
    offset += labelLen;

    put16le(out + offset, static_cast<uint16_t>(authLen));
    offset += 2;
    memcpy(out + offset, authPub, authLen);
    offset += authLen;

    memcpy(out + offset, salt, saltLen);
    offset += saltLen;

    put32le(out + offset, static_cast<uint32_t>(kemPubLen));
    offset += 4;
    memcpy(out + offset, kemPub, kemPubLen);
    offset += kemPubLen;

    put32le(out + offset, static_cast<uint32_t>(kemCtLen));
    offset += 4;
    memcpy(out + offset, kemCt, kemCtLen);
    offset += kemCtLen;

    return offset;
}

}  // namespace toothpaste
