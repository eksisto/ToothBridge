import { describe, expect, it } from "vitest";
import { ml_kem1024 } from "@noble/post-quantum/ml-kem.js";

import { CAPS, capsSuiteBit } from "./handshake";
import { chooseHandshake } from "./v2";
import {
    chooseV3HandshakeFragmentBytes,
    deriveSessionKey,
    encapsulate1024,
    encodeBoardSigData,
    encodeClientSigData,
    encodeIdentityPackage,
    encodeTranscript,
    generateIdentity,
    identityCommitment,
    identityLabel,
    isMissingIdentityCharacteristic,
    parseIdentityPackage,
    readFirstIdentityChunk,
    signClientData,
    supportsPqcIdentity,
    V3_CONSERVATIVE_FRAGMENT_BYTES,
    V3_MIN_FRAGMENT_BYTES,
    V3_PROTOCOL,
    v3HandshakeFragmentBytes,
    verifyBoardSignature,
    verifySignature,
    BoardIdentityChangedError,
} from "./v3";

const fill = (len: number, seed: number, step = 1) =>
    Uint8Array.from({ length: len }, (_, i) => (seed + i * step) & 0xff);

const clientPk = fill(V3_PROTOCOL.publicKeyBytes, 0x00);
const boardPk = fill(V3_PROTOCOL.publicKeyBytes, 0x80);
const clientPkg = encodeIdentityPackage(clientPk);
const boardPkg = encodeIdentityPackage(boardPk);
const salt = fill(V3_PROTOCOL.saltBytes, 0x00);
const kemPub = fill(V3_PROTOCOL.kemPublicKeyBytes, 0x00, 7);
const kemCt = fill(V3_PROTOCOL.kemCiphertextBytes, 0x00, 11);

const hex = (bytes: Uint8Array) =>
    Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join("");

const digestHex = async (data: Uint8Array) =>
    hex(new Uint8Array(await crypto.subtle.digest("SHA-256", new Uint8Array(data))));

describe("suite-2 identity package", () => {
    it("encodes the TPQ1 header", () => {
        expect(clientPkg.length).toBe(V3_PROTOCOL.identityHeaderBytes + V3_PROTOCOL.publicKeyBytes);
        expect(new TextDecoder().decode(clientPkg.slice(0, 4))).toBe("TPQ1");
        expect(clientPkg[4]).toBe(V3_PROTOCOL.identityVersion);
        expect(clientPkg[5]).toBe(V3_PROTOCOL.sigAlgMldsa65);
        expect(clientPkg[6]).toBe(V3_PROTOCOL.kemAlgMlkem1024);
        expect(clientPkg[8] | (clientPkg[9] << 8)).toBe(V3_PROTOCOL.publicKeyBytes);
    });

    it("parses what it encodes and rejects tampering", () => {
        const parsed = parseIdentityPackage(clientPkg);
        expect(hex(parsed.publicKey)).toBe(hex(clientPk));

        const badMagic = clientPkg.slice();
        badMagic[0] ^= 0xff;
        expect(() => parseIdentityPackage(badMagic)).toThrow();

        const badLength = clientPkg.slice();
        badLength[8] = (badLength[8] + 1) & 0xff;
        expect(() => parseIdentityPackage(badLength)).toThrow();

        expect(() => parseIdentityPackage(clientPkg.slice(0, -1))).toThrow();
    });

    it("derives the pairing label and HID commitment", async () => {
        // Vector shared with tools/test_v3_transcript.sh and the firmware.
        expect(await identityLabel(clientPkg)).toBe("4457d7c81a223ec19b3ccf77ec9fff27");
        expect(await identityCommitment(clientPkg)).toBe("RFfXyBoiPsGbPM937J//J+wVYbGleE7GVQKndk2Cq4I=");
    });
});

describe("suite-2 transcript encoders", () => {
    it("matches the C/Python vectors", async () => {
        expect(await digestHex(encodeBoardSigData(salt, clientPkg, boardPkg, kemPub)))
            .toBe("68a0dd778f5f2f4bf10c7f162d5961bf9872a45cd1dda20a023f948695e25bc9");
        expect(await digestHex(encodeClientSigData(salt, clientPkg, boardPkg, kemPub, kemCt)))
            .toBe("062ee48e09057faad01148ee7cec701f1daf9b496826e223f35187965b33322c");
        expect(await digestHex(encodeTranscript(salt, clientPkg, boardPkg, kemPub, kemCt)))
            .toBe("76abe19943b4c86b812c58d271f597183ce09e99cdf1b699401c78aecf864868");
    });
});

describe("suite-2 crypto", () => {
    it("derives deterministic ML-DSA-65 keys from a seed", () => {
        const identity = generateIdentity(new Uint8Array(32));
        expect(hex(identity.publicKey).slice(0, 64))
            .toBe("424b2f267e58d5b3b44d71acfc6a656bb26950d57c61db1c880bcfa1feab443f");
    });

    it("signs and verifies the client handshake payload", () => {
        const identity = generateIdentity(fill(32, 7));
        const data = encodeClientSigData(salt, identity.packageBytes, boardPkg, kemPub, kemCt);
        const sig = signClientData(data, identity.secretKey);
        expect(sig.length).toBe(V3_PROTOCOL.signatureBytes);
        expect(verifySignature(sig, data, identity.publicKey)).toBe(true);

        const tampered = data.slice();
        tampered[tampered.length - 1] ^= 1;
        expect(verifySignature(sig, tampered, identity.publicKey)).toBe(false);
    });

    it("derives K_sess from ML-KEM-1024 and the transcript", async () => {
        const keypair = ml_kem1024.keygen(fill(64, 3));
        const kem = encapsulate1024(keypair.publicKey);
        expect(kem.cipherText.length).toBe(V3_PROTOCOL.kemCiphertextBytes);
        expect(kem.sharedSecret.length).toBe(V3_PROTOCOL.sharedSecretBytes);
        const t1 = await deriveSessionKey(kem.sharedSecret, salt, fill(32, 1));
        const t2 = await deriveSessionKey(kem.sharedSecret, salt, fill(32, 2));
        expect(hex(t1)).not.toBe(hex(t2));
    });
});

describe("active quantum attacker substitution tests", () => {
    // A board signature authenticates the ephemeral KEM public key. Replacing
    // either the key or the signature must make verification fail, which is
    // the property batch 5 requires against an on-path attacker.
    const boardIdentity = generateIdentity(fill(32, 0x33));
    const clientIdentity = generateIdentity(fill(32, 0x55));
    const goodSig = signClientData(
        encodeBoardSigData(salt, clientIdentity.packageBytes, boardIdentity.packageBytes, kemPub),
        boardIdentity.secretKey
    );

    it("rejects a substituted KEM_PUB", () => {
        const substitute = fill(V3_PROTOCOL.kemPublicKeyBytes, 0x11);
        const data = encodeBoardSigData(salt, clientIdentity.packageBytes, boardIdentity.packageBytes, substitute);
        expect(verifySignature(goodSig, data, boardIdentity.publicKey)).toBe(false);
    });

    it("rejects a substituted board identity", () => {
        const attacker = generateIdentity(fill(32, 0x77));
        const data = encodeBoardSigData(salt, clientIdentity.packageBytes, attacker.packageBytes, kemPub);
        expect(verifySignature(goodSig, data, boardIdentity.publicKey)).toBe(false);
    });

    it("rejects a substituted client identity", () => {
        const attacker = generateIdentity(fill(32, 0x88));
        const data = encodeBoardSigData(salt, attacker.packageBytes, boardIdentity.packageBytes, kemPub);
        expect(verifySignature(goodSig, data, boardIdentity.publicKey)).toBe(false);
    });

    it("rejects a stale salt / replayed KEM_PUB", () => {
        const staleSalt = fill(V3_PROTOCOL.saltBytes, 0x99);
        const data = encodeBoardSigData(staleSalt, clientIdentity.packageBytes, boardIdentity.packageBytes, kemPub);
        expect(verifySignature(goodSig, data, boardIdentity.publicKey)).toBe(false);
    });

    it("rejects a KEM_CT swapped by the attacker (client signature covers it)", () => {
        const goodClientSig = signClientData(
            encodeClientSigData(salt, clientIdentity.packageBytes, boardIdentity.packageBytes, kemPub, kemCt),
            clientIdentity.secretKey
        );
        const otherCt = fill(V3_PROTOCOL.kemCiphertextBytes, 0x22);
        const data = encodeClientSigData(salt, clientIdentity.packageBytes, boardIdentity.packageBytes, kemPub, otherCt);
        expect(verifySignature(goodClientSig, data, clientIdentity.publicKey)).toBe(false);
    });
});

describe("board identity pinning", () => {
    const boardIdentity = generateIdentity(fill(32, 0x33));
    const clientIdentity = generateIdentity(fill(32, 0x55));
    const boardSig = signClientData(
        encodeBoardSigData(salt, clientIdentity.packageBytes, boardIdentity.packageBytes, kemPub),
        boardIdentity.secretKey
    );

    it("accepts BOARD_SIG when the package still matches the pinned one", () => {
        expect(() => verifyBoardSignature(
            boardIdentity.packageBytes,
            boardIdentity.packageBytes,
            boardSig,
            salt,
            clientIdentity.packageBytes,
            kemPub
        )).not.toThrow();
    });

    it("reports a rotated board identity as a re-pair, not a signature failure", () => {
        // A board whose NVS was cleared has a new identity package; BOARD_SIG
        // is made with the new key, so verification against the pinned package
        // can only fail. The dedicated error lets the UI say "re-pair".
        const rotated = generateIdentity(fill(32, 0x44));
        expect(() => verifyBoardSignature(
            boardIdentity.packageBytes,
            rotated.packageBytes,
            boardSig,
            salt,
            clientIdentity.packageBytes,
            kemPub
        )).toThrow(BoardIdentityChangedError);
    });

    it("still rejects a corrupted KEM_PUB with the pinned package", () => {
        const substitute = fill(V3_PROTOCOL.kemPublicKeyBytes, 0x11);
        expect(() => verifyBoardSignature(
            boardIdentity.packageBytes,
            boardIdentity.packageBytes,
            boardSig,
            salt,
            clientIdentity.packageBytes,
            substitute
        )).toThrow(/BOARD_SIG verification failed/);
    });
});

describe("capability negotiation", () => {
    const suite2Bit = capsSuiteBit(V3_PROTOCOL.suite);

    it("recognizes the suite-2 capability", () => {
        const caps = CAPS.PQC_IDENTITY | suite2Bit;
        expect(supportsPqcIdentity(caps)).toBe(true);
        expect(supportsPqcIdentity(CAPS.PQC_IDENTITY)).toBe(false);
        expect(supportsPqcIdentity(suite2Bit)).toBe(false);
    });

    it("prefers suite 2, then v2, and refuses downgrades", () => {
        expect(chooseHandshake("v3", 0, CAPS.PQC_IDENTITY | suite2Bit, true))
            .toEqual({ kind: "v3", reason: "caps" });
        expect(chooseHandshake("v2", 0, CAPS.HANDSHAKE_V2 | capsSuiteBit(1), false))
            .toEqual({ kind: "v2", reason: "caps" });
        expect(chooseHandshake("v3", CAPS.PQC_IDENTITY | suite2Bit, CAPS.HANDSHAKE_V2 | capsSuiteBit(1), true).kind)
            .toBe("downgrade");
        expect(chooseHandshake("v3", CAPS.PQC_IDENTITY | suite2Bit, 0, true).kind).toBe("downgrade");
        expect(chooseHandshake("v2", 0, 0, false)).toEqual({ kind: "v1", reason: "no-caps" });
    });
});

describe("suite-2 fragment sizing", () => {
    it("needs 104 B per fragment so the 3309 B signature fits 32 fragments", () => {
        expect(V3_MIN_FRAGMENT_BYTES).toBe(104);
        expect(V3_CONSERVATIVE_FRAGMENT_BYTES).toBe(104);
        expect(Math.ceil(V3_PROTOCOL.signatureBytes / 32)).toBe(104);
    });

    it("uses the firmware's mtu - 96 formula when the host reports a MTU", () => {
        expect(v3HandshakeFragmentBytes(200)).toBe(104);
        expect(v3HandshakeFragmentBytes(216)).toBe(120);
        expect(v3HandshakeFragmentBytes(247)).toBe(151);
        expect(v3HandshakeFragmentBytes(256)).toBe(160);
        expect(v3HandshakeFragmentBytes(517)).toBe(420);
        expect(v3HandshakeFragmentBytes(185)).toBeLessThan(V3_MIN_FRAGMENT_BYTES);
        expect(v3HandshakeFragmentBytes(23)).toBe(0);
    });

    it("falls back to the conservative 104 B when the MTU is hidden", () => {
        // Browsers expose no MTU. 104 B is the largest payload that still
        // fits a 157 B ATT MTU without giving up the 32-fragment cap.
        expect(v3HandshakeFragmentBytes(null)).toBe(V3_CONSERVATIVE_FRAGMENT_BYTES);
        expect(v3HandshakeFragmentBytes(undefined)).toBe(V3_CONSERVATIVE_FRAGMENT_BYTES);
    });

    it("clamps a board-announced size to 104..430", () => {
        expect(chooseV3HandshakeFragmentBytes(420, null)).toEqual({ bytes: 420, source: "announced" });
        expect(chooseV3HandshakeFragmentBytes(104, 517)).toEqual({ bytes: 104, source: "announced" });
        expect(chooseV3HandshakeFragmentBytes(450, null)).toEqual({ bytes: 430, source: "announced" });
        expect(chooseV3HandshakeFragmentBytes(80, null)).toEqual({ bytes: 104, source: "announced" });
    });

    it("falls back to the MTU or 104 B when the field is 0 or missing", () => {
        expect(chooseV3HandshakeFragmentBytes(0, 517)).toEqual({ bytes: 420, source: "mtu" });
        expect(chooseV3HandshakeFragmentBytes(undefined, 256)).toEqual({ bytes: 160, source: "mtu" });
        expect(chooseV3HandshakeFragmentBytes(0, null)).toEqual({ bytes: 104, source: "fallback" });
        expect(chooseV3HandshakeFragmentBytes(undefined, undefined)).toEqual({ bytes: 104, source: "fallback" });
        expect(chooseV3HandshakeFragmentBytes(0, 0)).toEqual({ bytes: 104, source: "fallback" });
        expect(chooseV3HandshakeFragmentBytes(undefined, 0)).toEqual({ bytes: 104, source: "fallback" });
    });
});

describe("first identity chunk read", () => {
    const chunk = Uint8Array.from([1, 2, 3]);
    const noSleep = async () => {};

    it("returns the first successful read without retrying", async () => {
        let calls = 0;
        const data = await readFirstIdentityChunk(async () => {
            calls++;
            return chunk;
        }, noSleep);
        expect(data).toBe(chunk);
        expect(calls).toBe(1);
    });

    it("retries a transient read failure", async () => {
        let calls = 0;
        const data = await readFirstIdentityChunk(async () => {
            calls++;
            if (calls === 1) throw new Error("GATT operation failed");
            return chunk;
        }, noSleep);
        expect(data).toBe(chunk);
        expect(calls).toBe(2);
    });

    it("returns null immediately when the firmware has no identity chunks", async () => {
        let calls = 0;
        const data = await readFirstIdentityChunk(async () => {
            calls++;
            throw new DOMException("Characteristic not found", "NotFoundError");
        }, noSleep);
        expect(data).toBeNull();
        expect(calls).toBe(1);
    });

    it("recognizes the Tauri backend's missing-characteristic error", () => {
        expect(isMissingIdentityCharacteristic(new Error("characteristic not found: 19b10003"))).toBe(true);
        expect(isMissingIdentityCharacteristic(new Error("reading characteristic failed: timed out"))).toBe(false);
    });

    it("throws instead of falling back after repeated transient failures", async () => {
        let calls = 0;
        await expect(readFirstIdentityChunk(async () => {
            calls++;
            throw new Error("GATT operation failed");
        }, noSleep)).rejects.toThrow(/after 3 attempts/);
        expect(calls).toBe(3);
    });
});
