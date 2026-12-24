#include "handshake_reassembly.h"

#include <cstring>
#include "secure_zero.h"

namespace toothpaste {

void HandshakeReassembler::reset()
{
    // Handshake payloads are public keys and KEM ciphertexts today; batch 2
    // also carries temporary secret material through this buffer, so clear it
    // rather than just dropping the length.
    secureZero(buffer_, sizeof(buffer_));
    size_ = 0;
    messageType_ = 0;
    fragCount_ = 0;
    nextFragIndex_ = 0;
    startedAtMs_ = 0;
    active_ = false;
}

HandshakeReassembler::Result HandshakeReassembler::feed(
    uint8_t type, uint32_t fragIndex, uint32_t fragCount,
    const uint8_t* data, size_t len, uint32_t nowMs)
{
    if (data == nullptr && len != 0) {
        reset();
        return Result::kError;
    }
    if (len > kMaxFragmentBytes || fragCount < 1 || fragCount > kMaxFragments ||
        fragIndex >= fragCount) {
        reset();
        return Result::kError;
    }

    // Fragment 0 always starts a new message. A previous partial message can
    // only be abandoned at this point (or by timeout/poll), which keeps the
    // state machine from mixing fragments of two messages.
    if (fragIndex == 0) {
        reset();
        active_ = true;
        messageType_ = type;
        fragCount_ = fragCount;
        nextFragIndex_ = 1;
        startedAtMs_ = nowMs;
    }
    else {
        if (!active_) {
            reset();
            return Result::kError;
        }
        if (nowMs - startedAtMs_ > kTimeoutMs) {
            reset();
            return Result::kError;
        }
        if (type != messageType_ || fragCount != fragCount_) {
            reset();
            return Result::kError;
        }
        // A retransmitted fragment is already in the buffer. Dropping the
        // whole message over it would make one duplicated BLE write fatal,
        // which is what write-with-response was supposed to prevent. Ignore
        // duplicates of fragments we have; a gap is still fatal.
        if (fragIndex < nextFragIndex_) {
            return Result::kNeedMore;
        }
        if (fragIndex != nextFragIndex_) {
            reset();
            return Result::kError;
        }
    }

    // size_ <= kMaxMessageBytes and len <= kMaxFragmentBytes, so the
    // subtraction cannot underflow.
    if (len > kMaxMessageBytes - size_) {
        reset();
        return Result::kError;
    }

    if (len > 0) {
        memcpy(buffer_ + size_, data, len);
        size_ += len;
    }

    if (fragIndex == 0) {
        // fragIndex is known to be < fragCount, so fragCount == 1 completes.
        if (fragCount == 1) {
            active_ = false;
            return Result::kComplete;
        }
        return Result::kNeedMore;
    }

    nextFragIndex_++;
    if (nextFragIndex_ == fragCount_) {
        active_ = false;
        return Result::kComplete;
    }
    return Result::kNeedMore;
}

bool HandshakeReassembler::poll(uint32_t nowMs)
{
    if (!active_) {
        return false;
    }
    if (nowMs - startedAtMs_ > kTimeoutMs) {
        reset();
        return true;
    }
    return false;
}

}  // namespace toothpaste
