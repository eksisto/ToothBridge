import { describe, it, expect, vi, beforeEach, afterEach } from "vitest";
import { fromBinary, toBinary } from "@bufbuild/protobuf";

import { createMouseStream } from "../packetService/packetFunctions";
import { MouseHandler, BUTTON_PRESS, BUTTON_RELEASE } from "./mouseHandler";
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

describe("MouseHandler streaming", () => {
    beforeEach(() => vi.useFakeTimers());
    afterEach(() => vi.useRealTimers());

    function collect() {
        const sent: EncryptedData[] = [];
        const handler = new MouseHandler(() => (payload) => {
            sent.push(payload as EncryptedData);
        });
        return { sent, handler, values: () => sent.map(mouseValue) };
    }

    it("accumulates motion and carries sub-pixel remainders", async () => {
        const { handler, values } = collect();

        handler.addMotion(3.6, 2.2);
        await vi.advanceTimersByTimeAsync(20);
        expect(values()).toHaveLength(1);
        expect(values()[0].frames.map((f) => [f.x, f.y])).toEqual([[3, 2]]);

        // 0.6 + 0.6 and 0.2 + 0.9 cross a whole pixel
        handler.addMotion(0.6, 0.9);
        await vi.advanceTimersByTimeAsync(20);
        expect(values()).toHaveLength(2);
        expect(values()[1].frames.map((f) => [f.x, f.y])).toEqual([[1, 1]]);
    });

    it("keeps one packet in flight and coalesces motion meanwhile", async () => {
        const sent: EncryptedData[] = [];
        let release!: () => void;
        const handler = new MouseHandler(() => (payload) => {
            sent.push(payload as EncryptedData);
            return new Promise<void>((resolve) => { release = resolve; });
        });

        handler.addMotion(5, 0);
        await vi.advanceTimersByTimeAsync(20);
        expect(sent).toHaveLength(1);

        handler.addMotion(2, 0);
        handler.addMotion(3, 0);
        await vi.advanceTimersByTimeAsync(100);
        expect(sent).toHaveLength(1);

        release();
        await vi.advanceTimersByTimeAsync(20);
        expect(sent.map(mouseValue).map((v) => v.frames.map((f) => f.x))).toEqual([[5], [5]]);
    });

    it("sends a button change ahead of queued motion and carries earlier motion", async () => {
        const { handler, values } = collect();

        handler.addMotion(4, 0);
        handler.setButtons(BUTTON_PRESS, 0, BUTTON_PRESS);
        await vi.advanceTimersByTimeAsync(0);

        expect(values()).toHaveLength(1);
        const packet = values()[0];
        expect(packet.lClick).toBe(BUTTON_PRESS);
        expect(packet.rClick).toBe(0);
        expect(packet.mClick).toBe(BUTTON_PRESS);
        expect(packet.frames.map((f) => f.x)).toEqual([4]);
    });

    it("holds motion behind a queued button change so the press goes first", async () => {
        const sent: EncryptedData[] = [];
        let release!: () => void;
        const handler = new MouseHandler(() => (payload) => {
            sent.push(payload as EncryptedData);
            return new Promise<void>((resolve) => { release = resolve; });
        });

        handler.setButtons(BUTTON_PRESS, 0, 0);
        handler.setButtons(BUTTON_RELEASE, 0, 0);
        await vi.advanceTimersByTimeAsync(0);
        expect(sent).toHaveLength(1);

        handler.addMotion(10, 0); // held behind the second button event
        release();
        await vi.advanceTimersByTimeAsync(1);
        expect(sent).toHaveLength(2);
        expect(mouseValue(sent[1]).lClick).toBe(BUTTON_RELEASE);
        expect(mouseValue(sent[1]).frames).toHaveLength(0);

        release();
        await vi.advanceTimersByTimeAsync(20);
        expect(sent).toHaveLength(3);
        expect(mouseValue(sent[2]).frames.map((f) => f.x)).toEqual([10]);
    });

    it("carries motion between a queued press and release on the release packet", async () => {
        const sent: EncryptedData[] = [];
        let release!: () => void;
        const handler = new MouseHandler(() => (payload) => {
            sent.push(payload as EncryptedData);
            return new Promise<void>((resolve) => { release = resolve; });
        });

        handler.setButtons(BUTTON_PRESS, 0, 0);
        await vi.advanceTimersByTimeAsync(0);
        expect(sent).toHaveLength(1);

        // The press is still in flight: drag motion and its release queue behind it
        handler.addMotion(12, 0);
        handler.setButtons(BUTTON_RELEASE, 0, 0);
        release();
        await vi.advanceTimersByTimeAsync(1);
        expect(sent).toHaveLength(2);

        const releasePacket = mouseValue(sent[1]);
        expect(releasePacket.lClick).toBe(BUTTON_RELEASE);
        expect(releasePacket.frames.map((f) => f.x)).toEqual([12]);

        release();
        await vi.advanceTimersByTimeAsync(0);
    });

    it("releases buttons on reset after the handler sent input", async () => {
        const { handler, values } = collect();

        handler.addMotion(3, 0);
        await vi.advanceTimersByTimeAsync(20);
        expect(values()).toHaveLength(1);

        handler.reset();
        await vi.advanceTimersByTimeAsync(0);
        expect(values()).toHaveLength(2);
        expect(values()[1].lClick).toBe(BUTTON_RELEASE);
        expect(values()[1].rClick).toBe(BUTTON_RELEASE);
        expect(values()[1].mClick).toBe(BUTTON_RELEASE);
    });

    it("sends nothing on reset when the handler was never used", async () => {
        const { handler, sent } = collect();

        handler.reset();
        await vi.advanceTimersByTimeAsync(20);
        expect(sent).toHaveLength(0);
    });

    it("sends only one release when reset is called twice", async () => {
        const { handler, values } = collect();

        handler.addMotion(3, 0);
        await vi.advanceTimersByTimeAsync(20);
        expect(values()).toHaveLength(1);

        handler.reset();
        await vi.advanceTimersByTimeAsync(0);
        handler.reset();
        await vi.advanceTimersByTimeAsync(20);

        expect(values()).toHaveLength(2);
        expect(values()[1].lClick).toBe(BUTTON_RELEASE);
    });
});
