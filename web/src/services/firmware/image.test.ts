import { describe, expect, it } from "vitest";

import {
    ESP_IMAGE_MAGIC,
    formatImageSize,
    inspectLocalImage,
    PARTITION_TABLE_OFFSET,
} from "./image";

// Mirrors the real merged image: esptool merge_bin writes the header with
// --flash_size in the high nibble of byte 3 and --flash_freq (80m = 0xf) in the
// low nibble. Verified against a 4 MB MSC build (byte 3 = 0x2F).
function mergedImage(options: {
    size?: number;
    flashSizeCode?: number;
    headerMagic?: number;
    partitionTableMagic?: number[];
} = {}): Uint8Array {
    const { size = 0x20000, flashSizeCode = 0x20, headerMagic = ESP_IMAGE_MAGIC, partitionTableMagic = [0xaa, 0x50] } = options;
    const bytes = new Uint8Array(size);
    bytes[0] = headerMagic;
    bytes[3] = flashSizeCode | 0x0f;
    bytes[PARTITION_TABLE_OFFSET] = partitionTableMagic[0] ?? 0;
    bytes[PARTITION_TABLE_OFFSET + 1] = partitionTableMagic[1] ?? 0;
    return bytes;
}

describe("local image inspection", () => {
    it("accepts a merged image and reports its size and declared flash", () => {
        const result = inspectLocalImage(mergedImage());
        expect(result).toEqual({ ok: true, size: 0x20000, declaredFlashSize: "4MB" });
    });

    it("reads every flash size code esptool writes", () => {
        const decode = (code: number) => {
            const result = inspectLocalImage(mergedImage({ flashSizeCode: code }));
            return result.ok ? result.declaredFlashSize : "rejected";
        };
        expect(decode(0x00)).toBe("1MB");
        expect(decode(0x10)).toBe("2MB");
        expect(decode(0x20)).toBe("4MB");
        expect(decode(0x30)).toBe("8MB");
        expect(decode(0x40)).toBe("16MB");
        // 0x50 and up are unassigned; report "unknown" rather than guessing.
        expect(decode(0x50)).toBeNull();
    });

    it("rejects a file that is too small to hold the partition table", () => {
        expect(inspectLocalImage(new Uint8Array(0x100)).ok).toBe(false);
        expect(inspectLocalImage(new Uint8Array(PARTITION_TABLE_OFFSET + 1))).toEqual({
            ok: false,
            problem: "too-small",
        });
    });

    it("rejects a file without the ESP image header", () => {
        expect(inspectLocalImage(mergedImage({ headerMagic: 0x00 }))).toEqual({
            ok: false,
            problem: "not-an-image",
        });
    });

    it("rejects an application-only image, which has no partition table", () => {
        // Same header magic as a merged image, nothing at 0x8000: this is what
        // build/ToothBridge.bin looks like, and it boots into a reset loop.
        expect(inspectLocalImage(mergedImage({ partitionTableMagic: [0x00, 0x00] }))).toEqual({
            ok: false,
            problem: "app-only",
        });
    });
});

describe("image size formatting", () => {
    it("reports megabytes with one decimal", () => {
        expect(formatImageSize(884816)).toBe("0.8 MB");
        expect(formatImageSize(4 * 1024 * 1024)).toBe("4.0 MB");
    });
});
