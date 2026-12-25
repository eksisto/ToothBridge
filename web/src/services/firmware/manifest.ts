// Firmware manifest parsing, signature verification and binary checks
// (docs/PQC.md "发布资产签名").
//
// The bytes covered by ML-DSA-65 are the manifest's canonical form: JSON with
// sorted keys and no whitespace. tools/sign_firmware.py produces exactly these
// bytes, so the publisher never ships a "signed copy" that differs from what
// the browser reads. Never re-serialize a parsed manifest for verification.
//
// Two rules keep the two implementations byte-identical, both enforced by
// validateManifest rather than assumed:
//
//   - every string is printable ASCII (see asciiJson below);
//   - the manifest has no unknown fields, so the validated object and the
//     signed document always have the same shape.
//
// This module is deliberately free of react/noble imports at the top level
// (the signature check loads @noble/post-quantum lazily) so the build-time
// script in web/scripts/ can import it under plain Node.

import pinnedKey from "./firmwarePublicKey.json" with { type: "json" };

export const FIRMWARE_MANIFEST_VERSION = 1;
export const FIRMWARE_SIGNATURE_ALGORITHM = "ML-DSA-65";
export const FIRMWARE_ASSET_PREFIX = "ToothBridgeFirmware_";
export const MANIFEST_FILE = "manifest.json";
export const SIGNATURE_FILE = "manifest.json.sig";

/**
 * Full firmware tag: `fw-v<major>.<minor>.<patch>` plus optional pre-release
 * and/or build metadata (`-rc1`, `+build.7`, `-rc1+build.7`).
 *
 * Enforced on both sides because the tag ends up in a URL path: the release
 * workflow passes `$GITHUB_REF_NAME` straight to tools/sign_firmware.py, and
 * fetch-firmware.mjs copies it into public/firmware/<tag>/. A tag with `/`, `..`
 * or whitespace would either escape that directory or be rejected by a client
 * that already has an older manifest — tools/sign_firmware.py carries the same
 * pattern, and tools/test_firmware_manifest.sh fails if the two drift apart.
 */
export const FIRMWARE_TAG_PATTERN = /^fw-v\d+\.\d+\.\d+(?:[-.][0-9A-Za-z.-]+)?(?:\+[0-9A-Za-z.-]+)?$/;

export interface FirmwareBoard {
    /** Stable id, equal to the asset name suffix: "4MB_MBEDTLS_LED48". */
    board: string;
    /** Asset file name, as published. */
    file: string;
    /** Human-readable label for the board picker. */
    label: string;
    /** Flash size string accepted by esptool, e.g. "4MB". */
    flashSize: string;
    /** Exact byte length of the binary. */
    size: number;
    /** Lowercase hex SHA-256 of the binary. */
    sha256: string;
}

export interface FirmwareManifest {
    version: number;
    tag: string;
    boards: FirmwareBoard[];
}

export interface FirmwarePublicKey {
    algorithm: string;
    publicKey: string; // base64, ML-DSA-65: 1952 B
    sha256: string;    // lowercase hex of the raw public key
}

export const PINNED_FIRMWARE_KEY = pinnedKey as FirmwarePublicKey;

// Sizes fixed by FIPS 204, kept next to the algorithm name so adding ML-DSA-87
// later is one table entry rather than three scattered literals.
const SIGNATURE_BYTES: Record<string, number> = { "ML-DSA-65": 3309 };
const PUBLIC_KEY_BYTES: Record<string, number> = { "ML-DSA-65": 1952 };

const encoder = new TextEncoder();

// ------------------------------------------------------------- base64/hex

export function bytesToHex(bytes: Uint8Array): string {
    return Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join("");
}

export function base64ToBytes(value: string): Uint8Array {
    const binary = atob(value.trim());
    const out = new Uint8Array(binary.length);
    for (let i = 0; i < binary.length; i++) out[i] = binary.charCodeAt(i);
    return out;
}

export async function sha256Hex(data: Uint8Array): Promise<string> {
    // The copy narrows Uint8Array<ArrayBufferLike> to the BufferSource the
    // WebCrypto typings require.
    return bytesToHex(new Uint8Array(await crypto.subtle.digest("SHA-256", new Uint8Array(data))));
}

// ------------------------------------------------------------- canonical form

/**
 * The Python signer canonicalizes with json.dumps(..., ensure_ascii=True), which
 * escapes every non-ASCII character, while JSON.stringify emits raw UTF-8. The
 * two would disagree on any non-ASCII string, so such a string is rejected here
 * instead of producing a signature no client can verify.
 */
const PRINTABLE_ASCII = /^[\x20-\x7e]*$/;

function asciiJson(value: string): string {
    if (!PRINTABLE_ASCII.test(value)) {
        throw new Error("Manifest strings must be printable ASCII");
    }
    return JSON.stringify(value);
}

/** JSON with sorted keys and no whitespace: what the signature covers. */
export function canonicalJson(value: unknown): string {
    if (value === null || typeof value === "number" || typeof value === "boolean") {
        return JSON.stringify(value);
    }
    if (typeof value === "string") return asciiJson(value);
    if (Array.isArray(value)) {
        return `[${value.map((item) => canonicalJson(item)).join(",")}]`;
    }
    if (typeof value === "object") {
        const entries = Object.entries(value as Record<string, unknown>)
            .filter(([, item]) => item !== undefined)
            .sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
        return `{${entries.map(([key, item]) => `${asciiJson(key)}:${canonicalJson(item)}`).join(",")}}`;
    }
    throw new Error(`Cannot canonicalize ${typeof value}`);
}

export function canonicalManifestBytes(manifest: FirmwareManifest): Uint8Array {
    return encoder.encode(canonicalJson(manifest));
}

// ------------------------------------------------------------- verification

export async function verifyManifestSignature(
    manifest: FirmwareManifest,
    signatureBase64: string,
    publicKey: FirmwarePublicKey = PINNED_FIRMWARE_KEY
): Promise<void> {
    if (publicKey.algorithm !== FIRMWARE_SIGNATURE_ALGORITHM) {
        throw new Error(`Unsupported signature algorithm ${publicKey.algorithm}`);
    }
    const keyBytes = base64ToBytes(publicKey.publicKey);
    if (keyBytes.length !== PUBLIC_KEY_BYTES[publicKey.algorithm]) {
        throw new Error(`${publicKey.algorithm} public key must be ${PUBLIC_KEY_BYTES[publicKey.algorithm]} B, got ${keyBytes.length}`);
    }
    if (await sha256Hex(keyBytes) !== publicKey.sha256) {
        throw new Error("Firmware public key does not match its pinned fingerprint");
    }
    const signature = base64ToBytes(signatureBase64);
    const signatureBytes = SIGNATURE_BYTES[publicKey.algorithm];
    if (signature.length !== signatureBytes) {
        throw new Error(`${publicKey.algorithm} signature must be ${signatureBytes} B, got ${signature.length}`);
    }
    const { ml_dsa65 } = await import("@noble/post-quantum/ml-dsa.js");
    if (!ml_dsa65.verify(signature, canonicalManifestBytes(manifest), keyBytes)) {
        throw new Error("Firmware manifest signature does not verify");
    }
}

/**
 * The full 64-character SHA-256 of the pinned key, byte-identical to the value
 * printed by the release tooling and in release notes, so a person comparing
 * the two does not have to reconstruct a truncated form.
 */
export function formatPublicKeyFingerprint(publicKey: FirmwarePublicKey = PINNED_FIRMWARE_KEY): string {
    return publicKey.sha256;
}

// ------------------------------------------------------------- manifest shape

export function parseManifest(text: string): FirmwareManifest {
    let raw: unknown;
    try {
        raw = JSON.parse(text);
    } catch {
        throw new Error("Firmware manifest is not valid JSON");
    }
    return validateManifest(raw);
}

const MANIFEST_FIELDS = ["version", "tag", "boards"] as const;
/** Written by web/scripts/fetch-firmware.mjs next to the signed fields. */
const SERVED_ONLY_FIELDS = ["signature"] as const;
const BOARD_FIELDS = ["board", "file", "label", "flashSize", "size", "sha256"] as const;

export function validateManifest(raw: unknown): FirmwareManifest {
    if (typeof raw !== "object" || raw === null || Array.isArray(raw)) {
        throw new Error("Firmware manifest is not an object");
    }
    const doc = raw as Record<string, unknown>;
    requireOnlyFields(doc, "Firmware manifest", [...MANIFEST_FIELDS, ...SERVED_ONLY_FIELDS]);
    if (doc.version !== FIRMWARE_MANIFEST_VERSION) {
        throw new Error(`Unsupported manifest version ${String(doc.version)}`);
    }
    if (typeof doc.tag !== "string" || !FIRMWARE_TAG_PATTERN.test(doc.tag)) {
        throw new Error("Firmware manifest has an invalid tag");
    }
    if (!Array.isArray(doc.boards) || doc.boards.length === 0) {
        throw new Error("Firmware manifest lists no boards");
    }
    const boards = doc.boards.map((entry, index) => validateBoard(entry, index));
    const seen = new Set<string>();
    for (const board of boards) {
        if (seen.has(board.file)) throw new Error(`Duplicate board file ${board.file}`);
        seen.add(board.file);
    }
    return { version: FIRMWARE_MANIFEST_VERSION, tag: doc.tag, boards };
}

function validateBoard(raw: unknown, index: number): FirmwareBoard {
    const where = `board #${index}`;
    if (typeof raw !== "object" || raw === null || Array.isArray(raw)) {
        throw new Error(`${where} is not an object`);
    }
    const doc = raw as Record<string, unknown>;
    requireOnlyFields(doc, where, BOARD_FIELDS);
    const file = requireString(doc.file, `${where} file`);
    if (!file.startsWith(FIRMWARE_ASSET_PREFIX) || !file.endsWith(".bin")) {
        throw new Error(`${where}: file name must be ${FIRMWARE_ASSET_PREFIX}*.bin`);
    }
    if (file.includes("/") || file.includes("\\") || file.includes("..")) {
        throw new Error(`${where}: file name must not contain a path`);
    }
    const sha256 = requireString(doc.sha256, `${where} sha256`).toLowerCase();
    if (!/^[0-9a-f]{64}$/.test(sha256)) throw new Error(`${where}: sha256 must be 64 hex characters`);
    const size = doc.size;
    if (typeof size !== "number" || !Number.isSafeInteger(size) || size <= 0) {
        throw new Error(`${where}: size must be a positive integer`);
    }
    const flashSize = requireString(doc.flashSize, `${where} flashSize`);
    if (!/^\d+MB$/.test(flashSize)) throw new Error(`${where}: flashSize must look like "4MB"`);
    return {
        board: requireString(doc.board, `${where} board`),
        file,
        label: requireString(doc.label, `${where} label`),
        flashSize,
        size,
        sha256,
    };
}

function requireString(value: unknown, what: string): string {
    if (typeof value !== "string" || value.length === 0) throw new Error(`${what} must be a non-empty string`);
    if (!PRINTABLE_ASCII.test(value)) throw new Error(`${what} must be printable ASCII`);
    return value;
}

/**
 * An unknown field would be dropped from the canonical form, so a manifest the
 * signer accepted could be rejected here (or the reverse) without a clear cause.
 * Rejecting it keeps the two sides on one definition.
 */
function requireOnlyFields(doc: Record<string, unknown>, what: string, allowed: readonly string[]): void {
    for (const key of Object.keys(doc)) {
        if (!allowed.includes(key)) throw new Error(`${what} has an unknown field "${key}"`);
    }
}

// ------------------------------------------------------------- binary checks

/** Checks one downloaded image against its manifest entry. */
export async function verifyBinary(bytes: Uint8Array, board: FirmwareBoard): Promise<void> {
    if (bytes.length !== board.size) {
        throw new Error(`${board.file}: got ${bytes.length} bytes, manifest says ${board.size}`);
    }
    const digest = await sha256Hex(bytes);
    if (digest !== board.sha256) {
        throw new Error(`${board.file}: SHA-256 ${digest} does not match the manifest`);
    }
}

/** "4MB" -> 4194304 bytes. */
export function flashSizeBytes(flashSize: string): number {
    const match = /^(\d+)MB$/.exec(flashSize);
    if (!match) throw new Error(`Unsupported flash size ${flashSize}`);
    return parseInt(match[1], 10) * 1024 * 1024;
}

/**
 * Compares the manifest's flash size with esptool-js's getFlashSize(). That call
 * returns a value from DETECTED_FLASH_SIZES_NUM, which is in kilobytes (a 4 MB
 * part yields 4096), so the manifest's byte count has to be divided down. The
 * manifest stores esptool's own string ("4MB") because writeFlash() takes it.
 */
export function matchesDetectedFlashSize(flashSize: string, detectedKb: number): boolean {
    return flashSizeBytes(flashSize) === detectedKb * 1024;
}

/** URL of a manifest file inside a release directory served from this origin. */
export function releaseUrl(tag: string, file: string = MANIFEST_FILE): string {
    return `/firmware/${tag}/${file}`;
}

/** URL of one asset inside a release directory served from this origin. */
export function boardUrl(tag: string, board: FirmwareBoard): string {
    return releaseUrl(tag, board.file);
}
