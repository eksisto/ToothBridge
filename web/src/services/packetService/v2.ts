import { ml_kem768 } from "@noble/post-quantum/ml-kem.js";

import { CAPS, capsSuiteBit, hasCapability, supportsCryptoSuite, supportsHybridHandshake } from "./handshake";

// v2 hybrid key exchange (PQC_PLAN.md batch 2).
//
// Combiner and transcript layout must match the firmware byte for byte:
// firmware/components/ble/ble_v2.cpp and docs/PROTOCOL.md.
export const V2_PROTOCOL = {
    /** HKDF info for the handshake key K0 (static ECDH only). */
    kexInfo: "toothpaste-v2-kex",
    /** HKDF info for the session key. */
    aeadInfo: "toothpaste-v2 aead",
    /** Domain separator for the transcript hash. */
    transcriptLabel: "toothpaste-v2 transcript",
    /** DataPacket.cryptoSuite for the post-handshake session. */
    suite: 1,
    publicKeyBytes: 1184,
    ciphertextBytes: 1088,
    sharedSecretBytes: 32,
    transcriptHashBytes: 32,
} as const;

const encoder = new TextEncoder();

function u16le(value: number): Uint8Array {
    if (value < 0 || value > 0xffff) throw new Error(`u16 out of range: ${value}`);
    return new Uint8Array([value & 0xff, (value >>> 8) & 0xff]);
}

function u32le(value: number): Uint8Array {
    if (value < 0 || value > 0xffffffff) throw new Error(`u32 out of range: ${value}`);
    return new Uint8Array([
        value & 0xff,
        (value >>> 8) & 0xff,
        (value >>> 16) & 0xff,
        (value >>> 24) & 0xff,
    ]);
}

function concat(parts: Uint8Array[]): Uint8Array {
    const total = parts.reduce((sum, part) => sum + part.length, 0);
    const out = new Uint8Array(total);
    let offset = 0;
    for (const part of parts) {
        out.set(part, offset);
        offset += part.length;
    }
    return out;
}

/**
 * transcript = label || u16le(len(authPub)) || authPub || salt0 ||
 *              u32le(len(kemPub)) || kemPub ||
 *              u32le(len(kemCt)) || kemCt
 *
 * authPub is the raw 65-byte uncompressed P-256 key the transmitter sent in
 * AUTH; salt0 is the CHALLENGE salt.
 */
export function encodeTranscript(
    authPub: Uint8Array,
    salt: Uint8Array,
    kemPub: Uint8Array,
    kemCt: Uint8Array
): Uint8Array {
    return concat([
        encoder.encode(V2_PROTOCOL.transcriptLabel),
        u16le(authPub.length),
        authPub,
        salt,
        u32le(kemPub.length),
        kemPub,
        u32le(kemCt.length),
        kemCt,
    ]);
}

export async function sha256(data: Uint8Array): Promise<Uint8Array> {
    return new Uint8Array(await crypto.subtle.digest("SHA-256", new Uint8Array(data)));
}

/** HKDF-SHA256, 32-byte output. */
export async function hkdfSha256(ikm: Uint8Array, salt: Uint8Array, info: string): Promise<Uint8Array> {
    const key = await crypto.subtle.importKey("raw", new Uint8Array(ikm), "HKDF", false, ["deriveBits"]);
    const bits = await crypto.subtle.deriveBits(
        { name: "HKDF", hash: "SHA-256", salt: new Uint8Array(salt), info: encoder.encode(info) },
        key,
        256
    );
    return new Uint8Array(bits);
}

/** K0 = HKDF(salt0, ss_static, "toothpaste-v2-kex"). */
export function deriveHandshakeKey(ssStatic: Uint8Array, salt: Uint8Array): Promise<Uint8Array> {
    return hkdfSha256(ssStatic, salt, V2_PROTOCOL.kexInfo);
}

/** K_sess = HKDF(salt0 || transcript_hash, ss_static || ss_kem, "toothpaste-v2 aead"). */
export async function deriveSessionKey(
    ssStatic: Uint8Array,
    ssKem: Uint8Array,
    salt: Uint8Array,
    transcriptHash: Uint8Array
): Promise<Uint8Array> {
    const ikm = concat([ssStatic, ssKem]);
    const hkdfSalt = concat([salt, transcriptHash]);
    return hkdfSha256(ikm, hkdfSalt, V2_PROTOCOL.aeadInfo);
}

export interface KemEncapsulation {
    cipherText: Uint8Array;
    sharedSecret: Uint8Array;
}

/** Encapsulate against the board's ephemeral ML-KEM-768 public key. */
export function encapsulate(kemPub: Uint8Array): KemEncapsulation {
    if (kemPub.length !== V2_PROTOCOL.publicKeyBytes) {
        throw new Error(`ML-KEM public key must be ${V2_PROTOCOL.publicKeyBytes} B, got ${kemPub.length}`);
    }
    const { cipherText, sharedSecret } = ml_kem768.encapsulate(kemPub);
    if (cipherText.length !== V2_PROTOCOL.ciphertextBytes || sharedSecret.length !== V2_PROTOCOL.sharedSecretBytes) {
        throw new Error("ML-KEM encapsulation returned unexpected lengths");
    }
    return { cipherText, sharedSecret };
}

/** Decapsulation is only used by tests; the browser never owns a KEM secret. */
export function decapsulate(cipherText: Uint8Array, secretKey: Uint8Array): Uint8Array {
    return ml_kem768.decapsulate(cipherText, secretKey);
}

// Pairing-label migration (PQC_PLAN.md batch 3). Firmware >= 0.14.0 registers
// a transmitter under SHA-256/128 instead of the old 48-bit label, so every
// pairing created before the upgrade is no longer recognized by the device.
export const PAIRING_LABEL_SCHEME = "sha256-128";
/** Written while a pairing is being attempted, before PONG confirms it. */
export const PAIRING_LABEL_PENDING = "pending";
/** A confirmed pairing made with firmware that predates the SHA-256 label. */
export const PAIRING_LABEL_LEGACY = "legacy";

export type PairingLabelState = "current" | "pending" | "legacy" | "unknown";

/**
 * Compare the label scheme recorded locally with the device capability.
 *
 * - current: local pairing already uses the SHA-256 label scheme.
 * - pending: a pairing attempt was started but never confirmed; this is not
 *            the post-upgrade "old pairing" case, so do not claim it is.
 * - legacy:  device uses SHA-256 labels, local pairing predates them; the
 *            device will answer PEER_UNKNOWN and the user must re-pair.
 * - unknown: device does not advertise the new scheme (old firmware), so a
 *            local pairing can still be valid.
 */
export function classifyPairingLabel(
    localScheme: string | null | undefined,
    caps: number | null | undefined
): PairingLabelState {
    if (!hasCapability(caps, CAPS.PAIRING_LABEL_SHA256)) return "unknown";
    if (localScheme === PAIRING_LABEL_SCHEME) return "current";
    if (localScheme === PAIRING_LABEL_PENDING) return "pending";
    return "legacy";
}

export type HandshakeChoice = "v3" | "v2" | "v1" | "downgrade";

/**
 * Decide how to proceed after CHALLENGE.
 *
 * - v3: the device advertises the suite-2 pure-PQC identity handshake.
 * - v2: the device advertises the hybrid handshake and suite 1.
 * - downgrade: the device previously advertised v3 or v2 but no longer does;
 *   refuse instead of falling back.
 * - v1: never seen a stronger handshake from this device; old firmware is
 *   still allowed.
 */
export function chooseHandshake(knownCaps: number | null | undefined, currentCaps: number | null | undefined): HandshakeChoice {
    const current = currentCaps ?? 0;
    const known = knownCaps ?? 0;
    const currentV3 = hasCapability(current, CAPS.PQC_IDENTITY) &&
        hasCapability(current, capsSuiteBit(2));
    const knownV3 = hasCapability(known, CAPS.PQC_IDENTITY) ||
        hasCapability(known, capsSuiteBit(2));
    if (currentV3) return "v3";
    if (supportsHybridHandshake(current) && supportsCryptoSuite(current, V2_PROTOCOL.suite)) {
        // A device that used to offer suite 2 must not be allowed to settle
        // for the weaker hybrid handshake.
        return knownV3 ? "downgrade" : "v2";
    }
    if (knownV3 || hasCapability(known, CAPS.HANDSHAKE_V2) || supportsCryptoSuite(known, V2_PROTOCOL.suite)) {
        return "downgrade";
    }
    return "v1";
}

// Capability pinning per device MAC. Caps are public; plain localStorage is
// enough (encrypted storage would require an unlocked session).
const CAPS_KEY_PREFIX = "toothpaste.caps.";

export function loadKnownCaps(macAddress: string): number {
    try {
        const raw = globalThis.localStorage?.getItem(CAPS_KEY_PREFIX + macAddress);
        return raw ? Number(raw) >>> 0 : 0;
    } catch {
        return 0;
    }
}

export function clearKnownCaps(macAddress: string): void {
    try {
        globalThis.localStorage?.removeItem(CAPS_KEY_PREFIX + macAddress);
    } catch {
        // ignore
    }
}

export function saveKnownCaps(macAddress: string, caps: number): void {
    try {
        globalThis.localStorage?.setItem(CAPS_KEY_PREFIX + macAddress, String(caps >>> 0));
    } catch {
        // Storage may be unavailable (private mode); pinning is best-effort.
    }
}

/** Suite capability bit for suite 1, re-exported for callers building UI text. */
export const V2_SUITE_CAP = capsSuiteBit(V2_PROTOCOL.suite);
