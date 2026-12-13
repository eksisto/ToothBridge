import { describe, expect, it } from "vitest";

import {
    FILE_BACKEND_INTERNAL,
    FILE_BACKEND_SD,
    FILE_CAP_FORMAT_ALLOWED,
    FILE_CAP_SD_ERROR,
    FILE_CAP_SD_FOREIGN,
    FILE_CAP_SD_NEEDS_FORMAT,
    FILE_CAP_SD_PRESENT,
    FILE_CAP_SECURE_ERASE,
    capsFormatAllowed,
    capsSdNeedsAttention,
    capsSecureErase,
    parseFileCaps,
} from "./caps";

function v1Payload(overrides: Partial<{
    protocol: number;
    phy: number;
    mtu: number;
    maxChunk: number;
    freeBytes: number;
    maxFile: number;
    bufferBytes: number;
    totalBytes: number;
}> = {}): Uint8Array {
    const values = {
        protocol: 1,
        phy: 2,
        mtu: 517,
        maxChunk: 420,
        freeBytes: 0xffffffff,
        maxFile: 0xffffffff,
        bufferBytes: 6 * 1024 * 1024,
        totalBytes: 0xffffffff,
        ...overrides,
    };
    const bytes = new Uint8Array(22);
    const view = new DataView(bytes.buffer);
    bytes[0] = values.protocol;
    bytes[1] = values.phy;
    view.setUint16(2, values.mtu, true);
    view.setUint16(4, values.maxChunk, true);
    view.setUint32(6, values.freeBytes, true);
    view.setUint32(10, values.maxFile, true);
    view.setUint32(14, values.bufferBytes, true);
    view.setUint32(18, values.totalBytes, true);
    return bytes;
}

function v2Payload(): Uint8Array {
    const bytes = new Uint8Array(48);
    const view = new DataView(bytes.buffer);
    bytes[0] = 2;
    bytes[1] = 2;
    view.setUint16(2, 517, true);
    view.setUint16(4, 420, true);
    view.setUint32(6, 0xffffffff, true);
    view.setUint32(10, 0xffffffff, true);
    view.setUint32(14, 6 * 1024 * 1024, true);
    view.setUint32(18, 0xffffffff, true);
    view.setBigUint64(22, 29_700_000_000n, true);
    view.setBigUint64(30, 5_800_000n, true);
    view.setBigUint64(38, 32_000_000_000n, true);
    bytes[46] = FILE_BACKEND_SD;
    bytes[47] = FILE_CAP_SD_PRESENT | FILE_CAP_SECURE_ERASE | FILE_CAP_FORMAT_ALLOWED;
    return bytes;
}

describe("parseFileCaps", () => {
    it("rejects a payload shorter than the v1 prefix", () => {
        expect(parseFileCaps(new Uint8Array(21))).toBeNull();
    });

    it("reads the v1 prefix and leaves backend/flags at zero", () => {
        const caps = parseFileCaps(v1Payload());
        expect(caps).not.toBeNull();
        expect(caps!.protocol).toBe(1);
        expect(caps!.phy).toBe(2);
        expect(caps!.mtu).toBe(517);
        expect(caps!.maxChunk).toBe(420);
        // Saturation is still visible as the sentinel; the view renders it as
        // a lower bound when no v2 extension is present.
        expect(caps!.freeBytes).toBe(0xffffffff);
        expect(caps!.totalBytes).toBe(0xffffffff);
        expect(caps!.backend).toBe(0);
        expect(caps!.flags).toBe(0);
    });

    it("reads the 64-bit values from the v2 extension", () => {
        const caps = parseFileCaps(v2Payload());
        expect(caps).not.toBeNull();
        expect(caps!.protocol).toBe(2);
        expect(caps!.freeBytes).toBe(29_700_000_000);
        expect(caps!.totalBytes).toBe(32_000_000_000);
        expect(caps!.maxFile).toBe(5_800_000);
        expect(caps!.backend).toBe(FILE_BACKEND_SD);
        expect(caps!.flags & FILE_CAP_SD_PRESENT).not.toBe(0);
    });

    it("uses the byteOffset of a sliced payload", () => {
        const backing = new Uint8Array(60);
        backing.set(v2Payload(), 12);
        const caps = parseFileCaps(backing.subarray(12, 12 + 48));
        expect(caps).not.toBeNull();
        expect(caps!.freeBytes).toBe(29_700_000_000);
    });
});

describe("card state helpers", () => {
    it("treats a present card on the internal volume as needing attention", () => {
        expect(capsSdNeedsAttention(parseFileCaps(v1Payload()))).toBe(false);
        const blank = v2Payload();
        blank[47] = FILE_CAP_SD_PRESENT | FILE_CAP_SD_NEEDS_FORMAT;
        expect(capsSdNeedsAttention(parseFileCaps(blank))).toBe(true);

        const foreign = v2Payload();
        foreign[47] = FILE_CAP_SD_PRESENT | FILE_CAP_SD_FOREIGN;
        expect(capsSdNeedsAttention(parseFileCaps(foreign))).toBe(true);

        // Present and valid, but not active yet (inserted during a transfer):
        // not an error, so no format entry point.
        const waiting = v2Payload();
        waiting[46] = FILE_BACKEND_INTERNAL;
        waiting[47] = FILE_CAP_SD_PRESENT;
        expect(capsSdNeedsAttention(parseFileCaps(waiting))).toBe(false);

        // The card's header opened but its filesystem did not mount.
        const broken = v2Payload();
        broken[46] = FILE_BACKEND_INTERNAL;
        broken[47] = FILE_CAP_SD_PRESENT | FILE_CAP_SD_ERROR;
        expect(capsSdNeedsAttention(parseFileCaps(broken))).toBe(true);
    });

    it("reports secure erase only when the firmware says it can", () => {
        expect(capsSecureErase(parseFileCaps(v1Payload()))).toBe(false);
        expect(capsSecureErase(parseFileCaps(v2Payload()))).toBe(true);
    });

    it("reports the format entry point only when the build allows it", () => {
        // v1 firmware never reports the flag, and a kiosk build clears it.
        expect(capsFormatAllowed(parseFileCaps(v1Payload()))).toBe(false);
        expect(capsFormatAllowed(parseFileCaps(v2Payload()))).toBe(true);

        const denied = v2Payload();
        denied[47] = FILE_CAP_SD_PRESENT | FILE_CAP_SECURE_ERASE;
        expect(capsFormatAllowed(parseFileCaps(denied))).toBe(false);
    });
});
