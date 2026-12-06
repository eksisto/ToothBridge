// Structural checks for a firmware image the user picked from their own disk
// (the "flash a local file" path in UpdateOverlay).
//
// Nothing here proves authenticity. A local file has no signature, and this
// module must not pretend otherwise: what it checks is the layout that
// tools/check_firmware_layout.py checks on the publisher side, so a file that
// would fail there also fails here instead of bricking a board.
//
// Merged image layout (same offsets the release job produces):
//   0x0     ESP image header, magic 0xE9
//   0x8000  partition table, magic 0xAA 0x50
//   0x10000 app

/** ESP image header magic, first byte of the merged image. */
export const ESP_IMAGE_MAGIC = 0xe9;

/** Where a merged image carries its partition table. */
export const PARTITION_TABLE_OFFSET = 0x8000;

const PARTITION_TABLE_MAGIC = [0xaa, 0x50] as const;

/**
 * Image header byte 3, high nibble: the flash size the image was merged with
 * (`esptool ... --flash_size`). Left nibble is the flash frequency.
 */
const FLASH_SIZE_CODES: Record<number, string> = {
    0x00: "1MB",
    0x10: "2MB",
    0x20: "4MB",
    0x30: "8MB",
    0x40: "16MB",
};

export type LocalImageProblem = "too-small" | "not-an-image" | "app-only";

export type LocalImageInspection =
    | { ok: true; size: number; declaredFlashSize: string | null }
    | { ok: false; problem: LocalImageProblem };

/**
 * Rejects anything that is not a merged, bootable image. An application-only
 * image has the same magic at 0x0, so the partition table is what tells the two
 * apart; without it the ROM boots into a silent reset loop.
 */
export function inspectLocalImage(bytes: Uint8Array): LocalImageInspection {
    if (bytes.length < PARTITION_TABLE_OFFSET + PARTITION_TABLE_MAGIC.length) {
        return { ok: false, problem: "too-small" };
    }
    if (bytes[0] !== ESP_IMAGE_MAGIC) {
        return { ok: false, problem: "not-an-image" };
    }
    if (bytes[PARTITION_TABLE_OFFSET] !== PARTITION_TABLE_MAGIC[0]
        || bytes[PARTITION_TABLE_OFFSET + 1] !== PARTITION_TABLE_MAGIC[1]) {
        return { ok: false, problem: "app-only" };
    }
    return { ok: true, size: bytes.length, declaredFlashSize: FLASH_SIZE_CODES[bytes[3] & 0xf0] ?? null };
}

/** Byte count for the local image summary, e.g. 884816 -> "0.8 MB". */
export function formatImageSize(bytes: number): string {
    return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
}
