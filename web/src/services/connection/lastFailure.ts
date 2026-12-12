// The failure that outlived its link.
//
// `failure` in the context describes why the UI is in its current state, and
// sessionLost() clears it: nothing can be retried on a link that is gone. A
// handshake that fails and then drops therefore lost its attribution within a
// few hundred milliseconds, and the user was left with a bare "disconnected"
// while the only record was the log.
//
// This slot keeps the last attribution, with the device it belonged to, until
// one of these happens:
//
//   - a new connection starts (the failure may belong to another device);
//   - a link reaches `ready`;
//   - the user dismisses it.
//
// A lost link keeps it. That is the whole point: the banner has to be readable
// after the fact.
//
// Kept out of BLEContext so the rule can be tested without a provider.

import type { ConnectionFailure } from "./failure";

export interface LastFailure extends ConnectionFailure {
    /** Device the failure belonged to; the context clears `device` on teardown. */
    deviceName: string | null;
}

/**
 * Copy a live failure into the post-teardown slot.
 *
 * The device name is passed in because it is gone from state by the time the
 * banner renders: `device` is cleared on disconnect.
 */
export function lastFailureOf(
    failure: ConnectionFailure,
    deviceName: string | null,
): LastFailure {
    return {
        ...failure,
        deviceName,
    };
}
