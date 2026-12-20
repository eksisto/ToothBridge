import { describe, it, expect } from "vitest";
import { toBinary, fromBinary } from "@bufbuild/protobuf";

import {
    unpackResponsePacket,
    supportsVerify,
    createVerifyPacket,
    createKeyboardStream,
    createMouseStream,
    createUnencryptedPacket,
    createFileFormatRequest,
    createFileBeginPacket,
    createFileEndPacket,
    isVersionCompatible,
    MIN_FIRMWARE_VERSION,
    VERIFY_MIN_FIRMWARE_VERSION,
} from "./packetFunctions";
import * as ToothPacketPB from "./toothpacket/toothpacket_pb.js";

// The range the App's BLE provider passes to isVersionCompatible. Kept in sync
// by reading the same constant instead of restating "0.18.0" here.
const supportedFirmwareVersions = [`${MIN_FIRMWARE_VERSION}^`];

// Hand-encoded ResponsePacket wire bytes: field 1 (responseType) as varint,
// so any enum value — including ones this build doesn't know — can be decoded
function responseTypeBytes(value: number): Uint8Array {
    return new Uint8Array([0x08, value]);
}

describe("createFileFormatRequest", () => {
    it("always carries the user's confirmation", () => {
        // The firmware refuses confirm=false, so the client must never send it;
        // that would look like a UI bug on the device side.
        const request = createFileFormatRequest(false);
        expect(request.packetType).toBe(ToothPacketPB.EncryptedData_PacketType.FILE_TRANSFER);
        expect(request.packetData.case).toBe("fileFormatRequest");
        if (request.packetData.case === "fileFormatRequest") {
            expect(request.packetData.value.confirm).toBe(true);
            expect(request.packetData.value.secureErase).toBe(false);
        }
    });

    it("passes secureErase through unchanged", () => {
        const request = createFileFormatRequest(true);
        if (request.packetData.case === "fileFormatRequest") {
            expect(request.packetData.value.secureErase).toBe(true);
        } else {
            expect.fail("expected a fileFormatRequest payload");
        }
    });
});

describe("unpackResponsePacket with unknown responseType values", () => {
    it("decodes an unknown value (99) as a plain number without throwing", () => {
        const packet = unpackResponsePacket(responseTypeBytes(99));

        expect(packet.responseType).toBe(99);
        expect(typeof packet.responseType).toBe("number");
    });

    it("an unknown value does not equal any named enum member", () => {
        // This is the old-web + new-firmware compatibility guarantee: an enum
        // value the generated code doesn't know falls through every branch
        const packet = unpackResponsePacket(responseTypeBytes(99));
        const namedMembers = Object.values(
            ToothPacketPB.ResponsePacket_ResponseType
        ).filter((v): v is number => typeof v === "number");

        for (const member of namedMembers) {
            expect(packet.responseType === member).toBe(false);
        }
    });

    it("decodes DECRYPT_FAILED (4) and PONG (5)", () => {
        expect(ToothPacketPB.ResponsePacket_ResponseType.DECRYPT_FAILED).toBe(4);
        expect(ToothPacketPB.ResponsePacket_ResponseType.PONG).toBe(5);

        expect(unpackResponsePacket(responseTypeBytes(4)).responseType)
            .toBe(ToothPacketPB.ResponsePacket_ResponseType.DECRYPT_FAILED);
        expect(unpackResponsePacket(responseTypeBytes(5)).responseType)
            .toBe(ToothPacketPB.ResponsePacket_ResponseType.PONG);
    });

    it("decodes HANDSHAKE_MTU_TOO_SMALL (13) so the UI can name the real cause", () => {
        // A link that needs more than 32 fragments per message cannot carry a
        // suite-2 signature; the firmware reports 13 instead of staying silent.
        expect(ToothPacketPB.ResponsePacket_ResponseType.HANDSHAKE_MTU_TOO_SMALL).toBe(13);
        expect(unpackResponsePacket(responseTypeBytes(13)).responseType)
            .toBe(ToothPacketPB.ResponsePacket_ResponseType.HANDSHAKE_MTU_TOO_SMALL);
        // The two handshake-only values stay distinct: 12 is a fragment, not an error.
        expect(unpackResponsePacket(responseTypeBytes(12)).responseType)
            .toBe(ToothPacketPB.ResponsePacket_ResponseType.HANDSHAKE_FRAGMENT);
    });

    it("still decodes the pre-existing values", () => {
        for (const [wire, named] of [
            [0, ToothPacketPB.ResponsePacket_ResponseType.KEEPALIVE],
            [1, ToothPacketPB.ResponsePacket_ResponseType.PEER_UNKNOWN],
            [2, ToothPacketPB.ResponsePacket_ResponseType.PEER_KNOWN],
            [3, ToothPacketPB.ResponsePacket_ResponseType.CHALLENGE],
        ] as const) {
            expect(unpackResponsePacket(responseTypeBytes(wire)).responseType).toBe(named);
        }
    });
});

describe("supportsVerify (VERIFY/PONG version gate)", () => {
    it("is false for firmware below 0.10.0 — old firmware never answers VERIFY", () => {
        expect(supportsVerify("0.9.0")).toBe(false);
        expect(supportsVerify("0.9.9")).toBe(false);
        expect(supportsVerify("0.8.2")).toBe(false);
    });

    it("is true for 0.10.0 and newer", () => {
        expect(supportsVerify(VERIFY_MIN_FIRMWARE_VERSION)).toBe(true);
        expect(supportsVerify("0.10.1")).toBe(true);
        expect(supportsVerify("0.11.0")).toBe(true);
        expect(supportsVerify("1.0.0")).toBe(true);
    });

    it("is false for malformed versions", () => {
        expect(supportsVerify("")).toBe(false);
        expect(supportsVerify("not-a-version")).toBe(false);
    });
});

describe("createVerifyPacket", () => {
    it("carries the nonce through an encode/decode round trip", () => {
        const nonce = crypto.getRandomValues(new Uint8Array(16));
        const packet = createVerifyPacket(nonce);

        expect(packet.packetData.case).toBe("verifyPacket");

        const decoded = fromBinary(
            ToothPacketPB.EncryptedDataSchema,
            toBinary(ToothPacketPB.EncryptedDataSchema, packet)
        );

        expect(decoded.packetData.case).toBe("verifyPacket");
        if (decoded.packetData.case !== "verifyPacket") {
            throw new Error(`expected verifyPacket, got ${decoded.packetData.case}`);
        }
        expect(Array.from(decoded.packetData.value.nonce)).toEqual(Array.from(nonce));
    });

    it("encodes small enough for the 253-byte BLE limit", () => {
        // EncryptedData plaintext + 12 B IV + 16 B GCM tag + DataPacket
        // overhead must stay well under the on-air limit
        const nonce = crypto.getRandomValues(new Uint8Array(16));
        const plaintext = toBinary(
            ToothPacketPB.EncryptedDataSchema,
            createVerifyPacket(nonce)
        );
        expect(plaintext.length).toBeLessThan(200);
    });
});

describe("isVersionCompatible (moved from BLEContext)", () => {
    it("supports caret ranges and exact matches as before", () => {
        expect(isVersionCompatible("0.9.0", ["0.9.0^"])).toBe(true);
        expect(isVersionCompatible("0.12.0", ["0.9.0^"])).toBe(true);
        expect(isVersionCompatible("0.8.0", ["0.9.0^"])).toBe(false);
        expect(isVersionCompatible("0.9.0", ["0.9.0"])).toBe(true);
    });

    it("refuses firmware below the 0.18.0 floor the App now requires", () => {
        // The file-transfer path depends on the resume offset, the END digest
        // and the staging caps request (0.17.0); 0.18.0 adds negotiated
        // handshake fragment sizes. The floor makes an older device fail at
        // the connection instead of mid-handshake or at the first FILE_BEGIN.
        expect(isVersionCompatible("0.17.0", supportedFirmwareVersions)).toBe(false);
        expect(isVersionCompatible("0.16.0", supportedFirmwareVersions)).toBe(false);
        expect(isVersionCompatible("0.11.0", supportedFirmwareVersions)).toBe(false);
        expect(isVersionCompatible("0.9.0", supportedFirmwareVersions)).toBe(false);
    });

    it("accepts 0.18.0 and anything newer", () => {
        expect(isVersionCompatible(MIN_FIRMWARE_VERSION, supportedFirmwareVersions)).toBe(true);
        expect(isVersionCompatible("0.18.1", supportedFirmwareVersions)).toBe(true);
        expect(isVersionCompatible("1.0.0", supportedFirmwareVersions)).toBe(true);
    });
});

describe("createKeyboardStream chunking", () => {
    function messages(text: string): string[] {
        return createKeyboardStream(text).map((packet) => {
            const decoded = fromBinary(
                ToothPacketPB.EncryptedDataSchema,
                toBinary(ToothPacketPB.EncryptedDataSchema, packet)
            );
            if (decoded.packetData.case !== "keyboardPacket") {
                throw new Error(`expected keyboardPacket, got ${decoded.packetData.case}`);
            }
            // The firmware copies `length` bytes; it must match the payload
            expect(decoded.packetData.value.length).toBe(decoded.packetData.value.message.length);
            return decoded.packetData.value.message;
        });
    }

    it("chunks long text by bytes so the 190-byte field never overflows", () => {
        const chunks = messages("a".repeat(200));
        expect(chunks.map((chunk) => chunk.length)).toEqual([180, 20]);
    });

    it("drops non-ASCII instead of sending bytes the firmware would mistype", () => {
        expect(messages("你".repeat(95))).toEqual([]);
        expect(messages("ab你cd")).toEqual(["abcd"]);
    });
});

describe("createMouseStream click states", () => {
    function roundTrip(frames: { x: number; y: number }[], l = 0, r = 0, m = 0, wheel = 0) {
        const decoded = fromBinary(
            ToothPacketPB.EncryptedDataSchema,
            toBinary(ToothPacketPB.EncryptedDataSchema, createMouseStream(frames, l, r, m, wheel))
        );
        if (decoded.packetData.case !== "mousePacket") {
            throw new Error(`expected mousePacket, got ${decoded.packetData.case}`);
        }
        return decoded.packetData.value;
    }

    it("carries the middle-click state through encode/decode", () => {
        const press = roundTrip([], 0, 0, 1);
        expect(press.mClick).toBe(1);
        expect(press.lClick).toBe(0);
        expect(press.rClick).toBe(0);

        const release = roundTrip([], 0, 0, 2);
        expect(release.mClick).toBe(2);
    });

    it("keeps left/right clicks and wheel independent of middle", () => {
        const packet = roundTrip([{ x: 3, y: -4 }], 1, 2, 0, 5);
        expect(packet.lClick).toBe(1);
        expect(packet.rClick).toBe(2);
        expect(packet.mClick).toBe(0);
        expect(packet.wheel).toBe(5);
        expect(packet.frames).toHaveLength(1);
    });
});

describe("createUnencryptedPacket (AUTH) session id", () => {
    const auth = (
        input: string,
        cryptoSuite: number,
        clientSessionId?: number,
    ) => fromBinary(
        ToothPacketPB.DataPacketSchema,
        createUnencryptedPacket(input, cryptoSuite, clientSessionId),
    );

    it("carries the connection's log id so the board can print s=<id>", () => {
        const packet = auth("a".repeat(32), 2, 3);
        expect(packet.clientSessionId).toBe(3n);
    });

    it("leaves the field at its default when no id exists", () => {
        // Pre-connect / pairing label writes still work; the board prints s=-.
        const packet = auth("a".repeat(32), 2);
        expect(packet.clientSessionId).toBe(0n);
        expect(auth("a".repeat(32), 2, 0).clientSessionId).toBe(0n);
    });

    it("keeps AUTH well under the 514-byte packet bound", () => {
        // The largest id a session can reach in one run is far below 2^53; the
        // 10-byte varint case is the wire bound the board must still accept.
        const bytes = createUnencryptedPacket("a".repeat(32), 2, Number.MAX_SAFE_INTEGER);
        expect(bytes.length).toBeLessThan(514);
    });
});

describe("file transfer builders", () => {
    it("sends a resume offset and the digest in FILE_BEGIN", () => {
        const sha = new Uint8Array(32).fill(0x11);
        const begin = createFileBeginPacket(7, "a.bin", 4096, sha, "", 1024);
        expect(begin.packetData.case).toBe("fileBeginPacket");
        if (begin.packetData.case === "fileBeginPacket") {
            expect(begin.packetData.value.offset).toBe(1024);
            // The App always sends the digest with BEGIN as well as with END,
            // so firmware that predates the END field still accepts it.
            expect(Array.from(begin.packetData.value.sha256)).toEqual(Array.from(sha));
        }
        const fresh = createFileBeginPacket(8, "a.bin", 4096, sha, "");
        if (fresh.packetData.case === "fileBeginPacket") {
            expect(fresh.packetData.value.offset).toBe(0);
        }
    });

    it("leaves the digest out of FILE_BEGIN when asked to", () => {
        // Protocol shape for a client that only learns the digest while reading
        // the file; the firmware accepts it when FILE_END carries the digest.
        const begin = createFileBeginPacket(9, "a.bin", 4096, null, "");
        if (begin.packetData.case === "fileBeginPacket") {
            expect(begin.packetData.value.sha256.length).toBe(0);
        }
    });

    it("carries the digest with FILE_END when BEGIN had none", () => {
        const sha = new Uint8Array(32).fill(0xab);
        const end = createFileEndPacket(7, sha);
        expect(end.packetData.case).toBe("fileEndPacket");
        if (end.packetData.case === "fileEndPacket") {
            expect(end.packetData.value.transferId).toBe(7);
            expect(Array.from(end.packetData.value.sha256)).toEqual(Array.from(sha));
        }
        const legacy = createFileEndPacket(7);
        if (legacy.packetData.case === "fileEndPacket") {
            expect(legacy.packetData.value.sha256.length).toBe(0);
        }
    });
});
