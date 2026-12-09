import { describe, expect, it } from "vitest";
import { ml_dsa65 } from "@noble/post-quantum/ml-dsa.js";

import {
    bytesToHex,
    canonicalJson,
    canonicalManifestBytes,
    FIRMWARE_MANIFEST_VERSION,
    flashSizeBytes,
    formatPublicKeyFingerprint,
    matchesDetectedFlashSize,
    parseManifest,
    PINNED_FIRMWARE_KEY,
    sha256Hex,
    verifyBinary,
    verifyManifestSignature,
    type FirmwareManifest,
} from "./manifest";

// A throwaway signing key for tests. The pinned key is the real release key and
// its secret is not in the repository, so signing tests use their own pair.
const testSeed = Uint8Array.from({ length: 32 }, (_, i) => (i * 7 + 1) & 0xff);
const testKeys = ml_dsa65.keygen(testSeed);
const testPublicKey = {
    algorithm: "ML-DSA-65",
    publicKey: btoa(String.fromCharCode(...testKeys.publicKey)),
    sha256: "",
};

const base64 = (bytes: Uint8Array) => btoa(String.fromCharCode(...bytes));

const boardEntry = (name: string, flashSize: string, size: number, sha256: string) => ({
    board: name,
    file: `ToothBridgeFirmware_${name}.bin`,
    label: name.replaceAll("_", " "),
    flashSize,
    size,
    sha256,
});

const manifest: FirmwareManifest = {
    version: FIRMWARE_MANIFEST_VERSION,
    tag: "fw-v9.9.9",
    boards: [
        boardEntry("4MB_MBEDTLS_LED48", "4MB", 4, "0".repeat(64)),
        boardEntry("8MB_MBEDTLS", "8MB", 8, "1".repeat(64)),
    ],
};

async function signTestManifest(doc: FirmwareManifest): Promise<string> {
    return base64(ml_dsa65.sign(canonicalManifestBytes(doc), testKeys.secretKey));
}

async function testKey() {
    return { ...testPublicKey, sha256: await sha256Hex(testKeys.publicKey) };
}

describe("canonical manifest encoding", () => {
    it("sorts keys and drops whitespace", () => {
        expect(canonicalJson({ b: 1, a: [{ d: 2, c: 3 }] }))
            .toBe('{"a":[{"c":3,"d":2}],"b":1}');
    });

    it("matches the byte layout the Python signer produces", () => {
        // Keep in sync with tools/sign_firmware.py's canonical_bytes().
        const expected = JSON.stringify({
            boards: [
                {
                    board: "4MB_MBEDTLS_LED48",
                    file: "ToothBridgeFirmware_4MB_MBEDTLS_LED48.bin",
                    flashSize: "4MB",
                    label: "4MB MBEDTLS LED48",
                    sha256: "0".repeat(64),
                    size: 4,
                },
                {
                    board: "8MB_MBEDTLS",
                    file: "ToothBridgeFirmware_8MB_MBEDTLS.bin",
                    flashSize: "8MB",
                    label: "8MB MBEDTLS",
                    sha256: "1".repeat(64),
                    size: 8,
                },
            ],
            tag: "fw-v9.9.9",
            version: 1,
        });
        expect(new TextDecoder().decode(canonicalManifestBytes(manifest))).toBe(expected);
    });

    it("rejects non-ASCII strings, which the Python signer escapes differently", () => {
        // json.dumps(ensure_ascii=True) would emit \uXXXX here, JSON.stringify
        // raw UTF-8: the two canonical forms would disagree.
        expect(() => canonicalJson({ label: "4MB 主板" })).toThrow(/printable ASCII/);
        expect(() => canonicalJson({ "主板": "x" })).toThrow(/printable ASCII/);
        expect(canonicalJson({ label: "4MB MBEDTLS LED48" })).toBe('{"label":"4MB MBEDTLS LED48"}');
    });
});

describe("signature verification", () => {
    it("accepts a manifest signed by the pinned key", async () => {
        const signature = await signTestManifest(manifest);
        await expect(verifyManifestSignature(manifest, signature, await testKey())).resolves.toBeUndefined();
    });

    it("rejects a manifest whose board size was edited", async () => {
        const signature = await signTestManifest(manifest);
        const tampered: FirmwareManifest = {
            ...manifest,
            boards: manifest.boards.map((b, i) => (i === 0 ? { ...b, size: b.size + 1 } : b)),
        };
        await expect(verifyManifestSignature(tampered, signature, await testKey()))
            .rejects.toThrow(/does not verify/);
    });

    it("rejects a signature made with another key", async () => {
        const otherKeys = ml_dsa65.keygen(new Uint8Array(32).fill(0x42));
        const foreign = base64(ml_dsa65.sign(canonicalManifestBytes(manifest), otherKeys.secretKey));
        await expect(verifyManifestSignature(manifest, foreign, await testKey()))
            .rejects.toThrow(/does not verify/);
    });

    it("rejects a pinned key whose recorded fingerprint does not match", async () => {
        // A self-consistency check on the committed key file: it catches a bad
        // edit, not a tamperer (who would rewrite both fields).
        const key = await testKey();
        await expect(verifyManifestSignature(manifest, await signTestManifest(manifest), {
            ...key,
            sha256: "f".repeat(64),
        })).rejects.toThrow(/pinned fingerprint/);
    });

    it("rejects a truncated signature", async () => {
        const signature = await signTestManifest(manifest);
        await expect(verifyManifestSignature(manifest, signature.slice(0, 100), await testKey()))
            .rejects.toThrow(/3309/);
    });

    it("pins a 1952-byte ML-DSA-65 key", () => {
        expect(PINNED_FIRMWARE_KEY.algorithm).toBe("ML-DSA-65");
        expect(atob(PINNED_FIRMWARE_KEY.publicKey).length).toBe(1952);
        // Same value the Python tooling and the release notes print.
        expect(formatPublicKeyFingerprint()).toBe(PINNED_FIRMWARE_KEY.sha256);
    });

    it("rejects a key of the wrong length", async () => {
        const key = await testKey();
        const truncated = { ...key, publicKey: btoa("short"), sha256: await sha256Hex(new TextEncoder().encode("short")) };
        await expect(verifyManifestSignature(manifest, await signTestManifest(manifest), truncated))
            .rejects.toThrow(/must be 1952 B/);
    });
});

describe("manifest parsing", () => {
    const text = JSON.stringify(manifest);

    it("round-trips a valid manifest", () => {
        expect(parseManifest(text)).toEqual(manifest);
    });

    it("ignores extra fields such as the embedded signature", () => {
        const served = JSON.stringify({ ...manifest, signature: "AAAA" });
        expect(parseManifest(served)).toEqual(manifest);
    });

    it("rejects unknown fields, which would be dropped from the canonical form", () => {
        expect(() => parseManifest(JSON.stringify({ ...manifest, minVersion: 2 })))
            .toThrow(/unknown field "minVersion"/);
        const board = { ...manifest.boards[0], notes: "x" };
        expect(() => parseManifest(JSON.stringify({ ...manifest, boards: [board] })))
            .toThrow(/unknown field "notes"/);
    });

    it("rejects non-ASCII values", () => {
        const board = { ...manifest.boards[0], label: "4MB 主板" };
        expect(() => parseManifest(JSON.stringify({ ...manifest, boards: [board] })))
            .toThrow(/printable ASCII/);
    });

    it("rejects an unknown version", () => {
        expect(() => parseManifest(JSON.stringify({ ...manifest, version: 2 })))
            .toThrow(/Unsupported manifest version/);
    });

    it("rejects a path in a file name", () => {
        const evil = { ...manifest, boards: [{ ...manifest.boards[0], file: "ToothBridgeFirmware_../../x.bin" }] };
        expect(() => parseManifest(JSON.stringify(evil))).toThrow(/path/);
    });

    it("rejects an asset name outside the release prefix", () => {
        const evil = { ...manifest, boards: [{ ...manifest.boards[0], file: "firmware.bin" }] };
        expect(() => parseManifest(JSON.stringify(evil))).toThrow(/ToothBridgeFirmware_/);
    });

    it("rejects a short or non-hex digest", () => {
        const short = { ...manifest, boards: [{ ...manifest.boards[0], sha256: "abc" }] };
        expect(() => parseManifest(JSON.stringify(short))).toThrow(/sha256/);
        const nonHex = { ...manifest, boards: [{ ...manifest.boards[0], sha256: "z".repeat(64) }] };
        expect(() => parseManifest(JSON.stringify(nonHex))).toThrow(/sha256/);
    });

    it("rejects a malformed tag", () => {
        // The tag becomes a URL path segment (releaseUrl), and the release
        // workflow passes $GITHUB_REF_NAME through unchanged. `+` and `-rc1`
        // are valid git tags but no client can place them in a path safely.
        for (const tag of ["../v1", "fw-v1/hotfix", "v9.9.9", "fw-v1.0.0-", "fw-v1.0+build/1"]) {
            expect(() => parseManifest(JSON.stringify({ ...manifest, tag }))).toThrow(/tag/);
        }
    });

    it("accepts the tag forms the release workflow actually produces", () => {
        // PRE-RELEASE AND BUILD METADATA are kept: `isFirmwareRelease` filters
        // prereleases at release selection, but a manifest that already exists
        // must still parse, otherwise one `--prerelease` run poisons every
        // later build.
        for (const tag of ["fw-v1.0.0", "fw-v1.0.0-rc1", "fw-v1.0.0+build.7", "fw-v1.0.0-rc1+build.7"]) {
            expect(parseManifest(JSON.stringify({ ...manifest, tag })).tag).toBe(tag);
        }
    });

    it("rejects a duplicate file", () => {
        const dup = { ...manifest, boards: [manifest.boards[0], manifest.boards[0]] };
        expect(() => parseManifest(JSON.stringify(dup))).toThrow(/Duplicate/);
    });

    it("rejects an empty board list", () => {
        expect(() => parseManifest(JSON.stringify({ ...manifest, boards: [] }))).toThrow(/no boards/);
    });
});

describe("flash size", () => {
    it("converts manifest strings to the byte counts esptool reports", () => {
        expect(flashSizeBytes("4MB")).toBe(4 * 1024 * 1024);
        expect(flashSizeBytes("8MB")).toBe(8 * 1024 * 1024);
        expect(flashSizeBytes("16MB")).toBe(16 * 1024 * 1024);
    });

    it("rejects anything that is not a whole number of megabytes", () => {
        expect(() => flashSizeBytes("4mb")).toThrow();
        expect(() => flashSizeBytes("4096")).toThrow();
        expect(() => flashSizeBytes("")).toThrow();
    });

    it("compares against getFlashSize(), which reports kilobytes", () => {
        // esptool-js DETECTED_FLASH_SIZES_NUM: 0x15 -> 2048, 0x16 -> 4096, 0x17 -> 8192.
        expect(matchesDetectedFlashSize("4MB", 4096)).toBe(true);
        expect(matchesDetectedFlashSize("8MB", 8192)).toBe(true);
        expect(matchesDetectedFlashSize("4MB", 8192)).toBe(false);
        expect(matchesDetectedFlashSize("8MB", 4096)).toBe(false);
        expect(matchesDetectedFlashSize("4MB", 4194304)).toBe(false);
    });
});

describe("binary verification", () => {
    const bytes = Uint8Array.from([1, 2, 3, 4]);

    it("accepts matching bytes", async () => {
        const board = boardEntry("4MB_MBEDTLS_LED48", "4MB", bytes.length, await sha256Hex(bytes));
        await expect(verifyBinary(bytes, board)).resolves.toBeUndefined();
    });

    it("rejects a shorter file", async () => {
        const board = boardEntry("4MB_MBEDTLS_LED48", "4MB", bytes.length + 1, await sha256Hex(bytes));
        await expect(verifyBinary(bytes, board)).rejects.toThrow(/manifest says/);
    });

    it("rejects a same-length file with different bytes", async () => {
        const board = boardEntry("4MB_MBEDTLS_LED48", "4MB", bytes.length, await sha256Hex(bytes));
        const other = Uint8Array.from([1, 2, 3, 5]);
        await expect(verifyBinary(other, board)).rejects.toThrow(/does not match/);
    });

    it("computes lowercase hex digests", async () => {
        const digest = await sha256Hex(new Uint8Array(0));
        expect(digest).toBe("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        expect(digest).toBe(digest.toLowerCase());
        expect(bytesToHex(new Uint8Array([0, 15, 255]))).toBe("000fff");
    });
});
