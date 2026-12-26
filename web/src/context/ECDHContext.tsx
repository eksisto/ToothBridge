import { createContext, useRef, useMemo } from "react";
import type { ReactNode, RefObject } from "react";
import { saveBase64, loadBase64 } from "../services/localSecurity/EncryptedStorage";
import { ec as EC } from "elliptic";
import { create, toBinary } from "@bufbuild/protobuf";
import { diag } from "../lib/diagnostics";

import * as ToothPacketPB from '../services/packetService/toothpacket/toothpacket_pb.js';
import type { DataPacket, DataPacket_PacketID, EncryptedData } from '../services/packetService/toothpacket/toothpacket_pb.js';
import { fragmentHandshakeMessage, HANDSHAKE_TRANSPORT, HANDSHAKE_TYPE } from '../services/packetService/handshake';
import { deriveHandshakeKey, deriveSessionKey, encodeTranscript, sha256, PAIRING_LABEL_PENDING, V2_PROTOCOL } from '../services/packetService/v2';
import {
    deriveSessionKey as deriveV3SessionKey,
    encodeClientSigData,
    encapsulate1024,
    identityLabel,
    signClientData,
    transcriptHash as v3TranscriptHash,
    verifyBoardSignature,
    V3_PROTOCOL,
    type IdentityKeys,
} from '../services/packetService/v3';
import {
    clearStoredPqcIdentity,
    commitPendingPqcIdentity,
    createPendingPqcIdentity,
    discardPendingPqcIdentity,
    hasStoredPqcIdentity,
    loadPqcIdentityForHandshake,
} from '../services/packetService/pqcIdentityStore';

const ec = new EC("p256"); // Define the elliptic curve (secp256r1)

export interface ECDHContextValue {
    keyPair: RefObject<CryptoKeyPair | null>;
    generateECDHKeyPair: () => Promise<CryptoKeyPair>;
    saveSelfKeys: (clientID: string, sharedSecret: ArrayBuffer) => Promise<void>;
    compressKey: (pkey: CryptoKey) => Promise<Uint8Array>;
    decompressKey: (compressedBytes: Uint8Array) => ArrayBufferLike;
    importPeerPublicKey: (rawKeyBuffer: BufferSource) => Promise<CryptoKey>;
    deriveSharedSecret: (peerPubKey: CryptoKey) => Promise<ArrayBuffer>;
    deriveAESKey: (sharedSecret: BufferSource, salt?: Uint8Array<ArrayBuffer>) => Promise<void>;
    savePeerPublicKey: (peerPublicKey: ArrayBuffer, clientID: string) => Promise<void>;
    encryptText: (unEncryptedData: string | Uint8Array<ArrayBuffer>, aad?: ArrayBuffer | null) => Promise<DataPacket>;
    decryptText: (ciphertextBase64: string) => Promise<string>;
    createEncryptedPackets: (
        packetId: DataPacket_PacketID,
        payload: EncryptedData,
        slowMode?: boolean,
        packetPrefix?: number
    ) => AsyncGenerator<DataPacket>;
    // Handshake transport (docs/PQC.md "协议字段"): one encrypted
    // HANDSHAKE_PACKET per fragment, in order. Batch 2 supplies the payloads.
    createHandshakePackets: (
        type: number,
        payload: Uint8Array,
        maxFragmentBytes?: number
    ) => AsyncGenerator<DataPacket>;
    // Decrypt an iv(12) || ciphertext || tag(16) blob (ResponsePacket.handshakeData).
    decryptBytes: (payload: Uint8Array) => Promise<Uint8Array>;

    // --- v2 hybrid key exchange (docs/PQC.md "旧套件（兼容窗口）") ---
    /** 0 = legacy session, 1 = hybrid ML-KEM-768 session, 2 = suite 2. */
    sessionSuite: () => number;
    /** Drop all session secrets (disconnect). */
    resetSession: () => void;

    // --- suite 2: pure-PQC identity (docs/PQC.md "Suite 2") ---
    /** True when a stored ML-DSA identity exists for this device. */
    hasPqcIdentity: (clientID: string) => Promise<boolean>;
    /** Generate a fresh ML-DSA identity and persist it with the board package. */
    createPqcIdentity: (clientID: string, boardPackage: Uint8Array) => Promise<Uint8Array>;
    /** Load the stored identity and pinned board package; returns the client package. */
    loadPqcIdentity: (clientID: string) => Promise<Uint8Array>;
    /** Drop a stored suite-2 identity when the user falls back to legacy pairing. */
    clearPqcIdentity: (clientID: string) => Promise<void>;
    /** Promote a pending pairing attempt after a verified PONG. */
    commitPqcIdentity: (clientID: string) => Promise<boolean>;
    /** Drop a pairing attempt the board rejected, keeping the committed one. */
    discardPendingPqcIdentity: (clientID: string) => Promise<void>;
    /** Pairing label for the loaded client identity package. */
    pqcIdentityLabel: () => Promise<string>;
    /** Encrypt-and-fragment replacement for suite 2: plaintext HandshakePackets. */
    createPlaintextHandshakePackets: (
        type: number,
        payload: Uint8Array,
        maxFragmentBytes?: number
    ) => AsyncGenerator<DataPacket>;
    /**
     * Verify BOARD_SIG, encapsulate to the ephemeral KEM key, derive K_sess,
     * and produce KEM_CT plus CLIENT_SIG. Board identity is pinned.
     */
    finishV3Handshake: (
        kemPub: Uint8Array,
        boardSig: Uint8Array,
        salt: Uint8Array<ArrayBuffer>,
        currentBoardPackage?: Uint8Array
    ) => Promise<{ kemCt: Uint8Array; clientSig: Uint8Array; transcriptHash: Uint8Array }>;

    /** Derive K0 from the stored static ECDH secret and the CHALLENGE salt. */
    prepareV2Handshake: (salt: Uint8Array<ArrayBuffer>) => Promise<void>;
    /** Decrypt a KEM_PUB fragment with K0. */
    decryptHandshakeBytes: (payload: Uint8Array) => Promise<Uint8Array>;
    /** Encrypt and fragment KEM_CT with K0 (must run before finishV2Handshake). */
    createV2KemCtPackets: (kemCt: Uint8Array, maxFragmentBytes: number) => AsyncGenerator<DataPacket>;
    /** Derive K_sess, install it, and return the transcript hash for VERIFY. */
    finishV2Handshake: (
        kemPub: Uint8Array,
        kemCt: Uint8Array,
        ssKem: Uint8Array,
        salt: Uint8Array<ArrayBuffer>
    ) => Promise<Uint8Array>;
    loadKeys: (clientID: string, salt?: Uint8Array<ArrayBuffer>) => Promise<void>;
    processPeerKeyAndGenerateSharedSecret: (peerKeyBase64: string, deviceMacAddress: string) => Promise<string>;
}

// Shared context for ECDH operations
export const ECDHContext = createContext<ECDHContextValue | null>(null);

// The device types the pairing key through the host keyboard, so a Caps Lock
// left on while it types arrives with every base64 letter case-flipped
// (digits and '+'/'/' are unaffected). Base64 is case-sensitive, so restore
// the original case before decoding.
export const invertKeyCase = (key: string): string =>
    key.replace(/[a-zA-Z]/g, (c) => (c === c.toLowerCase() ? c.toUpperCase() : c.toLowerCase()));

/**
 * Decompress a compressed P-256 public key (33 bytes) to uncompressed format (65 bytes)
 * Uses elliptic curve math to recover the full Y coordinate from the compressed format
 * @returns Uncompressed key in raw format (65 bytes): [0x04, ...x, ...y]
 */
export const decompressKey = (compressedBytes: Uint8Array): ArrayBuffer => {
    try {
        console.log("[ECDHContext] Decompressing key, input length:", compressedBytes.length);
        const key = ec.keyFromPublic(compressedBytes, "array");
        const pubPoint = key.getPublic();
        const x = pubPoint.getX().toArray("be", 32);
        const y = pubPoint.getY().toArray("be", 32);

        console.log("[ECDHContext] Decompressed x length:", x.length, "y length:", y.length);

        if (x.length !== 32) throw new Error(`X coordinate should be 32 bytes, got ${x.length}`);
        if (y.length !== 32) throw new Error(`Y coordinate should be 32 bytes, got ${y.length}`);

        const uncompressed = new Uint8Array(65);
        uncompressed[0] = 0x04;
        uncompressed.set(x, 1);
        uncompressed.set(y, 33);

        console.log("[ECDHContext] Decompressed key successfully, output length:", uncompressed.length);
        return uncompressed.buffer;
    } catch (error) {
        console.error("[ECDHContext] Error decompressing key:", error);
        throw error;
    }
};

export const ECDHProvider = ({ children }: { children: ReactNode }) => {
    const aesKey = useRef<CryptoKey | null>(null); // AESKey cryptoKey for encrypting/decrypting messages
    const keyPair = useRef<CryptoKeyPair | null>(null);
    // v2 handshake state: ss_static, the transmitter's own public key (part of
    // the transcript), K0 while the handshake is in flight, and the active suite.
    const sharedSecretBytesRef = useRef<Uint8Array | null>(null);
    const selfPublicKeyBytesRef = useRef<Uint8Array | null>(null);
    const handshakeKeyRef = useRef<Uint8Array | null>(null);
    const sessionSuiteRef = useRef(0);
    // Suite 2: the transmitter's ML-DSA identity and the board identity
    // package pinned during pairing.
    const pqcIdentityRef = useRef<IdentityKeys | null>(null);
    const pqcBoardIdentityRef = useRef<Uint8Array | null>(null);

    /**
     * Generate a new ECDH key pair using P-256 curve
     * Stores the pair in keyPair.current for later use in key derivation
     */
    const generateECDHKeyPair = async (): Promise<CryptoKeyPair> => {
        const pair = await crypto.subtle.generateKey(
            {
                name: "ECDH",
                namedCurve: "P-256",
            },
            false, // Extractable (only applies to private key)
            ["deriveKey", "deriveBits"]
        );
        keyPair.current = pair; // Store the key pair in state
        return pair;
    };

    /**
     * Save self public key and shared secret to IndexedDB storage
     * @throws {Error} If key pair is not yet generated
     */
    const saveKeys = async (clientID: string, sharedSecret: ArrayBuffer): Promise<void> => {
        if (!keyPair.current) {
            return;
        }

        if (!sharedSecret) {
            return;
        }

        // Export the public key as an arraybuffer (65 bytes uncompressed)
        var rawPublicKey = await crypto.subtle.exportKey("raw", keyPair.current.publicKey);

        // Convert the arraybuffer to base64 for storage
        var b64SelfPubkey = arrayBufferToBase64(rawPublicKey);

        // Store the shared secret in base64 format
        var b64SharedSecret = arrayBufferToBase64(sharedSecret);

        // Keep the raw values for the v2 combiner; they are also persisted.
        selfPublicKeyBytesRef.current = new Uint8Array(rawPublicKey);
        sharedSecretBytesRef.current = new Uint8Array(sharedSecret);
        sessionSuiteRef.current = 0;
        handshakeKeyRef.current = null;

        // Store the public key and shared secret in IndexedDB under the clientID
        await saveBase64(clientID, "SelfPublicKey", b64SelfPubkey);
        await saveBase64(clientID, "sharedSecret", b64SharedSecret);

        return;
    };

    /**
     * Compress a P-256 public key from uncompressed (65 bytes) to compressed (33 bytes) format
     * Uses point compression with prefix 0x02 (even Y) or 0x03 (odd Y)
     * @throws {Error} If key format is not valid uncompressed P-256 format
     */
    const compressKey = async (pkey: CryptoKey): Promise<Uint8Array> => {
        try {
            const rawKey = new Uint8Array(await crypto.subtle.exportKey("raw", pkey));
            console.log("[ECDHContext] Compressing key, raw length:", rawKey.length);

            if (rawKey[0] !== 0x04 || rawKey.length !== 65) {
                throw new Error(`Unexpected raw public key format: first byte ${rawKey[0].toString(16)}, length ${rawKey.length}`);
            }
            const x = rawKey.slice(1, 33);
            const y = rawKey.slice(33, 65);

            if (x.length !== 32 || y.length !== 32) {
                throw new Error(`Invalid key component lengths: x=${x.length}, y=${y.length}`);
            }

            const prefix = y[y.length - 1] % 2 === 0 ? 0x02 : 0x03;
            const compressed = new Uint8Array(33);
            compressed[0] = prefix;
            compressed.set(x, 1);

            console.log("[ECDHContext] Compressed key successfully");
            return compressed;
        } catch (error) {
            console.error("[ECDHContext] Error compressing key:", error);
            throw error;
        }
    };

    /**
     * Import a peer's uncompressed public key as a CryptoKey object for ECDH operations
     */
    const importPeerPublicKey = async (rawKeyBuffer: BufferSource): Promise<CryptoKey> => {
        return await crypto.subtle.importKey("raw",
            rawKeyBuffer,
            { name: "ECDH", namedCurve: "P-256" },
            true, // Extractable
            []);
    };

    /**
     * Import a private key in PKCS8 format as a CryptoKey for ECDH operations
     * (currently unused, kept for future key-import flows)
     */
    const importSelfPrivateKey = async (rawKeyBuffer: BufferSource): Promise<CryptoKey> => {
        return await crypto.subtle.importKey(
            "pkcs8", // Private key format
            rawKeyBuffer,
            { name: "ECDH", namedCurve: "P-256" },
            false, // extractable
            ["deriveKey", "deriveBits"] // Key usages for ECDH
        );
    };

    /**
     * Import raw AES-GCM key bytes as a CryptoKey for encryption/decryption
     * (currently unused, kept for future key-import flows)
     */
    async function importAESKeyFromBytes(keyBytes: BufferSource, extractable = false, usages: KeyUsage[] = ["encrypt", "decrypt"]): Promise<CryptoKey> {
        return await crypto.subtle.importKey(
            "raw",
            keyBytes,
            { name: "AES-GCM" },
            extractable,
            usages
        );
    }

    /**
     * Save peer's public key to IndexedDB storage in base64 format
     * @throws {Error} If peerPublicKey is null or invalid
     */
    const savePeerPublicKey = async (peerPublicKey: ArrayBuffer, clientID: string): Promise<void> => {
        if (!peerPublicKey) {
            throw new Error("Invalid peer public key");
        }

        const PeerPublicKeyBase64 = arrayBufferToBase64(peerPublicKey);
        await saveBase64(clientID, "PeerPublicKey", PeerPublicKeyBase64);
    };

    /**
     * Derive the shared secret using ECDH with peer's public key
     * @returns The shared secret (256 bits)
     */
    const deriveSharedSecret = async (peerPubKey: CryptoKey): Promise<ArrayBuffer> => {
        return await crypto.subtle.deriveBits(
            {
                name: "ECDH",
                public: peerPubKey,
            },
            keyPair.current!.privateKey,
            256
        );
    };

    /**
     * Derive AES-GCM encryption key from a shared secret using HKDF
     * Stores result in aesKey.current
     */
    const deriveAESKey = async (sharedSecret: BufferSource, salt: Uint8Array<ArrayBuffer> = new Uint8Array([])): Promise<void> => {
        const info = new TextEncoder().encode("aes-gcm-256");
        const keyMaterial = await crypto.subtle.importKey(
            "raw",
            sharedSecret,
            "HKDF",
            false,
            ["deriveKey"]
        );

        const aesKeyGen = await crypto.subtle.deriveKey(
            {
                name: "HKDF",
                hash: "SHA-256",
                salt,
                info,
            },
            keyMaterial,
            {
                name: "AES-GCM",
                length: 256,
            },
            false, // not extractable
            ["encrypt", "decrypt"]
        );


        aesKey.current = aesKeyGen;
    };

    /**
     * Encrypt data using AES-GCM with the derived shared secret key
     * Generates random 12-byte IV and returns authentication tag separately
     * @param aad - Additional authenticated data (unused but available for integrity checking)
     * @returns DataPacket with encryptedData, IV, tag, and metadata
     */
    const encryptText = async (unEncryptedData: string | Uint8Array<ArrayBuffer>, aad?: ArrayBuffer | null): Promise<DataPacket> => {
        const iv = crypto.getRandomValues(new Uint8Array(12));
        const data = unEncryptedData instanceof Uint8Array ? unEncryptedData : new TextEncoder().encode(unEncryptedData);

        const encryptedBytes = new Uint8Array(await crypto.subtle.encrypt(
            { name: "AES-GCM", iv },
            aesKey.current!,
            data
        ));

        const ciphertextLength = encryptedBytes.length - 16; // 16-byte auth tag

        return create(ToothPacketPB.DataPacketSchema, {
            encryptedData: encryptedBytes.slice(0, ciphertextLength),
            dataLen: ciphertextLength,
            iv,
            tag: encryptedBytes.slice(ciphertextLength),
        });
    };

    /**
     * Decrypt ciphertext using AES-GCM with the derived shared secret key
     * Expected format: base64 string with 12-byte IV prepended to ciphertext+tag
     * @returns Decrypted plaintext as UTF-8 string
     */
    const decryptText = async (ciphertextBase64: string): Promise<string> => {
        try {
            const ciphertextArray = new Uint8Array(base64ToArrayBuffer(ciphertextBase64));
            console.log("[ECDHContext] Decrypting, ciphertext length:", ciphertextArray.length);

            if (ciphertextArray.length < 12) {
                throw new Error(`Ciphertext too short: need at least 12 bytes for IV, got ${ciphertextArray.length}`);
            }

            const iv = ciphertextArray.slice(0, 12);
            const data = ciphertextArray.slice(12);
            console.log("[ECDHContext] IV length:", iv.length, "data length:", data.length);

            const decrypted = await crypto.subtle.decrypt(
                { name: "AES-GCM", iv },
                aesKey.current!,
                data
            );

            console.log("[ECDHContext] Decrypted successfully");
            return new TextDecoder().decode(decrypted);
        } catch (error) {
            console.error("[ECDHContext] Decryption error:", error);
            throw error;
        }
    };

    /**
     * Create and encrypt a ToothPacket payload, yielding encrypted DataPackets
     * Generator function that can yield multiple packets if payload exceeds max size
     */
    const createEncryptedPackets = async function* (
        packetId: DataPacket_PacketID,
        payload: EncryptedData,
        slowMode = true,
        packetPrefix = 0
    ): AsyncGenerator<DataPacket> {

        // Convert the protobuf payload to a byte array for encryption
        const toothPacketBinary = toBinary(ToothPacketPB.EncryptedDataSchema, payload);

        // Encrypt the encryptedData component of a ToothPacket and get DataPacket
        const encryptedPacket = await encryptText(toothPacketBinary, null);

        // Set packet metadata
        encryptedPacket.packetID = packetId;
        encryptedPacket.slowMode = slowMode;

        // Not used for now
        encryptedPacket.packetNumber = 1;
        encryptedPacket.totalPackets = 1;
        encryptedPacket.cryptoSuite = sessionSuiteRef.current;

        yield encryptedPacket;
    };

    /**
     * Decrypt an iv(12) || ciphertext || tag(16) blob.
     * ResponsePacket.handshakeData uses this layout because it has no
     * separate iv/tag fields like DataPacket.
     */
    const decryptBytes = async (payload: Uint8Array): Promise<Uint8Array> => {
        if (payload.length < 12 + 16) {
            throw new Error(`Handshake payload too short: ${payload.length} B`);
        }
        const iv = payload.slice(0, 12);
        const ciphertextAndTag = payload.slice(12);
        const decrypted = await crypto.subtle.decrypt(
            { name: "AES-GCM", iv },
            aesKey.current!,
            ciphertextAndTag
        );
        return new Uint8Array(decrypted);
    };

    /**
     * Encrypt and fragment one handshake message into HANDSHAKE_PACKETs.
     * The fragment layout and limits are in services/packetService/handshake.ts
     * and mirrored by the firmware and the Python probe.
     */
    const createHandshakePackets = async function* (
        type: number,
        payload: Uint8Array,
        maxFragmentBytes: number = HANDSHAKE_TRANSPORT.preferredFragmentBytes
    ): AsyncGenerator<DataPacket> {
        for (const fragment of fragmentHandshakeMessage(type, payload, maxFragmentBytes)) {
            const plaintext = toBinary(ToothPacketPB.HandshakePacketSchema, fragment);
            const encryptedPacket = await encryptText(plaintext, null);

            encryptedPacket.packetID = ToothPacketPB.DataPacket_PacketID.HANDSHAKE_PACKET;
            // Handshake fragments stay on suite 0 (legacy ECDH-derived key);
            // the negotiated suite applies to the data packets that follow.
            encryptedPacket.cryptoSuite = 0;
            encryptedPacket.slowMode = false;
            encryptedPacket.packetNumber = fragment.fragIndex + 1;
            encryptedPacket.totalPackets = fragment.fragCount;

            yield encryptedPacket;
        }
    };

    /** Import raw AES-GCM key bytes. */
    const importAesKeyBytes = (bytes: Uint8Array, usages: KeyUsage[]): Promise<CryptoKey> =>
        crypto.subtle.importKey("raw", new Uint8Array(bytes), { name: "AES-GCM" }, false, usages);

    /** Encrypt with explicit key bytes, returning the DataPacket fields. */
    const encryptWithRawKey = async (keyBytes: Uint8Array, plaintext: Uint8Array): Promise<DataPacket> => {
        const key = await importAesKeyBytes(keyBytes, ["encrypt"]);
        const iv = crypto.getRandomValues(new Uint8Array(12));
        const encrypted = new Uint8Array(await crypto.subtle.encrypt(
            { name: "AES-GCM", iv },
            key,
            new Uint8Array(plaintext)
        ));
        const ciphertextLength = encrypted.length - 16;
        return create(ToothPacketPB.DataPacketSchema, {
            encryptedData: encrypted.slice(0, ciphertextLength),
            dataLen: ciphertextLength,
            iv,
            tag: encrypted.slice(ciphertextLength),
        });
    };

    /** Decrypt an iv(12) || ciphertext || tag(16) blob with explicit key bytes. */
    const decryptWithRawKey = async (keyBytes: Uint8Array, payload: Uint8Array): Promise<Uint8Array> => {
        if (payload.length < 12 + 16) throw new Error(`Handshake payload too short: ${payload.length} B`);
        const key = await importAesKeyBytes(keyBytes, ["decrypt"]);
        const iv = new Uint8Array(payload.slice(0, 12));
        const ciphertextAndTag = new Uint8Array(payload.slice(12));
        return new Uint8Array(await crypto.subtle.decrypt({ name: "AES-GCM", iv }, key, ciphertextAndTag));
    };

    const resetSession = (): void => {
        aesKey.current = null;
        sharedSecretBytesRef.current = null;
        selfPublicKeyBytesRef.current = null;
        handshakeKeyRef.current = null;
        sessionSuiteRef.current = 0;
        pqcIdentityRef.current = null;
        pqcBoardIdentityRef.current = null;
    };

    const prepareV2Handshake = async (salt: Uint8Array<ArrayBuffer>): Promise<void> => {
        const ssStatic = sharedSecretBytesRef.current;
        if (!ssStatic) throw new Error("No stored static ECDH secret for v2");
        if (salt.length !== 32) throw new Error(`CHALLENGE salt must be 32 B, got ${salt.length}`);
        handshakeKeyRef.current = await deriveHandshakeKey(ssStatic, salt);
        sessionSuiteRef.current = 0;
    };

    const decryptHandshakeBytes = async (payload: Uint8Array): Promise<Uint8Array> => {
        const k0 = handshakeKeyRef.current;
        if (!k0) throw new Error("K0 not derived");
        return decryptWithRawKey(k0, payload);
    };

    const createV2KemCtPackets = async function* (
        kemCt: Uint8Array,
        maxFragmentBytes: number
    ): AsyncGenerator<DataPacket> {
        const k0 = handshakeKeyRef.current;
        if (!k0) throw new Error("K0 not derived");
        for (const fragment of fragmentHandshakeMessage(HANDSHAKE_TYPE.KEM_CT, kemCt, maxFragmentBytes)) {
            const plaintext = toBinary(ToothPacketPB.HandshakePacketSchema, fragment);
            const packet = await encryptWithRawKey(k0, plaintext);
            packet.packetID = ToothPacketPB.DataPacket_PacketID.HANDSHAKE_PACKET;
            // KEM_CT is protected by K0, so it stays on the legacy suite.
            packet.cryptoSuite = 0;
            packet.slowMode = false;
            packet.packetNumber = fragment.fragIndex + 1;
            packet.totalPackets = fragment.fragCount;
            yield packet;
        }
    };

    const finishV2Handshake = async (
        kemPub: Uint8Array,
        kemCt: Uint8Array,
        ssKem: Uint8Array,
        salt: Uint8Array<ArrayBuffer>
    ): Promise<Uint8Array> => {
        if (kemPub.length !== V2_PROTOCOL.publicKeyBytes) throw new Error("KEM public key length");
        if (kemCt.length !== V2_PROTOCOL.ciphertextBytes) throw new Error("KEM ciphertext length");
        if (ssKem.length !== V2_PROTOCOL.sharedSecretBytes) throw new Error("KEM shared secret length");
        const ssStatic = sharedSecretBytesRef.current;
        const authPub = selfPublicKeyBytesRef.current;
        if (!ssStatic) throw new Error("No stored static ECDH secret for v2");
        if (!authPub || authPub.length !== 65) throw new Error("No stored self public key for the transcript");

        const transcriptHash = await sha256(encodeTranscript(authPub, salt, kemPub, kemCt));
        const kSess = await deriveSessionKey(ssStatic, ssKem, salt, transcriptHash);
        aesKey.current = await importAesKeyBytes(kSess, ["encrypt", "decrypt"]);
        sessionSuiteRef.current = V2_PROTOCOL.suite;
        handshakeKeyRef.current = null;
        return transcriptHash;
    };

    // --- suite 2: pure-PQC identity (docs/PQC.md "Suite 2") ---

    const hasPqcIdentity = async (clientID: string): Promise<boolean> => {
        try {
            return await hasStoredPqcIdentity(clientID);
        } catch {
            return false;
        }
    };

    const createPqcIdentity = async (clientID: string, boardPackage: Uint8Array): Promise<Uint8Array> => {
        // Pending slot only: an attempt the board rejects must not clobber the
        // registration that still works.
        const identity = await createPendingPqcIdentity(clientID, boardPackage);
        pqcIdentityRef.current = identity;
        pqcBoardIdentityRef.current = boardPackage;
        sessionSuiteRef.current = 0;
        return identity.packageBytes;
    };

    const loadPqcIdentity = async (clientID: string): Promise<Uint8Array> => {
        const loaded = await loadPqcIdentityForHandshake(clientID);
        pqcIdentityRef.current = loaded.identity;
        pqcBoardIdentityRef.current = loaded.boardPackage;
        sessionSuiteRef.current = 0;
        return loaded.identity.packageBytes;
    };

    const pqcIdentityLabel = async (): Promise<string> => {
        const identity = pqcIdentityRef.current;
        if (!identity) throw new Error("No suite-2 identity loaded");
        return identityLabel(identity.packageBytes);
    };

    const commitPqcIdentity = async (clientID: string): Promise<boolean> => {
        return commitPendingPqcIdentity(clientID);
    };

    const discardPendingPqcIdentityForDevice = async (clientID: string): Promise<void> => {
        await discardPendingPqcIdentity(clientID);
    };

    const clearPqcIdentity = async (clientID: string): Promise<void> => {
        pqcIdentityRef.current = null;
        pqcBoardIdentityRef.current = null;
        try {
            await clearStoredPqcIdentity(clientID);
        } catch (error) {
            console.warn("[v3] failed to clear suite-2 identity", error);
        }
    };

    /** Suite-2 handshake messages are plaintext; signatures bind them. */
    const createPlaintextHandshakePackets = async function* (
        type: number,
        payload: Uint8Array,
        maxFragmentBytes: number = HANDSHAKE_TRANSPORT.preferredFragmentBytes
    ): AsyncGenerator<DataPacket> {
        for (const fragment of fragmentHandshakeMessage(type, payload, maxFragmentBytes)) {
            const plaintext = toBinary(ToothPacketPB.HandshakePacketSchema, fragment);
            yield create(ToothPacketPB.DataPacketSchema, {
                packetID: ToothPacketPB.DataPacket_PacketID.HANDSHAKE_PACKET,
                cryptoSuite: V3_PROTOCOL.suite,
                slowMode: false,
                packetNumber: fragment.fragIndex + 1,
                totalPackets: fragment.fragCount,
                dataLen: plaintext.length,
                encryptedData: plaintext,
                iv: new Uint8Array(12),
                tag: new Uint8Array(16),
            });
        }
    };

    const finishV3Handshake = async (
        kemPub: Uint8Array,
        boardSig: Uint8Array,
        salt: Uint8Array<ArrayBuffer>,
        currentBoardPackage: Uint8Array = pqcBoardIdentityRef.current ?? new Uint8Array()
    ): Promise<{ kemCt: Uint8Array; clientSig: Uint8Array; transcriptHash: Uint8Array }> => {
        const identity = pqcIdentityRef.current;
        const pinnedBoardPackage = pqcBoardIdentityRef.current;
        if (!identity || !pinnedBoardPackage) throw new Error("Suite-2 identity not loaded");
        if (kemPub.length !== V3_PROTOCOL.kemPublicKeyBytes) throw new Error("KEM public key length");
        if (boardSig.length !== V3_PROTOCOL.signatureBytes) throw new Error("BOARD_SIG length");

        // Verify against the package this connection actually read. A changed
        // package means the board was re-keyed (NVS cleared) and this is a
        // re-pair, not a BOARD_SIG failure. The pinned package is only the
        // expectation; the transcript binds the current one.
        verifyBoardSignature(
            pinnedBoardPackage,
            currentBoardPackage,
            boardSig,
            salt,
            identity.packageBytes,
            kemPub
        );

        const { cipherText: kemCt, sharedSecret: ssKem } = encapsulate1024(kemPub);
        const tHash = await v3TranscriptHash(salt, identity.packageBytes, currentBoardPackage, kemPub, kemCt);
        const kSess = await deriveV3SessionKey(ssKem, salt, tHash);
        aesKey.current = await importAesKeyBytes(kSess, ["encrypt", "decrypt"]);
        sessionSuiteRef.current = V3_PROTOCOL.suite;
        handshakeKeyRef.current = null;

        const clientSigData = encodeClientSigData(salt, identity.packageBytes, currentBoardPackage, kemPub, kemCt);
        const clientSig = signClientData(clientSigData, identity.secretKey);
        return { kemCt, clientSig, transcriptHash: tHash };
    };

    /**
     * Load previously saved keys from IndexedDB storage for a device
     * Restores shared secret and derives AES key using HKDF with provided salt
     * Updates internal aesKey.current state
     */
    const loadKeys = async (clientID: string, salt: Uint8Array<ArrayBuffer> = new Uint8Array([])): Promise<void> => {
        var sharedSecretB64 = await loadBase64(clientID, "sharedSecret");
        var sharedSecretBuffer = base64ToArrayBuffer(sharedSecretB64 as string);
        sharedSecretBytesRef.current = new Uint8Array(sharedSecretBuffer);

        const selfPubB64 = await loadBase64(clientID, "SelfPublicKey");
        selfPublicKeyBytesRef.current = selfPubB64
            ? new Uint8Array(base64ToArrayBuffer(selfPubB64 as string))
            : null;

        // A new connection always starts on the legacy suite and no K0
        sessionSuiteRef.current = 0;
        handshakeKeyRef.current = null;

        // Derive the AES key from the stored shared secret using the provided salt
        await deriveAESKey(sharedSecretBuffer, salt);
    };

    /**
     * Complete key exchange flow: decompress peer key, generate our key pair, derive AES key, and save all keys
     * Single high-level function that encapsulates the entire ECDH handshake process
     * @param peerKeyBase64 - Peer's compressed public key in base64 format (decodes to 33 bytes)
     * @returns Base64-encoded uncompressed self public key to send to peer
     * @throws {Error} If peer key is not 33 bytes, or if any cryptographic operation fails
     */
    const processPeerKeyAndGenerateSharedSecret = async (peerKeyBase64: string, deviceMacAddress: string): Promise<string> => {
        try {
            diag("info", "ecdh", "v1 key exchange started");
            console.log("[ECDHContext] Starting key exchange for device:", deviceMacAddress);

            // Decompress and import peer public key
            const compressedBytes = new Uint8Array(base64ToArrayBuffer(peerKeyBase64));
            console.log("[ECDHContext] Peer key decoded, length:", compressedBytes.length);

            if (compressedBytes.length !== 33) {
                throw new Error(`Compressed public key must be 33 bytes, got ${compressedBytes.length}`);
            }

            // Decompress the peer's compressed public key to raw uncompressed format
            // Then import it as a CryptoKey object for ECDH operations.
            // If the key doesn't decode, retry the case-inverted string: a Caps
            // Lock on during HID typing flips every letter, which invalidates the
            // 0x02/0x03 point prefix. An untouched key always starts with 'A', so
            // the two variants can never both be valid.
            let rawUncompressed: ArrayBuffer;
            try {
                rawUncompressed = decompressKey(compressedBytes);
            } catch (decodeError) {
                const flippedBytes = new Uint8Array(base64ToArrayBuffer(invertKeyCase(peerKeyBase64)));
                if (flippedBytes.length !== 33) {
                    throw decodeError;
                }
                try {
                    rawUncompressed = decompressKey(flippedBytes);
                    console.log("[ECDHContext] Peer key accepted after case inversion (Caps Lock was likely on)");
                } catch {
                    throw decodeError;
                }
            }
            console.log("[ECDHContext] Decompressed peer key");

            const peerPublicKeyObject = await importPeerPublicKey(rawUncompressed);
            console.log("[ECDHContext] Imported peer public key as CryptoKey");

            // Save the peer public key
            const rawPeerPublicKey = await crypto.subtle.exportKey('raw', peerPublicKeyObject);
            await savePeerPublicKey(rawPeerPublicKey, deviceMacAddress);
            console.log("[ECDHContext] Saved peer public key");

            // Generate our key pair
            await generateECDHKeyPair();
            console.log("[ECDHContext] Generated self key pair");

            // Export our public key in raw uncompressed format and convert to base64 for sending to peer
            const rawSelfPublicKey = await crypto.subtle.exportKey('raw', keyPair.current!.publicKey);
            const b64SelfPublic = arrayBufferToBase64(rawSelfPublicKey);
            console.log("[ECDHContext] Exported self public key, base64 length:", b64SelfPublic.length);

            // Derive shared secret using peer's public key
            const sharedSecret = await deriveSharedSecret(peerPublicKeyObject);
            console.log("[ECDHContext] Derived shared secret");

            // Save all keys (self public key and shared secret)
            await saveKeys(deviceMacAddress, sharedSecret);
            // The pairing is not confirmed until CHALLENGE/VERIFY succeeds.
            // Mark it pending so a failed attempt is not mistaken for a
            // pre-migration pairing on the next connection.
            try {
                await saveBase64(deviceMacAddress, "LabelScheme", PAIRING_LABEL_PENDING);
            } catch (error) {
                console.warn("[ECDHContext] Failed to record pending label scheme", error);
            }
            console.log("[ECDHContext] Saved all keys");
            diag("info", "ecdh", "v1 session keys derived");

            return b64SelfPublic;
        } catch (error) {
            diag("error", "ecdh", "v1 key exchange failed");
            console.error("[ECDHContext] Key exchange failed:", error);
            throw error;
        }
    };

    // Context Provider return
    const contextValue: ECDHContextValue = useMemo(() => ({
        keyPair,
        generateECDHKeyPair,
        saveSelfKeys: saveKeys,
        compressKey,
        decompressKey,
        importPeerPublicKey,
        deriveSharedSecret,
        deriveAESKey,
        savePeerPublicKey,
        encryptText,
        decryptText,
        createEncryptedPackets,
        createHandshakePackets,
        decryptBytes,
        sessionSuite: () => sessionSuiteRef.current,
        resetSession,
        hasPqcIdentity,
        createPqcIdentity,
        loadPqcIdentity,
        commitPqcIdentity,
        discardPendingPqcIdentity: discardPendingPqcIdentityForDevice,
        clearPqcIdentity,
        pqcIdentityLabel,
        createPlaintextHandshakePackets,
        finishV3Handshake,
        prepareV2Handshake,
        decryptHandshakeBytes,
        createV2KemCtPackets,
        finishV2Handshake,
        loadKeys,
        processPeerKeyAndGenerateSharedSecret,
    }), []);

    return (
        <ECDHContext.Provider value={contextValue}>
            {children}
        </ECDHContext.Provider>
    );
};

// Convert byte array to Base64 string
export function arrayBufferToBase64(buffer: ArrayBufferLike): string {
    const rawBytes = new Uint8Array(buffer);
    const binaryString = Array.from(rawBytes, (b) => String.fromCharCode(b)).join("");
    return btoa(binaryString);
}

// Convert Base64 string to byte array
export function base64ToArrayBuffer(base64: string): ArrayBuffer {
    const decoded = atob(base64);
    const bytes = new Uint8Array(decoded.length);
    for (let i = 0; i < decoded.length; i++) {
        bytes[i] = decoded.charCodeAt(i);
    }
    return bytes.buffer;
}
