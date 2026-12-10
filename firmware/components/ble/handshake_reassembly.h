#ifndef HANDSHAKE_REASSEMBLY_H
#define HANDSHAKE_REASSEMBLY_H

#include <cstddef>
#include <cstdint>

// Reassembly state for one handshake message (PQC_PLAN.md batch 1).
//
// Each message arrives as an ordered sequence of encrypted HandshakePacket
// fragments. This class is pure state + bounds checking: no ESP-IDF, no
// timers, no allocation. The caller decrypts fragments, passes them here, and
// owns the transport timeout (poll()).
//
// Limits are deliberately per-connection and fixed. A wireless peer can start
// a message but never finish it, so every limit here exists to cap the damage:
// bytes, fragment count, and elapsed time.
namespace toothpaste {

class HandshakeReassembler {
public:
    // Largest handshake message this transport accepts. Current v2 sizes:
    // ML-KEM-768 pubkey 1184 B, ciphertext 1088 B. The headroom covers
    // ML-KEM-1024 (1568 B per half) and leaves room for a larger future KEM
    // without redesigning the transport.
    static constexpr size_t kMaxMessageBytes = 8192;

    // HandshakePacket.data is capped at 430 B by shared/toothpacket.options.
    static constexpr size_t kMaxFragmentBytes = 430;

    // 8192 / 430 = 20 fragments worst case; 32 leaves headroom for senders
    // that use smaller fragments.
    static constexpr uint32_t kMaxFragments = 32;

    // A message that cannot be assembled within this window is dropped. The
    // window starts at fragment 0 and is not extended by later fragments, so
    // a peer cannot hold the buffer indefinitely by trickling data.
    static constexpr uint32_t kTimeoutMs = 5000;

    enum class Result : uint8_t {
        kNeedMore,  // fragment accepted, message incomplete
        kComplete,  // message fully assembled; read it, then call reset()
        kError,     // fragment rejected; any partial message was dropped
    };

    // Drop all state and zero the buffer.
    void reset();

    // Feed one decrypted fragment. Caller must call reset() after kComplete
    // before feeding the next message. A fragment whose index was already
    // accepted is ignored (duplicates are retransmissions, not corruption); a
    // fragment past nextFragIndex_ is a gap and drops the message.
    Result feed(uint8_t type, uint32_t fragIndex, uint32_t fragCount,
                const uint8_t* data, size_t len, uint32_t nowMs);

    // Drop an in-progress message whose age exceeds kTimeoutMs.
    // Returns true when state was released.
    bool poll(uint32_t nowMs);

    bool active() const { return active_; }
    uint8_t messageType() const { return messageType_; }
    const uint8_t* messageData() const { return buffer_; }
    size_t messageSize() const { return size_; }
    uint32_t fragmentCount() const { return fragCount_; }

private:
    uint8_t buffer_[kMaxMessageBytes];
    size_t size_ = 0;
    uint8_t messageType_ = 0;
    uint32_t fragCount_ = 0;
    uint32_t nextFragIndex_ = 0;
    uint32_t startedAtMs_ = 0;
    bool active_ = false;
};

// Sender-side budget. feed() enforces the same ceiling on the receiving side,
// so a sender that stays within it cannot produce a message the peer drops.
constexpr uint32_t kMaxHandshakeFragments = HandshakeReassembler::kMaxFragments;

// Fragments needed for `bytes` at `fragmentBytes` each. An empty message still
// travels as one (empty) fragment. A zero fragment size returns 0, which every
// caller treats as "this link cannot carry a handshake".
constexpr uint32_t handshakeFragmentCount(size_t bytes, size_t fragmentBytes)
{
    if (fragmentBytes == 0) return 0;
    const size_t count = (bytes + fragmentBytes - 1) / fragmentBytes;
    return static_cast<uint32_t>(count == 0 ? 1 : count);
}

}  // namespace toothpaste

#endif  // HANDSHAKE_REASSEMBLY_H
