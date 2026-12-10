// US-ASCII filtering for the HID text path.
//
// The protocol carries text as raw bytes and the firmware maps each byte to a
// HID usage with a US keyboard layout (`IDFHIDKeyboard::print`). A byte >= 0x80
// indexes outside that table, so a non-ASCII character used to type an
// unrelated key: 0xE4 ("你" in UTF-8) came out as 0x5C ("\"), and a continuation
// byte in 0x80..0x87 turned into a lone modifier bit. There is no way to express
// non-ASCII text over this channel, so drop it on the client, keep the text
// buffer and the target host in sync, and tell the user.

/**
 * Maximum bytes per KeyboardPacket. The protobuf field holds 190 bytes
 * including the terminating NUL and PROTOCOL.md caps the message at 190; 180
 * leaves headroom and stays below the `uint8_t` length the firmware reads.
 */
export const MAX_KEYBOARD_CHUNK_BYTES = 180;

export interface HidTextResult {
    /** The parts of `value` the firmware can actually type. */
    text: string;
    /** Number of code points that were not typeable. */
    dropped: number;
}

/**
 * Keep the characters the HID text path can type: printable ASCII plus the
 * three whitespace/editing controls the protocol already uses ("\b" for
 * backspace, "\t", "\n"). Everything else is counted as dropped.
 */
export function toHidAscii(value: string): HidTextResult {
    let text = "";
    let dropped = 0;

    for (const char of value) {
        const code = char.codePointAt(0) ?? 0;
        const typeable =
            code === 0x08 || code === 0x09 || code === 0x0a
            || (code >= 0x20 && code <= 0x7e);
        if (typeable) text += char;
        else dropped++;
    }

    return { text, dropped };
}

/**
 * Split text into the chunks one KeyboardPacket can carry. The input is
 * filtered first, so every remaining code point is one byte and the split
 * cannot cut a UTF-8 sequence in half.
 */
export function hidChunks(value: string, maxBytes: number = MAX_KEYBOARD_CHUNK_BYTES): string[] {
    if (maxBytes < 1) throw new RangeError("maxBytes must be at least 1");

    const ascii = toHidAscii(value).text;
    const chunks: string[] = [];
    for (let i = 0; i < ascii.length; i += maxBytes) {
        chunks.push(ascii.slice(i, i + maxBytes));
    }
    return chunks;
}
