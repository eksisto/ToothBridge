import { describe, expect, it } from "vitest";

import { sha256Slices } from "./sha256";

const encoder = new TextEncoder();

function hex(bytes: Uint8Array): string {
    return Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join("");
}

// SHA-256("abc") and SHA-256("") from FIPS 180-4 / the usual reference values.
const ABC =
    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
const EMPTY =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

function slicesOf(data: Uint8Array) {
    return async (start: number, end: number): Promise<ArrayBuffer> => {
        // Return a copy with exactly the requested byte length, like File.slice
        // does; a view's buffer would be larger and hide an offset bug.
        return data.slice(start, end).buffer;
    };
}

describe("sha256Slices", () => {
    it("hashes the empty input", async () => {
        const digest = await sha256Slices(0, slicesOf(new Uint8Array(0)));
        expect(hex(digest)).toBe(EMPTY);
    });

    it("matches the reference digest for one slice", async () => {
        const digest = await sha256Slices(3, slicesOf(encoder.encode("abc")));
        expect(hex(digest)).toBe(ABC);
    });

    it("produces the same digest across slice boundaries", async () => {
        const data = encoder.encode("abcabcabcabcabcabcabc");
        const whole = await sha256Slices(data.length, slicesOf(data), data.length);
        const split = await sha256Slices(data.length, slicesOf(data), 4);
        expect(hex(split)).toBe(hex(whole));
        // And the same value Web Crypto computes for the whole input.
        const webcrypto = new Uint8Array(
            await crypto.subtle.digest("SHA-256", data),
        );
        expect(hex(split)).toBe(hex(webcrypto));
    });

    it("reads every byte exactly once", async () => {
        const data = new Uint8Array(10);
        for (let i = 0; i < data.length; i++) data[i] = i;
        const calls: Array<[number, number]> = [];
        await sha256Slices(
            10,
            async (start, end) => {
                calls.push([start, end]);
                return data.slice(start, end).buffer;
            },
            3,
        );
        expect(calls).toEqual([
            [0, 3],
            [3, 6],
            [6, 9],
            [9, 10],
        ]);
    });

    it("reports the bytes hashed so far", async () => {
        const data = new Uint8Array(10);
        const seen: number[] = [];
        await sha256Slices(10, slicesOf(data), 3, (hashed) => seen.push(hashed));
        expect(seen).toEqual([3, 6, 9, 10]);
    });

    it("stops reading when onSlice aborts", async () => {
        const data = new Uint8Array(10);
        let reads = 0;
        await expect(
            sha256Slices(
                10,
                async (start, end) => {
                    reads++;
                    return data.slice(start, end).buffer;
                },
                3,
                () => {
                    throw new Error("cancelled");
                },
            ),
        ).rejects.toThrow(/cancelled/);
        expect(reads).toBe(1);
    });

    it("rejects a short read instead of hashing fewer bytes", async () => {
        await expect(
            sha256Slices(4, async (_start, _end) => new ArrayBuffer(2)),
        ).rejects.toThrow(/short read/);
    });

    it("rejects a negative size", async () => {
        await expect(sha256Slices(-1, async () => new ArrayBuffer(0))).rejects.toThrow(
            /invalid file size/,
        );
    });
});
