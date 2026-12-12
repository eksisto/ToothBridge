// `link closed on request` is the one lifecycle line a user-requested
// disconnect writes. It has to be emitted while the session scope is still
// published, otherwise it cannot be filtered by `[web s<n>]` together with the
// rest of the link — and exactly once, so a teardown does not look like two
// events. It must also be emitted only when a link was actually open: the same
// button appears on the device picker (a parked transport) and on the
// handshake-failed banner (no transport at all). The provider has no component
// tests (vitest runs in node and only collects *.test.ts), so the ordering, the
// guard and the single-writer rule are asserted against the source, the same
// way services/connection/lastFailure.test.ts checks the failure lifecycle.

import { describe, expect, it } from "vitest";

import bleContextSource from "./BLEContext.tsx?raw";

/** Slice of `source` from `start` up to (excluding) `end`. */
function between(source: string, start: string, end: string): string {
    const from = source.indexOf(start);
    expect(from, `missing anchor: ${start}`).toBeGreaterThan(-1);
    const to = source.indexOf(end, from + start.length);
    expect(to, `missing end anchor after ${start}: ${end}`).toBeGreaterThan(-1);
    return source.slice(from, to);
}

const disconnectBody = between(
    bleContextSource,
    "const disconnect = useCallback(",
    "const contextValue: BLEContextValue",
);

describe("user-initiated disconnect", () => {
    it("logs the close while the session scope is still published", () => {
        const closeAt = disconnectBody.indexOf(
            'diag("info", "ble", "link closed on request")',
        );
        const clearAt = disconnectBody.indexOf("setDiagnosticSession(null)");

        expect(closeAt, "missing close line").toBeGreaterThan(-1);
        expect(clearAt, "missing session clear").toBeGreaterThan(-1);
        expect(closeAt, "close line must be written before the scope is cleared").toBeLessThan(clearAt);
    });

    it("logs the close only for a link that was open", () => {
        // A parked transport from the device picker never opened a session, and
        // the handshake-failed banner offers this button with no transport at
        // all. Either way the close has to stay unclaimed.
        const guard = between(
            disconnectBody,
            "const closingLink =",
            "setDiagnosticSession(null)",
        );

        expect(guard).toContain("sessionIdRef.current !== null");
        expect(guard).toContain("link closed on request");
    });

    it("writes the close line only once", () => {
        // sessionLost("requested") runs after the transport is released. It
        // must not repeat the line: the second copy would be outside the
        // session scope and only add noise.
        const sessionLost = between(
            bleContextSource,
            "const sessionLost = (reason: SessionEnd) => {",
            "sessionLostRef.current = sessionLost;",
        );
        expect(sessionLost).not.toContain("link closed on request");
        expect(
            bleContextSource.match(/diag\("info", "ble", "link closed on request"\)/g),
        ).toHaveLength(1);
    });
});
