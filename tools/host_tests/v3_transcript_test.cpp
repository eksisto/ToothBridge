// Host test for the suite-2 transcript/signature-payload encoders.
//
// The encoders are pure (no ESP-IDF, no crypto). The shell script hashes each
// output and compares it with vectors generated independently in Python and
// TypeScript, catching field-order or endianness drift.

#include "v3_transcript.h"

#include <cstdio>
#include <cstring>

using namespace toothpaste;

namespace {

constexpr size_t kPkLen = 1952;

void fill(uint8_t* out, size_t len, uint8_t seed, uint8_t step)
{
    for (size_t i = 0; i < len; i++) {
        out[i] = static_cast<uint8_t>(seed + i * step);
    }
}

uint8_t clientPk[kPkLen];
uint8_t boardPk[kPkLen];
uint8_t clientPkg[2048];
uint8_t boardPkg[2048];
uint8_t salt[kV3SaltBytes];
uint8_t kemPub[1568];
uint8_t kemCt[1568];
uint8_t out[kV3TranscriptMaxBytes];

int usage(const char* argv0)
{
    std::fprintf(stderr, "usage: %s board|client|transcript\n", argv0);
    return 2;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) return usage(argv[0]);

    fill(clientPk, sizeof(clientPk), 0x00, 1);
    fill(boardPk, sizeof(boardPk), 0x80, 1);
    fill(salt, sizeof(salt), 0, 1);
    fill(kemPub, sizeof(kemPub), 0x00, 7);
    fill(kemCt, sizeof(kemCt), 0x00, 11);

    // Same package layout used by identity_package.cpp; duplicated here so
    // this test only depends on the transcript encoder.
    auto encodePackage = [](const uint8_t* pk, uint8_t* dst) {
        std::memcpy(dst, "TPQ1", 4);
        dst[4] = 1;
        dst[5] = 1;
        dst[6] = 2;
        dst[7] = 0;
        dst[8] = static_cast<uint8_t>(kPkLen & 0xff);
        dst[9] = static_cast<uint8_t>((kPkLen >> 8) & 0xff);
        dst[10] = 0;
        dst[11] = 0;
        std::memcpy(dst + 12, pk, kPkLen);
        return static_cast<size_t>(12 + kPkLen);
    };
    const size_t clientPkgLen = encodePackage(clientPk, clientPkg);
    const size_t boardPkgLen = encodePackage(boardPk, boardPkg);

    size_t len = 0;
    if (std::strcmp(argv[1], "board") == 0) {
        len = v3EncodeBoardSigData(clientPkg, clientPkgLen,
                                   boardPkg, boardPkgLen,
                                   salt, sizeof(salt),
                                   kemPub, sizeof(kemPub),
                                   out, sizeof(out));
    } else if (std::strcmp(argv[1], "client") == 0) {
        len = v3EncodeClientSigData(clientPkg, clientPkgLen,
                                    boardPkg, boardPkgLen,
                                    salt, sizeof(salt),
                                    kemPub, sizeof(kemPub),
                                    kemCt, sizeof(kemCt),
                                    out, sizeof(out));
    } else if (std::strcmp(argv[1], "transcript") == 0) {
        len = v3EncodeTranscript(clientPkg, clientPkgLen,
                                 boardPkg, boardPkgLen,
                                 salt, sizeof(salt),
                                 kemPub, sizeof(kemPub),
                                 kemCt, sizeof(kemCt),
                                 out, sizeof(out));
    } else {
        return usage(argv[0]);
    }

    if (len == 0) {
        std::fprintf(stderr, "FAIL: encoder rejected the fixed vector\n");
        return 1;
    }
    if (std::fwrite(out, 1, len, stdout) != len) return 1;
    return 0;
}
