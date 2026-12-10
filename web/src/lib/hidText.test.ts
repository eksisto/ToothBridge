import { describe, expect, it } from "vitest";

import { MAX_KEYBOARD_CHUNK_BYTES, hidChunks, toHidAscii } from "./hidText";

// The firmware maps one ASCII byte to a HID usage (IDFHIDKeyboard::print). A
// byte >= 0x80 indexes outside that table and types an unrelated key, so the
// client has to drop non-ASCII text instead of sending bytes the device cannot
// turn into the intended character.

describe("toHidAscii", () => {
    it("keeps printable ASCII unchanged", () => {
        const ascii = "Hello, world! 123 ~`!@#$%^&*()[]{}|;:'\",.<>/?";
        expect(toHidAscii(ascii)).toEqual({ text: ascii, dropped: 0 });
    });

    it("keeps the editing controls the protocol already uses", () => {
        expect(toHidAscii("a\bb\tc\nd")).toEqual({ text: "a\bb\tc\nd", dropped: 0 });
    });

    it("drops every CJK character and counts it", () => {
        // One code point per character, three UTF-8 bytes each. The old chunker
        // counted UTF-16 units, so 95 of them were "95 characters" but 285
        // bytes, which overflowed the 190-byte protobuf field.
        const cjk = "你".repeat(95);
        expect(toHidAscii(cjk)).toEqual({ text: "", dropped: 95 });
    });

    it("drops combined characters, emoji and other controls", () => {
        const result = toHidAscii("e\u0301😀\u0000\u007f\u0080");
        expect(result.text).toBe("e");
        expect(result.dropped).toBe(5);
    });

    it("keeps the ASCII around a dropped character in order", () => {
        expect(toHidAscii("ab你cd")).toEqual({ text: "abcd", dropped: 1 });
    });
});

describe("hidChunks", () => {
    it("returns nothing for text the device cannot type", () => {
        expect(hidChunks("你".repeat(95))).toEqual([]);
    });

    it("never exceeds the byte budget", () => {
        const chunks = hidChunks("x".repeat(MAX_KEYBOARD_CHUNK_BYTES * 2 + 40));
        expect(chunks.map((chunk) => chunk.length)).toEqual([180, 180, 40]);
    });

    it("filters before splitting so a chunk stays ASCII", () => {
        const chunks = hidChunks(`a${"你"}b`, 2);
        expect(chunks).toEqual(["ab"]);
    });

    it("refuses a non-positive budget instead of looping forever", () => {
        expect(() => hidChunks("abc", 0)).toThrow(RangeError);
    });
});
