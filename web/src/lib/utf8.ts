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

/**
 * Truncate a file name to `maxBytes` of UTF-8 while keeping its extension.
 *
 * The firmware field holds 120 bytes. A name of 40 CJK characters is exactly
 * 120 bytes, so a plain prefix cut dropped `.xlsx` and the target machine got
 * an extension-less file. The extension is reserved first and the stem is cut
 * to the remaining budget; a missing extension, a trailing dot, or an
 * extension that does not fit on its own falls back to the plain prefix cut.
 */
export function truncateFileName(name: string, maxBytes: number): string {
    if (maxBytes <= 0) return "";
    const bytes = encoder.encode(name);
    if (bytes.length <= maxBytes) return name;

    const dot = name.lastIndexOf(".");
    if (dot <= 0 || dot === name.length - 1) return utf8Prefix(bytes, maxBytes);

    const extension = name.slice(dot);
    const extensionBytes = encoder.encode(extension).length;
    if (extensionBytes >= maxBytes) return utf8Prefix(bytes, maxBytes);

    const stem = truncateUtf8(name.slice(0, dot), maxBytes - extensionBytes);
    if (stem.length === 0) return utf8Prefix(bytes, maxBytes);
    return stem + extension;
}
