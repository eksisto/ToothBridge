import { describe, it, expect } from "vitest";
import { create, fromBinary, toBinary } from "@bufbuild/protobuf";

import {
    CAPS,
    HANDSHAKE_FRAGMENT_GAP_MS,
    HANDSHAKE_TRANSPORT,
    HANDSHAKE_TYPE,
    HandshakeReassembler,
    capsSuiteBit,
    fragmentHandshakeMessage,
    hasCapability,
    hasFragmentTransport,
    maxHandshakeFragmentBytes,
    supportsCryptoSuite,
    supportsHandshakeFragmentation,
    writeHandshakeFragment,
    supportsHybridHandshake,
} from "./handshake";
import * as ToothPacketPB from "./toothpacket/toothpacket_pb.js";

function pattern(size: number, seed = 0x5a): Uint8Array {
    const out = new Uint8Array(size);
    for (let i = 0; i < size; i++) {
        out[i] = (seed + i * 31 + (i >> 3)) & 0xff;
    }
    return out;
}

describe("capability bitfield", () => {
    it("treats missing caps as v1 (no capabilities)", () => {
        expect(hasCapability(undefined, CAPS.HANDSHAKE_FRAGMENT)).toBe(false);
        expect(hasCapability(0, CAPS.HANDSHAKE_FRAGMENT)).toBe(false);
        expect(supportsHandshakeFragmentation(undefined)).toBe(false);
        expect(supportsHandshakeFragmentation(0)).toBe(false);
    });

    it("recognizes the handshake fragment bit", () => {
        // Transport bit plus at least one message-level bit, as 0.13.0+ sets it.
        expect(supportsHandshakeFragmentation(CAPS.HANDSHAKE_FRAGMENT | CAPS.HANDSHAKE_V2)).toBe(true);
        expect(supportsHandshakeFragmentation(CAPS.HANDSHAKE_FRAGMENT | CAPS.PQC_IDENTITY)).toBe(true);
        expect(hasFragmentTransport(CAPS.HANDSHAKE_FRAGMENT)).toBe(true);
        // Unknown higher bits must not clear a known bit
        expect(supportsHandshakeFragmentation(0x8000_0000 | CAPS.HANDSHAKE_FRAGMENT | CAPS.HANDSHAKE_V2)).toBe(true);
    });

    it("does not treat a bare 0.12.0 transport bit as a usable handshake", () => {
        // 0.12.0 only implemented the transport and dropped every message.
        expect(supportsHandshakeFragmentation(CAPS.HANDSHAKE_FRAGMENT)).toBe(false);
        expect(hasFragmentTransport(CAPS.HANDSHAKE_FRAGMENT)).toBe(true);
    });

    it("maps crypto suites to caps bits 8..15", () => {
        expect(capsSuiteBit(1)).toBe(1 << 8);
        expect(capsSuiteBit(8)).toBe(1 << 15);
        expect(capsSuiteBit(0)).toBe(0);
        expect(capsSuiteBit(9)).toBe(0);

        // Suite 0 is legacy and always allowed; suite 1 needs its bit
        expect(supportsCryptoSuite(0, 0)).toBe(true);
        expect(supportsCryptoSuite(0, 1)).toBe(false);
        expect(supportsCryptoSuite(capsSuiteBit(1), 1)).toBe(true);
        expect(supportsCryptoSuite(capsSuiteBit(1), 2)).toBe(false);
    });

    it("keeps the v2 handshake bit separate from the transport bit", () => {
        expect(supportsHybridHandshake(CAPS.HANDSHAKE_FRAGMENT)).toBe(false);
        expect(supportsHybridHandshake(CAPS.HANDSHAKE_V2)).toBe(true);
    });
});

describe("maxHandshakeFragmentBytes", () => {
    it("maps the range of real ATT MTUs to payload sizes", () => {
        expect(HANDSHAKE_TRANSPORT.maxResponseBlobBytes).toBe(480);
        expect(maxHandshakeFragmentBytes(23)).toBe(0);
        expect(maxHandshakeFragmentBytes(157)).toBe(61);
        expect(maxHandshakeFragmentBytes(185)).toBe(89);
        expect(maxHandshakeFragmentBytes(200)).toBe(104);
        expect(maxHandshakeFragmentBytes(216)).toBe(120);
        expect(maxHandshakeFragmentBytes(247)).toBe(151);
        expect(maxHandshakeFragmentBytes(256)).toBe(160);
        expect(maxHandshakeFragmentBytes(517)).toBe(HANDSHAKE_TRANSPORT.preferredFragmentBytes);
    });

    it("reports 0 when no fragment can fit", () => {
        expect(maxHandshakeFragmentBytes(0)).toBe(0);
        expect(maxHandshakeFragmentBytes(-1)).toBe(0);
        expect(maxHandshakeFragmentBytes(Number.NaN)).toBe(0);
        expect(maxHandshakeFragmentBytes(96)).toBe(0);
    });
});

describe("fragmentHandshakeMessage", () => {
    it("emits a single empty fragment for an empty message", () => {
        const fragments = fragmentHandshakeMessage(HANDSHAKE_TYPE.KEM_PUB, new Uint8Array(0));
        expect(fragments).toHaveLength(1);
        expect(fragments[0].fragIndex).toBe(0);
        expect(fragments[0].fragCount).toBe(1);
        expect(fragments[0].data.length).toBe(0);
    });

    it("splits a 1184 B ML-KEM-768 public key into three 420 B fragments", () => {
        const payload = pattern(1184);
        const fragments = fragmentHandshakeMessage(HANDSHAKE_TYPE.KEM_PUB, payload, 420);

        expect(fragments).toHaveLength(3);
        expect(fragments.map((f) => f.fragIndex)).toEqual([0, 1, 2]);
        expect(fragments.every((f) => f.fragCount === 3)).toBe(true);
        expect(fragments.map((f) => f.data.length)).toEqual([420, 420, 344]);
        expect(fragments.every((f) => f.type === HANDSHAKE_TYPE.KEM_PUB)).toBe(true);

        const joined = new Uint8Array(1184);
        let offset = 0;
        for (const fragment of fragments) {
            joined.set(fragment.data, offset);
            offset += fragment.data.length;
        }
        expect(joined).toEqual(payload);
    });

    it("fills the 8192 B message limit with 20 fragments of 430 B", () => {
        const fragments = fragmentHandshakeMessage(HANDSHAKE_TYPE.KEM_CT, pattern(8192), 430);
        expect(fragments).toHaveLength(20);
        expect(fragments[19].fragCount).toBe(20);
        expect(fragments[19].data.length).toBe(22);
    });

    it("rejects messages and fragment sizes outside the transport limits", () => {
        expect(() => fragmentHandshakeMessage(1, pattern(8193), 430)).toThrow(/max 8192/);
        // 8192 B at 200 B per fragment needs 41 fragments (> 32)
        expect(() => fragmentHandshakeMessage(1, pattern(8192), 200)).toThrow(/max 32/);
        expect(() => fragmentHandshakeMessage(1, pattern(10), 0)).toThrow(/1\.\.430/);
        expect(() => fragmentHandshakeMessage(1, pattern(10), 431)).toThrow(/1\.\.430/);
        expect(() => fragmentHandshakeMessage(-1, pattern(10), 10)).toThrow(/0\.\.255/);
        expect(() => fragmentHandshakeMessage(256, pattern(10), 10)).toThrow(/0\.\.255/);
    });

    it("enforces the 32-fragment boundary at 104 B", () => {
        // A 3309 B signature fits exactly 32 fragments at 104 B; one byte less
        // per fragment needs 33 and is rejected.
        expect(fragmentHandshakeMessage(5, pattern(3309), 104)).toHaveLength(32);
        expect(() => fragmentHandshakeMessage(5, pattern(3309), 103)).toThrow(/max 32/);
    });

    it("round-trips ResponsePacket.maxHandshakeFragmentBytes", () => {
        const packet = create(ToothPacketPB.ResponsePacketSchema, {
            responseType: ToothPacketPB.ResponsePacket_ResponseType.CHALLENGE,
            maxHandshakeFragmentBytes: 420,
        });
        const decoded = fromBinary(
            ToothPacketPB.ResponsePacketSchema,
            toBinary(ToothPacketPB.ResponsePacketSchema, packet),
        );
        expect(decoded.maxHandshakeFragmentBytes).toBe(420);
    });

    it("round-trips fragments through the generated protobuf schema", () => {
        const fragment = fragmentHandshakeMessage(HANDSHAKE_TYPE.KEM_CT, pattern(700), 420)[1];
        const decoded = fromBinary(ToothPacketPB.HandshakePacketSchema,
            toBinary(ToothPacketPB.HandshakePacketSchema, fragment));
        expect(decoded.type).toBe(HANDSHAKE_TYPE.KEM_CT);
        expect(decoded.fragIndex).toBe(1);
        expect(decoded.fragCount).toBe(2);
        expect(decoded.data).toEqual(fragment.data);
    });
});

describe("HandshakeReassembler", () => {
    function feedWhole(payload: Uint8Array, chunk: number, type = 1, startMs = 1000) {
        const fragments = fragmentHandshakeMessage(type, payload, chunk);
        const reassembler = new HandshakeReassembler();
        let result = reassembler.push(fragments[0], startMs);
        for (let i = 1; i < fragments.length; i++) {
            expect(result.status).toBe("need-more");
            result = reassembler.push(fragments[i], startMs + i);
        }
        return { result, reassembler };
    }

    it("reassembles one and many fragments", () => {
        for (const [size, chunk] of [[0, 430], [200, 430], [1184, 420], [1088, 420], [8192, 430]] as const) {
            const payload = pattern(size);
            const { result, reassembler } = feedWhole(payload, chunk);
            expect(result.status).toBe("complete");
            if (result.status !== "complete") continue;
            expect(result.message.type).toBe(1);
            expect(result.message.data).toEqual(payload);
            // A completed message releases its working state
            expect(reassembler.isActive()).toBe(false);
        }
    });

    it("drops the partial message on an out-of-order fragment", () => {
        const payload = pattern(900);
        const fragments = fragmentHandshakeMessage(1, payload, 420);
        const r = new HandshakeReassembler();

        expect(r.push(fragments[0], 0).status).toBe("need-more");
        expect(r.isActive()).toBe(true);
        expect(r.push(fragments[2], 10)).toEqual({ status: "error", reason: expect.any(String) });
        expect(r.isActive()).toBe(false);
        // The dropped message cannot be resumed
        expect(r.push(fragments[1], 20).status).toBe("error");
    });

    it("rejects type and fragCount changes mid-message", () => {
        const fragments = fragmentHandshakeMessage(1, pattern(900), 420);
        const r = new HandshakeReassembler();

        expect(r.push(fragments[0], 0).status).toBe("need-more");
        expect(r.push({ ...fragments[1], type: 2 }, 10).status).toBe("error");

        expect(r.push(fragments[0], 20).status).toBe("need-more");
        expect(r.push({ ...fragments[1], fragCount: 9 }, 30).status).toBe("error");
    });

    it("rejects invalid fragment fields", () => {
        const r = new HandshakeReassembler();
        const data = new Uint8Array(1);
        const invalid = [
            { type: 1, fragIndex: 0, fragCount: 0, data },              // fragCount < 1
            { type: 1, fragIndex: 1, fragCount: 1, data },              // index >= count
            { type: 1, fragIndex: 0, fragCount: 33, data },             // too many fragments
            { type: 1, fragIndex: 0, fragCount: 1, data: new Uint8Array(431) }, // oversize data
            { type: 256, fragIndex: 0, fragCount: 1, data },            // type out of range
        ];
        for (const fragment of invalid) {
            expect(r.push(fragment, 0).status).toBe("error");
        }
    });

    it("enforces the 8192 B message limit", () => {
        const exact = new HandshakeReassembler();
        const fragments = fragmentHandshakeMessage(1, pattern(8192), 430);
        let result = exact.push(fragments[0], 0);
        for (let i = 1; i < fragments.length; i++) {
            result = exact.push(fragments[i], i);
        }
        expect(result.status).toBe("complete");

        // Hand-build 8193 B from 20 fragments: 19 * 430 + 23
        const oversize = new HandshakeReassembler();
        const chunk = new Uint8Array(430);
        for (let i = 0; i < 19; i++) {
            expect(oversize.push({ type: 1, fragIndex: i, fragCount: 20, data: chunk }, i).status)
                .toBe("need-more");
        }
        expect(oversize.push({ type: 1, fragIndex: 19, fragCount: 20, data: new Uint8Array(23) }, 20).status)
            .toBe("error");
        expect(oversize.isActive()).toBe(false);
    });

    it("enforces the reassembly timeout without extending it per fragment", () => {
        const fragments = fragmentHandshakeMessage(1, pattern(900), 420);
        const r = new HandshakeReassembler();

        expect(r.push(fragments[0], 1000).status).toBe("need-more");
        // Exactly at the deadline is still alive
        expect(r.poll(1000 + HANDSHAKE_TRANSPORT.timeoutMs)).toBe(false);
        expect(r.isActive()).toBe(true);
        // One ms later the buffer is released
        expect(r.poll(1000 + HANDSHAKE_TRANSPORT.timeoutMs + 1)).toBe(true);
        expect(r.isActive()).toBe(false);
        // A late fragment cannot revive the message
        expect(r.push(fragments[1], 1000 + HANDSHAKE_TRANSPORT.timeoutMs + 2).status).toBe("error");
        // A new fragment 0 starts cleanly
        expect(r.push(fragments[0], 20000).status).toBe("need-more");
    });

    it("restarts cleanly when fragment 0 of a new message arrives", () => {
        const r = new HandshakeReassembler();
        const first = fragmentHandshakeMessage(1, pattern(900), 420);
        expect(r.push(first[0], 0).status).toBe("need-more");
        const second = fragmentHandshakeMessage(2, pattern(100), 420);
        expect(r.push(second[0], 10).status).toBe("complete");
    });
});

describe("writeHandshakeFragment", () => {
    const uuid = "char-uuid";
    const bytes = new Uint8Array([1, 2, 3]);

    it("uses the ATT-acknowledged write when the transport offers it", async () => {
        const calls: string[] = [];
        const transport = {
            write: async () => { calls.push("without-response"); },
            writeWithResponse: async () => { calls.push("with-response"); },
        };
        const sleeps: number[] = [];
        await writeHandshakeFragment(transport, uuid, bytes, async (ms) => { sleeps.push(ms); });
        // No extra delay: the ACK already paces the next fragment.
        expect(calls).toEqual(["with-response"]);
        expect(sleeps).toEqual([]);
    });

    it("falls back to write-without-response plus a gap", async () => {
        const calls: string[] = [];
        const transport = {
            write: async () => { calls.push("without-response"); },
        };
        const sleeps: number[] = [];
        await writeHandshakeFragment(transport, uuid, bytes, async (ms) => { sleeps.push(ms); });
        expect(calls).toEqual(["without-response"]);
        expect(sleeps).toEqual([HANDSHAKE_FRAGMENT_GAP_MS]);
    });
});
