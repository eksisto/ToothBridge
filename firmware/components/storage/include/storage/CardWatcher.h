#pragma once

#include <cstdint>

namespace storage {

enum class CardEvent {
  kNone,
  kInserted,
  kRemoved,
};

// Debounces a card-detect input.
//
// The caller feeds the polarity-corrected presence and a monotonic millisecond
// clock. A change is reported only after the input has held the new level for
// `debounce_ms`; a bounce back cancels the pending change. The constructor takes
// the level the device booted with, so a card that was already in the socket
// does not announce an insertion nobody saw.
//
// A free-standing class instead of logic inside StorageManager: the debounce is
// the part that is easy to get wrong and impossible to reproduce on a bench
// without a switch-and-bounce rig, so it runs in the host tests with a fake
// clock while the device only supplies the GPIO reading.
class CardWatcher {
 public:
  explicit CardWatcher(bool present, uint32_t debounce_ms);

  // `present` is true when a card is inserted. Returns kInserted / kRemoved
  // once, when the level has been stable for the debounce interval.
  CardEvent update(bool present, uint32_t now_ms);

  // Adopts `present` as the stable level and forgets any pending transition.
  // Used after an operation during which card events were ignored (a format),
  // so the watcher re-synchronises with the socket instead of replaying it.
  void reset(bool present);

  bool present() const { return present_; }

 private:
  bool present_;
  bool pending_ = false;
  bool pending_present_ = false;
  uint32_t pending_since_ms_ = 0;
  uint32_t debounce_ms_;
};

}  // namespace storage
