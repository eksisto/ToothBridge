// Host tests for the incoming data-path admission rules (FIX_PLAN PH-01/PH-03).
//
// packet_gate.h is pure: no ESP-IDF, no mbedTLS, no protobuf. Every rule it
// encodes was reachable from an unpaired BLE central, so the boundaries are
// pinned here instead of on the board:
//
//   dataGate()          - a DATA_PACKET is only decrypted when this connection
//                         actually installed a session key, and the packet's
//                         suite matches the session's.
//   payloadGate()       - a v2/suite-2 session may only drive HID, files or the
//                         device name after VERIFY proved the key; VERIFY itself
//                         is exempt, or the handshake could never complete.
//   mouseFramesUsable() - num_frames (peer-controlled uint32) and frames_count
//                         (nanopb's decoded count, <= 20) must agree. Exercised
//                         as the full declared x decoded matrix.
//   consumerControlCodesUsable() - the same consistency rule for
//                         ConsumerControlPacket.length vs code_count, bounded
//                         by code[10]. A length > 10 also blocked packetTask and
//                         leaked stack reads into HID reports.
//
// The two gates are separate because they run at different points: the first
// before the ciphertext is touched, the second after the payload is known.

#include "packet_gate.h"

#include <cstdio>
#include <initializer_list>
#include <string>

namespace {

int failures = 0;
int checks = 0;

void check(bool cond, const char* what)
{
    checks++;
    if (!cond) {
        failures++;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void checkGate(toothpaste::DataGate actual, toothpaste::DataGate expected,
               const char* what)
{
    checks++;
    if (actual != expected) {
        failures++;
        std::fprintf(stderr, "FAIL: %s (got %d, expected %d)\n", what,
                     static_cast<int>(actual), static_cast<int>(expected));
    }
}

void testDataGateWithoutSessionKey()
{
    using namespace toothpaste;
    // The original bug: a zeroed aesKey decrypts a packet sealed with 32 zero
    // bytes, so "GCM succeeded" never implied "session established". Every suite
    // must be refused while no key exists, whatever state the machine claims.
    for (uint32_t suite : {kSuiteLegacy, kSuiteHybridV2, kSuitePqcV3}) {
        for (SessionSuite s : {SessionSuite::kNone, SessionSuite::kV2,
                               SessionSuite::kV3}) {
            checkGate(dataGate(false, suite, s), DataGate::kNoSessionKey,
                      "no session key must refuse data");
        }
    }
}

void testDataGateUnknownSuite()
{
    using namespace toothpaste;
    // Unknown suites are reported even before a key exists: the peer needs the
    // explicit UNSUPPORTED_SUITE answer (docs/PROTOCOL.md).
    for (bool key : {false, true}) {
        for (uint32_t suite : {3u, 4u, 0x7fffffffu, 0xffffffffu}) {
            checkGate(dataGate(key, suite, SessionSuite::kNone),
                      DataGate::kUnsupportedSuite,
                      "unknown suite must be reported, not downgraded");
        }
    }
}

void testDataGateV3Session()
{
    using namespace toothpaste;
    checkGate(dataGate(true, kSuitePqcV3, SessionSuite::kV3), DataGate::kAccept,
              "suite-2 session accepts suite 2 data");
    checkGate(dataGate(true, kSuiteHybridV2, SessionSuite::kV3),
              DataGate::kDowngrade, "suite 1 data in a suite-2 session");
    checkGate(dataGate(true, kSuiteLegacy, SessionSuite::kV3),
              DataGate::kDowngrade, "suite 0 data in a suite-2 session");
}

void testDataGateV2Session()
{
    using namespace toothpaste;
    checkGate(dataGate(true, kSuiteHybridV2, SessionSuite::kV2), DataGate::kAccept,
              "v2 session accepts suite 1 data");
    checkGate(dataGate(true, kSuiteLegacy, SessionSuite::kV2),
              DataGate::kDowngrade, "suite 0 data in a v2 session");
    checkGate(dataGate(true, kSuitePqcV3, SessionSuite::kV2),
              DataGate::kUnsupportedSuite,
              "suite 2 data cannot be used by a v2 session");
}

void testDataGateLegacySession()
{
    using namespace toothpaste;
    checkGate(dataGate(true, kSuiteLegacy, SessionSuite::kNone), DataGate::kAccept,
              "suite 0 data in a v1 session");
    checkGate(dataGate(true, kSuiteHybridV2, SessionSuite::kNone),
              DataGate::kUnsupportedSuite, "suite 1 data without a v2 session");
    checkGate(dataGate(true, kSuitePqcV3, SessionSuite::kNone),
              DataGate::kUnsupportedSuite, "suite 2 data without a suite-2 session");
}

void testDataGateBlockedHandshake()
{
    using namespace toothpaste;
    // A connection that declared v2/suite 2 and has not finished must refuse
    // every suite: this is the downgrade-stripping window.
    for (uint32_t suite : {kSuiteLegacy, kSuiteHybridV2, kSuitePqcV3}) {
        checkGate(dataGate(true, suite, SessionSuite::kBlocked),
                  DataGate::kHandshakeBlocked,
                  "incomplete handshake must refuse data");
    }
}

void testPayloadGateVerifyIsExempt()
{
    using namespace toothpaste;
    // The deadlock this avoids: VERIFY is the message that sets the flag, so
    // gating VERIFY behind the flag would mean a suite-2 session could never
    // become verified at all.
    for (SessionSuite s : {SessionSuite::kNone, SessionSuite::kV2,
                           SessionSuite::kV3, SessionSuite::kBlocked}) {
        for (bool verified : {false, true}) {
            checkGate(payloadGate(verified, s, PayloadClass::kVerify),
                      DataGate::kAccept, "VERIFY is never gated by the flag");
        }
    }
}

void testPayloadGateNeedsVerification()
{
    using namespace toothpaste;
    const PayloadClass gated[] = {PayloadClass::kHid, PayloadClass::kFile,
                                  PayloadClass::kDeviceControl};
    for (PayloadClass payload : gated) {
        for (SessionSuite s : {SessionSuite::kV2, SessionSuite::kV3}) {
            checkGate(payloadGate(false, s, payload),
                      DataGate::kSessionUnverified,
                      "unverified v2/suite-2 session must not act on payloads");
            checkGate(payloadGate(true, s, payload), DataGate::kAccept,
                      "verified v2/suite-2 session may act on payloads");
        }
        // v1 has no transcript to verify: pre-0.10.0 clients never send VERIFY,
        // so requiring the flag here would refuse every v1 session.
        checkGate(payloadGate(false, SessionSuite::kNone, payload),
                  DataGate::kAccept, "v1 payloads do not require VERIFY");
    }
}

void testMouseFrames()
{
    using namespace toothpaste;
    check(kMouseFrameCapacity == 20, "frame capacity matches .options max_count:20");

    // The matrix from the fix plan: every declared count against every decoded
    // count. Only the diagonal up to the array capacity may be accepted, and the
    // accepted loop bound must be exactly frames_count.
    const uint32_t declared[] = {0, 1, 19, 20, 21, 255, 256, 1000, 0xffffffffu};
    const size_t decoded[] = {0, 1, 20};

    for (uint32_t numFrames : declared) {
        for (size_t framesCount : decoded) {
            size_t out = 999;
            const bool accepted = mouseFramesUsable(numFrames, framesCount, &out);

            // frames_count > 20 is impossible for nanopb but must still be
            // refused if a future options bump raises the two out of step.
            const bool expected = (numFrames == framesCount) &&
                                  (framesCount <= kMouseFrameCapacity);
            const std::string what = "num_frames=" + std::to_string(numFrames) +
                                     " frames_count=" + std::to_string(framesCount);
            check(accepted == expected, what.c_str());
            if (accepted) {
                check(out == framesCount, "accepted loop bound equals frames_count");
            } else {
                check(out == 999, "rejected packet leaves the out count untouched");
            }
        }
    }

    // frames_count above the array capacity: no num_frames value can rescue it.
    for (uint32_t numFrames : declared) {
        check(mouseFramesUsable(numFrames, 21, nullptr) == false,
              "21 decoded frames never accepted");
        size_t out = 0;
        check(mouseFramesUsable(numFrames, 21, &out) == false,
              "21 decoded frames never accepted");
    }

    // A null out pointer is a programming error, not a valid packet.
    check(mouseFramesUsable(20, 20, nullptr) == false, "null out pointer refused");
}

void testConsumerControlCodes()
{
    using namespace toothpaste;
    check(kConsumerControlCodeCapacity == 10,
          "consumer code capacity matches .options max_count:10");

    const uint32_t declared[] = {0, 1, 9, 10, 11, 255, 256, 0xffffffffu};
    const size_t decoded[] = {0, 1, 10, 11};

    for (uint32_t length : declared) {
        for (size_t codeCount : decoded) {
            size_t out = 999;
            const bool accepted = consumerControlCodesUsable(length, codeCount, &out);
            const bool expected = (length == codeCount) &&
                                  (codeCount <= kConsumerControlCodeCapacity);
            const std::string what = "length=" + std::to_string(length) +
                                     " code_count=" + std::to_string(codeCount);
            check(accepted == expected, what.c_str());
            if (accepted) {
                check(out == codeCount, "accepted loop bound equals code_count");
            } else {
                check(out == 999, "rejected packet leaves the out count untouched");
            }
        }
    }

    // Explicit boundary cases from the audit: length > 10 and length != decoded.
    size_t out = 0;
    check(consumerControlCodesUsable(11, 10, &out) == false,
          "length > array capacity rejected even when decoded is valid");
    check(consumerControlCodesUsable(2, 1, &out) == false,
          "length mismatching code_count rejected");
    check(consumerControlCodesUsable(1, 2, &out) == false,
          "length smaller than code_count rejected");
    check(consumerControlCodesUsable(10, 10, nullptr) == false,
          "null out pointer refused");
}

}  // namespace

int main()
{
    testDataGateWithoutSessionKey();
    testDataGateUnknownSuite();
    testDataGateV3Session();
    testDataGateV2Session();
    testDataGateLegacySession();
    testDataGateBlockedHandshake();
    testPayloadGateVerifyIsExempt();
    testPayloadGateNeedsVerification();
    testMouseFrames();
    testConsumerControlCodes();

    if (failures != 0) {
        std::fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("data gate: %d checks PASS\n", checks);
    return 0;
}
