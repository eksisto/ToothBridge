import { describe, expect, it } from "vitest";

import { getErrorMessage } from "./utils";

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
