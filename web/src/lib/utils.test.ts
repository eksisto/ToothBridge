import { describe, expect, it } from "vitest";

import { FILE_CAPS_SATURATED, formatBytes, formatCapsBytes, getErrorMessage } from "./utils";

describe("getErrorMessage", () => {
    it("returns the message of an Error", () => {
        expect(getErrorMessage(new Error("boom"))).toBe("boom");
    });

    it("returns a thrown string unchanged", () => {
        expect(getErrorMessage("permission denied")).toBe("permission denied");
    });

    it("prefers a string message field over JSON", () => {
        expect(getErrorMessage({ message: "not connected", code: 5 })).toBe("not connected");
    });

    it("serialises plain objects instead of [object Object]", () => {
        // Tauri rejects with non-Error values; String() used to log `{}`.
        expect(getErrorMessage({ kind: "AlreadyGrabbed", detail: "x" }))
            .toBe('{"kind":"AlreadyGrabbed","detail":"x"}');
    });

    it("falls back to the type tag for circular objects", () => {
        const circular: Record<string, unknown> = {};
        circular.self = circular;
        expect(getErrorMessage(circular)).toBe("[object Object]");
    });

    it("handles null and undefined", () => {
        expect(getErrorMessage(null)).toBe("null");
        expect(getErrorMessage(undefined)).toBe("undefined");
    });
});

describe("formatBytes", () => {
    it("keeps whole bytes unit-less scaling", () => {
        expect(formatBytes(0)).toBe("0 B");
        expect(formatBytes(512)).toBe("512 B");
        expect(formatBytes(1536)).toBe("1.5 KB");
        expect(formatBytes(2 * 1024 * 1024)).toBe("2.0 MB");
    });
});

describe("formatCapsBytes", () => {
    it("renders ordinary values like formatBytes", () => {
        expect(formatCapsBytes(1024 * 1024)).toBe("1.0 MB");
    });

    it("marks the saturated FILE_CAPS value as a lower bound", () => {
        // A 64 GB card cannot be reported in a 32-bit field; firmware sends
        // UINT32_MAX and the App must not claim the volume is 4 GB.
        expect(formatCapsBytes(FILE_CAPS_SATURATED)).toBe("≥ 4.0 GB");
        expect(formatCapsBytes(FILE_CAPS_SATURATED - 1)).toBe("4.0 GB");
    });

    it("does not treat a real v2 size above 4 GiB as the sentinel", () => {
        // The v2 extension reports the real 64-bit value. A 32 GB card is
        // larger than UINT32_MAX, and the old `>=` comparison rendered it as
        // ">= 4.0 GB" - the exact bug v2 exists to fix.
        expect(formatCapsBytes(32_000_000_000)).toBe("29.8 GB");
    });
});
