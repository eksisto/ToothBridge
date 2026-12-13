// Host tests for the card-detect debounce.
//
// The device feeds a GPIO level and the millisecond clock; this test feeds the
// same interface with a scripted level and an exact clock, which is the only way
// to pin the "stable for N ms" rule without a bouncing switch.
//
// docs/SD_STORAGE_PLAN.md 6.2: 100-200 ms debounce, no switch on a single edge.

#include <cstdio>

#include "storage/CardWatcher.h"

namespace {

int failures = 0;
const char* test_name = "";

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s] %s:%d: %s\n", test_name, __FILE__,     \
                   __LINE__, #cond);                                         \
      failures++;                                                            \
    }                                                                        \
  } while (0)

#define RUN(fn)                                                              \
  do {                                                                       \
    test_name = #fn;                                                         \
    fn();                                                                    \
  } while (0)

using storage::CardEvent;
using storage::CardWatcher;

void testStartsAtTheBootLevel()
{
  CardWatcher watcher(/*present=*/true, 150);
  CHECK(watcher.present());
  // The first sample matches the level the device booted with: no event.
  CHECK(watcher.update(true, 0) == CardEvent::kNone);
  CHECK(watcher.update(true, 1000) == CardEvent::kNone);

  CardWatcher empty(/*present=*/false, 150);
  CHECK(empty.update(false, 0) == CardEvent::kNone);
  CHECK(!empty.present());
}

void testInsertionWaitsForTheDebounceWindow()
{
  CardWatcher watcher(false, 150);
  // First sample of the new level only starts the window.
  CHECK(watcher.update(true, 1000) == CardEvent::kNone);
  CHECK(watcher.update(true, 1149) == CardEvent::kNone);
  CHECK(!watcher.present());
  // At exactly the debounce interval the change is committed.
  CHECK(watcher.update(true, 1150) == CardEvent::kInserted);
  CHECK(watcher.present());
  // Reported once, not on every following sample.
  CHECK(watcher.update(true, 1200) == CardEvent::kNone);
}

void testRemovalUsesTheSameWindow()
{
  CardWatcher watcher(true, 150);
  CHECK(watcher.update(false, 10) == CardEvent::kNone);
  CHECK(watcher.update(false, 159) == CardEvent::kNone);
  CHECK(watcher.update(false, 160) == CardEvent::kRemoved);
  CHECK(!watcher.present());
}

void testBounceRestartsTheWindow()
{
  CardWatcher watcher(false, 150);
  CHECK(watcher.update(true, 0) == CardEvent::kNone);
  CHECK(watcher.update(true, 100) == CardEvent::kNone);
  // A bounce back cancels the pending insertion.
  CHECK(watcher.update(false, 120) == CardEvent::kNone);
  CHECK(watcher.update(false, 400) == CardEvent::kNone);
  // The next insertion starts a fresh window instead of inheriting the first.
  CHECK(watcher.update(true, 500) == CardEvent::kNone);
  CHECK(watcher.update(true, 649) == CardEvent::kNone);
  CHECK(watcher.update(true, 650) == CardEvent::kInserted);
}

void testInterleavedEdgesKeepTheLastLevel()
{
  CardWatcher watcher(false, 100);
  CHECK(watcher.update(true, 0) == CardEvent::kNone);
  CHECK(watcher.update(false, 30) == CardEvent::kNone);   // bounce back
  CHECK(watcher.update(true, 40) == CardEvent::kNone);    // bounce again
  CHECK(watcher.update(true, 139) == CardEvent::kNone);
  CHECK(watcher.update(true, 140) == CardEvent::kInserted);
  CHECK(watcher.present());
}

void testZeroDebounceIsImmediateAndUsefulForTests()
{
  CardWatcher watcher(false, 0);
  CHECK(watcher.update(true, 7) == CardEvent::kNone);  // first sample arms
  CHECK(watcher.update(true, 7) == CardEvent::kInserted);
}

void testResetAdoptsTheSocketWithoutAnEvent()
{
  // A format ignores card events for minutes. Afterwards the watcher must
  // re-synchronise with whatever is in the socket, not replay an insertion
  // that happened while the format held the task.
  CardWatcher watcher(true, 150);
  watcher.reset(/*present=*/false);
  CHECK(!watcher.present());
  CHECK(watcher.update(false, 5000) == CardEvent::kNone);

  watcher.reset(/*present=*/true);
  CHECK(watcher.present());
  CHECK(watcher.update(true, 6000) == CardEvent::kNone);
}

void testCounterWrapDoesNotStall()
{
  // esp_timer_get_time()/1000 wraps after ~49.7 days. Unsigned subtraction must
  // still measure the window across the wrap.
  CardWatcher watcher(false, 150);
  const uint32_t start = 0xfffffff0u;
  CHECK(watcher.update(true, start) == CardEvent::kNone);
  CHECK(watcher.update(true, start + 149) == CardEvent::kNone);
  CHECK(watcher.update(true, start + 150) == CardEvent::kInserted);
}

}  // namespace

int main()
{
  RUN(testStartsAtTheBootLevel);
  RUN(testInsertionWaitsForTheDebounceWindow);
  RUN(testRemovalUsesTheSameWindow);
  RUN(testBounceRestartsTheWindow);
  RUN(testInterleavedEdgesKeepTheLastLevel);
  RUN(testZeroDebounceIsImmediateAndUsefulForTests);
  RUN(testResetAdoptsTheSocketWithoutAnEvent);
  RUN(testCounterWrapDoesNotStall);

  if (failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("storage_card_watcher_test: PASS\n");
  return 0;
}
