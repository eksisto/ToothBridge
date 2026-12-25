import { describe, it, expect } from "vitest";

import { keyboardHandler } from "./keyboardHandler";
import type { EncryptedData } from "../packetService/toothpacket/toothpacket_pb.js";

function sendShortcut(keys: string[]) {
    const sent: EncryptedData[] = [];
    const ok = keyboardHandler.sendKeyboardShortcut(keys, (payload) => {
        for (const packet of [payload].flat() as EncryptedData[]) sent.push(packet);
    });
    return { ok, sent };
}

function keycode(packet: EncryptedData) {
    if (packet.packetData.case !== "keycodePacket") {
        throw new Error(`expected keycodePacket, got ${packet.packetData.case}`);
    }
    return [...packet.packetData.value.code];
}

describe("sendKeyboardShortcut", () => {
    it("sends a lone modifier instead of dropping it", () => {
        const { ok, sent } = sendShortcut(["Meta"]);
        expect(ok).toBe(true);
        expect(sent).toHaveLength(1);
        expect(keycode(sent[0])).toEqual([0, 0, 0, 0, 0, 0x83, 0, 0]);
    });

    it("sends a modifiers-only combination", () => {
        const { sent } = sendShortcut(["Control", "Shift"]);
        expect(sent).toHaveLength(1);
        expect(keycode(sent[0])).toEqual([0x80, 0, 0, 0, 0, 0x81, 0, 0]);
    });

    it("sends unmodified single characters as text", () => {
        const { ok, sent } = sendShortcut(["a", "b"]);
        expect(ok).toBe(true);
        expect(sent).toHaveLength(2);
        expect(sent[0].packetData.case).toBe("keyboardPacket");
        if (sent[0].packetData.case === "keyboardPacket") {
            expect(sent[0].packetData.value.message).toBe("a");
        }
        expect(sent[1].packetData.case).toBe("keyboardPacket");
        if (sent[1].packetData.case === "keyboardPacket") {
            expect(sent[1].packetData.value.message).toBe("b");
        }
    });

    it("keeps a mixed character and named key sequence on the ordered keycode path", () => {
        const { ok, sent } = sendShortcut(["a", "Enter"]);
        expect(ok).toBe(true);
        expect(sent.map(keycode)).toEqual([
            [0, 0, 0, 0, 0, 0x61, 0, 0],
            [0, 0, 0, 0, 0, 0xb0, 0, 0],
        ]);
    });

    it("keeps the modifiers on every key of a combination", () => {
        const { sent } = sendShortcut(["Control", "k", "c"]);
        expect(sent.map(keycode)).toEqual([
            [0x80, 0, 0, 0, 0, 0x6b, 0, 0],
            [0x80, 0, 0, 0, 0, 0x63, 0, 0],
        ]);
    });

    it("reports failure when a key has no HID usage", () => {
        const { ok, sent } = sendShortcut(["Control", "Convert"]);
        expect(ok).toBe(false);
        expect(sent).toHaveLength(0);
    });

    it("reports failure when the text path drops the only key", () => {
        const { ok, sent } = sendShortcut(["é"]);
        expect(ok).toBe(false);
        expect(sent).toHaveLength(0);
    });
});
