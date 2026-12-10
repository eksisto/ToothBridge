import { describe, it, expect } from "vitest";
import { readFileSync } from "node:fs";

import { dispatchInputEvent, type InputEventPayload } from "./globalCapture";
import type { EncryptedData } from "../packetService/toothpacket/toothpacket_pb.js";

// The Rust side serialises the same struct from shared/input_event_contract.json
// (src-tauri/src/input_event.rs). A rename on either side must break one test.
const fixture = JSON.parse(
    readFileSync(new URL("../../../../shared/input_event_contract.json", import.meta.url), "utf8")
) as InputEventPayload;

// Compile-time exhaustiveness: adding/removing a field on the interface without
// updating this object (and the fixture above) is a type error.
const _contractKeys: Record<keyof InputEventPayload, true> = {
    kind: true,
    key: true,
    modifiers: true,
    button: true,
    frames: true,
    deltaY: true,
};
void _contractKeys;

function collect() {
    const sent: unknown[] = [];
    const send = (payload: unknown) => { sent.push(payload); };
    return { sent, send };
}

function mousePacket(payload: unknown) {
    const packet = payload as EncryptedData;
    if (packet.packetData.case !== "mousePacket") {
        throw new Error(`expected mousePacket, got ${packet.packetData.case}`);
    }
    return packet.packetData.value;
}

describe("global capture event contract", () => {
    it("uses the same field names as the Rust InputEvent", () => {
        expect(Object.keys(fixture).sort()).toEqual(
            ["button", "deltaY", "frames", "key", "kind", "modifiers"]
        );
        expect(Object.keys(fixture.frames![0]).sort()).toEqual(["x", "y"]);
    });

    it("dispatches a wheel event read from deltaY", () => {
        // The Rust struct field is `delta_y`; without camelCase serde it arrived
        // as `delta_y` and every wheel event was silently dropped here.
        const { sent, send } = collect();
        dispatchInputEvent(fixture, send);

        expect(sent).toHaveLength(1);
        // deltaY < 0 (wheel up) maps to a positive wheel step, matching the
        // DOM path's -e.deltaY sign convention.
        expect(mousePacket(sent[0]).wheel).toBe(1);
    });

    it("ignores a zero or missing wheel delta", () => {
        const { sent, send } = collect();
        dispatchInputEvent({ ...fixture, deltaY: 0 }, send);
        dispatchInputEvent({ ...fixture, deltaY: null }, send);
        expect(sent).toHaveLength(0);
    });

    it("maps protocol button ids to the click fields", () => {
        // 1 = left, 2 = right, 3 = middle (src-tauri/src/input_event.rs).
        const expected: Array<[number, "lClick" | "rClick" | "mClick"]> = [
            [1, "lClick"],
            [2, "rClick"],
            [3, "mClick"],
        ];
        for (const [button, field] of expected) {
            const { sent, send } = collect();
            dispatchInputEvent(
                { ...fixture, kind: "mouse_down", button, frames: null, deltaY: null },
                send,
            );
            expect(sent).toHaveLength(1);
            const packet = mousePacket(sent[0]);
            for (const other of ["lClick", "rClick", "mClick"] as const) {
                expect(packet[other]).toBe(other === field ? 1 : 0);
            }
        }
    });

    it("splits oversized frame batches instead of dropping the packet", () => {
        const { sent, send } = collect();
        const frames = Array.from({ length: 45 }, (_, i) => ({ x: i, y: i }));
        dispatchInputEvent({ ...fixture, kind: "mouse_frames", frames }, send);

        expect(sent).toHaveLength(3);
        expect(sent.map((p) => mousePacket(p).frames.length)).toEqual([20, 20, 5]);
        expect(sent.reduce<number>((n, p) => n + mousePacket(p).numFrames, 0)).toBe(45);
    });
});
