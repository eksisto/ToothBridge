import { describe, expect, it } from "vitest";

import { base64urlToArrayBuffer } from "./Storage";

const bytes = (buffer: ArrayBufferLike) => Array.from(new Uint8Array(buffer));

describe("base64urlToArrayBuffer", () => {
    it("restores padding for one-byte and two-byte tails", () => {
        expect(bytes(base64urlToArrayBuffer("-_8"))).toEqual([0xfb, 0xff]);
        expect(bytes(base64urlToArrayBuffer("-w"))).toEqual([0xfb]);
        expect(bytes(base64urlToArrayBuffer("aGVsbG8"))).toEqual([...new TextEncoder().encode("hello")]);
    });

    it("accepts unpadded input whose length is a multiple of four", () => {
        expect(bytes(base64urlToArrayBuffer("-__+"))).toEqual([0xfb, 0xff, 0xfe]);
    });

    it("rejects lengths that cannot be base64", () => {
        expect(() => base64urlToArrayBuffer("a")).toThrow("Invalid base64url string length");
        expect(() => base64urlToArrayBuffer("abcde")).toThrow("Invalid base64url string length");
    });
});
