import { ml_dsa65 } from "@noble/post-quantum/ml-dsa.js";
import { ml_kem1024 } from "@noble/post-quantum/ml-kem.js";

import { CAPS, capsSuiteBit, HANDSHAKE_TRANSPORT, hasCapability, maxHandshakeFragmentBytes } from "./handshake";

// Suite 2: pure-PQC identity and key exchange (docs/PQC.md "Suite 2").
//
// Layouts must match firmware/components/ble/{v3_transcript,identity_package}.cpp
// and tools/ble_probe.py byte for byte. See docs/PROTOCOL.md, "Suite 2".
export const V3_PROTOCOL = {
    /** ML-DSA-65 signature over the board/client handshake transcript. */
    boardSigLabel: "toothpaste-v3 board",
    clientSigLabel: "toothpaste-v3 client",
    transcriptLabel: "toothpaste-v3 transcript",
    aeadInfo: "toothpaste-v3 aead",
    suite: 2,
    identityMagic: "TPQ1",
    identityVersion: 1,
    sigAlgMldsa65: 1,
    kemAlgMlkem1024: 2,
    identityHeaderBytes: 12,
    identityMaxBytes: 2048,
    publicKeyBytes: 1952,
    signatureBytes: 3309,
    kemPublicKeyBytes: 1568,
    kemCiphertextBytes: 1568,
    sharedSecretBytes: 32,
    saltBytes: 32,
    transcriptHashBytes: 32,
} as const;

// HandshakePacket.type values for suite 2. Suite 1 reuses KEM_PUB/KEM_CT.
export const V3_HANDSHAKE_TYPE = {
    KEM_PUB: 1,
    KEM_CT: 2,
    CLIENT_IDENTITY: 3,
    BOARD_SIG: 4,
    CLIENT_SIG: 5,
} as const;

// Read-only identity chunks, 160 B each (firmware ble.h). 160 B keeps one
// read response inside the common minimum ATT MTUs (185/256) and leaves room
// for the response header; it is unrelated to the handshake fragment size.
export const IDENTITY_CHUNK_UUIDS = [
    "19b10003-e8f2-537e-4f6c-d104768a1214",
    "19b10004-e8f2-537e-4f6c-d104768a1214",
    "19b10005-e8f2-537e-4f6c-d104768a1214",
    "19b10006-e8f2-537e-4f6c-d104768a1214",
    "19b10007-e8f2-537e-4f6c-d104768a1214",
    "19b10008-e8f2-537e-4f6c-d104768a1214",
    "19b10009-e8f2-537e-4f6c-d104768a1214",
    "19b1000a-e8f2-537e-4f6c-d104768a1214",
    "19b1000b-e8f2-537e-4f6c-d104768a1214",
    "19b1000c-e8f2-537e-4f6c-d104768a1214",
    "19b1000d-e8f2-537e-4f6c-d104768a1214",
    "19b1000e-e8f2-537e-4f6c-d104768a1214",
    "19b1000f-e8f2-537e-4f6c-d104768a1214",
] as const;

// Suite 2 signs with a 3309 B ML-DSA-65 signature and the transport accepts at
// most 32 fragments, so anything below 104 B per fragment cannot finish the
// handshake even on a perfect link.
export const V3_MIN_FRAGMENT_BYTES = Math.ceil(V3_PROTOCOL.signatureBytes / 32);

/** Fragment size used when the host refuses to report its ATT MTU. */
export const V3_CONSERVATIVE_FRAGMENT_BYTES = V3_MIN_FRAGMENT_BYTES;

/**
 * Payload bytes per suite-2 fragment for a known ATT MTU, or the conservative
 * 104 B when the browser hides it. Returns the firmware's mtu - 96 value
 * (capped at 420) otherwise; values below 104 cannot carry a suite-2 handshake
 * and 0 means no fragment fits at all.
 */
export function v3HandshakeFragmentBytes(mtu: number | null | undefined): number {
    if (mtu == null) return V3_CONSERVATIVE_FRAGMENT_BYTES;
    return maxHandshakeFragmentBytes(mtu);
}

/** Protocol cap for one handshake fragment's data field. */
export const V3_MAX_ANNOUNCED_FRAGMENT_BYTES = HANDSHAKE_TRANSPORT.maxFragmentBytes;

export type V3FragmentSizeSource = "announced" | "mtu" | "fallback";

export interface V3FragmentSizeChoice {
    bytes: number;
    source: V3FragmentSizeSource;
}

/**
 * Pick the transmitter -> board fragment size from the board's CHALLENGE
 * announcement, the host MTU, or the conservative 104 B fallback.
 * Announced values are clamped to 104..430: below 104 cannot carry a suite-2
 * handshake and 430 is the protocol's per-fragment cap.
 */
export function chooseV3HandshakeFragmentBytes(
    announced: number | null | undefined,
    mtu: number | null | undefined
): V3FragmentSizeChoice {
    if (announced != null && Number.isFinite(announced) && announced > 0) {
        return {
            bytes: Math.min(
                V3_MAX_ANNOUNCED_FRAGMENT_BYTES,
                Math.max(V3_MIN_FRAGMENT_BYTES, Math.floor(announced))
            ),
            source: "announced",
        };
    }
    if (mtu != null && Number.isFinite(mtu) && mtu > 0) {
        return { bytes: v3HandshakeFragmentBytes(mtu), source: "mtu" };
    }
    return { bytes: V3_CONSERVATIVE_FRAGMENT_BYTES, source: "fallback" };
}

/** How often the first identity chunk read is retried before giving up. */
export const IDENTITY_READ_ATTEMPTS = 3;
const IDENTITY_READ_RETRY_DELAY_MS = 300;

/**
 * A missing characteristic means pre-suite-2 firmware, not a failed read.
 * WebTransport throws NotFoundError; TauriTransport forwards the Rust
 * backend's "characteristic not found: <uuid>" string.
 */
export function isMissingIdentityCharacteristic(error: unknown): boolean {
    if (typeof DOMException !== "undefined" && error instanceof DOMException) {
        return error.name === "NotFoundError";
    }
    const message = error instanceof Error ? error.message : String(error);
    return /characteristic not found/i.test(message);
}

function describeError(error: unknown): string {
    return error instanceof Error ? error.message : String(error);
}

/**
 * Read the first identity chunk with retries.
 *
 * Returning null is reserved for "this device has no identity chunks" (old
 * firmware). A transient read failure is retried and then thrown: callers must
 * not treat it as an old device, because that would clear a confirmed suite-2
 * identity and fall back to a pairing the firmware no longer accepts.
 */
export async function readFirstIdentityChunk(
    read: (uuid: string) => Promise<Uint8Array>,
    sleep: (ms: number) => Promise<void> = (ms) => new Promise((resolve) => setTimeout(resolve, ms))
): Promise<Uint8Array | null> {
    let lastError: unknown = null;
    for (let attempt = 0; attempt < IDENTITY_READ_ATTEMPTS; attempt++) {
        try {
            return await read(IDENTITY_CHUNK_UUIDS[0]);
        } catch (error) {
            lastError = error;
            if (isMissingIdentityCharacteristic(error)) return null;
            if (attempt + 1 < IDENTITY_READ_ATTEMPTS) {
                await sleep(IDENTITY_READ_RETRY_DELAY_MS);
            }
        }
    }
    throw new Error(
        `Device identity read failed after ${IDENTITY_READ_ATTEMPTS} attempts: ${describeError(lastError)}`
    );
}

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

export function bytesToBase64(bytes: Uint8Array): string {
    let binary = "";
    for (const byte of bytes) binary += String.fromCharCode(byte);
    return btoa(binary);
}

export function base64ToBytes(value: string): Uint8Array {
    const binary = atob(value);
    const out = new Uint8Array(binary.length);
    for (let i = 0; i < binary.length; i++) out[i] = binary.charCodeAt(i);
    return out;
}

// ---------------------------------------------------------- identity package

export interface IdentityPackage {
    publicKey: Uint8Array;
    /** Raw package bytes (header included), as transmitted/read from GATT. */
    bytes: Uint8Array;
}

export function encodeIdentityPackage(publicKey: Uint8Array): Uint8Array {
    if (publicKey.length !== V3_PROTOCOL.publicKeyBytes) {
        throw new Error(`ML-DSA public key must be ${V3_PROTOCOL.publicKeyBytes} B, got ${publicKey.length}`);
    }
    const out = new Uint8Array(V3_PROTOCOL.identityHeaderBytes + publicKey.length);
    out.set(encoder.encode(V3_PROTOCOL.identityMagic), 0);
    out[4] = V3_PROTOCOL.identityVersion;
    out[5] = V3_PROTOCOL.sigAlgMldsa65;
    out[6] = V3_PROTOCOL.kemAlgMlkem1024;
    out[7] = 0;
    out.set(u16le(publicKey.length), 8);
    out[10] = 0;
    out[11] = 0;
    out.set(publicKey, V3_PROTOCOL.identityHeaderBytes);
    return out;
}

export function parseIdentityPackage(bytes: Uint8Array): IdentityPackage {
    if (bytes.length < V3_PROTOCOL.identityHeaderBytes) {
        throw new Error("Identity package too short");
    }
    const magic = new TextDecoder().decode(bytes.slice(0, 4));
    if (magic !== V3_PROTOCOL.identityMagic) throw new Error("Identity package magic mismatch");
    if (bytes[4] !== V3_PROTOCOL.identityVersion) throw new Error("Unsupported identity package version");
    if (bytes[5] !== V3_PROTOCOL.sigAlgMldsa65) throw new Error("Unsupported signature algorithm");
    if (bytes[6] !== V3_PROTOCOL.kemAlgMlkem1024) throw new Error("Unsupported KEM algorithm");
    const pkLen = bytes[8] | (bytes[9] << 8);
    if (pkLen !== V3_PROTOCOL.publicKeyBytes) throw new Error(`Unexpected public key length ${pkLen}`);
    if (bytes.length !== V3_PROTOCOL.identityHeaderBytes + pkLen) {
        throw new Error("Identity package length does not match its header");
    }
    return {
        publicKey: bytes.slice(V3_PROTOCOL.identityHeaderBytes),
        bytes,
    };
}

/** Pairing label: SHA-256(package) truncated to 128 bits, lowercase hex. */
export async function identityLabel(packageBytes: Uint8Array): Promise<string> {
    const digest = await sha256(packageBytes);
    return Array.from(digest.slice(0, 16), (b) => b.toString(16).padStart(2, "0")).join("");
}

/** HID commitment: base64(SHA-256(package)), 44 characters. */
export async function identityCommitment(packageBytes: Uint8Array): Promise<string> {
    return bytesToBase64(await sha256(packageBytes));
}

// --------------------------------------------------- transcript/sign payloads

function signaturePrefix(label: string, salt: Uint8Array, idT: Uint8Array, idB: Uint8Array): Uint8Array {
    if (salt.length !== V3_PROTOCOL.saltBytes) throw new Error(`Salt must be ${V3_PROTOCOL.saltBytes} B`);
    return concat([
        encoder.encode(label),
        salt,
        u16le(idT.length),
        idT,
        u16le(idB.length),
        idB,
    ]);
}

export function encodeBoardSigData(
    salt: Uint8Array,
    clientIdentity: Uint8Array,
    boardIdentity: Uint8Array,
    kemPub: Uint8Array
): Uint8Array {
    return concat([
        signaturePrefix(V3_PROTOCOL.boardSigLabel, salt, clientIdentity, boardIdentity),
        u32le(kemPub.length),
        kemPub,
    ]);
}

export function encodeClientSigData(
    salt: Uint8Array,
    clientIdentity: Uint8Array,
    boardIdentity: Uint8Array,
    kemPub: Uint8Array,
    kemCt: Uint8Array
): Uint8Array {
    return concat([
        signaturePrefix(V3_PROTOCOL.clientSigLabel, salt, clientIdentity, boardIdentity),
        u32le(kemPub.length),
        kemPub,
        u32le(kemCt.length),
        kemCt,
    ]);
}

export function encodeTranscript(
    salt: Uint8Array,
    clientIdentity: Uint8Array,
    boardIdentity: Uint8Array,
    kemPub: Uint8Array,
    kemCt: Uint8Array
): Uint8Array {
    return concat([
        signaturePrefix(V3_PROTOCOL.transcriptLabel, salt, clientIdentity, boardIdentity),
        u32le(kemPub.length),
        kemPub,
        u32le(kemCt.length),
        kemCt,
    ]);
}

export async function transcriptHash(
    salt: Uint8Array,
    clientIdentity: Uint8Array,
    boardIdentity: Uint8Array,
    kemPub: Uint8Array,
    kemCt: Uint8Array
): Promise<Uint8Array> {
    return sha256(encodeTranscript(salt, clientIdentity, boardIdentity, kemPub, kemCt));
}

/** K_sess = HKDF(salt = salt0 || transcript_hash, ikm = ss_kem, "toothpaste-v3 aead"). */
export async function deriveSessionKey(
    ssKem: Uint8Array,
    salt: Uint8Array,
    transcriptHashBytes: Uint8Array
): Promise<Uint8Array> {
    if (ssKem.length !== V3_PROTOCOL.sharedSecretBytes) throw new Error("KEM secret length");
    if (transcriptHashBytes.length !== V3_PROTOCOL.transcriptHashBytes) throw new Error("Transcript hash length");
    return hkdfSha256(ssKem, concat([salt, transcriptHashBytes]), V3_PROTOCOL.aeadInfo);
}

// ------------------------------------------------------------- crypto ops

export interface IdentityKeys {
    seed: Uint8Array;
    secretKey: Uint8Array;
    publicKey: Uint8Array;
    packageBytes: Uint8Array;
}

/** Deterministic ML-DSA-65 keygen from a stored 32-byte seed. */
export function generateIdentity(seed: Uint8Array): IdentityKeys {
    if (seed.length !== 32) throw new Error(`Identity seed must be 32 B, got ${seed.length}`);
    const { publicKey, secretKey } = ml_dsa65.keygen(seed);
    return { seed, secretKey, publicKey, packageBytes: encodeIdentityPackage(publicKey) };
}

export function signBoardData(data: Uint8Array, secretKey: Uint8Array): Uint8Array {
    return ml_dsa65.sign(data, secretKey);
}

export function signClientData(data: Uint8Array, secretKey: Uint8Array): Uint8Array {
    return ml_dsa65.sign(data, secretKey);
}

export function verifySignature(signature: Uint8Array, data: Uint8Array, publicKey: Uint8Array): boolean {
    if (signature.length !== V3_PROTOCOL.signatureBytes) return false;
    try {
        return ml_dsa65.verify(signature, data, publicKey);
    } catch {
        return false;
    }
}

/**
 * The board's identity package read on this connection differs from the one
 * pinned at pairing time.
 *
 * A cleared board NVS produces a new identity, so BOARD_SIG can no longer be
 * checked against the pinned key. That is a re-pair, not an attack on the
 * KEM_PUB, and must not be reported as a signature failure.
 */
export class BoardIdentityChangedError extends Error {
    constructor() {
        super("Board identity changed since pairing");
        this.name = "BoardIdentityChangedError";
    }
}

function bytesEqual(a: Uint8Array, b: Uint8Array): boolean {
    if (a.length !== b.length) return false;
    let diff = 0;
    for (let i = 0; i < a.length; i++) {
        diff |= a[i] ^ b[i];
    }
    return diff === 0;
}

/**
 * Check BOARD_SIG against the identity package the board published on this
 * connection, after confirming it is still the package pinned at pairing.
 *
 * A differing package throws BoardIdentityChangedError before any signature
 * check, so a rotated identity has its own outcome instead of surfacing as
 * "identity substitution or corrupted KEM_PUB".
 */
export function verifyBoardSignature(
    pinnedPackage: Uint8Array,
    currentPackage: Uint8Array,
    boardSig: Uint8Array,
    salt: Uint8Array,
    clientPackage: Uint8Array,
    kemPub: Uint8Array
): void {
    if (!bytesEqual(pinnedPackage, currentPackage)) {
        throw new BoardIdentityChangedError();
    }
    const boardIdentity = parseIdentityPackage(currentPackage);
    const data = encodeBoardSigData(salt, clientPackage, currentPackage, kemPub);
    if (!verifySignature(boardSig, data, boardIdentity.publicKey)) {
        throw new Error("BOARD_SIG verification failed: corrupted KEM_PUB or invalid signature");
    }
}

export interface KemEncapsulation1024 {
    cipherText: Uint8Array;
    sharedSecret: Uint8Array;
}

export function encapsulate1024(kemPub: Uint8Array): KemEncapsulation1024 {
    if (kemPub.length !== V3_PROTOCOL.kemPublicKeyBytes) {
        throw new Error(`ML-KEM-1024 public key must be ${V3_PROTOCOL.kemPublicKeyBytes} B, got ${kemPub.length}`);
    }
    const { cipherText, sharedSecret } = ml_kem1024.encapsulate(kemPub);
    if (cipherText.length !== V3_PROTOCOL.kemCiphertextBytes ||
        sharedSecret.length !== V3_PROTOCOL.sharedSecretBytes) {
        throw new Error("ML-KEM-1024 encapsulation returned unexpected lengths");
    }
    return { cipherText, sharedSecret };
}

/** Test-only: decapsulation lives on the board. */
export function decapsulate1024(cipherText: Uint8Array, secretKey: Uint8Array): Uint8Array {
    return ml_kem1024.decapsulate(cipherText, secretKey);
}

// --------------------------------------------------------------- capabilities

export function supportsPqcIdentity(caps: number | null | undefined): boolean {
    return hasCapability(caps, CAPS.PQC_IDENTITY) &&
        hasCapability(caps, capsSuiteBit(V3_PROTOCOL.suite));
}
