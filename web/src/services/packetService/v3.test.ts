import { describe, expect, it } from "vitest";
import { ml_kem1024 } from "@noble/post-quantum/ml-kem.js";

import { CAPS, capsSuiteBit } from "./handshake";
import { chooseHandshake } from "./v2";
import {
    deriveSessionKey,
    encapsulate1024,
    encodeBoardSigData,
    encodeClientSigData,
    encodeIdentityPackage,
    encodeTranscript,
    generateIdentity,
    identityCommitment,
    identityLabel,
    parseIdentityPackage,
    signClientData,
    supportsPqcIdentity,
    verifySignature,
    V3_PROTOCOL,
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

describe("capability negotiation", () => {
    const suite2Bit = capsSuiteBit(V3_PROTOCOL.suite);

    it("recognizes the suite-2 capability", () => {
        const caps = CAPS.PQC_IDENTITY | suite2Bit;
        expect(supportsPqcIdentity(caps)).toBe(true);
        expect(supportsPqcIdentity(CAPS.PQC_IDENTITY)).toBe(false);
        expect(supportsPqcIdentity(suite2Bit)).toBe(false);
    });

    it("prefers suite 2, then v2, and refuses downgrades", () => {
        expect(chooseHandshake(0, CAPS.PQC_IDENTITY | suite2Bit)).toBe("v3");
        expect(chooseHandshake(0, CAPS.HANDSHAKE_V2 | capsSuiteBit(1))).toBe("v2");
        expect(chooseHandshake(CAPS.PQC_IDENTITY | suite2Bit, CAPS.HANDSHAKE_V2 | capsSuiteBit(1)))
            .toBe("downgrade");
        expect(chooseHandshake(CAPS.PQC_IDENTITY | suite2Bit, 0)).toBe("downgrade");
        expect(chooseHandshake(0, 0)).toBe("v1");
    });
});
