// FILE_CAPS payload parsing shared by the BLE context and its tests.
//
// Layout (little-endian), docs/PROTOCOL.md "FILE_CAPS":
//   0  protocol u8 (2 from firmware 0.16.0; 0.17.0 adds flag bit 4)
//   1  phy u8 (0 unknown, 1 = 1M, 2 = 2M)
//   2  mtu u16
//   4  maxChunk u16
//   6  freeBytes u32
//   10 maxFile u32
//   14 bufferBytes u32
//   18 totalBytes u32
//   22 freeBytes u64      \
//   30 maxFile u64         | v2 extension, only present when length >= 48
//   38 totalBytes u64      |
//   46 backend u8          |
//   47 flags u8           /
//
// The 32-bit prefix is unchanged so older clients keep working. A value of
// UINT32_MAX there means "at least 4 GiB", never a real size; the v2 fields are
// the ones to display when they are present.

export const FILE_CAPS_V1_LEN = 22;
export const FILE_CAPS_V2_LEN = 48;
export const FILE_CAPS_PROTOCOL_V2 = 2;

export const FILE_CAP_ENCRYPTED = 1 << 0;
export const FILE_CAP_SD_PRESENT = 1 << 1;
export const FILE_CAP_SD_NEEDS_FORMAT = 1 << 2;
export const FILE_CAP_SD_FOREIGN = 1 << 3;
export const FILE_CAP_STREAMING = 1 << 4;
export const FILE_CAP_SECURE_ERASE = 1 << 5;
// Not in the original plan's flag table. Set when the card's header opened but
// its filesystem did not mount, which is the one "needs a format" case that
// bits 2 and 3 do not cover.
export const FILE_CAP_SD_ERROR = 1 << 6;
// The firmware acts on FileFormatRequest. Without it the App must not offer a
// destructive entry point that the build always refuses.
export const FILE_CAP_FORMAT_ALLOWED = 1 << 7;

export const FILE_BACKEND_NONE = 0;
export const FILE_BACKEND_INTERNAL = 1;
export const FILE_BACKEND_SD = 2;

export interface FileCaps {
    protocol: number;
    phy: number;
    mtu: number;
    maxChunk: number;
    freeBytes: number;
    maxFile: number;
    bufferBytes: number;
    totalBytes: number;
    // Zero for a v1 payload, where the firmware does not report these.
    backend: number;
    flags: number;
}

export function parseFileCaps(payload: Uint8Array): FileCaps | null {
    if (payload.length < FILE_CAPS_V1_LEN) return null;

    const view = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
    const caps: FileCaps = {
        protocol: payload[0],
        phy: payload[1],
        mtu: view.getUint16(2, true),
        maxChunk: view.getUint16(4, true),
        freeBytes: view.getUint32(6, true),
        maxFile: view.getUint32(10, true),
        bufferBytes: view.getUint32(14, true),
        totalBytes: view.getUint32(18, true),
        backend: FILE_BACKEND_NONE,
        flags: 0,
    };

    if (payload.length >= FILE_CAPS_V2_LEN) {
        // 64-bit volumes are far below Number.MAX_SAFE_INTEGER (1 TiB is 2^40).
        caps.freeBytes = Number(view.getBigUint64(22, true));
        caps.maxFile = Number(view.getBigUint64(30, true));
        caps.totalBytes = Number(view.getBigUint64(38, true));
        caps.backend = payload[46];
        caps.flags = payload[47];
    }

    return caps;
}

export function hasCapFlag(caps: FileCaps | null, flag: number): boolean {
    return caps !== null && (caps.flags & flag) !== 0;
}

export function capsSdPresent(caps: FileCaps | null): boolean {
    return hasCapFlag(caps, FILE_CAP_SD_PRESENT);
}

export function capsSdNeedsFormat(caps: FileCaps | null): boolean {
    return hasCapFlag(caps, FILE_CAP_SD_NEEDS_FORMAT);
}

export function capsSdForeign(caps: FileCaps | null): boolean {
    return hasCapFlag(caps, FILE_CAP_SD_FOREIGN);
}

export function capsSecureErase(caps: FileCaps | null): boolean {
    return hasCapFlag(caps, FILE_CAP_SECURE_ERASE);
}

export function capsSdError(caps: FileCaps | null): boolean {
    return hasCapFlag(caps, FILE_CAP_SD_ERROR);
}

/**
 * True when the firmware will act on a format request. A build compiled with
 * `TOOTHBRIDGE_STORAGE_ALLOW_FORMAT_SD=n` (kiosk deployments) clears it, and
 * the view hides its format entry point instead of offering a request that
 * always answers "not ready".
 */
export function capsFormatAllowed(caps: FileCaps | null): boolean {
    return hasCapFlag(caps, FILE_CAP_FORMAT_ALLOWED);
}

/**
 * True when a card is inserted but nothing about it is usable: not formatted,
 * not readable, or belonging to another device. This is the condition the
 * Files view offers a format for.
 */
export function capsSdNeedsAttention(caps: FileCaps | null): boolean {
    if (!capsSdPresent(caps)) return false;
    // A present but not yet activated card (inserted during a transfer) is not
    // an error: it has none of these flags and the storage task will switch to
    // it when the transfer ends.
    return capsSdNeedsFormat(caps) || capsSdForeign(caps) || capsSdError(caps);
}
