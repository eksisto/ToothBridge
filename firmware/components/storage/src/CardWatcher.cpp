#include "storage/CardWatcher.h"

namespace storage {

CardWatcher::CardWatcher(bool present, uint32_t debounce_ms)
    : present_(present), debounce_ms_(debounce_ms)
{
}

CardEvent CardWatcher::update(bool present, uint32_t now_ms)
{
  if (present == present_) {
    pending_ = false;
    return CardEvent::kNone;
  }

  if (!pending_ || pending_present_ != present) {
    // First sample of a new level, or the input bounced back and forth. Start
    // (or restart) the interval; nothing is committed yet.
    pending_ = true;
    pending_present_ = present;
    pending_since_ms_ = now_ms;
    return CardEvent::kNone;
  }

  // Unsigned subtraction also handles the 32-bit millisecond counter wrapping.
  if (now_ms - pending_since_ms_ < debounce_ms_) {
    return CardEvent::kNone;
  }

  present_ = present;
  pending_ = false;
  return present ? CardEvent::kInserted : CardEvent::kRemoved;
}

void CardWatcher::reset(bool present)
{
  present_ = present;
  pending_ = false;
}

}  // namespace storage
