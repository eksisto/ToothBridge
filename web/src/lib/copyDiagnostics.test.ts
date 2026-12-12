import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";

import {
    diag,
    recentDiagnosticsText,
    resetDiagnostics,
    setDiagnosticSession,
} from "./diagnostics";
import { copyDiagnosticsToClipboard } from "./copyDiagnostics";
import type { DiagFields } from "./diagnostics";

describe("recentDiagnosticsText", () => {
    beforeEach(() => resetDiagnostics());

    it("returns the buffered lines in order, one per line", () => {
        setDiagnosticSession(3);
        diag("info", "ble", "connect started", { device: "aa:bb" });
        diag("warn", "transport", "LINK_LOST");

        const lines = recentDiagnosticsText().split("\n");

        expect(lines).toHaveLength(2);
        expect(lines[0]).toMatch(
            /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z \[web s3\] \[info\] ble: connect started device=aa:bb$/,
        );
        expect(lines[1]).toContain("[warn] transport: LINK_LOST");
    });

    it("is empty when nothing was recorded", () => {
        expect(recentDiagnosticsText()).toBe("");
    });

    it("keeps each line under the scope it was written with", () => {
        // A copy runs later. Formatting the buffer with the scope of that
        // moment would relabel every earlier line with the current session.
        setDiagnosticSession(3);
        diag("info", "ble", "link up", { mtu: 247 });
        setDiagnosticSession(4);
        diag("info", "ble", "link up", { mtu: 247 });

        const lines = recentDiagnosticsText().split("\n");

        expect(lines[0]).toContain("[web s3]");
        expect(lines[1]).toContain("[web s4]");
    });

    it("re-sanitizes fields the entry carried before formatting", () => {
        // A field value with control characters was already folded on the way
        // in; the copy path must not reintroduce a newline or a secret from a
        // widened whitelist.
        const fields = { reason: "a\nb", seed: "PqcIdentitySeed=abc" } as DiagFields;
        diag("error", "ble", "failed", fields);

        const text = recentDiagnosticsText();

        expect(text.split("\n")).toHaveLength(1);
        expect(text).toContain("reason=a_b");
        expect(text).not.toContain("PqcIdentitySeed");
    });
});

/**
 * A `document` stub for the selection-copy path. The suite runs in the node
 * environment, so there is no DOM unless a test installs one.
 */
function stubDocument(execCommand: () => boolean) {
    const selected: string[] = [];
    const commands: string[] = [];
    let appended = 0;
    let removed = 0;
    const textarea = {
        value: "",
        style: {} as Record<string, string>,
        setAttribute: vi.fn(),
        select() {
            selected.push(textarea.value);
        },
        remove() {
            removed += 1;
        },
    };
    const documentStub = {
        createElement: () => textarea,
        body: {
            appendChild() {
                appended += 1;
            },
        },
        execCommand: (command: string) => {
            commands.push(command);
            return execCommand();
        },
    };
    vi.stubGlobal("document", documentStub as unknown as Document);
    return { selected, commands, appended: () => appended, removed: () => removed };
}

describe("copyDiagnosticsToClipboard", () => {
    beforeEach(() => resetDiagnostics());
    afterEach(() => vi.unstubAllGlobals());

    it("reports an empty buffer instead of copying nothing", async () => {
        const writeText = vi.fn(async () => undefined);
        vi.stubGlobal("navigator", { clipboard: { writeText } });

        await expect(copyDiagnosticsToClipboard()).resolves.toEqual({
            ok: false,
            reason: "empty",
        });
        expect(writeText).not.toHaveBeenCalled();
    });

    it("copies the buffered lines and counts them", async () => {
        const writeText = vi.fn<(text: string) => Promise<void>>(async () => undefined);
        vi.stubGlobal("navigator", { clipboard: { writeText } });
        diag("info", "app", "app started (desktop)");
        diag("info", "ble", "link up", { mtu: 247 });

        const result = await copyDiagnosticsToClipboard();

        expect(result).toEqual({ ok: true, lines: 2 });
        const copied = writeText.mock.calls[0][0];
        expect(copied.split("\n")).toHaveLength(2);
        expect(copied).toContain("link up mtu=247");
    });

    it("falls back to a selection copy when the async API is missing", async () => {
        // Old WebKitGTK: `navigator.clipboard` does not exist at all.
        vi.stubGlobal("navigator", {});
        const dom = stubDocument(() => true);
        diag("info", "app", "app started (desktop)");

        await expect(copyDiagnosticsToClipboard()).resolves.toEqual({ ok: true, lines: 1 });

        expect(dom.commands).toEqual(["copy"]);
        expect(dom.selected).toHaveLength(1);
        expect(dom.selected[0]).toContain("app started (desktop)");
        expect(dom.appended()).toBe(1);
        expect(dom.removed()).toBe(1);
    });

    it("falls back to a selection copy when the async write is rejected", async () => {
        vi.stubGlobal("navigator", {
            clipboard: {
                writeText: vi.fn(async () => {
                    throw new Error("NotAllowedError: no user activation");
                }),
            },
        });
        const dom = stubDocument(() => true);
        diag("info", "app", "app started (desktop)");

        await expect(copyDiagnosticsToClipboard()).resolves.toEqual({ ok: true, lines: 1 });

        expect(dom.commands).toEqual(["copy"]);
    });

    it("reports a rejected clipboard write when both paths fail", async () => {
        vi.stubGlobal("navigator", {
            clipboard: {
                writeText: vi.fn(async () => {
                    throw new Error("denied");
                }),
            },
        });
        const dom = stubDocument(() => false);
        diag("info", "app", "app started (desktop)");

        await expect(copyDiagnosticsToClipboard()).resolves.toEqual({
            ok: false,
            reason: "clipboard",
        });
        // The textarea must not be left in the document.
        expect(dom.removed()).toBe(1);
    });

    it("reports a clipboard failure when neither path exists", async () => {
        vi.stubGlobal("navigator", {});
        diag("info", "app", "app started (desktop)");

        await expect(copyDiagnosticsToClipboard()).resolves.toEqual({
            ok: false,
            reason: "clipboard",
        });
    });
});
