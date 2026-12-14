import { create, toBinary, fromBinary } from "@bufbuild/protobuf";
import { hidChunks } from "../../lib/hidText";
import * as ToothPacketPB from './toothpacket/toothpacket_pb.js';
import type { EncryptedData, ResponsePacket } from './toothpacket/toothpacket_pb.js';

export interface MouseFrameLike {
    x: number;
    y: number;
}

// One MousePacket carries at most this many frames (shared/toothpacket.options
// `frames max_count:20`). A longer packet is rejected wholesale by the
// firmware's nanopb decoder, losing the movement and any click in it.
export const MAX_MOUSE_FRAMES_PER_PACKET = 20;

// Integer field helper: protobuf int32 rejects fractional values outright
// (`invalid int32` from the encoder), and the firmware indexes a frame array
// with the count.
function toInt32(value: number | undefined | null): number {
    const n = Number(value);
    return Number.isFinite(n) ? Math.trunc(n) : 0;
}

// Create an unencrypted DataPacket from an input string.
// cryptoSuite is the handshake intent on AUTH: 0 = legacy, 1 = request v2.
// clientSessionId is this connection's `s<n>` log id; the board prints it as
// `s=<id>` on its own lines so one session can be filtered across all three
// layers. It is not authenticated (PROTOCOL.md, DataPacket).
export function createUnencryptedPacket(
    inputString: string,
    cryptoSuite = 0,
    clientSessionId = 0,
): Uint8Array<ArrayBuffer> {
    const encoder = new TextEncoder();
    const textData = encoder.encode(inputString); // Encode the input string into a byte array

    // protobuf packets
    const unencryptedPacket = create(ToothPacketPB.DataPacketSchema, {});
    unencryptedPacket.encryptedData = textData;
    unencryptedPacket.packetID = 1;
    unencryptedPacket.slowMode = true;
    unencryptedPacket.packetNumber = 1;
    unencryptedPacket.dataLen = textData.length;
    unencryptedPacket.tag = new Uint8Array(16); // Empty tag for unencrypted packet
    unencryptedPacket.iv = new Uint8Array(12); // Empty IV for unencrypted packet
    unencryptedPacket.cryptoSuite = cryptoSuite;
    // protoc-gen-es maps uint64 to bigint. 0/absent is the same wire state here:
    // the board prints `s=-` either way.
    if (clientSessionId > 0) unencryptedPacket.clientSessionId = BigInt(clientSessionId);

    return toBinary(ToothPacketPB.DataPacketSchema, unencryptedPacket);
}

// Return an EncryptedData packet containing a MousePacket
export function createMousePacket(x: number, y: number, leftClick = 0, rightClick = 0, middleClick = 0): EncryptedData {
    const frame = create(ToothPacketPB.FrameSchema, {});
    frame.x = Math.round(x);
    frame.y = Math.round(y);

    const mousePacket = create(ToothPacketPB.MousePacketSchema, {});

    mousePacket.frames = [frame];
    mousePacket.numFrames = 1;
    mousePacket.lClick = leftClick;
    mousePacket.rClick = rightClick;
    mousePacket.mClick = middleClick;

    const encryptedPacket = create(ToothPacketPB.EncryptedDataSchema, {
        packetType: ToothPacketPB.EncryptedData_PacketType.MOUSE,
        packetData: {
        case: "mousePacket",
        value: mousePacket,
        },
    });

    return encryptedPacket
}

// Return an EncryptedData packet containing a MousePacket
//
// Frames beyond MAX_MOUSE_FRAMES_PER_PACKET are dropped (oldest first) instead
// of producing a packet the firmware discards; clicks and wheel always survive
// because they are not part of the frame list.
export function createMouseStream(frames: MouseFrameLike[], leftClick = 0, rightClick = 0, middleClick = 0, scrollDelta = 0): EncryptedData {
    const mousePacket = create(ToothPacketPB.MousePacketSchema, {});

    const capped = frames.length > MAX_MOUSE_FRAMES_PER_PACKET
        ? frames.slice(frames.length - MAX_MOUSE_FRAMES_PER_PACKET)
        : frames;

    for (const frame of capped) {
        const pbFrame = create(ToothPacketPB.FrameSchema, {});
        pbFrame.x = Math.round(frame.x);
        pbFrame.y = Math.round(frame.y);
        mousePacket.frames.push(pbFrame);
    }

    mousePacket.numFrames = capped.length;
    mousePacket.lClick = toInt32(leftClick);
    mousePacket.rClick = toInt32(rightClick);
    mousePacket.mClick = toInt32(middleClick);
    // Wheel is an int32 on the wire. Fractional deltas (touchpad, Firefox's
    // line-based deltaMode) used to make the encoder throw and the scroll
    // report vanish; truncate to whole notches like the DOM path does.
    mousePacket.wheel = toInt32(scrollDelta);

    const encryptedPacket = create(ToothPacketPB.EncryptedDataSchema, {
        packetType: ToothPacketPB.EncryptedData_PacketType.MOUSE,
        packetData: {
        case: "mousePacket",
        value: mousePacket,
        },
    });

    return encryptedPacket
}

// Return an EncryptedData packet containing a KeyboardPacket
export function createKeyboardPacket(keyString: string): EncryptedData {

    const keyboardPacket = create(ToothPacketPB.KeyboardPacketSchema, {});
    keyboardPacket.message = keyString;
    keyboardPacket.length = keyString.length;

    const encryptedPacket = create(ToothPacketPB.EncryptedDataSchema, {
        packetType: ToothPacketPB.EncryptedData_PacketType.KEYBOARD_STRING,
        packetData: {
        case: "keyboardPacket",
        value: keyboardPacket,
        },
    });


    return encryptedPacket
}

export function createKeyboardStream(keyStrings: string | string[]): EncryptedData[] {
    // Handle both single string and array of strings
    const fullString = Array.isArray(keyStrings) ? keyStrings.join('') : keyStrings;

    const packets: EncryptedData[] = [];

    // Chunk by bytes, not UTF-16 units, and drop what the HID path cannot
    // type (see lib/hidText): the protobuf field is sized in bytes, so 100 CJK
    // characters used to overflow it and the firmware rejected the whole
    // packet instead of typing anything.
    for (const chunk of hidChunks(fullString)) {
        const keyboardPacket = create(ToothPacketPB.KeyboardPacketSchema, {});
        keyboardPacket.message = chunk;
        keyboardPacket.length = chunk.length;

        const encryptedPacket = create(ToothPacketPB.EncryptedDataSchema, {
            packetType: ToothPacketPB.EncryptedData_PacketType.KEYBOARD_STRING,
            packetData: {
                case: "keyboardPacket",
                value: keyboardPacket,
            },
        });

        packets.push(encryptedPacket);
    }

    return packets;
}

// Return an EncryptedData packet containing a KeycodePacket
export function createKeyCodePacket(keycode: Uint8Array): EncryptedData {
    const keycodePacket = create(ToothPacketPB.KeycodePacketSchema, {});
    keycodePacket.code = keycode;
    keycodePacket.length = keycode.length;

    const encryptedPacket = create(ToothPacketPB.EncryptedDataSchema, {
        packetType: ToothPacketPB.EncryptedData_PacketType.KEYBOARD_KEYCODE,
        packetData: {
        case: "keycodePacket",
        value: keycodePacket,
        },
    });

    return encryptedPacket;
}

// Return an EncryptedData packet containing a RenamePacket
export function createRenamePacket(newName: string): EncryptedData {
    const renamePacket = create(ToothPacketPB.RenamePacketSchema, {});
    renamePacket.message = newName;
    renamePacket.length = newName.length;

    const encryptedPacket = create(ToothPacketPB.EncryptedDataSchema, {
        packetType: ToothPacketPB.EncryptedData_PacketType.RENAME,
        packetData: {
        case: "renamePacket",
        value: renamePacket,
        },
    });

    return encryptedPacket;
}

// Return an EncryptedData packet containing a RenamePacket
export function createConsumerControlPacket(code: number): EncryptedData {
    const controlPacket = create(ToothPacketPB.ConsumerControlPacketSchema, {});
    controlPacket.code.push(code);
    controlPacket.length = 1;

    const encryptedPacket = create(ToothPacketPB.EncryptedDataSchema, {
        packetType: ToothPacketPB.EncryptedData_PacketType.CONSUMER_CONTROL,
        packetData: {
        case: "consumerControlPacket",
        value: controlPacket,
        },
    });

    return encryptedPacket;
}

// Return an EncryptedData packet containing a MouseJigglePacket
export function createMouseJigglePacket(enable: boolean): EncryptedData {
    const jigglePacket = create(ToothPacketPB.MouseJigglePacketSchema, {});
    jigglePacket.enable = enable;

    const encryptedPacket = create(ToothPacketPB.EncryptedDataSchema, {
        packetType: ToothPacketPB.EncryptedData_PacketType.COMPOSITE,
        packetData: {
        case: "mouseJigglePacket",
        value: jigglePacket,
        },
    });

    return encryptedPacket;
}

// ------------------------------------------------------------- files ------

function createFileEncryptedData(
    packetData: Extract<EncryptedData["packetData"], { case:
        | "fileBeginPacket"
        | "fileChunkPacket"
        | "fileEndPacket"
        | "fileAbortPacket"
        | "fileCapsRequest"
        | "fileClearRequest"
        | "fileFormatRequest" }>
): EncryptedData {
    return create(ToothPacketPB.EncryptedDataSchema, {
        packetType: ToothPacketPB.EncryptedData_PacketType.FILE_TRANSFER,
        packetData,
    });
}

/**
 * FILE_BEGIN. `sha256` may be null since firmware 0.17.0: the digest can travel
 * with FILE_END instead, and the firmware checks it after the whole file has
 * been written. The App hashes the whole file before BEGIN, so it has the
 * digest at this point and still sends it with FILE_END - that is the 0.17.0
 * shape, and sending it once keeps BEGIN small on a low-MTU link. It requires
 * firmware 0.17.0 precisely because 0.16.0 and older read this field and
 * reject the transfer without it.
 * `offset` resumes a staged transfer after a dropped link; 0 starts a new one.
 */
export function createFileBeginPacket(
    transferId: number,
    name: string,
    size: number,
    sha256: Uint8Array | null,
    mime: string,
    offset = 0
): EncryptedData {
    return createFileEncryptedData({
        case: "fileBeginPacket",
        value: create(ToothPacketPB.FileBeginPacketSchema, {
            transferId,
            name,
            size,
            sha256: sha256 ?? new Uint8Array(),
            mime,
            offset,
        }),
    });
}

export function createFileChunkPacket(
    transferId: number,
    offset: number,
    data: Uint8Array
): EncryptedData {
    return createFileEncryptedData({
        case: "fileChunkPacket",
        value: create(ToothPacketPB.FileChunkPacketSchema, {
            transferId,
            offset,
            data,
        }),
    });
}

/**
 * FILE_END. `sha256` carries the digest when FILE_BEGIN had none; passing null
 * leaves the field empty and the firmware verifies the digest from BEGIN.
 */
export function createFileEndPacket(
    transferId: number,
    sha256: Uint8Array | null = null,
): EncryptedData {
    return createFileEncryptedData({
        case: "fileEndPacket",
        value: create(ToothPacketPB.FileEndPacketSchema, {
            transferId,
            sha256: sha256 ?? new Uint8Array(),
        }),
    });
}

export function createFileAbortPacket(transferId: number): EncryptedData {
    return createFileEncryptedData({
        case: "fileAbortPacket",
        value: create(ToothPacketPB.FileAbortPacketSchema, { transferId }),
    });
}

/**
 * FILE_CAPS request. `streaming` tells firmware 0.17.0+ that this client
 * understands staged transfers and reports the staging area's maxFile; a
 * client that leaves it false keeps the PSRAM-sized ceiling its timeouts were
 * built for.
 */
export function createFileCapsRequest(streaming = true): EncryptedData {
    return createFileEncryptedData({
        case: "fileCapsRequest",
        value: create(ToothPacketPB.FileCapsRequestSchema, { streaming }),
    });
}

export function createFileClearRequest(): EncryptedData {
    return createFileEncryptedData({
        case: "fileClearRequest",
        value: create(ToothPacketPB.FileClearRequestSchema, {}),
    });
}

/**
 * Format the device's SD card. `confirm` is the user's second confirmation and
 * must be true; the firmware refuses the request without it. `secureErase`
 * asks the card to erase all blocks first, which can take minutes and is not a
 * guarantee on every card.
 */
export function createFileFormatRequest(secureErase: boolean): EncryptedData {
    return createFileEncryptedData({
        case: "fileFormatRequest",
        value: create(ToothPacketPB.FileFormatRequestSchema, {
            confirm: true,
            secureErase,
        }),
    });
}

export function unpackResponsePacket(responsePacketBytes: Uint8Array): ResponsePacket {
    // Deserialize the ResponsePacket from binary data
    return fromBinary(ToothPacketPB.ResponsePacketSchema, responsePacketBytes);
}

/**
 * Check if a device firmware version is compatible with supported versions
 * Supports exact matches, caret versions (^), and suffix validation
 * @param deviceFirmwareVersion - Device version string (e.g., "1.0.0" or "1.0.0-beta")
 * @param supportedFirmwareVersions - List of supported versions with optional "^" for >= matching and suffixes
 * @returns True if version is supported, false otherwise
 */
export function isVersionCompatible(deviceFirmwareVersion: string, supportedFirmwareVersions: string[] = []): boolean {
    // Extract base version (x.y.z) and suffix (anything after)
    const versionMatch = deviceFirmwareVersion.match(/^(\d+\.\d+\.\d+)(.*)/);

    if (!versionMatch) {
        console.error("Invalid firmware version format:", deviceFirmwareVersion);
        return false; // Invalid version format
    }

    const baseVersion = versionMatch[1];
    const suffix = versionMatch[2]; // Empty string if no suffix

    // Check for exact full version match
    if (supportedFirmwareVersions.includes(deviceFirmwareVersion)) {
        return true;
    }

    // If device has a suffix, the suffix must be explicitly supported
    if (suffix && !supportedFirmwareVersions.includes(suffix)) {
        return false;
    }

    // Check the base version
    // Exact match
    if (supportedFirmwareVersions.includes(baseVersion)) {
        return true;
    }

    // Check for caret versions (x.y.z^ means >= x.y.z)
    for (const supportedVersion of supportedFirmwareVersions) {
        if (supportedVersion.endsWith('^')) {
            const supportedBase = supportedVersion.slice(0, -1); // Remove the '^'
            if (isVersionGreaterOrEqual(baseVersion, supportedBase)) {
                return true;
            }
        }
    }

    return false;
}

/**
 * Compare semantic versions (x.y.z format)
 * @returns True if version1 >= version2
 */
function isVersionGreaterOrEqual(version1: string, version2: string): boolean {
    const v1 = version1.split('.').map(Number);
    const v2 = version2.split('.').map(Number);

    for (let i = 0; i < 3; i++) {
        if (v1[i] > v2[i]) return true;
        if (v1[i] < v2[i]) return false;
    }

    return true; // Versions are equal
}

// First firmware version this build can talk to at all.
//
// 0.17.0 is the floor because the file-transfer path depends on it: the App
// sends resume offsets and an END-carried digest, and it requests the staging
// ceiling through FileCapsRequest.streaming. None of that exists in earlier
// firmware, so a device below the floor would fail at the first FILE_BEGIN -
// or, worse, report the PSRAM-sized maxFile the App's staging code does not
// expect. Rather than probe features per connection, the App states one range
// and refuses the link below it; the Files view then names the upgrade.
//
// It is a floor, not a pin: `supportedFirmwareVersions` appends `^`, which
// accepts anything newer.
export const MIN_FIRMWARE_VERSION = "0.17.0";

// First firmware version that answers a VERIFY packet with PONG.
// Older firmware silently drops VERIFY, so sending it there would only
// trip the verification timeout and false-positive a key mismatch.
export const VERIFY_MIN_FIRMWARE_VERSION = "0.10.0";

/**
 * True when the firmware is known to support the VERIFY/PONG exchange.
 */
export function supportsVerify(firmwareVersion: string): boolean {
    return isVersionCompatible(firmwareVersion, [`${VERIFY_MIN_FIRMWARE_VERSION}^`]);
}

/**
 * Build the encrypted VERIFY payload: a 16-byte random nonce the firmware
 * echoes back in a PONG ResponsePacket when decryption succeeds.
 */
export function createVerifyPacket(nonce: Uint8Array, transcriptHash?: Uint8Array): EncryptedData {
    const verifyPacket = create(ToothPacketPB.VerifyPacketSchema, {});
    verifyPacket.nonce = nonce;
    if (transcriptHash) verifyPacket.transcriptHash = transcriptHash;

    return create(ToothPacketPB.EncryptedDataSchema, {
        // No dedicated PacketType value exists (same as mouseJigglePacket);
        // the firmware dispatches on the oneof, not on packetType
        packetType: ToothPacketPB.EncryptedData_PacketType.COMPOSITE,
        packetData: {
            case: "verifyPacket",
            value: verifyPacket,
        },
    });
}
