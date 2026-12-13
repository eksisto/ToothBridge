import { describe, expect, it } from "vitest";

import { formatErrorKey, parseFileFormatted } from "./format";

function payload(status: number, code: number, message = ""): Uint8Array {
    const msg = new TextEncoder().encode(message);
    const bytes = new Uint8Array(3 + msg.length);
    bytes[0] = status;
    bytes[1] = code;
    bytes[2] = msg.length;
    bytes.set(msg, 3);
    return bytes;
}

describe("parseFileFormatted", () => {
    it("reads a successful result", () => {
        const result = parseFileFormatted(payload(0, 0, "formatted"));
        expect(result).not.toBeNull();
        expect(result!.ok).toBe(true);
        expect(result!.code).toBe(0);
        expect(result!.message).toBe("formatted");
    });

    it("reads a failure with its code and message", () => {
        const result = parseFileFormatted(payload(1, 3, "medium i/o failed"));
        expect(result!.ok).toBe(false);
        expect(result!.code).toBe(3);
        expect(result!.message).toBe("medium i/o failed");
    });

    it("rejects a payload shorter than the header", () => {
        expect(parseFileFormatted(new Uint8Array(0))).toBeNull();
        expect(parseFileFormatted(new Uint8Array(2))).toBeNull();
    });

    it("clamps a length byte that runs past the payload", () => {
        // A truncated message must not read into the next sector or throw.
        const bytes = payload(1, 2, "");
        bytes[2] = 200;
        const result = parseFileFormatted(bytes);
        expect(result).not.toBeNull();
        expect(result!.message).toBe("");
    });
});

describe("formatErrorKey", () => {
    it("maps every documented storage error code", () => {
        for (let code = 1; code <= 10; code++) {
            expect(formatErrorKey(code), `code ${code}`).toMatch(/^files\.formatErrors\./);
        }
    });

    it("returns null for an unknown code so the caller can show the firmware text", () => {
        expect(formatErrorKey(0)).toBeNull();
        expect(formatErrorKey(0xff)).toBeNull();
    });
});
