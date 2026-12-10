import { create } from "@bufbuild/protobuf";

import * as ToothPacketPB from "./toothpacket/toothpacket_pb.js";
import type { HandshakePacket } from "./toothpacket/toothpacket_pb.js";

// Handshake fragmentation transport (PQC_PLAN.md batch 1).
//
// Mirrors the firmware reassembler in
// firmware/components/ble/handshake_reassembly.{h,cpp}. Constants must stay in
// sync with that file and with docs/PROTOCOL.md; the Python probe
// (tools/ble_probe.py) carries the same limits.
export const HANDSHAKE_TRANSPORT = {
    /** Largest reassembled handshake message (KEM keys, ciphertexts). */
    maxMessageBytes: 8192,
    /** Hard protocol cap for one fragment's data field (toothpacket.options). */
    maxFragmentBytes: 430,
    /** ResponsePacket.handshakeData cap: iv(12) + ciphertext + tag(16). */
    maxResponseBlobBytes: 480,
    /** Recommended fragment payload at MTU 517; see maxHandshakeFragmentBytes(). */
    preferredFragmentBytes: 420,
    maxFragments: 32,
    timeoutMs: 5000,
} as const;

// HandshakePacket.type values. Batch 1 defines the transport only; batch 2
// fills in the payloads.
export const HANDSHAKE_TYPE = {
    KEM_PUB: 1,
    KEM_CT: 2,
} as const;

// ResponsePacket.caps bits. Keep in sync with ble.h / PROTOCOL.md.
export const CAPS = {
    /** Receiver accepts HANDSHAKE_PACKET fragments (transport, batch 1). */
    HANDSHAKE_FRAGMENT: 1 << 0,
    /** Receiver supports the v2 hybrid key exchange handshake (batch 2). */
    HANDSHAKE_V2: 1 << 1,
    /**
     * Receiver registers transmitters under a 128-bit SHA-256 pairing label
     * instead of the retired 48-bit legacy label (batch 3, firmware >= 0.14.0).
     */
    PAIRING_LABEL_SHA256: 1 << 2,
    /** Receiver supports suite 2: ML-DSA-65 identity + ML-KEM-1024 (batch 5). */
    PQC_IDENTITY: 1 << 3,
} as const;

/**
 * Capability bit that advertises support for `cryptoSuite` values 1..8.
 * Suite 0 (legacy) needs no bit; suites sit in caps bits 8..15.
 */
export function capsSuiteBit(suite: number): number {
    if (!Number.isInteger(suite) || suite < 1 || suite > 8) return 0;
    return 1 << (7 + suite);
}

export function hasCapability(caps: number | null | undefined, flag: number): boolean {
    return ((caps ?? 0) & flag) === flag;
}

// True when the receiver can carry a handshake message through the fragment
// transport. Both the transport bit and the message-level bit are required:
// a device that only sets HANDSHAKE_FRAGMENT (0.12.0-era firmware) has no
// consumer for the bytes and would drop every fragment after reassembly.
export function supportsHandshakeFragmentation(caps: number | null | undefined): boolean {
    if (!hasCapability(caps, CAPS.HANDSHAKE_FRAGMENT)) return false;
    return hasCapability(caps, CAPS.HANDSHAKE_V2) || hasCapability(caps, CAPS.PQC_IDENTITY);
}

/**
 * True when the receiver understands the fragment transport itself, without
 * asking whether any handshake message is implemented on top of it.
 *
 * Prefer supportsHandshakeFragmentation() at call sites: this is the raw bit.
 */
export function hasFragmentTransport(caps: number | null | undefined): boolean {
    return hasCapability(caps, CAPS.HANDSHAKE_FRAGMENT);
}

export function supportsHybridHandshake(caps: number | null | undefined): boolean {
    return hasCapability(caps, CAPS.HANDSHAKE_V2);
}

export function supportsCryptoSuite(caps: number | null | undefined, suite: number): boolean {
    if (suite === 0) return true;
    const bit = capsSuiteBit(suite);
    return bit !== 0 && hasCapability(caps, bit);
}

/**
 * Payload bytes per fragment for a negotiated ATT MTU.
 *
 * A full fragment DataPacket adds ~96 bytes of protobuf/IV/tag overhead on top
 * of the payload (same headroom the firmware uses for file chunks), so the
 * fragment must shrink on low-MTU links. Returns 0 when the MTU is too small
 * to carry a fragment at all.
 */
export function maxHandshakeFragmentBytes(mtu: number): number {
    if (!Number.isFinite(mtu) || mtu <= 0) return 0;
    return Math.max(0, Math.min(HANDSHAKE_TRANSPORT.preferredFragmentBytes, Math.floor(mtu) - 96));
}

export interface HandshakeFragment {
    type: number;
    fragIndex: number;
    fragCount: number;
    data: Uint8Array;
}

/**
 * Build the protobuf fragments for one handshake message.
 *
 * @throws when the type is out of range, the fragment size is invalid, or the
 * message would exceed the reassembly limits.
 */
export function fragmentHandshakeMessage(
    type: number,
    payload: Uint8Array,
    maxFragmentBytes: number = HANDSHAKE_TRANSPORT.preferredFragmentBytes
): HandshakePacket[] {
    if (!Number.isInteger(type) || type < 0 || type > 0xff) {
        throw new Error(`Handshake type must be 0..255, got ${type}`);
    }
    if (!Number.isInteger(maxFragmentBytes) || maxFragmentBytes < 1
        || maxFragmentBytes > HANDSHAKE_TRANSPORT.maxFragmentBytes) {
        throw new Error(`Handshake fragment size must be 1..${HANDSHAKE_TRANSPORT.maxFragmentBytes}, got ${maxFragmentBytes}`);
    }
    if (payload.length > HANDSHAKE_TRANSPORT.maxMessageBytes) {
        throw new Error(`Handshake message is ${payload.length} B, max ${HANDSHAKE_TRANSPORT.maxMessageBytes} B`);
    }

    // An empty message is still one fragment; fragCount 0 is invalid on the wire.
    const fragCount = Math.max(1, Math.ceil(payload.length / maxFragmentBytes));
    if (fragCount > HANDSHAKE_TRANSPORT.maxFragments) {
        throw new Error(`Handshake message needs ${fragCount} fragments, max ${HANDSHAKE_TRANSPORT.maxFragments}`);
    }

    const fragments: HandshakePacket[] = [];
    for (let index = 0; index < fragCount; index++) {
        const start = index * maxFragmentBytes;
        const end = Math.min(start + maxFragmentBytes, payload.length);
        fragments.push(create(ToothPacketPB.HandshakePacketSchema, {
            type,
            fragIndex: index,
            fragCount,
            data: payload.slice(start, end),
        }));
    }
    return fragments;
}

export interface ReassembledHandshake {
    type: number;
    data: Uint8Array;
}

export type HandshakeFeedResult =
    | { status: "need-more" }
    | { status: "complete"; message: ReassembledHandshake }
    | { status: "error"; reason: string };

/**
 * Reassembles decrypted HandshakePacket fragments.
 *
 * Rules match the firmware: fragments must arrive in order, all carry the same
 * type/fragCount, and the message is bounded by bytes, fragment count and
 * elapsed time. A protocol violation drops any partial message.
 */
export class HandshakeReassembler {
    private readonly buffer = new Uint8Array(HANDSHAKE_TRANSPORT.maxMessageBytes);
    private size = 0;
    private messageType = 0;
    private fragCount = 0;
    private nextFragIndex = 0;
    private startedAtMs = 0;
    private active = false;

    reset(): void {
        this.buffer.fill(0);
        this.size = 0;
        this.messageType = 0;
        this.fragCount = 0;
        this.nextFragIndex = 0;
        this.startedAtMs = 0;
        this.active = false;
    }

    isActive(): boolean {
        return this.active;
    }

    /** Bytes buffered for the in-progress message (test/diagnostic aid). */
    messageSize(): number {
        return this.size;
    }

    push(fragment: HandshakeFragment, nowMs: number = Date.now()): HandshakeFeedResult {
        const { type, fragIndex, fragCount, data } = fragment;

        if (!Number.isInteger(type) || type < 0 || type > 0xff
            || !Number.isInteger(fragIndex) || !Number.isInteger(fragCount)
            || data.length > HANDSHAKE_TRANSPORT.maxFragmentBytes
            || fragCount < 1 || fragCount > HANDSHAKE_TRANSPORT.maxFragments
            || fragIndex < 0 || fragIndex >= fragCount) {
            this.reset();
            return { status: "error", reason: "fragment fields out of range" };
        }

        if (fragIndex === 0) {
            this.reset();
            this.active = true;
            this.messageType = type;
            this.fragCount = fragCount;
            this.nextFragIndex = 1;
            this.startedAtMs = nowMs;
        }
        else {
            if (!this.active) {
                this.reset();
                return { status: "error", reason: "no message in progress" };
            }
            if (nowMs - this.startedAtMs > HANDSHAKE_TRANSPORT.timeoutMs) {
                this.reset();
                return { status: "error", reason: "reassembly timeout" };
            }
            if (type !== this.messageType || fragCount !== this.fragCount) {
                this.reset();
                return { status: "error", reason: "fragment does not match in-progress message" };
            }
            // A retransmitted fragment is already buffered. Ignoring it keeps
            // one duplicated write from discarding the whole message; a gap
            // is still an error.
            if (fragIndex < this.nextFragIndex) {
                return { status: "need-more" };
            }
            if (fragIndex !== this.nextFragIndex) {
                this.reset();
                return { status: "error", reason: "fragment does not match in-progress message" };
            }
        }

        if (data.length > HANDSHAKE_TRANSPORT.maxMessageBytes - this.size) {
            this.reset();
            return { status: "error", reason: "message exceeds byte limit" };
        }

        this.buffer.set(data, this.size);
        this.size += data.length;

        if (fragIndex === 0 && fragCount === 1) {
            const message = this.finish();
            return { status: "complete", message };
        }

        if (fragIndex !== 0) {
            this.nextFragIndex++;
            if (this.nextFragIndex === this.fragCount) {
                const message = this.finish();
                return { status: "complete", message };
            }
        }
        return { status: "need-more" };
    }

    /** Release a partial message whose age exceeds the timeout. */
    poll(nowMs: number = Date.now()): boolean {
        if (!this.active) return false;
        if (nowMs - this.startedAtMs > HANDSHAKE_TRANSPORT.timeoutMs) {
            this.reset();
            return true;
        }
        return false;
    }

    private finish(): ReassembledHandshake {
        const message = { type: this.messageType, data: this.buffer.slice(0, this.size) };
        // The firmware keeps completed bytes until the caller resets; here the
        // caller gets a copy, so release the working buffer immediately.
        this.reset();
        return message;
    }
}

/** Gap inserted between handshake fragments when the transport cannot ACK. */
export const HANDSHAKE_FRAGMENT_GAP_MS = 8;

/**
 * Write one handshake fragment and, when the host supports it, wait for the
 * ATT acknowledgement.
 *
 * A handshake message is spread over up to 32 writes and a gap drops the whole
 * reassembly (`handshake_reassembly.cpp`: a fragment past `nextFragIndex_`
 * resets the message). Plain write-without-response bursts therefore lose tail
 * fragments on a busy link —
 * measured as `Suite-2 fragment rejected type=3 frag=16/19` on the board and a
 * pairing that never completes on the desktop, where btleplug reports no MTU
 * and messages fragment into 104 B pieces.
 *
 * Hosts without `writeWithResponse` (or on a link where the peripheral declares
 * the characteristic without write-response support) get an inter-fragment
 * delay instead, which is enough to keep the controller queue from overflowing.
 */
export async function writeHandshakeFragment(
    transport: {
        write(uuid: string, data: Uint8Array): Promise<void>;
        writeWithResponse?(uuid: string, data: Uint8Array): Promise<void>;
    },
    characteristicUUID: string,
    bytes: Uint8Array,
    sleep: (ms: number) => Promise<void> = (ms) => new Promise((resolve) => setTimeout(resolve, ms))
): Promise<void> {
    if (transport.writeWithResponse) {
        await transport.writeWithResponse(characteristicUUID, bytes);
        return;
    }
    await transport.write(characteristicUUID, bytes);
    await sleep(HANDSHAKE_FRAGMENT_GAP_MS);
}
