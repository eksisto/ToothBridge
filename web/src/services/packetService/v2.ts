import { ml_kem768 } from "@noble/post-quantum/ml-kem.js";

import { CAPS, capsSuiteBit, hasCapability, supportsCryptoSuite, supportsHybridHandshake } from "./handshake";

// v2 hybrid key exchange (docs/PQC.md "旧套件（兼容窗口）").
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

// Pairing-label migration (docs/PQC.md "配对身份标签"). Firmware >= 0.14.0 registers
// a transmitter under SHA-256/128 instead of the old 48-bit label, so every
// pairing created before the upgrade is no longer recognized by the device.
export const PAIRING_LABEL_SCHEME = "sha256-128";
/** Written while a pairing is being attempted, before PONG confirms it. */
export const PAIRING_LABEL_PENDING = "pending";
/** A confirmed pairing made with firmware that predates the SHA-256 label. */
export const PAIRING_LABEL_LEGACY = "legacy";

export type PairingLabelState = "current" | "pending" | "legacy" | "unknown";

/**
 * The typed pairing code is not the SHA-256 commitment of the identity package
 * the device published.
 *
 * A dedicated type rather than a message match: the pairing overlay shows the
 * translated `ecdh.mismatch` guidance instead of the English Error text.
 */
export class PairingCodeMismatchError extends Error {
    constructor() {
        super("Pairing code does not match the device identity");
        this.name = "PairingCodeMismatchError";
    }
}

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

/**
 * What the caller originally asked for. `v3` means a stored ML-DSA identity
 * was used in AUTH, `v2` means a stored P-256 key, `v1` means no stored key.
 */
export type HandshakeIntent = "v3" | "v2" | "v1";

/**
 * The handshake the caller must run after CHALLENGE. A discriminated union
 * rather than a bare string: the dispatcher switches on `kind` and the reason
 * codes make the decision testable without parsing logs.
 */
export type HandshakeAction =
    | { kind: "v3"; reason: "caps" }
    | { kind: "v2"; reason: "caps" | "no-local-identity" }
    | { kind: "v1"; reason: "no-caps" | "no-local-identity" }
    | { kind: "downgrade"; reason: "stronger-seen"; seen: number; now: number }
    | { kind: "refuse"; reason: "identity-but-no-suite2" };

/**
 * Decide how to proceed after CHALLENGE.
 *
 * Intent and capability are separate inputs: a v2 client (old P-256 pairing)
 * that talks to a suite-2 board must upgrade if it owns an ML-DSA identity,
 * but must keep using the hybrid handshake if it does not. The old API folded
 * those cases into one "v3" answer that the v2 dispatcher never handled.
 *
 * A device that used to offer a stronger handshake is always refused, even if
 * the local client could not use that strength (downgrade detection wins over
 * the fallback).
 */
export function chooseHandshake(
    intent: HandshakeIntent,
    knownCaps: number | null | undefined,
    currentCaps: number | null | undefined,
    clientHasV3: boolean
): HandshakeAction {
    const current = currentCaps ?? 0;
    const known = knownCaps ?? 0;
    const currentV3 = hasCapability(current, CAPS.PQC_IDENTITY) &&
        hasCapability(current, capsSuiteBit(2));
    const knownV3 = hasCapability(known, CAPS.PQC_IDENTITY) ||
        hasCapability(known, capsSuiteBit(2));
    const currentHybrid = supportsHybridHandshake(current) &&
        supportsCryptoSuite(current, V2_PROTOCOL.suite);
    const knownHybrid = supportsHybridHandshake(known) ||
        supportsCryptoSuite(known, V2_PROTOCOL.suite);

    // Compare strengths, not individual bits: a device that still offers
    // suite 2 has not downgraded just because it dropped the weaker v2 bits.
    const knownStrength = knownV3 ? 2 : knownHybrid ? 1 : 0;
    const currentStrength = currentV3 ? 2 : currentHybrid ? 1 : 0;
    if (knownStrength > currentStrength) {
        return { kind: "downgrade", reason: "stronger-seen", seen: known, now: current };
    }

    switch (intent) {
        case "v3":
            if (currentV3 && clientHasV3) return { kind: "v3", reason: "caps" };
            if (clientHasV3) return { kind: "refuse", reason: "identity-but-no-suite2" };
            // Callers only set v3 intent after loading an identity. If that
            // invariant is broken, use the strongest handshake we can honour.
            return currentHybrid
                ? { kind: "v2", reason: "no-local-identity" }
                : { kind: "v1", reason: "no-local-identity" };
        case "v2":
            // A v2 client that did get an ML-DSA identity can still move up.
            if (currentV3 && clientHasV3) return { kind: "v3", reason: "caps" };
            if (currentHybrid) {
                // The B05-R1 case: suite-2 board, old P-256 pairing, no ML-DSA
                // identity. Stay on the hybrid handshake instead of falling to
                // v1 (the board drops everything in its kOffered state).
                return {
                    kind: "v2",
                    reason: currentV3 ? "no-local-identity" : "caps",
                };
            }
            return currentV3
                ? { kind: "v1", reason: "no-local-identity" }
                : { kind: "v1", reason: "no-caps" };
        case "v1":
            // No local key can drive v2/v3; let the board answer PEER_UNKNOWN
            // and turn that into the pairing prompt.
            return {
                kind: "v1",
                reason: currentV3 || currentHybrid ? "no-local-identity" : "no-caps",
            };
    }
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
