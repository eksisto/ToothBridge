import { readFileSync } from "node:fs";

import { describe, it, expect } from "vitest";

import {
    V2_PROTOCOL,
    chooseHandshake,
    classifyPairingLabel,
    decapsulate,
    deriveHandshakeKey,
    deriveSessionKey,
    encodeTranscript,
    encapsulate,
    PAIRING_LABEL_LEGACY,
    PAIRING_LABEL_PENDING,
    PAIRING_LABEL_SCHEME,
    sha256,
} from "./v2";
import { CAPS, capsSuiteBit } from "./handshake";
import { ml_kem768 } from "@noble/post-quantum/ml-kem.js";

const hex = (bytes: Uint8Array) => Buffer.from(bytes).toString("hex");

// Inputs for the transcript/HKDF vector. Values were generated independently
// with Python's cryptography/hashlib; the firmware uses the same layout.
const AUTH_PUB = Uint8Array.from([0x04, ...Array.from({ length: 64 }, (_, i) => i)]);
const SALT = Uint8Array.from({ length: 32 }, (_, i) => i);
const KEM_PUB = Uint8Array.from({ length: V2_PROTOCOL.publicKeyBytes }, (_, i) => (i * 7 + 1) & 0xff);
const KEM_CT = Uint8Array.from({ length: V2_PROTOCOL.ciphertextBytes }, (_, i) => (i * 11 + 3) & 0xff);
const SS_STATIC = Uint8Array.from({ length: 32 }, (_, i) => i);
const SS_KEM = Uint8Array.from({ length: 32 }, (_, i) => 32 + i);

// Deterministic ML-KEM-768 vector produced by the vendored C implementation
// (tools/mlkem_test/mlkem_cli.c). It pins noble to the firmware's KAT.
const MLKEM_SEED = Uint8Array.from({ length: 64 }, (_, i) => i);
const MLKEM_MSG = Uint8Array.from({ length: 32 }, (_, i) => 0x80 + i);
const MLKEM_PK_SHA256 = "0b7934c83125c788995e2ba6bd761e33046b3e40571be53e023309a29f398cc9";
const MLKEM_SK_SHA256 = "dac268bde6a8dd238e9887117d6b664e7a7a9350ad6b7c08a948e504809572a5";
const MLKEM_CT =
    "04c1e43bd82139e4600aa87fddc0793f7c147e0eb7dccc377f019d22c16ecdcbd22e05bb45e2fd38ca184e7bcc5bb504cdc13fc6d915cc029057311814bd916923de25330a22a53b6061dc17d892c437276108f1cb12bbbb37dce17eb4fecff68859850dbac4e0b6fc218a24caa82a4434b0886e63e824632aa32b0dce207636cbeb40a22b8432c094f07f54af3793d6449322066890576e7d191347e34578f264c5406379e7c0c46dbc1857dcd07ced02dd14a5e882cb8073a0906ae293e7a639499321751b7d9b3de1e38eebf20fc0957fe72643106eb8a87b3862e680c235d99a7e432f7bce65ccbed16973ed46f23c207e4096a563a945a867feaadb2a01d570d3bff7585c5f276a23e8f8995076904f89d0d044acf66a93550309326731ef4c0509047015e0068862de943e84cc9fab33850c86e295dca82d44b3ce236c186aad8120d9134d4f6597e7278534f42339286987c06c4ba0d52c82e451041106ceddb3c6154d72a8214de6ab4e7af96623684a36130d96498698724e4b5fe02f98e602e5d89f35335412bb7d3d9350bd61b99dd8f529b8f61e5d4f6cb78733d3048e491f3296fb9972ca8af433870287f2ee52ccf487166d7edbbafe475bd30c1aa831e5c34975e9b227c5005cce483d9feac2b392efbe5e7c1b81d72d61ef6a9c55f37170c694b40bae5e6b89274b25613db3de07d426bfb21db9a8f8cd2beb8756fdc9af863c904c2ff9453d21ce147c96c56e2e052dfaea6ad0ec6dc7eba35af185d2df99ee3d0ae22886d3135da04d90dc384857d128d38ea128f794d37d7c2dc74d5406455f04be7d75b5bcffc2b20fa34a5cb633c53874a3930abf387f16f5b0da53320dc5747956015f28a6ab54519d0528e4fe56515ace0109cbea117fefae7846e4c167734880ea6adb062abb7a530f5855133017fcdf4b25617881eb16538bf69f363d6f4bf9800b3687e0b18f63489a5da21acb78258f36c30e76b6d268c77131df64e8625aaf8fd1d43de92a1fa8578fb22ccde5b97e840fe97503c612199e7e99d7b4849035b3bd274228de0ad486fb788017e2124e34ebfb0885cfa1c5445d12f64da3694ca0eee205506950a08495f1be86ba0d756ce35c599e9507a3dbeea8403f78e71e1f0972a4b95519d34ab20b302a93902139666a6000f4549ed2db07ae211733c9050a10153dd55f3b02e9c345ffb4a58c0bd2ca34e23c3d3dc45ecd875321420f921527e7d1de27bf9525ae4c014ab52d147771be029d1dc18352d93f47c3ac7a2d2d6004d1a70da2207cb7de664166e2be537fdee44d9697f9a5ad80934cf189cd34c6160f05852de601efc8e745543369ca94d7d6f661de020c32b63fffa0e5f85da87494f8286b49f03a3e3006df6a8b9cbc4dd7846809d24d23d0a1ae191cb8fd1946d713762a14a2c4e68927774570c1f6e472047550ed8b83e5a77cc150d700f80433502daf12c33da4409e0f776add4b990dc6ed9a4202ea3eca5dec9fbe0281ca2e9e62c218d3dc5cd92ffc040a9ce0";
const MLKEM_SS = "ef91db44b6cd5b2c50f483481a3d6e2a08cc149764fcb8dc568851332da45ed9";

describe("v2 transcript and key combiner", () => {
    it("encodes the transcript exactly as the firmware does", async () => {
        const input = encodeTranscript(AUTH_PUB, SALT, KEM_PUB, KEM_CT);
        expect(input.length).toBe(2403);
        expect(hex(await sha256(input))).toBe(
            "9bc7798a59f787e5aad1b45ca16d201290a616df765e5a759c42dde7b042cad7"
        );
    });

    it("derives K0 with the static secret only", async () => {
        expect(hex(await deriveHandshakeKey(SS_STATIC, SALT))).toBe(
            "24535f557d563269c1c7568d4d9112d21987d0329a2cb3b85b467db91e82a6e1"
        );
    });

    it("derives K_sess from both shared secrets and the transcript", async () => {
        const transcriptHash = await sha256(encodeTranscript(AUTH_PUB, SALT, KEM_PUB, KEM_CT));
        expect(hex(await deriveSessionKey(SS_STATIC, SS_KEM, SALT, transcriptHash))).toBe(
            "cd29a1f6cf472d7915dc719821972f5e8725e633361957d044b24e05dfe0a79c"
        );
    });

    it("forward secrecy: the static secret alone cannot derive or decrypt the v2 session", async () => {
        const transcriptHash = await sha256(encodeTranscript(AUTH_PUB, SALT, KEM_PUB, KEM_CT));
        const kSess = await deriveSessionKey(SS_STATIC, SS_KEM, SALT, transcriptHash);
        // An attacker who breaks ECDH knows ss_static and the public transcript
        // but not the KEM shared secret.
        const attackerKey = await deriveSessionKey(SS_STATIC, new Uint8Array(32), SALT, transcriptHash);
        expect(hex(attackerKey)).not.toBe(hex(kSess));

        const key = await crypto.subtle.importKey("raw", new Uint8Array(kSess), { name: "AES-GCM" }, false, ["encrypt"]);
        const iv = crypto.getRandomValues(new Uint8Array(12));
        const ciphertext = new Uint8Array(await crypto.subtle.encrypt(
            { name: "AES-GCM", iv },
            key,
            new TextEncoder().encode("recorded v2 traffic")
        ));
        const wrongKey = await crypto.subtle.importKey("raw", new Uint8Array(attackerKey), { name: "AES-GCM" }, false, ["decrypt"]);
        await expect(crypto.subtle.decrypt({ name: "AES-GCM", iv }, wrongKey, ciphertext)).rejects.toThrow();
    });

    it("binds every handshake input into the transcript", async () => {
        const base = hex(await sha256(encodeTranscript(AUTH_PUB, SALT, KEM_PUB, KEM_CT)));
        const flippedPub = KEM_PUB.slice();
        flippedPub[0] ^= 0x01;
        expect(hex(await sha256(encodeTranscript(AUTH_PUB, SALT, flippedPub, KEM_CT)))).not.toBe(base);

        const flippedCt = KEM_CT.slice();
        flippedCt[0] ^= 0x01;
        expect(hex(await sha256(encodeTranscript(AUTH_PUB, SALT, KEM_PUB, flippedCt)))).not.toBe(base);

        const otherSalt = SALT.slice();
        otherSalt[0] ^= 0x01;
        expect(hex(await sha256(encodeTranscript(AUTH_PUB, otherSalt, KEM_PUB, KEM_CT)))).not.toBe(base);
    });
});

describe("noble ML-KEM-768 against the C KAT", () => {
    it("matches deterministic keygen and encapsulation", () => {
        const { publicKey, secretKey } = ml_kem768.keygen(MLKEM_SEED);
        expect(hex(publicKey)).toHaveLength(1184 * 2);
        expect(hex(secretKey)).toHaveLength(2400 * 2);

        // SHA-256 keeps the test file readable while pinning the full keys.
        return Promise.all([sha256(publicKey), sha256(secretKey)]).then(([pkHash, skHash]) => {
            expect(hex(pkHash)).toBe(MLKEM_PK_SHA256);
            expect(hex(skHash)).toBe(MLKEM_SK_SHA256);

            const { cipherText, sharedSecret } = ml_kem768.encapsulate(publicKey, MLKEM_MSG);
            expect(hex(cipherText)).toBe(MLKEM_CT);
            expect(hex(sharedSecret)).toBe(MLKEM_SS);
            expect(hex(decapsulate(cipherText, secretKey))).toBe(MLKEM_SS);
        });
    });

    it("encapsulate() validates the public key length", () => {
        expect(() => encapsulate(new Uint8Array(1183))).toThrow(/1184/);
        const { publicKey } = ml_kem768.keygen(MLKEM_SEED);
        const { cipherText, sharedSecret } = encapsulate(publicKey);
        expect(cipherText).toHaveLength(V2_PROTOCOL.ciphertextBytes);
        expect(sharedSecret).toHaveLength(V2_PROTOCOL.sharedSecretBytes);
    });
});

describe("pairing label migration", () => {
    const shaCaps = CAPS.HANDSHAKE_FRAGMENT | CAPS.PAIRING_LABEL_SHA256;
    const oldFirmwareCaps = CAPS.HANDSHAKE_FRAGMENT;

    it("keeps the new capability bit clear of the existing caps bits", () => {
        expect(CAPS.PAIRING_LABEL_SHA256).toBe(1 << 2);
        expect(CAPS.PAIRING_LABEL_SHA256 & CAPS.HANDSHAKE_FRAGMENT).toBe(0);
        expect(CAPS.PAIRING_LABEL_SHA256 & CAPS.HANDSHAKE_V2).toBe(0);
        expect(CAPS.PAIRING_LABEL_SHA256 & capsSuiteBit(1)).toBe(0);
    });

    it("flags a pre-migration pairing only when the device uses SHA-256 labels", () => {
        expect(classifyPairingLabel(null, shaCaps)).toBe("legacy");
        expect(classifyPairingLabel(undefined, shaCaps)).toBe("legacy");
        expect(classifyPairingLabel(PAIRING_LABEL_LEGACY, shaCaps)).toBe("legacy");
        expect(classifyPairingLabel("legacy-48", shaCaps)).toBe("legacy");
    });

    it("treats a confirmed SHA-256 pairing and an unconfirmed attempt differently", () => {
        expect(classifyPairingLabel(PAIRING_LABEL_SCHEME, shaCaps)).toBe("current");
        // A first pairing that never reached PONG is not the upgrade case.
        expect(classifyPairingLabel(PAIRING_LABEL_PENDING, shaCaps)).toBe("pending");
    });

    it("does not judge a device that predates the label scheme", () => {
        expect(classifyPairingLabel(null, oldFirmwareCaps)).toBe("unknown");
        expect(classifyPairingLabel(null, 0)).toBe("unknown");
    });

    it("classifies the caps observed on 0.14.0 hardware", () => {
        // SuperMini 0.14.0: fragment | v2 | label-sha256 | suite 1.
        const hardwareCaps = 0x00000107;
        expect(classifyPairingLabel(null, hardwareCaps)).toBe("legacy");
        expect(classifyPairingLabel(PAIRING_LABEL_SCHEME, hardwareCaps)).toBe("current");
        expect(classifyPairingLabel(PAIRING_LABEL_PENDING, hardwareCaps)).toBe("pending");
    });

    it("matches shared/pairing_label_vectors.txt", async () => {
        // Same file the firmware host test replays (tools/test_pairing_label.sh):
        // each line is <88-char base64 AUTH payload> <32-hex label>. The payload
        // is the transmitter's uncompressed P-256 key (0x04 || X || Y) as
        // standard padded base64; the label is the first 128 bits of SHA-256
        // over those ASCII bytes, not over the decoded key.
        const path = new URL("../../../../shared/pairing_label_vectors.txt", import.meta.url);
        const lines = readFileSync(path, "utf8").split("\n");
        let vectors = 0;
        for (const raw of lines) {
            const line = raw.trim();
            if (line === "" || line.startsWith("#")) continue;
            const [payload, expected] = line.split(/\s+/);
            expect(payload).toHaveLength(88);
            const digest = await sha256(new TextEncoder().encode(payload));
            expect(hex(digest).slice(0, 32)).toBe(expected);
            vectors++;
        }
        expect(vectors).toBeGreaterThan(0);
    });
});

describe("capability downgrade policy", () => {
    const v2Caps = CAPS.HANDSHAKE_FRAGMENT | CAPS.HANDSHAKE_V2 | capsSuiteBit(1);
    const v1Caps = CAPS.HANDSHAKE_FRAGMENT;

    it("uses v2 when the device advertises both bits", () => {
        expect(chooseHandshake("v2", 0, v2Caps, false)).toEqual({ kind: "v2", reason: "caps" });
        expect(chooseHandshake("v2", v1Caps, v2Caps, false)).toEqual({ kind: "v2", reason: "caps" });
    });

    it("allows first-contact v1 fallback for old firmware", () => {
        expect(chooseHandshake("v2", 0, v1Caps, false)).toEqual({ kind: "v1", reason: "no-caps" });
        expect(chooseHandshake("v2", undefined, 0, false)).toEqual({ kind: "v1", reason: "no-caps" });
        expect(chooseHandshake("v1", 0, 0, false)).toEqual({ kind: "v1", reason: "no-caps" });
    });

    it("refuses a v1 answer from a device that previously advertised v2", () => {
        expect(chooseHandshake("v2", v2Caps, v1Caps, false).kind).toBe("downgrade");
        expect(chooseHandshake("v2", v2Caps, 0, false).kind).toBe("downgrade");
        // A device that advertises the handshake but not suite 1 is also refused
        expect(chooseHandshake("v2", v2Caps, CAPS.HANDSHAKE_V2, false).kind).toBe("downgrade");
    });

    it("reports the caps pair that triggered a downgrade", () => {
        expect(chooseHandshake("v2", v2Caps, v1Caps, false)).toEqual({
            kind: "downgrade",
            reason: "stronger-seen",
            seen: v2Caps,
            now: v1Caps,
        });
    });

    it("does not treat dropping the weaker bits of a still-suite-2 device as a downgrade", () => {
        const suite2Only = CAPS.PQC_IDENTITY | capsSuiteBit(2);
        const suite2AndV2 = suite2Only | v2Caps;
        expect(chooseHandshake("v3", suite2AndV2, suite2Only, true))
            .toEqual({ kind: "v3", reason: "caps" });
    });
});

// B05-R1's bug lived in a dimension the old tests never varied: what the
// caller intended vs. what the device offers. This is the full 3 x 4 x 2
// matrix; every row asserts the concrete action kind (and the reason where it
// distinguishes a fallback from an explicit refusal).
describe("handshake decision matrix (intent x caps x local identity)", () => {
    const noCaps = 0;
    const v2Caps = CAPS.HANDSHAKE_FRAGMENT | CAPS.HANDSHAKE_V2 | capsSuiteBit(1);
    const suite2Caps = v2Caps | CAPS.PQC_IDENTITY | capsSuiteBit(2);
    const suite2OnlyCaps = CAPS.HANDSHAKE_FRAGMENT | CAPS.PQC_IDENTITY | capsSuiteBit(2);

    const capsCases = [
        { name: "no-caps", caps: noCaps },
        { name: "v2", caps: v2Caps },
        { name: "suite2", caps: suite2Caps },
        { name: "suite2-only", caps: suite2OnlyCaps },
    ] as const;

    type Expected = { kind: string; reason: string };
    const matrix: Record<"v3" | "v2" | "v1", Record<"yes" | "no", Record<string, Expected>>> = {
        v3: {
            yes: {
                "no-caps": { kind: "refuse", reason: "identity-but-no-suite2" },
                v2: { kind: "refuse", reason: "identity-but-no-suite2" },
                suite2: { kind: "v3", reason: "caps" },
                "suite2-only": { kind: "v3", reason: "caps" },
            },
            no: {
                "no-caps": { kind: "v1", reason: "no-local-identity" },
                v2: { kind: "v2", reason: "no-local-identity" },
                suite2: { kind: "v2", reason: "no-local-identity" },
                "suite2-only": { kind: "v1", reason: "no-local-identity" },
            },
        },
        v2: {
            yes: {
                "no-caps": { kind: "v1", reason: "no-caps" },
                v2: { kind: "v2", reason: "caps" },
                suite2: { kind: "v3", reason: "caps" },
                "suite2-only": { kind: "v3", reason: "caps" },
            },
            no: {
                "no-caps": { kind: "v1", reason: "no-caps" },
                v2: { kind: "v2", reason: "caps" },
                // The B05-R1 row: suite-2 board, old P-256 pairing, no ML-DSA
                // identity. Must stay on the hybrid handshake.
                suite2: { kind: "v2", reason: "no-local-identity" },
                "suite2-only": { kind: "v1", reason: "no-local-identity" },
            },
        },
        v1: {
            yes: {
                "no-caps": { kind: "v1", reason: "no-caps" },
                v2: { kind: "v1", reason: "no-local-identity" },
                suite2: { kind: "v1", reason: "no-local-identity" },
                "suite2-only": { kind: "v1", reason: "no-local-identity" },
            },
            no: {
                "no-caps": { kind: "v1", reason: "no-caps" },
                v2: { kind: "v1", reason: "no-local-identity" },
                suite2: { kind: "v1", reason: "no-local-identity" },
                "suite2-only": { kind: "v1", reason: "no-local-identity" },
            },
        },
    };

    for (const intent of ["v3", "v2", "v1"] as const) {
        for (const identity of ["yes", "no"] as const) {
            for (const capsCase of capsCases) {
                const expected = matrix[intent][identity][capsCase.name];
                it(`${intent} intent, ${capsCase.name} caps, local identity=${identity} -> ${expected.kind}`, () => {
                    expect(chooseHandshake(intent, 0, capsCase.caps, identity === "yes")).toEqual(expected);
                });
            }
        }
    }
});
