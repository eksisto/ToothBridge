// Guards the rule that keeps a failed handshake readable after its link is
// gone:
//
//   - failConnection writes both the live slot and the retained copy;
//   - sessionLost clears the live slot and keeps the retained copy;
//   - a new connection and a `ready` link clear the retained copy;
//   - the banner for a dead link offers reconnect + dismiss, never anything
//     that needs a transport.
//
// The provider has no component tests (vitest runs in the node environment and
// only collects *.test.ts), so the wiring is asserted against the source text,
// the same way services/connection/failure.test.ts checks its call sites. The
// scans name the anchors they need, so a renamed helper fails loudly here.

import { describe, expect, it } from "vitest";

import bleContextSource from "../../context/BLEContext.tsx?raw";
import navbarSource from "../../components/Navigation/Navbar.tsx?raw";
import en from "../../locales/en/translation.json";
import zhCN from "../../locales/zh-CN/translation.json";
import { reportedFailure } from "./failure";
import { lastFailureOf } from "./lastFailure";

/** Slice of `source` from `start` up to (excluding) `end`. */
function between(source: string, start: string, end: string): string {
    const from = source.indexOf(start);
    expect(from, `missing anchor: ${start}`).toBeGreaterThan(-1);
    const to = source.indexOf(end, from + start.length);
    expect(to, `missing end anchor after ${start}: ${end}`).toBeGreaterThan(-1);
    return source.slice(from, to);
}

const localeHas = (locale: Record<string, unknown>, path: string): boolean => {
    const value = path.split(".").reduce<unknown>(
        (node, key) => (node && typeof node === "object"
            ? (node as Record<string, unknown>)[key]
            : undefined),
        locale,
    );
    return typeof value === "string" && value.trim().length > 0;
};

describe("lastFailureOf", () => {
    it("keeps the attribution the banner renders", () => {
        const failure = reportedFailure("v3.rx.fragment.rejected", { len: 20 });
        const kept = lastFailureOf(failure, "Desk board");

        expect(kept.category).toBe("handshake-fragment");
        expect(kept.step).toBe("v3.rx.fragment.rejected");
        expect(kept.detail).toEqual({ len: 20 });
        expect(kept.deviceName).toBe("Desk board");
    });

    it("records the device it belonged to, not the current context", () => {
        // The stored copy is rendered after teardown, when `device` is already
        // gone: the name has to come in from the failure site.
        const kept = lastFailureOf(reportedFailure("verify.timeout"), null);

        expect(kept.deviceName).toBeNull();
        expect(kept.step).toBe("verify.timeout");
    });
});

describe("BLEContext failure lifecycle", () => {
    it("records every fatal branch in both slots", () => {
        const failConnection = between(
            bleContextSource,
            "const failConnection = (",
            "// The host, not the device",
        );
        // Live link: publish the attribution and the status.
        const liveStart = failConnection.indexOf("const next = reportedFailure(");
        expect(liveStart, "missing anchor: const next = reportedFailure(").toBeGreaterThan(-1);
        const liveLink = failConnection.slice(liveStart);
        expect(liveLink).toContain("setLastFailure(lastFailureOf(next");
        expect(liveLink).toContain("setFailure(next)");
        // Link already gone: record it for the banner, do not touch the status.
        const linkGone = between(
            failConnection,
            "if (!transportRef.current) {",
            "const next = reportedFailure(",
        );
        expect(linkGone).toContain("setLastFailure(lastFailureOf(");
        expect(linkGone).not.toContain("setFailure(");
    });

    it("keeps the attribution when the link is lost", () => {
        const sessionLost = between(
            bleContextSource,
            "const sessionLost = (reason: SessionEnd) => {",
            "sessionLostRef.current = sessionLost;",
        );
        expect(sessionLost).toContain("setFailure(null)");
        expect(sessionLost).not.toContain("setLastFailure");
    });

    it("clears the attribution when a connection starts", () => {
        const connectStart = between(
            bleContextSource,
            'diag("info", "ble", "connect started"',
            "const sessionLost = (reason: SessionEnd)",
        );
        expect(connectStart).toContain("setLastFailure(null)");
    });

    it("clears the attribution when a link becomes ready", () => {
        expect(bleContextSource).toContain(
            "if (status === ConnectionStatus.ready) setLastFailure(null);",
        );
    });
});

describe("last-failure banner", () => {
    const branch = between(
        navbarSource,
        "if (status === ConnectionStatus.disconnected && lastFailure) {",
        "if (status === ConnectionStatus.downgrade) {",
    );

    it("names the device the failure belonged to", () => {
        expect(branch).toContain("lastFailure.deviceName");
        expect(branch).toContain("navbar.banner.lastFailureDevice");
    });

    it("offers reconnect and dismiss only", () => {
        // VERIFY retry writes to the transport and re-pairing starts from a
        // connection; neither can work from `disconnected`.
        expect(branch).toContain("onReconnect");
        expect(branch).toContain("dismissFailure");
        expect(branch).not.toContain("retryVerify");
        expect(branch).not.toContain("FAILURE_GUIDANCE");
    });

    it("is localized in both locales", () => {
        // A missing key renders as the raw id in a banner the user is meant to
        // act on.
        for (const locale of [en, zhCN] as unknown as Record<string, unknown>[]) {
            for (const key of ["lastFailure", "lastFailureDevice", "connectAgain", "dismiss"]) {
                expect(localeHas(locale, `navbar.banner.${key}`)).toBe(true);
            }
        }
    });
});
