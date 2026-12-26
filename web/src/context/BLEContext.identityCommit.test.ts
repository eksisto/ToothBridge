// commitPendingPqcIdentity() resolves false on a normal reconnect ("nothing to
// promote") and throws only when the pending record is incomplete. The board
// accepted the presented identity on every resolved call, so IdentityScheme
// must be recorded after the await regardless of the boolean return; a throw
// must skip it and leave the "pending" record intact.
//
// The provider has no component tests (vitest runs in node and only collects
// *.test.ts), so the structure is asserted against the source, the same way
// BLEContext.disconnect.test.ts checks the disconnect lifecycle.

import { describe, expect, it } from "vitest";

import bleContextSource from "./BLEContext.tsx?raw";

function between(source: string, start: string, end: string): string {
    const from = source.indexOf(start);
    expect(from, `missing anchor: ${start}`).toBeGreaterThan(-1);
    const to = source.indexOf(end, from + start.length);
    expect(to, `missing end anchor after ${start}: ${end}`).toBeGreaterThan(-1);
    return source.slice(from, to);
}

const commitBlock = between(
    bleContextSource,
    "// The board accepted this identity",
    'console.log("[v3] suite-2 pure-PQC handshake complete")',
);

describe("suite-2 identity commit", () => {
    it("records IdentityScheme after every resolved commit, not only a promoted pending pair", () => {
        const tryBody = between(commitBlock, "try {", "} catch (error)");

        const commitAt = tryBody.indexOf("await commitPqcIdentity(deviceObj.macAddress)");
        const schemeAt = tryBody.indexOf(
            'saveBase64(deviceObj.macAddress, "IdentityScheme", "pqc-mldsa65")',
        );

        expect(commitAt, "missing pending commit").toBeGreaterThan(-1);
        expect(schemeAt, "missing identity scheme write").toBeGreaterThan(-1);
        expect(schemeAt, "scheme must be recorded after commit resolves").toBeGreaterThan(commitAt);
        expect(tryBody, "scheme write must not depend on the promoted boolean").not.toContain("if (");
    });

    it("leaves the scheme pending when the commit throws", () => {
        const catchAt = commitBlock.indexOf("} catch (error)");
        const tryEnd = commitBlock.lastIndexOf("}", catchAt - 1);

        expect(catchAt).toBeGreaterThan(-1);
        expect(commitBlock.slice(0, tryEnd)).toContain("saveBase64");
        expect(commitBlock.slice(catchAt)).not.toContain("saveBase64");
    });
});
