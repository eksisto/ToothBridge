#ifndef PACKET_GATE_H
#define PACKET_GATE_H

#include <cstddef>
#include <cstdint>

// Admission rules for the incoming data path (FIX_PLAN PH-01 / PH-03).
//
// The firmware used to reach decryptSendString() without ever asking whether a
// session key existed. aesKey is a zero-filled array until a handshake installs
// one, so a packet sealed with 32 zero bytes passed GCM authentication and any
// BLE central could type into the host. The same path trusted num_frames (a
// uint32 sender field) as a loop bound over frames[20].
//
// Every rule is a pure function so tools/host_tests can exercise the boundaries
// without ESP-IDF, mbedTLS or protobuf. ble_taskexec.cpp is the only firmware
// caller; the host test is tools/host_tests/packet_gate_test.cpp.
namespace toothpaste {

// MousePacket.frames capacity (shared/toothpacket.options: max_count:20).
constexpr size_t kMouseFrameCapacity = 20;
// ConsumerControlPacket.code capacity (shared/toothpacket.options max_count:10).
constexpr size_t kConsumerControlCodeCapacity = 10;

// cryptoSuite values defined by docs/PROTOCOL.md. Anything else must be
// rejected with UNSUPPORTED_SUITE and never downgraded.
constexpr uint32_t kSuiteLegacy = 0;
constexpr uint32_t kSuiteHybridV2 = 1;
constexpr uint32_t kSuitePqcV3 = 2;

// Session state as far as the data path cares.
enum class SessionSuite : uint8_t {
    kNone,     // no v2/suite-2 session and no handshake in progress (v1)
    kV2,       // v2 hybrid complete, K_sess installed
    kV3,       // suite 2 complete, K_sess installed
    kBlocked,  // v2/suite 2 declared but not finished (or failed)
};

enum class DataGate : uint8_t {
    kAccept,
    kNoSessionKey,     // no handshake ever installed a key on this connection
    kSessionUnverified,// v2/suite-2 key installed, but VERIFY has not completed
    kHandshakeBlocked, // handshake declared but incomplete
    kDowngrade,        // packet suite is weaker than the session's
    kUnsupportedSuite, // suite this firmware does not implement
};

// Decoded payload classes. VERIFY is separated because it is the message that
// sets the verified flag: gating it behind that flag would deadlock the
// handshake.
enum class PayloadClass : uint8_t {
    kVerify,        // VerifyPacket: proves the key, allowed before VERIFY
    kHid,           // keyboard / keycode / mouse / consumer / jiggle
    kFile,          // file transfer
    kDeviceControl, // rename (reboots the board)
};

// Decide what to do with a DATA_PACKET before its ciphertext is touched.
inline DataGate dataGate(bool hasSessionKey, uint32_t packetSuite,
                         SessionSuite sessionSuite);

// Decide what to do with a payload that already decrypted. A v2/suite-2 session
// must complete VERIFY first; a v1 session has no transcript to verify and is
// not held to it (pre-0.10.0 clients never send VERIFY).
inline DataGate payloadGate(bool sessionVerified, SessionSuite sessionSuite,
                            PayloadClass payload);

// True when the packet's frame count is self-consistent and within capacity.
// On success *outCount is the number of frames to act on. A mismatch between
// num_frames and frames_count means the peer sent a malformed packet: reject
// it instead of clamping, so the two fields can never disagree on the wire.
inline bool mouseFramesUsable(uint32_t numFrames, size_t framesCount,
                              size_t* outCount);

// True when a ConsumerControlPacket's sender-controlled length agrees with
// nanopb's decoded code_count and the code[] capacity. On success *outCount is
// the loop bound; malformed packets are rejected rather than clamped, matching
// mouseFramesUsable().
inline bool consumerControlCodesUsable(uint32_t length, size_t codeCount,
                                       size_t* outCount);

// ---------------------------------------------------------------------------

inline DataGate dataGate(bool hasSessionKey, uint32_t packetSuite,
                         SessionSuite sessionSuite)
{
    // An unknown suite is reported as such even on an unauthenticated
    // connection: the peer needs the explicit answer (PROTOCOL.md).
    if (packetSuite > kSuitePqcV3) return DataGate::kUnsupportedSuite;

    if (!hasSessionKey) return DataGate::kNoSessionKey;

    switch (sessionSuite) {
    case SessionSuite::kV3:
        // A weaker suite inside a suite-2 session is a downgrade attempt.
        return packetSuite == kSuitePqcV3 ? DataGate::kAccept
                                          : DataGate::kDowngrade;

    case SessionSuite::kV2:
        if (packetSuite == kSuiteLegacy) return DataGate::kDowngrade;
        // suite 2 is defined but this session cannot use it.
        if (packetSuite != kSuiteHybridV2) return DataGate::kUnsupportedSuite;
        return DataGate::kAccept;

    case SessionSuite::kBlocked:
        return DataGate::kHandshakeBlocked;

    case SessionSuite::kNone:
    default:
        if (packetSuite == kSuiteLegacy) return DataGate::kAccept;
        return DataGate::kUnsupportedSuite;
    }
}

inline DataGate payloadGate(bool sessionVerified, SessionSuite sessionSuite,
                            PayloadClass payload)
{
    if (payload == PayloadClass::kVerify) return DataGate::kAccept;
    if (sessionSuite == SessionSuite::kV2 || sessionSuite == SessionSuite::kV3) {
        return sessionVerified ? DataGate::kAccept : DataGate::kSessionUnverified;
    }
    // kNone (v1) and kBlocked: kBlocked never reaches a payload because
    // dataGate refused the packet already.
    return DataGate::kAccept;
}

inline bool mouseFramesUsable(uint32_t numFrames, size_t framesCount,
                              size_t* outCount)
{
    if (outCount == nullptr) return false;
    if (framesCount > kMouseFrameCapacity) return false;
    if (numFrames != static_cast<uint32_t>(framesCount)) return false;
    *outCount = framesCount;
    return true;
}

inline bool consumerControlCodesUsable(uint32_t length, size_t codeCount,
                                       size_t* outCount)
{
    if (outCount == nullptr) return false;
    if (codeCount > kConsumerControlCodeCapacity) return false;
    if (length != static_cast<uint32_t>(codeCount)) return false;
    *outCount = codeCount;
    return true;
}

}  // namespace toothpaste

#endif  // PACKET_GATE_H
