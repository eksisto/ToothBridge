import { describe, it, expect } from "vitest";

import { HIDMap } from "./HIDMap";
import { screenKeyToKeyPress } from "./screenKeyboard";
import type { ScreenModifier } from "./screenKeyboard";
import { keyboardHandler } from "./keyboardHandler";
import type { EncryptedData } from "../packetService/toothpacket/toothpacket_pb.js";

function latched(...modifiers: ScreenModifier[]): Set<ScreenModifier> {
    return new Set(modifiers);
}

describe("screenKeyToKeyPress", () => {
    it("treats modifier keys as latches, not key presses", () => {
        for (const code of [
            "ShiftLeft",
            "ShiftRight",
            "ControlLeft",
            "ControlRight",
            "AltLeft",
            "AltRight",
            "MetaLeft",
            "MetaRight",
        ]) {
            expect(screenKeyToKeyPress(code, latched())).toBeNull();
        }
    });

    it("sends letters lowercased unless Shift is latched", () => {
        expect(screenKeyToKeyPress("KeyA", latched())).toEqual({ key: "a", modifiers: [] });
        expect(screenKeyToKeyPress("KeyA", latched("Shift"))).toEqual({ key: "A", modifiers: [] });
    });

    it("folds Shift into the printable character instead of the modifier list", () => {
        expect(screenKeyToKeyPress("Digit1", latched("Shift"))).toEqual({ key: "!", modifiers: [] });
        expect(screenKeyToKeyPress("Backquote", latched("Shift"))).toEqual({ key: "~", modifiers: [] });
        expect(screenKeyToKeyPress("Slash", latched())).toEqual({ key: "/", modifiers: [] });
        expect(screenKeyToKeyPress("Space", latched())).toEqual({ key: " ", modifiers: [] });
    });

    it("keeps Ctrl/Alt/Meta on printable keys", () => {
        expect(screenKeyToKeyPress("KeyC", latched("Control"))).toEqual({
            key: "c",
            modifiers: ["Control"],
        });
        expect(screenKeyToKeyPress("KeyC", latched("Control", "Shift"))).toEqual({
            key: "C",
            modifiers: ["Control"],
        });
        expect(screenKeyToKeyPress("Digit2", latched("Alt", "Shift"))).toEqual({
            key: "@",
            modifiers: ["Alt"],
        });
    });

    it("passes Shift as a modifier for named keys", () => {
        expect(screenKeyToKeyPress("Tab", latched("Shift"))).toEqual({
            key: "Tab",
            modifiers: ["Shift"],
        });
        expect(screenKeyToKeyPress("ArrowLeft", latched())).toEqual({
            key: "ArrowLeft",
            modifiers: [],
        });
    });

    it("resolves CapsLock, NumLock and numpad operators through HIDMap", () => {
        expect(screenKeyToKeyPress("CapsLock", latched())).toEqual({
            key: "CapsLock",
            modifiers: [],
        });
        expect(screenKeyToKeyPress("NumLock", latched())).toEqual({
            key: "NumLock",
            modifiers: [],
        });
        expect(screenKeyToKeyPress("NumpadDivide", latched())).toEqual({
            key: "NumpadDivide",
            modifiers: [],
        });
        expect(screenKeyToKeyPress("NumpadAdd", latched())).toEqual({
            key: "NumpadAdd",
            modifiers: [],
        });
    });

    it("sends numpad digits and the decimal as top-row characters", () => {
        // Keypad digit usages depend on the host's NumLock state (off on most
        // hosts without a numpad, e.g. phones), so the screen keyboard sends
        // the NumLock-independent top-row equivalent
        expect(screenKeyToKeyPress("Numpad0", latched())).toEqual({ key: "0", modifiers: [] });
        expect(screenKeyToKeyPress("Numpad7", latched())).toEqual({ key: "7", modifiers: [] });
        expect(screenKeyToKeyPress("NumpadDecimal", latched())).toEqual({ key: ".", modifiers: [] });

        // Ctrl/Alt/Meta still combine; a latched Shift is ignored rather than
        // turned into a modifier bit next to a digit
        expect(screenKeyToKeyPress("Numpad3", latched("Control", "Shift"))).toEqual({
            key: "3",
            modifiers: ["Control"],
        });
    });

    it("returns null for keys it cannot encode", () => {
        expect(screenKeyToKeyPress("IntlRo", latched())).toBeNull();
    });
});

describe("HIDMap numpad/lock encodings", () => {
    it("uses usage codes offset by 0x88 for non-printing keys", () => {
        // CapsLock 0x39, NumLock 0x53, Numpad1 0x59, Numpad0 0x62
        expect(HIDMap.CapsLock).toBe(0xc1);
        expect(HIDMap.NumLock).toBe(0xdb);
        expect(HIDMap.Numpad1).toBe(0xe1);
        expect(HIDMap.Numpad0).toBe(0xea);
    });
});

function captureSent() {
    const sent: EncryptedData[] = [];
    const send = (payload: unknown) => {
        sent.push(payload as EncryptedData);
    };
    return { sent, send };
}

describe("keyboardHandler.sendKeyCode", () => {
    it("sends a bare ASCII character without modifiers", () => {
        const { sent, send } = captureSent();

        expect(keyboardHandler.sendKeyCode("a", [], send)).toBe(true);
        expect(sent).toHaveLength(1);
        expect(sent[0].packetData.case).toBe("keycodePacket");
        if (sent[0].packetData.case !== "keycodePacket") return;

        expect([...sent[0].packetData.value.code].slice(0, 6)).toEqual([0, 0, 0, 0, 0, 0x61]);
    });

    it("puts modifier codes before the key code", () => {
        const { sent, send } = captureSent();

        expect(keyboardHandler.sendKeyCode("A", ["Control"], send)).toBe(true);
        if (sent[0].packetData.case !== "keycodePacket") return;

        expect([...sent[0].packetData.value.code].slice(0, 6)).toEqual([0x80, 0, 0, 0, 0, 0x41]);
    });

    it("rejects keys it cannot encode", () => {
        const { sent, send } = captureSent();

        expect(keyboardHandler.sendKeyCode("NotAKey", [], send)).toBe(false);
        expect(sent).toHaveLength(0);
    });

    it("rejects an unmapped multi-character key name even with modifiers", () => {
        // Unmodified it was already rejected by the HIDMap lookup; with modifiers
        // the branch skipped every check and sent the name's first character, so
        // Ctrl+Alt+"Convert" arrived on the host as Ctrl+C.
        const { sent, send } = captureSent();

        expect(keyboardHandler.sendKeyCode("Convert", ["Control", "Alt"], send)).toBe(false);
        expect(keyboardHandler.sendKeyCode("Unidentified", ["Control"], send)).toBe(false);
        expect(keyboardHandler.sendKeyCode("F25", ["Shift"], send)).toBe(false);
        expect(sent).toHaveLength(0);
    });

    it("rejects a single non-ASCII character even with modifiers", () => {
        // Its UTF-16 value is not a HID usage; the firmware would type whatever
        // key that number maps to. Modifiers must not bypass the ASCII check.
        const { sent, send } = captureSent();

        expect(keyboardHandler.sendKeyCode("é", [], send)).toBe(false);
        expect(keyboardHandler.sendKeyCode("é", ["Shift"], send)).toBe(false);
        expect(keyboardHandler.sendKeyCode("你", [], send)).toBe(false);
        expect(sent).toHaveLength(0);
    });
});
