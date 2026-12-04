// Host test for the v2 transcript encoding.
//
// Prints the encoded transcript bytes for the fixed vector used by the
// TypeScript and Python tests; tools/test_v2_transcript.sh hashes stdout and
// compares it with the shared expected value.

#include "v2_transcript.h"

#include <cstdio>
#include <cstring>
#include <vector>

using toothpaste::v2TranscriptEncode;

int main()
{
    const size_t authLen = 65;
    const size_t saltLen = 32;
    const size_t pubLen = 1184;
    const size_t ctLen = 1088;

    std::vector<uint8_t> auth(authLen);
    auth[0] = 0x04;
    for (size_t i = 1; i < authLen; i++) auth[i] = static_cast<uint8_t>(i - 1);

    std::vector<uint8_t> salt(saltLen);
    for (size_t i = 0; i < saltLen; i++) salt[i] = static_cast<uint8_t>(i);

    std::vector<uint8_t> kemPub(pubLen);
    for (size_t i = 0; i < pubLen; i++) kemPub[i] = static_cast<uint8_t>((i * 7 + 1) & 0xff);

    std::vector<uint8_t> kemCt(ctLen);
    for (size_t i = 0; i < ctLen; i++) kemCt[i] = static_cast<uint8_t>((i * 11 + 3) & 0xff);

    uint8_t out[toothpaste::kV2TranscriptMaxBytes];

    // Negative cases first: insufficient capacity and null inputs must fail.
    if (v2TranscriptEncode(auth.data(), auth.size(), salt.data(), salt.size(),
                           kemPub.data(), kemPub.size(), kemCt.data(), kemCt.size(),
                           out, 10) != 0) {
        std::fprintf(stderr, "FAIL: encoder accepted an undersized buffer\n");
        return 1;
    }
    if (v2TranscriptEncode(nullptr, auth.size(), salt.data(), salt.size(),
                           kemPub.data(), kemPub.size(), kemCt.data(), kemCt.size(),
                           out, sizeof(out)) != 0) {
        std::fprintf(stderr, "FAIL: encoder accepted a null input\n");
        return 1;
    }

    const size_t len = v2TranscriptEncode(auth.data(), auth.size(), salt.data(), salt.size(),
                                          kemPub.data(), kemPub.size(), kemCt.data(), kemCt.size(),
                                          out, sizeof(out));
    if (len != 2403) {
        std::fprintf(stderr, "FAIL: transcript length %zu, expected 2403\n", len);
        return 1;
    }
    if (std::fwrite(out, 1, len, stdout) != len) {
        std::fprintf(stderr, "FAIL: short write\n");
        return 1;
    }
    return 0;
}
