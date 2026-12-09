// Byte-accurate UTF-8 truncation.
//
// The firmware's protobuf string fields are sized in bytes (`char name[121]`
// holds 120 bytes plus the NUL), while JavaScript strings are counted in UTF-16
// units. Slicing a JS string therefore overflows a field that looked "short
// enough": 40 CJK characters are 40 code units but 120 bytes, and a 40-byte
// MIME type can be 41 bytes once a multi-byte character sits at the boundary.
// Everything that fills those fields goes through here instead.

const decoder = new TextDecoder();
const encoder = new TextEncoder();

/**
 * Keep at most `maxBytes` of a UTF-8 byte string, backing off to a code point
 * boundary so the result decodes cleanly.
 */
export function utf8Prefix(bytes: Uint8Array, maxBytes: number): string {
    let end = Math.min(bytes.length, maxBytes);
    while (end > 0) {
        const byte = bytes[end];
        if (byte === undefined || (byte & 0xc0) !== 0x80) break;
        end--;
    }
    return decoder.decode(bytes.slice(0, end));
}

/** Keep at most `maxBytes` bytes of `value`, never splitting a code point. */
export function truncateUtf8(value: string, maxBytes: number): string {
    if (maxBytes <= 0) return "";
    const bytes = encoder.encode(value);
    if (bytes.length <= maxBytes) return value;
    return utf8Prefix(bytes, maxBytes);
}
