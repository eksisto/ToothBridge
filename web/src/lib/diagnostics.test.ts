import { beforeEach, describe, expect, it, vi } from "vitest";

const host = vi.hoisted(() => ({ invoke: vi.fn(async () => undefined) }));
vi.mock("@tauri-apps/api/core", () => ({ invoke: host.invoke }));

import {
    closeDiagnosticTransport,
    diag,
    forwardConsole,
    isDiagnosticLine,
    openDiagnosticTransport,
    recentDiagnostics,
    recentDiagnosticsText,
    resetDiagnostics,
    setDiagnosticSession,
} from "./diagnostics";
import type { DiagFields } from "./diagnostics";

const ISO_UTC_MS = /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$/;

describe("diagnostics", () => {
    beforeEach(() => resetDiagnostics());

    it("stamps the host clock, the session and the transport instance", () => {
        setDiagnosticSession(3);
        const transport = openDiagnosticTransport();
        openDiagnosticTransport(); // the second instance just takes the next id

        const line = diag("info", "ble", "connected", { mtu: 247 });

        expect(line).toMatch(
            /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z \[web s3 t2\] \[info\] ble: connected mtu=247$/,
        );
        expect(recentDiagnostics()[0].time).toMatch(ISO_UTC_MS);
        closeDiagnosticTransport(transport);
    });

    it("keeps only the last 200 lines", () => {
        for (let i = 0; i < 205; i++) diag("info", "ble", `line ${i}`);

        const entries = recentDiagnostics();
        expect(entries).toHaveLength(200);
        expect(entries[0].message).toBe("line 5");
        expect(entries[199].message).toBe("line 204");
    });

    it("drops fields outside the whitelist, including binary payloads", () => {
        const fields = {
            active_listeners: 2,
            payload: new Uint8Array([1, 2, 3]),
            seed: "PqcIdentitySeed=abc",
        } as DiagFields;
        const line = diag("error", "transport", "INVARIANT_VIOLATION", fields);

        expect(line).toContain("active_listeners=2");
        expect(line).not.toContain("payload");
        expect(line).not.toContain("PqcIdentitySeed");
        expect(line).not.toContain("abc");
    });

    it("folds whitespace and control characters out of values", () => {
        const line = diag("warn", "transport", "STALE_EVENT_DROPPED", {
            reason: "bad\nvalue\u001b[2J",
        });

        expect(line).toContain("reason=bad_value_[2J");
        expect(line.split("\n")).toHaveLength(1);
    });

    it("records the device id so a failed connect joins the Rust line", () => {
        // Rust logs `connect device=<id>` before it can hand out `s<n>`, so this
        // is the only field both sides share when a connect fails.
        const line = diag("info", "ble", "connect started", { device: "aa:bb:cc:dd:ee:ff" });

        expect(line).toContain("device=aa:bb:cc:dd:ee:ff");
    });

    it("hands the line to the host sink when running in Tauri", async () => {
        const internals = {};
        (globalThis as { window?: unknown }).window = { __TAURI_INTERNALS__: internals };
        try {
            const line = diag("warn", "transport", "LINK_LOST");
            await vi.waitFor(() =>
                expect(host.invoke).toHaveBeenCalledWith("diag_log", { line })
            );
        } finally {
            delete (globalThis as { window?: unknown }).window;
        }
    });

    it("never formats a non-numeric session", () => {
        diag("info", "app", "started");
        expect(recentDiagnosticsText()).toContain("[web] [info] app: started");
    });

    it("keeps mirrored console.warn/error lines in the ring, not console.log", () => {
        // A failure report needs the uncaught-error line, so the copy action has
        // to see it. console.log stays behind the debugLog opt-in.
        forwardConsole("warn", "transport closed twice");
        forwardConsole("log", "dev chatter");

        const entries = recentDiagnostics();
        expect(entries).toHaveLength(1);
        expect(entries[0].tag).toBe("console");
        expect(entries[0].level).toBe("warn");
        expect(recentDiagnosticsText()).toContain("[warn] console: transport closed twice");
    });

    it("redacts secret-shaped tokens from console lines", () => {
        forwardConsole(
            "error",
            "failed Authorization: Bearer abcdef0123456789 PqcIdentitySeed=c2VjcmV0 " +
                "label 0123456789abcdef0123456789abcdef",
        );

        const text = recentDiagnosticsText();
        expect(text).toContain("PqcIdentitySeed=<redacted>");
        expect(text).toContain("Bearer <redacted>");
        expect(text).not.toContain("abcdef0123456789");
        expect(text).not.toContain("c2VjcmV0");
        expect(text).not.toContain("0123456789abcdef0123456789abcdef");
        expect(text).not.toContain("\n");
    });

    it("redacts JSON-quoted keys from object console arguments", () => {
        forwardConsole(
            "error",
            JSON.stringify({ seed: "shortseed", privateKey: "hunter2" }),
        );

        const text = recentDiagnosticsText();
        expect(text).not.toContain("shortseed");
        expect(text).not.toContain("hunter2");
        expect(text).toContain("seed");
    });

    it("keeps ordinary identifiers in console lines", () => {
        forwardConsole("warn", "toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN");
        expect(recentDiagnosticsText()).toContain(
            "toothpaste_ResponsePacket_ResponseType_PEER_UNKNOWN",
        );
    });

    it("bounds redaction work on long console lines and still redacts at the cut", () => {
        const seed = "0123456789abcdef0123456789abcdef";
        forwardConsole("error", `seed=${seed} ${"a".repeat(100_000)}`);

        const text = recentDiagnosticsText();
        expect(text).toContain("seed=<redacted>");
        expect(text).not.toContain(seed);
        expect(text).not.toContain("a".repeat(32));
        expect(text.length).toBeLessThan(600);
    });

    it("redacts alphabetic-only and leading-operator base64 blobs", () => {
        forwardConsole(
            "error",
            "value AbCdEfGhIjKlMnOpQrStUvWxYzAbCdEfGhIjKlMnOp " +
                "and /AbCdEfGhIjKlMnOpQrStUvWxYzAbCdEfGhIjKlMnOp==",
        );

        const text = recentDiagnosticsText();
        expect(text).toContain("value <redacted> and <redacted>");
        expect(text).not.toContain("AbCdEfGhIjKlMnOp");
    });

    it("marks its own lines so the console bridge can skip them", () => {
        expect(isDiagnosticLine(diag("info", "ble", "connected"))).toBe(true);
        expect(isDiagnosticLine("[web] [info] ble: connected")).toBe(false);
    });
});
