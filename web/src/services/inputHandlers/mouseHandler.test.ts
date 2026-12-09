import { describe, it, expect } from "vitest";
import { fromBinary, toBinary } from "@bufbuild/protobuf";

import { createMouseStream } from "../packetService/packetFunctions";
import { mouseHandler } from "./mouseHandler";
import * as ToothPacketPB from "../packetService/toothpacket/toothpacket_pb.js";
import type { EncryptedData } from "../packetService/toothpacket/toothpacket_pb.js";

function mouseValue(packet: EncryptedData) {
    const decoded = fromBinary(
        ToothPacketPB.EncryptedDataSchema,
        toBinary(ToothPacketPB.EncryptedDataSchema, packet)
    );
    if (decoded.packetData.case !== "mousePacket") {
        throw new Error(`expected mousePacket, got ${decoded.packetData.case}`);
    }
    return decoded.packetData.value;
}

describe("createMouseStream integer fields", () => {
    it("truncates fractional wheel deltas instead of throwing", () => {
        // Touchpads produce e.deltaY * 0.01 values like 0.03; protobuf int32
        // rejected them and the scroll report never left the app.
        expect(mouseValue(createMouseStream([], 0, 0, 0, 0.03)).wheel).toBe(0);
        expect(mouseValue(createMouseStream([], 0, 0, 0, -0.03)).wheel === 0).toBe(true);
        expect(mouseValue(createMouseStream([], 0, 0, 0, -1.5)).wheel).toBe(-1);
        expect(mouseValue(createMouseStream([], 0, 0, 0, 2.9)).wheel).toBe(2);
    });

    it("truncates fractional click states", () => {
        const packet = mouseValue(createMouseStream([], 1.9, 0.2, 2.7));
        expect(packet.lClick).toBe(1);
        expect(packet.rClick).toBe(0);
        expect(packet.mClick).toBe(2);
    });

    it("caps frames at the protocol limit, keeping the newest ones", () => {
        const frames = Array.from({ length: 25 }, (_, i) => ({ x: i, y: -i }));
        const packet = mouseValue(createMouseStream(frames));
        expect(packet.frames).toHaveLength(20);
        expect(packet.numFrames).toBe(20);
        expect(packet.frames[0].x).toBe(5);
        expect(packet.frames[19].x).toBe(24);
    });
});

describe("mouseHandler batching", () => {
    it("keeps every frame across chunks and sends clicks on the last one", () => {
        const sent: EncryptedData[] = [];
        const frames = Array.from({ length: 45 }, (_, i) => ({ x: i, y: i }));

        mouseHandler.sendMouseReport(frames, 1, 2, 1, -3, (payload) => {
            sent.push(payload as EncryptedData);
        });

        expect(sent).toHaveLength(3);
        const values = sent.map(mouseValue);
        expect(values.map((v) => v.frames.length)).toEqual([20, 20, 5]);
        expect(values.map((v) => v.numFrames)).toEqual([20, 20, 5]);
        expect(values.map((v) => v.lClick)).toEqual([0, 0, 1]);
        expect(values.map((v) => v.rClick)).toEqual([0, 0, 2]);
        expect(values.map((v) => v.mClick)).toEqual([0, 0, 1]);
        expect(values.map((v) => v.wheel)).toEqual([0, 0, -3]);
        expect(values.reduce((n, v) => n + v.frames.length, 0)).toBe(45);
    });
});
