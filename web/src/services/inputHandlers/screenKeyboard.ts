import { HIDMap } from "./HIDMap";

/**
 * Mapping for the on-screen keyboard: a rendered key (a KeyboardEvent.code)
 * plus the set of latched modifiers becomes the arguments accepted by
 * keyboardHandler.sendKeyCode.
 *
 * Printable keys are sent as ASCII characters, because the firmware maps an
 * ASCII byte to a HID usage with the US layout (KeyboardLayout_en_US). Named
 * keys (arrows, F-keys, numpad, ...) go through HIDMap.
 */

export type ScreenModifier = "Shift" | "Control" | "Alt" | "Meta";

export const SCREEN_MODIFIER_BY_EVENT_CODE: Record<string, ScreenModifier> = {
    ShiftLeft: "Shift",
    ShiftRight: "Shift",
    ControlLeft: "Control",
    ControlRight: "Control",
    AltLeft: "Alt",
    AltRight: "Alt",
    MetaLeft: "Meta",
    MetaRight: "Meta",
};

// HID reports are a bitmask, but a fixed order keeps generated packets and
// tests deterministic.
const MODIFIER_ORDER: ScreenModifier[] = ["Control", "Alt", "Shift", "Meta"];

// Printable keys other than letters and digits, as [unshifted, shifted].
// The keyboard layout mirrors a US physical keyboard, matching the firmware.
const PRINTABLE_KEYS: Record<string, readonly [string, string?]> = {
    Backquote: ["`", "~"],
    Minus: ["-", "_"],
    Equal: ["=", "+"],
    BracketLeft: ["[", "{"],
    BracketRight: ["]", "}"],
    Backslash: ["\\", "|"],
    Semicolon: [";", ":"],
    Quote: ["'", "\""],
    Comma: [",", "<"],
    Period: [".", ">"],
    Slash: ["/", "?"],
    Space: [" "],
};

const SHIFTED_DIGITS: Record<string, string> = {
    "1": "!",
    "2": "@",
    "3": "#",
    "4": "$",
    "5": "%",
    "6": "^",
    "7": "&",
    "8": "*",
    "9": "(",
    "0": ")",
};

// Numpad digits and the decimal key are sent as their top-row equivalents
// instead of keypad usages: hosts interpret keypad digit usages according to
// their own NumLock state (keypad 7 is "7" only with NumLock on, otherwise
// Home/navigation), and hosts without a real numpad default to NumLock off.
// The physical capture path sends the top-row character too (e.key === "7").
const NUMPAD_ASCII: Record<string, string> = {
    Numpad0: "0",
    Numpad1: "1",
    Numpad2: "2",
    Numpad3: "3",
    Numpad4: "4",
    Numpad5: "5",
    Numpad6: "6",
    Numpad7: "7",
    Numpad8: "8",
    Numpad9: "9",
    NumpadDecimal: ".",
};

export interface ScreenKeyPress {
    key: string;
    modifiers: string[];
}

/**
 * Resolve an on-screen key to a keycode payload description.
 *
 * Shift is folded into the character for printable keys (the firmware applies
 * the shift bit from the ASCII map), and passed as a modifier for named keys.
 * Caps Lock is deliberately not folded in: the host tracks Caps Lock itself,
 * so sending the unshifted letter behaves like a physical keyboard.
 *
 * Modifier keys return null; the caller latches them instead of sending.
 */
export function screenKeyToKeyPress(
    eventCode: string,
    latched: ReadonlySet<ScreenModifier>
): ScreenKeyPress | null {
    if (SCREEN_MODIFIER_BY_EVENT_CODE[eventCode]) {
        return null;
    }

    const shift = latched.has("Shift");
    const modifiers = MODIFIER_ORDER.filter((modifier) => latched.has(modifier));

    const letter = /^Key([A-Z])$/.exec(eventCode);
    if (letter) {
        return {
            key: shift ? letter[1] : letter[1].toLowerCase(),
            // Shift is encoded by the character itself, not as a modifier bit
            modifiers: modifiers.filter((modifier) => modifier !== "Shift"),
        };
    }

    const digit = /^Digit(\d)$/.exec(eventCode);
    if (digit) {
        return {
            key: shift ? SHIFTED_DIGITS[digit[1]] : digit[1],
            modifiers: modifiers.filter((modifier) => modifier !== "Shift"),
        };
    }

    const printable = PRINTABLE_KEYS[eventCode];
    if (printable) {
        return {
            key: shift && printable[1] ? printable[1] : printable[0],
            modifiers: modifiers.filter((modifier) => modifier !== "Shift"),
        };
    }

    // Numpad digits behave like printable characters (see NUMPAD_ASCII): a
    // latched Shift is meaningless here, Ctrl/Alt/Meta still form combos.
    const numpadAscii = NUMPAD_ASCII[eventCode];
    if (numpadAscii) {
        return {
            key: numpadAscii,
            modifiers: modifiers.filter((modifier) => modifier !== "Shift"),
        };
    }

    // Named keys: arrows, F-keys, Enter/Tab/Backspace, navigation cluster,
    // CapsLock/NumLock and the numpad operators all have encoded codes in
    // HIDMap.
    if (HIDMap[eventCode] !== undefined) {
        return { key: eventCode, modifiers };
    }

    return null;
}
