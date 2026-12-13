// FILE_FORMATTED payload decoding and its error-code mapping.
//
// Layout (docs/PROTOCOL.md "FILE_FORMATTED"):
//   0  status u8 (0 = ok, 1 = failed)
//   1  code u8 (storage error, see formatErrorKey)
//   2  len u8
//   3  message[len] (English fallback for a code this App does not know)
//
// Kept out of BLEContext so the decode and the code table are testable without
// a BLE stack, the same split as caps.ts.

/** status byte of a successful format. */
export const FILE_FORMATTED_OK = 0;

/** Result of a formatSd() call, resolved from FILE_FORMATTED. */
export interface FormatResult {
    ok: boolean;
    code: number;
    message: string;
}

/**
 * Decode `ResponsePacket.fileData` for a FILE_FORMATTED. Returns null when the
 * payload is too short to carry the header, which the caller should ignore
 * rather than settle a pending format with invented values.
 */
export function parseFileFormatted(payload: Uint8Array): FormatResult | null {
    if (payload.length < 3) return null;
    // The firmware writes 3 + len bytes; a truncated packet must not make the
    // decoder read past its end.
    const len = Math.min(payload[2], payload.length - 3);
    return {
        ok: payload[0] === FILE_FORMATTED_OK,
        code: payload[1],
        message: new TextDecoder().decode(payload.slice(3, 3 + len)),
    };
}

/**
 * i18n key for a FILE_FORMATTED failure code (`files.formatErrors.<name>`).
 * Null means this App has no translation and should show the firmware message.
 * The numbers are wire values; docs/PROTOCOL.md keeps the authoritative table.
 */
export function formatErrorKey(code: number): string | null {
    switch (code) {
        case 1: return "files.formatErrors.busy";
        case 2: return "files.formatErrors.noMedium";
        case 3: return "files.formatErrors.io";
        case 4: return "files.formatErrors.crypto";
        case 5: return "files.formatErrors.unsupported";
        case 6: return "files.formatErrors.needsFormat";
        case 7: return "files.formatErrors.foreign";
        case 8: return "files.formatErrors.noVolume";
        case 9: return "files.formatErrors.invalid";
        case 10: return "files.formatErrors.range";
        default: return null;
    }
}
