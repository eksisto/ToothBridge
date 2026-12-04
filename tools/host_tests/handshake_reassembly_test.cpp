// Host-side tests for the firmware handshake reassembler (PQC_PLAN.md batch 1).
//
// Compiled and run by tools/test_handshake_reassembly.sh with ASan + UBSan.
// The reassembler is deliberately free of ESP-IDF dependencies so the same
// state machine that runs on the ESP32-S3 is exercised here byte for byte.

#include "handshake_reassembly.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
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

}  // namespace

int main()
{
    testSingleFragment();
    testFragmentedMessages();
    testOutOfOrderAndMismatchDropState();
    testInvalidBounds();
    testMessageByteLimit();
    testTimeout();
    testFuzz();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("handshake reassembly tests: PASS\n");
    return 0;
}
