// Host test for the suite-2 rejection state policy (incremental audit L-04).
//
// A malformed suite-2 handshake message must reset the v3 runtime in every
// state, but only leave PAIRING open so the peer can retry without another
// long-press. Every other device state keeps the original DROP behavior.
// The reset must happen before the drop so a half-finished handshake cannot
// survive into the next attempt.

#include "ble_handshake_policy.h"

#include <cstdio>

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

struct Trace {
    int resets = 0;
    int drops = 0;
    char order[3] = {};
    int len = 0;

    void push(char c)
    {
        if (len < 2) order[len++] = c;
        order[len] = '\0';
    }
};

void checkState(DeviceState state, bool expectDrop, const char* name)
{
    Trace trace;
    const bool dropped = toothpaste::applySuite2Reject(
        state,
        [&] {
            trace.resets++;
            trace.push('r');
        },
        [&] {
            trace.drops++;
            trace.push('d');
        });

    check(dropped == expectDrop, name);
    check(trace.resets == 1, name);
    if (expectDrop) {
        check(trace.drops == 1, name);
        check(trace.len == 2 && trace.order[0] == 'r' && trace.order[1] == 'd', name);
    } else {
        check(trace.drops == 0, name);
        check(trace.len == 1 && trace.order[0] == 'r', name);
    }
}

}  // namespace

int main()
{
    check(toothpaste::suite2RejectAction(PAIRING) ==
              toothpaste::Suite2RejectAction::kStayInPairing,
          "PAIRING keeps the pairing window open");
    for (DeviceState state : {NOT_CONNECTED, UNPAIRED, READY, DISCONNECTED, ERROR, DROP}) {
        check(toothpaste::suite2RejectAction(state) ==
                  toothpaste::Suite2RejectAction::kDrop,
              "non-PAIRING rejects drop the link");
    }

    checkState(PAIRING, false, "PAIRING: reset v3 and stay in PAIRING");
    checkState(NOT_CONNECTED, true, "NOT_CONNECTED: reset v3 then drop");
    checkState(UNPAIRED, true, "UNPAIRED: reset v3 then drop");
    checkState(READY, true, "READY: reset v3 then drop");
    checkState(DISCONNECTED, true, "DISCONNECTED: reset v3 then drop");
    checkState(ERROR, true, "ERROR: reset v3 then drop");
    checkState(DROP, true, "DROP: reset v3 then drop");

    if (failures != 0) {
        std::fprintf(stderr, "%d suite-2 reject policy check(s) failed (%d run)\n",
                     failures, checks);
        return 1;
    }
    std::printf("suite-2 reject policy: all %d checks passed\n", checks);
    return 0;
}
