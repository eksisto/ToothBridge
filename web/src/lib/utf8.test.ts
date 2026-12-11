import { describe, expect, it } from "vitest";

import { truncateFileName, truncateUtf8, utf8Prefix } from "./utf8";

const byteLength = (value: string) => new TextEncoder().encode(value).length;

describe("utf8Prefix", () => {
    it("keeps ASCII up to the limit unchanged", () => {
        const bytes = new TextEncoder().encode("report.xlsx");
        expect(utf8Prefix(bytes, 120)).toBe("report.xlsx");
        expect(utf8Prefix(bytes, 6)).toBe("report");
    });

    it("never splits a multi-byte code point", () => {
        // "季度报表" is 12 bytes; a 7-byte budget must stop after the second
        // character (6 bytes) rather than emit a broken UTF-8 sequence.
        const bytes = new TextEncoder().encode("季度报表");
        for (let limit = 0; limit <= bytes.length; limit++) {
            const out = utf8Prefix(bytes, limit);
            expect(byteLength(out)).toBeLessThanOrEqual(limit);
            expect(out).not.toContain("\uFFFD");
            expect(new TextEncoder().encode(out)).toEqual(bytes.slice(0, byteLength(out)));
        }
    });

    it("stops at the limit when the cut lands exactly on a code point edge", () => {
        const bytes = new TextEncoder().encode("季度报表");
        expect(utf8Prefix(bytes, 3)).toBe("季");
        expect(utf8Prefix(bytes, 9)).toBe("季度报");
    });
});

describe("truncateFileName", () => {
    it("keeps the extension when a 120-byte name is exactly full", () => {
        // 40 CJK characters occupy the whole firmware field; the old prefix cut
        // lost `.xlsx` and stored an extension-less file.
        const name = "季".repeat(40) + ".xlsx";
        const out = truncateFileName(name, 120);
        expect(out.endsWith(".xlsx")).toBe(true);
        expect(byteLength(out)).toBeLessThanOrEqual(120);
        expect(out).not.toContain("\uFFFD");
        expect(new TextDecoder().decode(new TextEncoder().encode(out))).toBe(out);
    });

    it("falls back to a prefix cut when there is no extension", () => {
        const name = "报".repeat(50);
        const out = truncateFileName(name, 120);
        expect(out).toBe(utf8Prefix(new TextEncoder().encode(name), 120));
        expect(byteLength(out)).toBe(120);
    });

    it("stops on a code-point boundary while reserving the extension", () => {
        const name = "文档" + "a".repeat(200) + ".bin";
        const out = truncateFileName(name, 32);
        expect(byteLength(out)).toBe(32);
        expect(out.endsWith(".bin")).toBe(true);
        expect(out).not.toContain("\uFFFD");
    });

    it("falls back when the extension itself does not fit", () => {
        const name = "a." + "x".repeat(200);
        const out = truncateFileName(name, 32);
        expect(out).toBe(utf8Prefix(new TextEncoder().encode(name), 32));
        expect(byteLength(out)).toBe(32);
    });

    it("leaves a name that already fits untouched", () => {
        expect(truncateFileName("report.xlsx", 120)).toBe("report.xlsx");
        expect(truncateFileName("report.", 120)).toBe("report.");
        expect(truncateFileName(".hidden", 120)).toBe(".hidden");
    });
});

describe("truncateUtf8", () => {
    it("measures bytes, not UTF-16 units", () => {
        // 40 CJK characters are 40 code units but 120 bytes: the pre-fix
        // `String.slice(0, 40)` on a MIME type passed them through untouched.
        const mime = "节".repeat(40);
        expect(mime.length).toBe(40);
        expect(byteLength(mime)).toBe(120);

        const out = truncateUtf8(mime, 40);
        expect(byteLength(out)).toBeLessThanOrEqual(40);
        expect(out.length).toBe(13); // 39 bytes
    });

    it("keeps a value that already fits exactly", () => {
        const mime = "a".repeat(40);
        expect(truncateUtf8(mime, 40)).toBe(mime);

        const name = "a".repeat(120);
        expect(truncateUtf8(name, 120)).toBe(name);
    });

    it("returns an empty string for a zero or negative budget", () => {
        expect(truncateUtf8("application/octet-stream", 0)).toBe("");
        expect(truncateUtf8("application/octet-stream", -1)).toBe("");
    });

    it("drops the trailing character instead of splitting it", () => {
        // "报表" is 6 bytes. A 4-byte budget cannot hold the second character,
        // so the result is "报" (3 bytes) and stays valid UTF-8.
        expect(truncateUtf8("报表", 4)).toBe("报");
    });

    it("handles astral characters (4-byte code points)", () => {
        const emoji = "\u{1F9B7}"; // tooth, 4 bytes
        expect(byteLength(emoji)).toBe(4);
        expect(truncateUtf8(emoji + "x", 4)).toBe(emoji);
        expect(truncateUtf8(emoji + "x", 3)).toBe("");
    });
});
