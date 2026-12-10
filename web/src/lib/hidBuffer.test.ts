import { describe, expect, it } from "vitest";

import { toHidAscii } from "./hidText";

/**
 * The capture view keeps its text buffer ASCII-only by running every write
 * through toHidAscii (updateBufferAndSend). These cases model the sequences that
 * used to desync the buffer from what the target host received.
 */
function bufferAfterTyping(keys: string[]): string {
    let buffer = "";
    for (const key of keys) buffer = toHidAscii(buffer + key).text;
    return buffer;
}

function backspacesSent(buffer: string, previous: string): string {
    const removed = previous.length - buffer.length;
    return "\b".repeat(Math.max(0, removed));
}

describe("text buffer stays typeable", () => {
    it("pasting CJK cannot make the next ASCII key look like a deletion", () => {
        // The paste used to write "你好" into the buffer unfiltered. The next
        // key then looked like a shrink, so the diff sent a Backspace and the
        // ASCII character never arrived.
        const afterPaste = bufferAfterTyping(["你", "好"]);
        expect(afterPaste).toBe("");

        const afterKey = bufferAfterTyping(["你", "好", "a"]);
        expect(afterKey).toBe("a");
        expect(backspacesSent(afterKey, afterPaste)).toBe("");
    });

    it("keeps the ASCII part of a mixed paste contiguous", () => {
        const buffer = bufferAfterTyping(["用户", "abc", "密码"]);
        expect(buffer).toBe("abc");
        expect(backspacesSent(buffer, "")).toBe("");
    });

    it("only sends backspaces for characters the buffer actually tracked", () => {
        const typed = bufferAfterTyping(["a", "b"]);
        const deleted = toHidAscii(typed.slice(0, -1)).text;
        expect(backspacesSent(deleted, typed)).toBe("\b");
    });

    it("treats a fully dropped input as no change", () => {
        const before = bufferAfterTyping(["a"]);
        const after = bufferAfterTyping(["a", "你"]);
        expect(after).toBe(before);
    });
});
