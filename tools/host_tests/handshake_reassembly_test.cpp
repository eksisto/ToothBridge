// Host-side tests for the firmware handshake reassembler (PQC_PLAN.md batch 1).
//
// Compiled and run by tools/test_handshake_reassembly.sh with ASan + UBSan.
// The reassembler is deliberately free of ESP-IDF dependencies so the same
// state machine that runs on the ESP32-S3 is exercised here byte for byte.

#include "handshake_reassembly.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using toothpaste::HandshakeReassembler;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        unsigned long long va = (unsigned long long)(a);                     \
        unsigned long long vb = (unsigned long long)(b);                     \
        if (va != vb) {                                                      \
            std::fprintf(stderr,                                             \
                         "%s:%d: CHECK_EQ failed: %s (%llu) != %s (%llu)\n", \
                         __FILE__, __LINE__, #a, va, #b, vb);                \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

std::vector<uint8_t> pattern(size_t size, uint8_t seed = 0x5a)
{
    std::vector<uint8_t> out(size);
    for (size_t i = 0; i < size; ++i) {
        out[i] = (uint8_t)(seed + i * 31u + (i >> 3));
    }
    return out;
}

// Feed one whole message in chunks of `chunk`, checking the final bytes.
void feedWholeMessage(const std::vector<uint8_t>& payload, size_t chunk,
                      uint8_t type = 1)
{
    HandshakeReassembler r;
    uint32_t fragCount = (uint32_t)((payload.size() + chunk - 1) / chunk);
    if (fragCount == 0) fragCount = 1;
    HandshakeReassembler::Result result = HandshakeReassembler::Result::kNeedMore;
    for (uint32_t i = 0; i < fragCount; ++i) {
        size_t offset = (size_t)i * chunk;
        size_t len = payload.size() - offset;
        if (len > chunk) len = chunk;
        result = r.feed(type, i, fragCount, payload.data() + offset, len, 1000);
        if (i + 1 < fragCount) {
            CHECK(result == HandshakeReassembler::Result::kNeedMore);
        }
    }
    CHECK(result == HandshakeReassembler::Result::kComplete);
    CHECK_EQ(r.messageSize(), payload.size());
    CHECK_EQ(r.messageType(), type);
    if (!payload.empty()) {
        CHECK(std::memcmp(r.messageData(), payload.data(), payload.size()) == 0);
    }
}

void testSingleFragment()
{
    const auto payload = pattern(200);
    feedWholeMessage(payload, 430);
    // Empty payload is legal: it is one fragment with zero data bytes.
    feedWholeMessage({}, 430, 2);
}

void testFragmentedMessages()
{
    feedWholeMessage(pattern(1184), 420);  // ML-KEM-768 public key shape
    feedWholeMessage(pattern(1088), 420);  // ML-KEM-768 ciphertext shape
    feedWholeMessage(pattern(8192), 430);  // exact message limit (20 fragments)
    feedWholeMessage(pattern(300), 16);    // 19 small fragments (limit is 32)
}

void testOutOfOrderAndMismatchDropState()
{
    const auto payload = pattern(900);
    HandshakeReassembler r;
    CHECK(r.feed(1, 0, 3, payload.data(), 420, 0) == HandshakeReassembler::Result::kNeedMore);
    CHECK(r.active());
    // Skipping fragment 1 must drop the whole message rather than patch it.
    CHECK(r.feed(1, 2, 3, payload.data() + 840, 60, 10) == HandshakeReassembler::Result::kError);
    CHECK(!r.active());
    CHECK_EQ(r.messageSize(), 0);
    // The dropped message cannot be resumed.
    CHECK(r.feed(1, 1, 3, payload.data() + 420, 420, 20) == HandshakeReassembler::Result::kError);

    // A retransmitted fragment is ignored, not fatal: the message survives
    // and the next fragment still completes it.
    CHECK(r.feed(1, 0, 3, payload.data(), 100, 25) == HandshakeReassembler::Result::kNeedMore);
    CHECK(r.feed(1, 1, 3, payload.data() + 100, 100, 26) == HandshakeReassembler::Result::kNeedMore);
    CHECK(r.feed(1, 0, 3, payload.data(), 100, 27) == HandshakeReassembler::Result::kNeedMore);
    CHECK(r.feed(1, 1, 3, payload.data() + 100, 100, 28) == HandshakeReassembler::Result::kNeedMore);
    CHECK_EQ(r.messageSize(), 200);
    CHECK(r.feed(1, 2, 3, payload.data() + 200, 100, 29) == HandshakeReassembler::Result::kComplete);
    CHECK_EQ(r.messageSize(), 300);

    // A duplicate that disagrees with the message identity is still fatal.
    CHECK(r.feed(1, 0, 3, payload.data(), 100, 30) == HandshakeReassembler::Result::kNeedMore);
    CHECK(r.feed(1, 1, 3, payload.data() + 100, 100, 31) == HandshakeReassembler::Result::kNeedMore);
    CHECK(r.feed(2, 1, 3, payload.data() + 100, 100, 32) == HandshakeReassembler::Result::kError);
    CHECK(!r.active());

    CHECK(r.feed(1, 0, 2, payload.data(), 100, 30) == HandshakeReassembler::Result::kNeedMore);
    CHECK(r.feed(2, 1, 2, payload.data() + 100, 100, 40) == HandshakeReassembler::Result::kError);
    CHECK(!r.active());

    CHECK(r.feed(1, 0, 2, payload.data(), 100, 50) == HandshakeReassembler::Result::kNeedMore);
    CHECK(r.feed(1, 1, 3, payload.data() + 100, 100, 60) == HandshakeReassembler::Result::kError);
    CHECK(!r.active());
}

void testInvalidBounds()
{
    uint8_t byte = 0;
    HandshakeReassembler r;
    // fragCount 0, fragIndex >= fragCount, too many fragments, oversized data.
    CHECK(r.feed(1, 0, 0, &byte, 1, 0) == HandshakeReassembler::Result::kError);
    CHECK(r.feed(1, 1, 1, &byte, 1, 0) == HandshakeReassembler::Result::kError);
    CHECK(r.feed(1, 0, HandshakeReassembler::kMaxFragments + 1, &byte, 1, 0) ==
          HandshakeReassembler::Result::kError);
    std::vector<uint8_t> big(HandshakeReassembler::kMaxFragmentBytes + 1);
    CHECK(r.feed(1, 0, 1, big.data(), big.size(), 0) == HandshakeReassembler::Result::kError);

    // A non-zero fragment with no message in progress is always an error.
    CHECK(r.feed(1, 0, 1, &byte, 0, 0) == HandshakeReassembler::Result::kComplete);
    CHECK(!r.active());
    r.reset();
    CHECK(r.feed(1, 1, 2, &byte, 1, 0) == HandshakeReassembler::Result::kError);

    // Null data with non-zero length must not crash.
    CHECK(r.feed(1, 0, 1, nullptr, 4, 0) == HandshakeReassembler::Result::kError);

    // Maximum fragment count is accepted.
    r.reset();
    HandshakeReassembler::Result last = HandshakeReassembler::Result::kNeedMore;
    for (uint32_t i = 0; i < HandshakeReassembler::kMaxFragments; ++i) {
        last = r.feed(1, i, HandshakeReassembler::kMaxFragments, &byte, 1, 0);
    }
    CHECK(last == HandshakeReassembler::Result::kComplete);
    CHECK_EQ(r.messageSize(), HandshakeReassembler::kMaxFragments);
}

void testMessageByteLimit()
{
    // 19 * 430 + 22 = 8192: exactly the limit.
    {
        std::vector<uint8_t> payload = pattern(8192);
        HandshakeReassembler r;
        const uint32_t fragCount = 20;
        HandshakeReassembler::Result last = HandshakeReassembler::Result::kNeedMore;
        for (uint32_t i = 0; i < fragCount; ++i) {
            size_t len = (i + 1 < fragCount) ? 430 : 22;
            last = r.feed(1, i, fragCount, payload.data() + (size_t)i * 430, len, 0);
        }
        CHECK(last == HandshakeReassembler::Result::kComplete);
        CHECK_EQ(r.messageSize(), 8192);
    }
    // One byte more must be rejected, and the partial message dropped.
    {
        std::vector<uint8_t> payload = pattern(8193);
        HandshakeReassembler r;
        const uint32_t fragCount = 20;
        HandshakeReassembler::Result last = HandshakeReassembler::Result::kNeedMore;
        for (uint32_t i = 0; i < fragCount; ++i) {
            size_t len = (i + 1 < fragCount) ? 430 : 23;
            last = r.feed(1, i, fragCount, payload.data() + (size_t)i * 430, len, 0);
        }
        CHECK(last == HandshakeReassembler::Result::kError);
        CHECK(!r.active());
    }
}

void testTimeout()
{
    const auto payload = pattern(600);
    HandshakeReassembler r;
    CHECK(r.feed(1, 0, 2, payload.data(), 300, 1000) == HandshakeReassembler::Result::kNeedMore);
    // Boundary: exactly kTimeoutMs old is still alive.
    CHECK(!r.poll(1000 + HandshakeReassembler::kTimeoutMs));
    CHECK(r.active());
    // One millisecond past the boundary releases the buffer.
    CHECK(r.poll(1000 + HandshakeReassembler::kTimeoutMs + 1));
    CHECK(!r.active());
    CHECK_EQ(r.messageSize(), 0);
    // A late fragment cannot revive the dropped message.
    CHECK(r.feed(1, 1, 2, payload.data() + 300, 300, 10000) ==
          HandshakeReassembler::Result::kError);
    // A fresh fragment 0 starts a new message.
    CHECK(r.feed(1, 0, 1, payload.data(), 10, 10001) == HandshakeReassembler::Result::kComplete);
}

// Deterministic pseudo-random fuzz. The point is memory safety and state
// invariants under arbitrary fragment streams (acceptance: "fuzz does not
// crash"), not protocol semantics.
void testFuzz()
{
    uint64_t state = 0x9e3779b97f4a7c15ull;
    auto next = [&state]() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };

    HandshakeReassembler r;
    std::vector<uint8_t> data(HandshakeReassembler::kMaxFragmentBytes + 32);
    uint32_t now = 0;
    for (int iter = 0; iter < 200000; ++iter) {
        now += (uint32_t)(next() % 400);
        switch (next() % 10) {
            case 0:
                r.reset();
                break;
            case 1:
                r.poll(now);
                break;
            default: {
                uint32_t fragCount = (uint32_t)(next() % 40);
                uint32_t fragIndex = (uint32_t)(next() % 40);
                uint8_t type = (uint8_t)(next() % 5);
                size_t len = (size_t)(next() % data.size());
                for (size_t i = 0; i < len; ++i) {
                    data[i] = (uint8_t)next();
                }
                r.feed(type, fragIndex, fragCount, data.data(), len, now);
                break;
            }
        }
        // Invariants that must hold no matter what the peer sent.
        CHECK(r.messageSize() <= HandshakeReassembler::kMaxMessageBytes);
        if (r.active()) {
            CHECK(r.fragmentCount() >= 1);
            CHECK(r.fragmentCount() <= HandshakeReassembler::kMaxFragments);
        }
    }
    std::printf("fuzz: 200000 operations, no crash, invariants held\n");
}

// Replays shared/handshake_vectors.txt. The web and Python tests read the
// same file, so any implementation that drifts from the agreement fails.
void runVectorFile(const char* path)
{
    std::ifstream in(path);
    if (!in) {
        std::fprintf(stderr, "%s: cannot open vector file\n", path);
        g_failures++;
        return;
    }

    HandshakeReassembler r;
    std::vector<uint8_t> expected;
    std::string line;
    int lineNo = 0;

    auto fail = [&](const std::string& message) {
        std::fprintf(stderr, "%s:%d: %s\n", path, lineNo, message.c_str());
        g_failures++;
    };

    while (std::getline(in, line)) {
        ++lineNo;
        if (line.empty() || line[0] == '#') continue;

        std::istringstream fields(line);
        std::string op;
        fields >> op;

        if (op == "feed") {
            unsigned type = 0, fragIndex = 0, fragCount = 0;
            size_t len = 0;
            uint32_t nowMs = 0;
            std::string want;
            if (!(fields >> type >> fragIndex >> fragCount >> len >> nowMs >> want) ||
                type > 0xff) {
                fail("malformed feed line");
                continue;
            }

            std::vector<uint8_t> data(len);
            for (size_t i = 0; i < len; ++i) {
                data[i] = (uint8_t)((fragIndex * 53u + i * 31u + 7u) & 0xffu);
            }
            if (fragIndex == 0) expected.clear();

            // fragIndex 0 restarts the buffer, so its baseline is zero.
            const size_t before = (fragIndex == 0) ? 0 : r.messageSize();
            const auto result = r.feed((uint8_t)type, fragIndex, fragCount,
                                       data.data(), data.size(), nowMs);
            // A duplicate repeats bytes that are already buffered; appending
            // them would misalign the offset check below.
            if (result == HandshakeReassembler::Result::kComplete ||
                (result == HandshakeReassembler::Result::kNeedMore &&
                 r.messageSize() == before + data.size())) {
                expected.insert(expected.end(), data.begin(), data.end());
            }

            const char* got = "";
            switch (result) {
                case HandshakeReassembler::Result::kNeedMore: got = "need-more"; break;
                case HandshakeReassembler::Result::kComplete: got = "complete"; break;
                case HandshakeReassembler::Result::kError: got = "error"; break;
            }

            if (want == "need-more") {
                if (result != HandshakeReassembler::Result::kNeedMore) {
                    fail(std::string("expected need-more, got ") + got);
                }
                else if (!r.active() || r.messageSize() != expected.size()) {
                    fail("need-more state does not hold the accepted bytes");
                }
            }
            else if (want == "error") {
                if (result != HandshakeReassembler::Result::kError) {
                    fail(std::string("expected error, got ") + got);
                }
                else if (r.active() || r.messageSize() != 0) {
                    fail("error did not release the partial message");
                }
                expected.clear();
            }
            else if (want.rfind("complete:", 0) == 0) {
                const size_t wantBytes = (size_t)std::strtoul(want.c_str() + 9, nullptr, 10);
                if (result != HandshakeReassembler::Result::kComplete) {
                    fail(std::string("expected complete, got ") + got);
                }
                else if (r.active() || r.messageSize() != wantBytes ||
                         expected.size() != wantBytes ||
                         (wantBytes != 0 &&
                          std::memcmp(r.messageData(), expected.data(), wantBytes) != 0)) {
                    fail("completed message differs from the accepted fragments");
                }
                expected.clear();
            }
            else {
                fail("unknown expected result " + want);
            }
        }
        else if (op == "poll") {
            uint32_t nowMs = 0;
            int want = 0;
            if (!(fields >> nowMs >> want)) {
                fail("malformed poll line");
                continue;
            }
            const bool released = r.poll(nowMs);
            if (released != (want != 0)) {
                fail(released ? "poll released, expected retained"
                              : "poll retained, expected released");
            }
            if (released) expected.clear();
        }
        else {
            fail("unknown operation " + op);
        }
    }

    std::printf("handshake vectors: %s\n", path);
}

}  // namespace

// The board uses these numbers to refuse a handshake before sending anything
// (HANDSHAKE_MTU_TOO_SMALL). MTU 200 is the documented lower bound: 104 B
// fragments put the 3309 B signature in exactly 32.
void testFragmentBudget()
{
    using toothpaste::handshakeFragmentCount;
    constexpr uint32_t kSig = 3309;          // ML-DSA-65 signature
    constexpr uint32_t kSuiteMax = 3328;     // kV3MaxMessageBytes

    CHECK_EQ(handshakeFragmentCount(kSig, 104), 32);
    CHECK_EQ(handshakeFragmentCount(kSig, 103), 33);
    CHECK_EQ(handshakeFragmentCount(kSig, 89), 38);
    CHECK_EQ(handshakeFragmentCount(kSig, 50), 67);
    CHECK_EQ(handshakeFragmentCount(kSuiteMax, 104), 32);
    CHECK_EQ(handshakeFragmentCount(kSuiteMax, 103), 33);
    CHECK_EQ(handshakeFragmentCount(1, 104), 1);
    CHECK_EQ(handshakeFragmentCount(0, 104), 1);
    CHECK_EQ(handshakeFragmentCount(kSig, 0), 0);
    CHECK(toothpaste::kMaxHandshakeFragments == 32);
}

int main(int argc, char** argv)
{
    testSingleFragment();
    testFragmentedMessages();
    testOutOfOrderAndMismatchDropState();
    testInvalidBounds();
    testMessageByteLimit();
    testFragmentBudget();
    testTimeout();
    testFuzz();

    if (argc == 2) {
        runVectorFile(argv[1]);
    }
    else if (argc > 2) {
        std::fprintf(stderr, "usage: %s [handshake_vectors.txt]\n", argv[0]);
        g_failures++;
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("handshake reassembly tests: PASS\n");
    return 0;
}
