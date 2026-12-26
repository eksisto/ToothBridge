import {
    createContext,
    useContext,
    useState,
    useRef,
    useMemo,
    useCallback,
    useEffect,
} from "react";
import type { RefObject, ReactNode } from "react";
import i18n from "../i18n";
import { notifyPacketSent } from "../lib/appEvents";
import { keyExists, loadBase64, saveBase64, deleteBase64 } from "../services/localSecurity/EncryptedStorage";
import { ECDHContext, invertKeyCase } from "./ECDHContext";
import {
    createUnencryptedPacket,
    unpackResponsePacket,
    createVerifyPacket,
    supportsVerify,
    isVersionCompatible,
    MIN_FIRMWARE_VERSION,
    createFileBeginPacket,
    createFileChunkPacket,
    createFileEndPacket,
    createFileAbortPacket,
    createFileCapsRequest,
    createFileClearRequest,
    createFileFormatRequest,
} from "../services/packetService/packetFunctions";
import { parseFileCaps, type FileCaps } from "../services/fileTransfer/caps";
import { parseFileFormatted, type FormatResult } from "../services/fileTransfer/format";
import { FORMAT_TIMEOUT_MS } from "../services/fileTransfer/timeouts";
import { sha256Slices } from "../services/fileTransfer/sha256";
import { PacketQueue } from "../services/packetService/PacketQueue";
import { CAPS, HandshakeReassembler, HANDSHAKE_TYPE, hasCapability, writeHandshakeFragment } from "../services/packetService/handshake";
import {
    chooseHandshake,
    classifyPairingLabel,
    clearKnownCaps,
    encapsulate,
    loadKnownCaps,
    PairingCodeMismatchError,
    saveKnownCaps,
    PAIRING_LABEL_LEGACY,
    PAIRING_LABEL_PENDING,
    PAIRING_LABEL_SCHEME,
} from "../services/packetService/v2";
import type { HandshakeIntent } from "../services/packetService/v2";
import { chooseAuthPayload } from "../services/packetService/auth";
import {
    IDENTITY_CHUNK_UUIDS,
    identityCommitment,
    BoardIdentityChangedError,
    chooseV3HandshakeFragmentBytes,
    parseIdentityPackage,
    readFirstIdentityChunk,
    supportsPqcIdentity,
    V3_CONSERVATIVE_FRAGMENT_BYTES,
    V3_HANDSHAKE_TYPE,
    V3_MIN_FRAGMENT_BYTES,
    V3_PROTOCOL,
} from "../services/packetService/v3";
import {
    createTransport,
    SERVICE_UUID,
    PACKET_CHARACTERISTIC_UUID,
    SEMAPHORE_CHARACTERISTIC_UUID,
} from "../services/transport";
import type { Transport, DiscoveredDevice } from "../services/transport";
import {
    connectionFailure,
    formatFailure,
    reportedFailure,
} from "../services/connection/failure";
import type {
    ConnectionFailure,
    FailureDetail,
    FailureStep,
    ReportedFailureStep,
} from "../services/connection/failure";
import { lastFailureOf } from "../services/connection/lastFailure";
import type { LastFailure } from "../services/connection/lastFailure";
import { toBinary, fromBinary } from "@bufbuild/protobuf";
import { getErrorMessage } from "../lib/utils";
import { diag, setDiagnosticSession } from "../lib/diagnostics";
import { truncateUtf8, truncateFileName } from "../lib/utf8";
import {
    ACK_TIMEOUT_MS,
    BEGIN_TIMEOUT_MS,
    storeTimeoutMs,
} from "../services/fileTransfer/timeouts";
import {
    FileTransferCancelledError,
    FileTransferError,
    fileErrorToError,
    isStaleFileError,
    parseFileError,
} from "../services/fileTransfer/errors";

import * as ToothPacketPB from '../services/packetService/toothpacket/toothpacket_pb.js';
import type { DataPacket, EncryptedData } from '../services/packetService/toothpacket/toothpacket_pb.js';

// The connected device as exposed to the UI. Named for the old GATT
// characteristic field it replaces; consumers only use it as a
// "connection exists" guard and read `.name` / `.macAddress`.
export type ClipboardDevice = {
    id: string;
    name: string | null;
    macAddress: string;
};

/** Why a link is torn down. Only the `lost` case is a fault worth a warning. */
type SessionEnd = "lost" | "requested";

export const ConnectionStatus = {
    disconnected: 0,
    ready: 1,
    connected: 2,
    unsupported: 3,
    verifying: 4, // keys derived, VERIFY sent, waiting for PONG
    mismatch: 5,  // DECRYPT_FAILED received or verification timed out
    scanning: 6,  // desktop: scanning for advertising devices (no UI feedback from a native picker)
    downgrade: 7, // device previously advertised v2 but no longer does; refuse v1
    legacyPairing: 8, // pairing predates the device's SHA-256 label migration; re-pair
    hostMtuTooSmall: 9, // this host's ATT MTU cannot carry a suite-2 fragment
    handshakeFailed: 10, // suite-2/v2 handshake did not complete (link drop, stale fragments); reconnect, not re-pair
} as const;
export type ConnectionStatus = typeof ConnectionStatus[keyof typeof ConnectionStatus];

// Statuses that carry a `failure`. Only failConnection() writes them, so the
// status and its attribution cannot drift apart.
const FAILURE_STATUSES = [
    ConnectionStatus.mismatch,
    ConnectionStatus.handshakeFailed,
    ConnectionStatus.hostMtuTooSmall,
    ConnectionStatus.legacyPairing,
] as const;
type FailureStatus = typeof FAILURE_STATUSES[number];

/** True when the UI renders this status from `failure` instead of a fixed text. */
export function isFailureStatus(status: ConnectionStatus): boolean {
    return (FAILURE_STATUSES as readonly ConnectionStatus[]).includes(status);
}

// How long to wait for a PONG after sending a VERIFY packet before
// declaring a key mismatch
const VERIFY_TIMEOUT_MS = 3000;

// How long the desktop scan waits for advertising devices
const SCAN_TIMEOUT_MS = 5000;

// Backstop for the `scanning` state: the browser device picker has no timeout,
// and a cancelled picker used to leave the UI stuck on "Scanning…" forever.
const SCAN_STATE_TIMEOUT_MS = 15000;

// FILE_CAPS layout and its v2 extension live in services/fileTransfer/caps.ts,
// where they are unit-tested without a BLE stack. Re-exported here because the
// views already import the type from this module.
export type { FileCaps };

export type FilePhase = "hashing" | "sending" | "storing";

export interface FileProgress {
    sent: number;
    total: number;
    phase: FilePhase;
}

// Web Bluetooth rejects a write larger than ATT MTU - 3. Chrome reports this
// as NotSupportedError; other hosts use a message. Only these errors are
// mapped to hostMtuTooSmall, so a disconnect is still reported as a mismatch.
function isMtuWriteRejection(error: unknown): boolean {
    if (typeof DOMException !== "undefined" && error instanceof DOMException) {
        if (error.name === "NotSupportedError") return true;
    }
    const message = getErrorMessage(error).toLowerCase();
    return /mtu|too (long|large)|exceed|invalid attribute|maximum (length|size)/.test(message);
}

interface VoidWaiter {
    resolve: () => void;
    reject: (error: Error) => void;
}

/** A non-zero transfer id; zero means "no transfer" on both sides. */
function randomTransferId(): number {
    const random = crypto.getRandomValues(new Uint32Array(1))[0] >>> 0;
    return random === 0 ? 1 : random;
}

interface CapsWaiter {
    resolve: (caps: FileCaps) => void;
    reject: (error: Error) => void;
}

interface ClearWaiter {
    resolve: (ok: boolean) => void;
    reject: (error: Error) => void;
}

interface FormatWaiter {
    resolve: (result: FormatResult) => void;
    reject: (error: Error) => void;
}

interface AckWaiter {
    min: number;
    resolve: () => void;
    reject: (error: Error) => void;
}

interface ReadySignal {
    promise: Promise<void> | null;
    resolve: (() => void) | null;
}

export interface BLEContextValue {
    device: ClipboardDevice | null;
    server: Transport | null;
    pktCharacteristic: ClipboardDevice | null;
    status: ConnectionStatus;
    // Why the last connection attempt failed, when `status` is one of
    // mismatch / handshakeFailed / hostMtuTooSmall. Null on a fresh link.
    failure: ConnectionFailure | null;
    // The last failed connection, kept after the link that produced it is gone
    // (sessionLost clears `failure`). Cleared when a connection starts, when a
    // link reaches ready, or when the user dismisses it.
    lastFailure: LastFailure | null;
    dismissFailure: () => void;
    // ResponsePacket.caps from CHALLENGE; 0 means v1 firmware. Bit flags live
    // in services/packetService/handshake.ts (CAPS).
    caps: number;
    connectToDevice: () => Promise<void>;
    // Close the current link (the upstream cleanup path BLEContext already
    // runs on an unexpected disconnect). No-op when nothing is connected.
    disconnect: () => Promise<void>;
    readyToReceive: RefObject<ReadySignal>;
    sendEncrypted: (inputPayload: unknown, prefix?: number) => Promise<boolean>;
    sendUnencrypted: (inputString: string, cryptoSuite?: number) => Promise<void>;
    // Forget the v2 capability pin after a user-initiated re-pair.
    forgetKnownCaps: (macAddress: string) => void;
    // Suite-2 pairing. Resolves false when the device exposes no identity
    // chunks (pre-batch-5 firmware); the caller then uses the legacy flow.
    pairPqcDevice: (commitment: string) => Promise<boolean>;
    retryVerify: () => void;
    lastSendError: string | null;
    dismissSendError: () => void;
    // File transfer over the existing encrypted BLE channel. Firmware >= 0.11.0.
    fileCaps: FileCaps | null;
    requestFileCaps: () => Promise<FileCaps | null>;
    sendFile: (file: File, caps: FileCaps, onProgress?: (p: FileProgress) => void) => Promise<void>;
    // Abort the in-flight transfer, if any. No-op when nothing is sending.
    cancelFileTransfer: () => void;
    clearUploads: () => Promise<boolean>;
    // Format the device's SD card. Resolves when FILE_FORMATTED arrives; the
    // firmware has already re-enumerated USB by then. Rejects on timeout or
    // disconnect, so the caller can tell "not done" from "done and failed".
    formatSd: (secureErase: boolean) => Promise<FormatResult>;
    // True while a file is being sent/stored; the navbar disables input views
    // so the firmware's keyboard task is not active across the USB re-enum.
    fileTransferActive: boolean;
    // Desktop-only: scan found several devices and is waiting for the user to
    // pick one (the web host uses the browser's own device picker)
    scanChoices: DiscoveredDevice[] | null;
    selectDevice: (id: string) => void;
    cancelDeviceSelection: () => void;
    // Version the device reported when it did not satisfy the supported range,
    // or null when the link is fine. Lets a view name the floor to reach
    // instead of showing "unsupported" without a target.
    unsupportedFirmwareVersion: string | null;
}

export const BLEContext = createContext<BLEContextValue | null>(null);
export const useBLEContext = () => useContext(BLEContext);
// Supported firmware versions for the compatibility check at CHALLENGE time.
// The floor itself lives in packetFunctions.ts next to the version helpers, so
// it is unit-tested without mounting a React provider; this list is what the
// provider passes to the check.
export { MIN_FIRMWARE_VERSION };
export const supportedFirmwareVersions = [`${MIN_FIRMWARE_VERSION}^`];

export function BLEProvider({ children }: { children: ReactNode }) {

    // BLE Connection Variables
    const [status, setStatus] = useState<ConnectionStatus>(ConnectionStatus.disconnected); // 0 = disconnected, 1 = connected & paired, 2 = connected & not paired
    // Two-level attribution of the last failed connection: `category` drives
    // the UI copy and its actions, `step` names the branch that failed.
    const [failure, setFailure] = useState<ConnectionFailure | null>(null);
    const [lastFailure, setLastFailure] = useState<LastFailure | null>(null);
    const [device, setDevice] = useState<ClipboardDevice | null>(null);
    const [scanChoices, setScanChoices] = useState<DiscoveredDevice[] | null>(null);
    const [transport, setTransport] = useState<Transport | null>(null);
    // Capability bitfield from the latest CHALLENGE (0 for v1 firmware)
    const [caps, setCaps] = useState(0);

    // VERIFY/PONG state: nonce of the in-flight VERIFY packet and its timeout timer
    const verifyNonceRef = useRef<Uint8Array | null>(null);
    const verifyTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
    // Transcript hash the current VERIFY must echo (v2/suite-2 only). A retry
    // without it cannot be checked by the board.
    const verifyTranscriptRef = useRef<Uint8Array | null>(null);
    const verifyNeedsTranscriptRef = useRef(false);
    // Bumped on every connect and every teardown. Timers and async key setup
    // that were armed for an older link must not touch the current session.
    const connectionGenerationRef = useRef(0);
    // Send-failure toast is shown at most once per connection
    const sendErrorShownRef = useRef(false);
    const [lastSendError, setLastSendError] = useState<string | null>(null);

    /**
     * Log a failed step without touching the link state. Used by branches that
     * are not a connection failure (a wrong pairing code keeps the link up) and
     * by a fatal branch that fires after teardown, where the UI already moved on.
     */
    const logFailure = useCallback((step: FailureStep, detail?: FailureDetail): void => {
        diag("error", "ble", formatFailure(connectionFailure(step, detail)));
    }, []);

    const transportRef = useRef<Transport | null>(null);
    // `s<n>` Rust assigned to this link. AUTH carries it so the board's UART
    // lines can be filtered by the same key as [ble] and [web]
    // (docs/OBSERVABILITY.md). It is a log correlation id: no protocol branch
    // may read it. Lives as long as the link and is cleared with it.
    const sessionIdRef = useRef<number | null>(null);
    // Name of the device that most recently connected. Deliberately NOT cleared
    // on teardown: the "last failure" banner renders after `device` is gone and
    // has to say which device failed.
    const failureDeviceNameRef = useRef<string | null>(null);
    // Two connect clicks in the same tick both read `disconnected` from the
    // render that created them; without this the second opened a second
    // transport and stacked a second set of listeners.
    const connectInFlightRef = useRef(false);
    // Cleanup handler installed by the current session; disconnect() invokes it
    // after closing the link so the same teardown runs for user-initiated and
    // unexpected disconnects. The reason only picks the log level: a link the
    // user closed is not a fault and must not read like one.
    const sessionLostRef = useRef<((reason: SessionEnd) => void) | null>(null);

    const {
        loadKeys,
        createEncryptedPackets,
        resetSession,
        hasPqcIdentity,
        createPqcIdentity,
        loadPqcIdentity,
        commitPqcIdentity,
        discardPendingPqcIdentity,
        pqcIdentityLabel,
        createPlaintextHandshakePackets,
        finishV3Handshake,
        prepareV2Handshake,
        decryptHandshakeBytes,
        createV2KemCtPackets,
        finishV2Handshake,
    } = useContext(ECDHContext)!;
    const readyToReceive = useRef<ReadySignal>({ promise: null, resolve: null });

    // Serializes packet-level writes so mouse, keyboard, VERIFY and handshake
    // packets never interleave on the characteristic. File transfer
    // (sendFilePayload and the chunk batches in sendFile) intentionally bypasses
    // this queue: its chunks are self-contained and addressed by offset, and
    // keeping 8 writes in flight is what sustains throughput.
    const sendChainRef = useRef<Promise<void>>(Promise.resolve());
    function enqueueSend<T>(task: () => Promise<T>): Promise<T> {
        const next = sendChainRef.current.then(task, task);
        sendChainRef.current = next.then(() => undefined, () => undefined);
        return next;
    }
    // Handshake fragments still write directly through writeHandshakeFragment
    // (write-with-response when available); put them through the same chain.
    function writeHandshakeFragmentQueued(tp: Transport, bytes: Uint8Array): Promise<void> {
        return enqueueSend(() => writeHandshakeFragment(tp, PACKET_CHARACTERISTIC_UUID, bytes));
    }
    // KEM_PUB fragments arrive on the response characteristic; reuse the
    // handshake reassembler (transport limits live in packetService/handshake).
    // useMemo keeps the 8 KiB buffer from being reallocated on every render.
    const handshakeReassembler = useMemo(() => new HandshakeReassembler(), []);
    // Notifications reach the handler without ordering guarantees beyond the
    // BLE stack's own queue. The v2 path awaits WebCrypto decryption before
    // pushing, so two fragments could otherwise be applied out of order and
    // void the message. Both handshake consumers run through this chain, which
    // keeps them strictly serial.
    const handshakeFragmentQueue = useRef<Promise<void>>(Promise.resolve());

    // v2 handshake state. `caps` is mirrored in a ref because the notify
    // callback closes over the values from connect time.
    const capsRef = useRef(0);
    const knownCapsRef = useRef(0);
    const v2IntentRef = useRef(false);
    const v2StateRef = useRef<"idle" | "waiting-pub" | "waiting-pong">("idle");
    const v2SaltRef = useRef<Uint8Array<ArrayBuffer> | null>(null);
    const v2KemPubFragmentSizeRef = useRef(0);
    // Barrier so KEM_PUB notifications that arrive while loadKeys()/HKDF are
    // still running wait for K0 instead of failing decryption.
    const v2ReadyRef = useRef<Promise<void>>(Promise.resolve());
    const v2TimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

    // Suite-2 handshake state. The board's KEM_PUB and BOARD_SIG arrive as
    // plaintext HANDSHAKE_FRAGMENT notifications; KEM_CT and CLIENT_SIG go out
    // as plaintext HANDSHAKE_PACKETs. No ECDH material is involved.
    const v3IntentRef = useRef(false);
    const v3StateRef = useRef<"idle" | "waiting-board" | "waiting-pong">("idle");
    const v3SaltRef = useRef<Uint8Array<ArrayBuffer> | null>(null);
    const v3KemPubRef = useRef<Uint8Array | null>(null);
    const v3BoardSigRef = useRef<Uint8Array | null>(null);
    // Board identity package read on this connection. It is compared with the
    // package pinned at pairing and binds the transcript to the current one.
    const v3BoardPackageRef = useRef<Uint8Array | null>(null);
    const v3KemPubFragmentSizeRef = useRef(0);
    // Fragment size we use for our own messages. Fixed at the first send from
    // the board's announcement, the host's MTU, or the conservative 104 B
    // fallback so all three client messages use the same size.
    const v3ClientFragmentSizeRef = useRef(0);
    const v3TimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

    // File transfer state. Only one transfer is active at a time; the Files
    // view serializes uploads. Waiter refs are resolved by the notify handler.
    const [fileCaps, setFileCaps] = useState<FileCaps | null>(null);
    const [unsupportedFirmwareVersion, setDeviceFirmwareVersion] = useState<string | null>(null);
    const [fileTransferActive, setFileTransferActive] = useState(false);
    const fileCapsWaiter = useRef<CapsWaiter | null>(null);
    const fileBeginWaiter = useRef<VoidWaiter | null>(null);
    const fileDoneWaiter = useRef<VoidWaiter | null>(null);
    const fileClearWaiter = useRef<ClearWaiter | null>(null);
    const fileFormatWaiter = useRef<FormatWaiter | null>(null);
    const fileAckRef = useRef<{ received: number; waiters: AckWaiter[] }>({
        received: 0,
        waiters: [],
    });
    const fileXferIdRef = useRef(0);
    // Offset the firmware confirmed in its BEGIN ACK. A resume may be honored
    // with a smaller offset than the app asked for; this is the one to use.
    const fileBeginOffsetRef = useRef(0);
    // Staged transfer a retry can continue, keyed by file identity. Kept after
    // a failure (a disconnect is resumable) and cleared on success or cancel.
    const fileResumeRef = useRef<{ key: string; transferId: number; offset: number } | null>(null);
    // Set by Cancel. The hashing pass cannot be interrupted from outside, so it
    // checks this between slices; once the send loop starts, the waiters it
    // already rejected are what ends the transfer.
    const fileCancelRef = useRef(false);

    // Send a text string as a byte array without encryption. On AUTH,
    // cryptoSuite is the handshake intent (0 = v1, 1 = request v2).
    const sendUnencrypted = (inputString: string, cryptoSuite = 0): Promise<void> => {
        // cryptoSuite on AUTH is the handshake intent: 0 = v1,
        // 1 = request v2, 2 = request suite 2.
        if (cryptoSuite === 1) v2IntentRef.current = true;
        if (cryptoSuite === 2) v3IntentRef.current = true;
        const packetData = createUnencryptedPacket(inputString, cryptoSuite, sessionIdRef.current ?? 0);
        const tp = transportRef.current;
        return enqueueSend(async () => {
            try {
                if (!tp) throw new Error("Not connected");
                await tp.write(PACKET_CHARACTERISTIC_UUID, packetData);
            } catch (error) {
                // At ATT MTU 23..156 the AUTH packet itself does not fit. Report
                // the link limit instead of leaving the UI on "connected" with no
                // CHALLENGE ever arriving. The helper also writes the pairing label
                // and the v1 public key, so the step names the plaintext write, not
                // AUTH. A non-MTU write failure keeps the old behaviour (no status
                // change) but still leaves a structured line.
                if (isMtuWriteRejection(error)) {
                    const mtu = tp?.mtu();
                    failMtuTooSmall("handshake.tx.plaintext_mtu_rejected", mtu ? { mtu } : undefined);
                } else {
                    logFailure("handshake.tx.plaintext_failed", { reason: getErrorMessage(error) });
                }
            }
        });
    };

    // Encrypt and send untyped data stream (string, array, etc.) with a random IV and GCM tag added, chunk data if too large
    // inputPayload can be a single payload or an array of payloads
    // Uses a FIFO queue where encryption produces packets and sending consumes them concurrently
    // (encoding into protobuf must be done by the calling function)
    //
    // Resolves false when no packet was sent (no link) or the send failed; the
    // input path relies on that to keep its buffer for a retry. Callers that
    // need failure details use sendFilePayload(), which throws.
    const sendEncrypted = (inputPayload: unknown, prefix = 0): Promise<boolean> => {
        const tp = transportRef.current;
        if (!tp) return Promise.resolve(false);
        return enqueueSend(() => sendEncryptedNow(tp, inputPayload, prefix));
    };

    const sendEncryptedNow = async (tp: Transport, inputPayload: unknown, prefix: number): Promise<boolean> => {
        // Create a packet queue to hold encrypted packets before sending
        const packetQueue = new PacketQueue<DataPacket>();

        try {
            // Determine if input is an array or single payload
            const payloads = Array.isArray(inputPayload) ? inputPayload : [inputPayload];

            // Producer: Encrypt payloads and enqueue them
            const producerTask = (async () => {
                try {
                    for (const payload of payloads) {
                        // inputPayload is intentionally untyped at this boundary (string, Uint8Array,
                        // or protobuf EncryptedData depending on caller); the actual encoding into
                        // EncryptedData is the calling function's responsibility, per the comment above.
                        for await (const packet of createEncryptedPackets(0, payload as EncryptedData, true, prefix)) {
                            packetQueue.enqueue(packet);
                        }
                    }
                } finally {
                    packetQueue.finish();
                }
            })();

            // Consumer: Dequeue and send packets
            const consumerTask = (async () => {
                while (true) {
                    const packet = await packetQueue.dequeue();
                    if (packet === null) break;

                    // Each packet is a ToothBridge DataPacket object with encryptedData component
                    await tp.write(
                        PACKET_CHARACTERISTIC_UUID,
                        toBinary(ToothPacketPB.DataPacketSchema, packet)
                    );
                    notifyPacketSent();
                }
            })();

            // Wait for both producer and consumer to complete
            await Promise.all([producerTask, consumerTask]);
            return true;

        } catch (error) {
            console.error("Error sending encrypted packet", error);
            // Surface the first failure per connection — sends are otherwise silent
            if (!sendErrorShownRef.current) {
                sendErrorShownRef.current = true;
                setLastSendError(i18n.t("ble.sendFailed", { message: getErrorMessage(error) }));
            }
            return false;
        }
    };

    const failFileWaiters = (message: string) => {
        const error = new Error(message);
        fileCapsWaiter.current?.reject(error);
        fileCapsWaiter.current = null;
        fileBeginWaiter.current?.reject(error);
        fileBeginWaiter.current = null;
        fileDoneWaiter.current?.reject(error);
        fileDoneWaiter.current = null;
        fileClearWaiter.current?.reject(error);
        fileClearWaiter.current = null;
        fileFormatWaiter.current?.reject(error);
        fileFormatWaiter.current = null;
        for (const waiter of fileAckRef.current.waiters) waiter.reject(error);
        fileAckRef.current.waiters = [];
    };

    // Strict encrypted sender for file control/chunk packets: unlike
    // sendEncrypted(), errors are thrown so the transfer can fail cleanly.
    const sendFilePayload = useCallback(async (payload: EncryptedData): Promise<void> => {
        const tp = transportRef.current;
        if (!tp) throw new Error("Not connected");
        for await (const packet of createEncryptedPackets(0, payload, false, 0)) {
            await tp.write(
                PACKET_CHARACTERISTIC_UUID,
                toBinary(ToothPacketPB.DataPacketSchema, packet)
            );
        }
    }, [createEncryptedPackets]);

    const requestFileCaps = useCallback(async (): Promise<FileCaps | null> => {
        if (status !== ConnectionStatus.ready) return null;

        return new Promise<FileCaps | null>((resolve, reject) => {
            let settled = false;
            let timer: ReturnType<typeof setTimeout> | null = null;
            const finish = (caps: FileCaps | null) => {
                if (settled) return;
                settled = true;
                if (timer) clearTimeout(timer);
                fileCapsWaiter.current = null;
                resolve(caps);
            };
            const fail = (error: Error) => {
                if (settled) return;
                settled = true;
                if (timer) clearTimeout(timer);
                fileCapsWaiter.current = null;
                reject(error);
            };

            fileCapsWaiter.current = { resolve: finish, reject: fail };
            timer = setTimeout(() => finish(null), 3000);
            sendFilePayload(createFileCapsRequest()).catch(fail);
        });
    }, [status, sendFilePayload]);

    const clearUploads = useCallback(async (): Promise<boolean> => {
        if (status !== ConnectionStatus.ready) return false;

        return new Promise<boolean>((resolve, reject) => {
            let settled = false;
            let timer: ReturnType<typeof setTimeout> | null = null;
            const finish = (ok: boolean) => {
                if (settled) return;
                settled = true;
                if (timer) clearTimeout(timer);
                fileClearWaiter.current = null;
                if (ok) void requestFileCaps();
                resolve(ok);
            };
            const fail = (error: Error) => {
                if (settled) return;
                settled = true;
                if (timer) clearTimeout(timer);
                fileClearWaiter.current = null;
                reject(error);
            };

            fileClearWaiter.current = { resolve: finish, reject: fail };
            timer = setTimeout(() => fail(new Error("Clear timeout")), 15000);
            sendFilePayload(createFileClearRequest()).catch(fail);
        });
    }, [status, sendFilePayload, requestFileCaps]);

    const formatSd = useCallback(async (secureErase: boolean): Promise<FormatResult> => {
        if (status !== ConnectionStatus.ready) {
            throw new Error("Device not ready");
        }
        return new Promise<FormatResult>((resolve, reject) => {
            let settled = false;
            let timer: ReturnType<typeof setTimeout> | null = null;
            const settle = (fn: () => void) => {
                if (settled) return;
                settled = true;
                if (timer) clearTimeout(timer);
                fileFormatWaiter.current = null;
                fn();
            };

            fileFormatWaiter.current = {
                resolve: (result) => settle(() => resolve(result)),
                reject: (error) => settle(() => reject(error)),
            };
            // A secure erase can run for minutes and the firmware answers only
            // when the volume is back. The Files view shows a progress note in
            // the meantime instead of a spinner that implies seconds.
            timer = setTimeout(
                () => settle(() => reject(new Error("Format timeout"))),
                FORMAT_TIMEOUT_MS
            );
            sendFilePayload(createFileFormatRequest(secureErase)).catch((error) =>
                settle(() => reject(error))
            );
        });
    }, [status, sendFilePayload]);

    const sendFile = useCallback(async (
        file: File,
        caps: FileCaps,
        onProgress?: (p: FileProgress) => void
    ): Promise<void> => {
        if (status !== ConnectionStatus.ready) {
            throw new FileTransferError("deviceNotReady", "Device not ready");
        }
        const tp = transportRef.current;
        if (!tp) throw new FileTransferError("notConnected", "Not connected");
        if (file.size <= 0) throw new FileTransferError("emptyFile", "File is empty");
        if (caps.maxFile <= 0) {
            throw new FileTransferError("unavailable", "Device file transfer is not available");
        }
        if (caps.maxChunk <= 0) {
            throw new FileTransferError("linkTooSmall", "BLE link MTU is too small for file transfer");
        }
        if (file.size > caps.maxFile) {
            throw new FileTransferError(
                "fileTooLarge",
                `File is too large for the device (max ${caps.maxFile} bytes)`,
                { max: caps.maxFile },
            );
        }

        // Resume bookkeeping. A retry of the same file after a dropped link
        // continues the transfer the firmware staged: same transfer id, from
        // the last offset the firmware acknowledged. A different file, or a
        // fresh install of this module, starts from zero.
        const resumeKey = `${file.name}|${file.size}|${file.lastModified}`;
        const pending = fileResumeRef.current;
        const resuming = pending !== null && pending.key === resumeKey && pending.offset > 0;
        const transferId = resuming && pending !== null
            ? pending.transferId
            : randomTransferId();

        // FileBeginPacket must fit in a single ATT write. Measured serialized
        // sizes: 120 B name + 40 B mime = 271 B (MTU 517), 64 + 24 = 199 B
        // (MTU 256), 32 + 0 = 138 B (MTU 160). Keep low-MTU links usable
        // instead of letting the begin packet overflow the ATT payload.
        // These are content byte counts: the firmware arrays are 121/41 wide
        // so they hold 120/40 bytes plus the NUL (shared/toothpacket.options).
        const maxNameBytes = caps.mtu >= 400 ? 120 : caps.mtu >= 240 ? 64 : 32;
        const maxMimeBytes = caps.mtu >= 400 ? 40 : caps.mtu >= 240 ? 24 : 0;
        const safeName = truncateFileName(file.name || "file.bin", maxNameBytes);
        const mime = truncateUtf8(file.type || "", maxMimeBytes);

        fileXferIdRef.current = transferId;
        fileAckRef.current = { received: 0, waiters: [] };
        fileBeginOffsetRef.current = 0;

        const waitForAck = (min: number, timeoutMs: number) =>
            new Promise<void>((resolve, reject) => {
                const state = fileAckRef.current;
                if (state.received >= min) {
                    resolve();
                    return;
                }
                let settled = false;
                let timer: ReturnType<typeof setTimeout> | null = null;
                const waiter: AckWaiter = {
                    min,
                    resolve: () => {
                        if (settled) return;
                        settled = true;
                        if (timer) clearTimeout(timer);
                        resolve();
                    },
                    reject: (error) => {
                        if (settled) return;
                        settled = true;
                        if (timer) clearTimeout(timer);
                        reject(error);
                    },
                };
                timer = setTimeout(() => waiter.reject(new Error("Chunk ACK timeout")), timeoutMs);
                state.waiters.push(waiter);
            });

        const waitForBegin = () =>
            new Promise<void>((resolve, reject) => {
                let settled = false;
                let timer: ReturnType<typeof setTimeout> | null = null;
                const waiter: VoidWaiter = {
                    resolve: () => {
                        if (settled) return;
                        settled = true;
                        if (timer) clearTimeout(timer);
                        resolve();
                    },
                    reject: (error) => {
                        if (settled) return;
                        settled = true;
                        if (timer) clearTimeout(timer);
                        reject(error);
                    },
                };
                fileBeginWaiter.current = waiter;
                timer = setTimeout(() => waiter.reject(new Error("File begin timeout")), BEGIN_TIMEOUT_MS);
            });

        const waitForDone = () =>
            new Promise<void>((resolve, reject) => {
                let settled = false;
                let timer: ReturnType<typeof setTimeout> | null = null;
                const waiter: VoidWaiter = {
                    resolve: () => {
                        if (settled) return;
                        settled = true;
                        if (timer) clearTimeout(timer);
                        resolve();
                    },
                    reject: (error) => {
                        if (settled) return;
                        settled = true;
                        if (timer) clearTimeout(timer);
                        reject(error);
                    },
                };
                fileDoneWaiter.current = waiter;
                // The store step copies the staged file into UPLOADS/ (or
                // writes the PSRAM buffer), so this budget scales with the
                // file: timeouts.ts.
                timer = setTimeout(
                    () => waiter.reject(new Error("File store timeout")),
                    storeTimeoutMs(file.size)
                );
            });

        // Sends FILE_BEGIN and waits for its ACK. Returns the offset the
        // firmware will continue from: 0 for a new transfer, or the staged
        // offset for a resume (which is never larger than what was asked).
        const sendBegin = async (offset: number): Promise<number> => {
            const begin = waitForBegin();
            await sendFilePayload(
                createFileBeginPacket(transferId, safeName, file.size, null, mime, offset)
            );
            await begin;
            return fileBeginOffsetRef.current;
        };

        setFileTransferActive(true);
        fileCancelRef.current = false;
        let stored = false;
        try {
            // Hash the file in bounded slices before BEGIN. Web Crypto cannot
            // hash incrementally, and a resume covers a prefix this browser
            // will not read again, so the digest has to come from one pass over
            // the file rather than from the bytes actually sent. The slice
            // callback is also the only place Cancel can stop this pass.
            onProgress?.({ sent: 0, total: file.size, phase: "hashing" });
            const sha = await sha256Slices(
                file.size,
                (start, end) => file.slice(start, end).arrayBuffer(),
                undefined,
                (hashed) => {
                    if (fileCancelRef.current) throw new FileTransferCancelledError();
                    onProgress?.({ sent: hashed, total: file.size, phase: "hashing" });
                }
            );

            let sent: number;
            try {
                sent = await sendBegin(resuming && pending !== null ? pending.offset : 0);
            } catch (error) {
                if (!resuming) throw error;
                // The staged copy is gone: the card was formatted, the device
                // rebooted with a build without staging, or the journal did not
                // match. Start over instead of making the user do it.
                console.warn("[FileTransfer] resume rejected, restarting from 0", error);
                sent = await sendBegin(0);
            }
            // Until the first chunk ACK, this is the only safe resume point.
            fileResumeRef.current = { key: resumeKey, transferId, offset: sent };

            const chunkSize = Math.min(420, caps.maxChunk);
            const batchSize = 8;
            const batchBytes = chunkSize * batchSize;
            const bytesThisRun = file.size - sent;
            const sendStart = performance.now();
            onProgress?.({ sent, total: file.size, phase: "sending" });

            while (sent < file.size) {
                // One bounded read per batch: 8 chunks of ~420 B, not the whole
                // file. This is what keeps peak memory constant.
                const batchEnd = Math.min(sent + batchBytes, file.size);
                const data = new Uint8Array(
                    await file.slice(sent, batchEnd).arrayBuffer()
                );
                if (data.length !== batchEnd - sent) {
                    throw new Error("Short read from the local file");
                }

                const chunks: { offset: number; data: Uint8Array }[] = [];
                for (let local = 0; local < data.length; ) {
                    const n = Math.min(chunkSize, data.length - local);
                    chunks.push({ offset: sent + local, data: data.subarray(local, local + n) });
                    local += n;
                }

                const packets = await Promise.all(chunks.map(async (chunk) => {
                    const payload = createFileChunkPacket(transferId, chunk.offset, chunk.data);
                    const generator = createEncryptedPackets(0, payload, false, 0);
                    const next = await generator.next();
                    if (!next.value) throw new Error("Encryption failed");
                    return toBinary(ToothPacketPB.DataPacketSchema, next.value);
                }));

                await Promise.all(packets.map((packet) =>
                    tp.write(PACKET_CHARACTERISTIC_UUID, packet)
                ));

                // Firmware ACKs every 8 chunks (or on the final chunk). Waiting
                // here keeps its 32-slot packet queue from overflowing.
                await waitForAck(batchEnd, ACK_TIMEOUT_MS);
                sent = batchEnd;
                // The ACK is sent only after the firmware checkpointed the
                // staged bytes, so this offset is resumable.
                fileResumeRef.current = { key: resumeKey, transferId, offset: sent };
                onProgress?.({ sent, total: file.size, phase: "sending" });
            }

            const sendElapsed = (performance.now() - sendStart) / 1000;
            if (sendElapsed > 0) {
                console.log(
                    `[FileTransfer] ${bytesThisRun} B chunks in ${sendElapsed.toFixed(2)}s ` +
                    `(${(bytesThisRun / sendElapsed / 1024).toFixed(1)} KiB/s), ` +
                    `mtu=${caps.mtu}, phy=${caps.phy}, chunk=${chunkSize}`
                );
            }

            const done = waitForDone();
            onProgress?.({ sent: file.size, total: file.size, phase: "storing" });
            // The digest travels with END since firmware 0.17.0: BEGIN carried
            // none, and the firmware verifies it after writing the whole file.
            await sendFilePayload(createFileEndPacket(transferId, sha));
            await done;
            stored = true;
            console.log(
                `[FileTransfer] stored ${file.size} B, total ` +
                `${((performance.now() - sendStart) / 1000).toFixed(2)}s (incl. USB re-enum)`
            );
            void requestFileCaps();
        } catch (error) {
            void sendFilePayload(createFileAbortPacket(transferId)).catch(() => {});
            throw error;
        } finally {
            fileCancelRef.current = false;
            if (stored) fileResumeRef.current = null;
            fileXferIdRef.current = 0;
            fileAckRef.current = { received: 0, waiters: [] };
            fileBeginWaiter.current = null;
            fileDoneWaiter.current = null;
            setFileTransferActive(false);
        }
    }, [status, sendFilePayload, createEncryptedPackets, requestFileCaps]);

    // Abort the in-flight transfer. The firmware drops its staging state and
    // answers with FILE_ERROR "aborted", which rejects sendFile's waiters;
    // if the link is already gone, onDisconnected rejects them instead.
    const cancelFileTransfer = useCallback((): void => {
        const id = fileXferIdRef.current;
        if (id === 0) return;
        // Stops the hashing pass, which owns the "active" window before BEGIN.
        fileCancelRef.current = true;
        void sendFilePayload(createFileAbortPacket(id)).catch((error) => {
            console.error("Failed to send abort packet", error);
        });
        // Retire the id and stop the waiters here instead of waiting for the
        // firmware. The ABORT is answered with 0x10 "aborted", but every chunk
        // still in flight is answered with 0x03 "no matching transfer"; that
        // one could arrive first and replace the message the user expects with
        // "no matching transfer". Once the id is 0, both answers are stale and
        // cannot be attributed to this transfer either.
        const aborted = new FileTransferCancelledError();
        fileBeginWaiter.current?.reject(aborted);
        fileBeginWaiter.current = null;
        fileDoneWaiter.current?.reject(aborted);
        fileDoneWaiter.current = null;
        for (const waiter of fileAckRef.current.waiters) waiter.reject(aborted);
        fileAckRef.current.waiters = [];
        fileXferIdRef.current = 0;
        // The user chose to stop; the next send starts from zero.
        fileResumeRef.current = null;
    }, [sendFilePayload]);

    // Cancel any in-flight VERIFY exchange (timer + stored nonce)
    const clearVerifyTimer = () => {
        if (verifyTimerRef.current) {
            clearTimeout(verifyTimerRef.current);
            verifyTimerRef.current = null;
        }
        verifyNonceRef.current = null;
    };

    // Drop the in-flight v2 handshake state (timers, KEM_PUB buffer, salt).
    const clearV2Timer = () => {
        if (v2TimerRef.current) {
            clearTimeout(v2TimerRef.current);
            v2TimerRef.current = null;
        }
    };

    const resetV2Runtime = () => {
        clearV2Timer();
        handshakeReassembler.reset();
        v2StateRef.current = "idle";
        v2SaltRef.current = null;
        v2KemPubFragmentSizeRef.current = 0;
    };

    const clearV3Timer = () => {
        if (v3TimerRef.current) {
            clearTimeout(v3TimerRef.current);
            v3TimerRef.current = null;
        }
    };

    const resetV3Runtime = () => {
        clearV3Timer();
        handshakeReassembler.reset();
        v3StateRef.current = "idle";
        v3SaltRef.current = null;
        v3KemPubRef.current = null;
        v3BoardSigRef.current = null;
        v3BoardPackageRef.current = null;
        v3KemPubFragmentSizeRef.current = 0;
        v3ClientFragmentSizeRef.current = 0;
    };

    // Every fatal link state goes through one writer: log the branch, publish
    // the attribution, then set the status. A failure status can therefore never
    // appear without its `failure` object, and the UI needs no fallback copy.
    // When the link is already gone (sessionLost took over the UI) the branch is
    // still logged, which keeps the 16/9 table free of unreachable entries.
    const failConnection = (
        status: FailureStatus,
        step: ReportedFailureStep,
        detail?: FailureDetail,
    ) => {
        if (!transportRef.current) {
            logFailure(step, detail);
            // The link is already gone, but the branch still names the last
            // thing that happened. Record it like the live path below, so the
            // banner can explain a failure whose teardown raced the report.
            setLastFailure(lastFailureOf(reportedFailure(step, detail), failureDeviceNameRef.current));
            return;
        }
        const next = reportedFailure(step, detail);
        diag("error", "ble", formatFailure(next));
        setFailure(next);
        setLastFailure(lastFailureOf(next, failureDeviceNameRef.current));
        setStatus(status);
    };

    // The host, not the device, is the limiting side here: the board also
    // cannot carry a suite-2 signature on such a link, so "re-pair" would be
    // wrong advice. One helper for both directions: the host rejecting a write
    // (local MTU) and the board reporting HANDSHAKE_MTU_TOO_SMALL. Reset both
    // runtimes because either suite may have been in flight.
    const failMtuTooSmall = (step: ReportedFailureStep, detail?: FailureDetail) => {
        failConnection(ConnectionStatus.hostMtuTooSmall, step, detail);
        resetV2Runtime();
        resetV3Runtime();
        resetSession();
    };

    // A suite-2 failure is fatal for this connection: the identity handshake
    // is the only authentication on this path, so there is nothing to fall
    // back to. It is NOT a key mismatch: the pairing may still be valid and a
    // plain reconnect is the right recovery, so keep the two states apart.
    const failV3 = (step: ReportedFailureStep, detail?: FailureDetail) => {
        failConnection(ConnectionStatus.handshakeFailed, step, detail);
        resetV3Runtime();
        resetSession();
    };

    // A v2 failure is fatal for this connection: do not fall back to v1,
    // otherwise an active attacker could strip the handshake.
    const failV2 = (step: ReportedFailureStep, detail?: FailureDetail) => {
        failConnection(ConnectionStatus.handshakeFailed, step, detail);
        resetV2Runtime();
        resetSession();
    };

    // Send an encrypted VERIFY packet with a fresh nonce and arm the timeout.
    // v2 carries the transcript hash so the board can bind the check to the
    // handshake it just performed.
    const sendVerifyPacket = (transcriptHash?: Uint8Array) => {
        clearVerifyTimer();
        const nonce = crypto.getRandomValues(new Uint8Array(16));
        verifyNonceRef.current = nonce;
        verifyNeedsTranscriptRef.current = transcriptHash !== undefined;
        verifyTranscriptRef.current = transcriptHash ?? null;
        const generation = connectionGenerationRef.current;
        setStatus(ConnectionStatus.verifying);
        void sendEncrypted(createVerifyPacket(nonce, transcriptHash));
        verifyTimerRef.current = setTimeout(() => {
            if (generation !== connectionGenerationRef.current) return;
            verifyNonceRef.current = null;
            // A v2/suite-2 timeout has to drop that runtime too: leaving
            // v3StateRef on "waiting-pong" made retryVerify send a bare VERIFY
            // against a handshake the board had already discarded.
            resetV2Runtime();
            resetV3Runtime();
            verifyTranscriptRef.current = null;
            failConnection(ConnectionStatus.mismatch, "verify.timeout");
        }, VERIFY_TIMEOUT_MS);
    };

    // Load the stored keys, then start the VERIFY/PONG exchange that proves
    // both sides derived the same session key
    const startVerification = async (deviceObj: ClipboardDevice, salt?: Uint8Array<ArrayBuffer>): Promise<void> => {
        clearVerifyTimer();
        const generation = connectionGenerationRef.current;
        try {
            await loadKeys(deviceObj.macAddress, salt);
        } catch (error) {
            if (generation !== connectionGenerationRef.current) return;
            failConnection(ConnectionStatus.mismatch, "verify.key_load_failed", {
                reason: getErrorMessage(error),
            });
            return;
        }
        if (generation !== connectionGenerationRef.current) return;
        sendVerifyPacket();
    };

    // Re-run the VERIFY/PONG exchange after a mismatch (keys stay loaded).
    // A v2/suite-2 retry must replay the transcript hash; when the timeout
    // already cleared that state, start over from AUTH instead of sending a
    // VERIFY the board cannot check.
    const retryVerify = () => {
        if (!transportRef.current) return;
        // A retry invalidates the previous attribution. It also leaves the
        // banner state at once: the dialog must not keep offering Retry while a
        // re-AUTH is in flight (that branch waits for the peer before it sends
        // VERIFY, so status would otherwise stay on `mismatch`).
        setFailure(null);
        setStatus(ConnectionStatus.verifying);
        if (verifyNeedsTranscriptRef.current) {
            if (verifyTranscriptRef.current) {
                sendVerifyPacket(verifyTranscriptRef.current);
                return;
            }
            if (device) {
                void sendAuth(device);
                return;
            }
        }
        sendVerifyPacket();
    };

    // Stable identity: SendErrorToast's auto-dismiss timer depends on this
    const dismissSendError = useCallback(() => setLastSendError(null), []);
    // The user closed the "last connection failed" banner. No other writer may
    // clear it: a failure that is still being explained must stay readable.
    const dismissFailure = useCallback(() => setLastFailure(null), []);

    // A link that reached `ready` has nothing left to report. Clearing on the
    // state change rather than at each ready writer means a future writer
    // cannot forget it.
    useEffect(() => {
        if (status === ConnectionStatus.ready) setLastFailure(null);
    }, [status]);

    // Try to load the self public key from storage and send it unencrypted.
    // A stored ML-DSA identity selects suite 2; otherwise cryptoSuite=1 asks
    // for the v2 hybrid handshake and old firmware ignores the field.
    const sendAuth = async (device: ClipboardDevice): Promise<void> => {
        if (!transportRef.current) return;
        const generation = connectionGenerationRef.current;

        try {
            const payload = await chooseAuthPayload({
                hasPqcIdentity: () => hasPqcIdentity(device.macAddress),
                loadPqcIdentityLabel: async () => {
                    await loadPqcIdentity(device.macAddress);
                    return pqcIdentityLabel();
                },
                loadLegacyPublicKey: () => loadBase64(device.macAddress, "SelfPublicKey"),
            });
            // The link may have dropped (or been replaced) while the identity
            // was read from storage; an AUTH for the old session must not be
            // written onto the next transport.
            if (generation !== connectionGenerationRef.current) return;

            if (payload.kind === "pqc") {
                v3IntentRef.current = true;
                v2IntentRef.current = false;
                await sendUnencrypted(payload.label, V3_PROTOCOL.suite);
            } else if (payload.kind === "legacy") {
                v2IntentRef.current = true;
                sendUnencrypted(payload.publicKey, 1);
            }
        } catch (error) {
            // A stored identity that cannot be loaded used to leave the UI on
            // "verifying" forever: the AUTH was never sent, so no CHALLENGE
            // (and no failure reply) arrived. Fail the link with the cause.
            if (generation !== connectionGenerationRef.current) return;
            failV3("v3.tx.auth.no_stored_identity", { reason: getErrorMessage(error) });
        }
    };

    // A user-initiated re-pair is the escape hatch from a capability pin:
    // clear it so a legitimately downgraded/reflashed device can pair again.
    const forgetKnownCaps = useCallback((macAddress: string) => {
        knownCapsRef.current = 0;
        clearKnownCaps(macAddress);
    }, []);

    // Derive K0, then wait for the board's KEM_PUB fragments.
    const startV2Handshake = async (
        deviceObj: ClipboardDevice,
        salt: Uint8Array<ArrayBuffer>
    ): Promise<void> => {
        clearVerifyTimer();
        resetV2Runtime();
        v2StateRef.current = "waiting-pub";
        v2SaltRef.current = salt;
        setStatus(ConnectionStatus.verifying);
        const generation = connectionGenerationRef.current;

        const ready = (async () => {
            await loadKeys(deviceObj.macAddress, salt);
            await prepareV2Handshake(salt);
        })();
        // Notifications may arrive while loadKeys/HKDF are in flight; they
        // await this barrier before decrypting.
        v2ReadyRef.current = ready.catch(() => {});
        try {
            await ready;
        } catch (error) {
            if (generation !== connectionGenerationRef.current) return;
            failV2("v2.start.prepare_failed", { reason: getErrorMessage(error) });
            return;
        }
        if (generation !== connectionGenerationRef.current) return;
        v2TimerRef.current = setTimeout(() => {
            if (generation !== connectionGenerationRef.current) return;
            failV2("v2.rx.kem_pub_timeout");
        }, 5000);
    };

    // KEM_PUB received: encapsulate, send KEM_CT with K0, install K_sess,
    // then send VERIFY with the transcript hash.
    const completeV2 = async (kemPub: Uint8Array): Promise<void> => {
        const salt = v2SaltRef.current;
        const tp = transportRef.current;
        if (!salt || !tp) {
            failV2("v2.rx.missing_state");
            return;
        }
        const generation = connectionGenerationRef.current;
        try {
            const { cipherText, sharedSecret } = encapsulate(kemPub);
            // Reuse the board's own KEM_PUB fragment size: it already reflects
            // the negotiated MTU, and the client has no MTU API on the web.
            const fragmentSize = Math.min(430, Math.max(1, v2KemPubFragmentSizeRef.current || 420));
            for await (const packet of createV2KemCtPackets(cipherText, fragmentSize)) {
                await writeHandshakeFragmentQueued(tp,
                    toBinary(ToothPacketPB.DataPacketSchema, packet));
            }
            const transcriptHash = await finishV2Handshake(kemPub, cipherText, sharedSecret, salt);
            if (generation !== connectionGenerationRef.current) return;
            v2StateRef.current = "waiting-pong";
            clearV2Timer();
            sendVerifyPacket(transcriptHash);
        } catch (error) {
            if (generation !== connectionGenerationRef.current) return;
            failV2("v2.tx.kem_ct.failed", { reason: getErrorMessage(error) });
        }
    };

    // Decrypt and reassemble one KEM_PUB fragment (HANDSHAKE_FRAGMENT notify).
    const handleHandshakeResponse = async (encryptedPayload: Uint8Array): Promise<void> => {
        if (v2StateRef.current !== "waiting-pub") {
            return;
        }
        try {
            await v2ReadyRef.current;
            const plaintext = await decryptHandshakeBytes(encryptedPayload);
            const fragment = fromBinary(ToothPacketPB.HandshakePacketSchema, plaintext);
            if (v2KemPubFragmentSizeRef.current === 0 && fragment.data.length > 0) {
                v2KemPubFragmentSizeRef.current = fragment.data.length;
            }
            const result = handshakeReassembler.push(fragment);
            if (result.status === "error") {
                failV2("v2.rx.fragment.rejected", { reason: result.reason });
                return;
            }
            if (result.status !== "complete") {
                return;
            }
            if (result.message.type !== HANDSHAKE_TYPE.KEM_PUB
                || result.message.data.length !== 1184) {
                failV2("v2.rx.unexpected_message", {
                    reason: `type=${result.message.type}`,
                    len: result.message.data.length,
                });
                return;
            }
            await completeV2(result.message.data);
        } catch (error) {
            failV2("v2.rx.kem_pub_decrypt_failed", { reason: getErrorMessage(error) });
        }
    };

    // ---------------------------------------------------- suite 2

    // Read the board identity package from the 13 read-only chunks and
    // return the trimmed package. Returns null on firmware before suite 2, where
    // the first characteristic does not exist.
    const readBoardIdentityPackage = async (tp: Transport): Promise<Uint8Array | null> => {
        const chunks: Uint8Array[] = [];
        // The first chunk answers "does this firmware have suite 2?". Retry a
        // transient read: one failed GATT read must not be mistaken for old
        // firmware, because the caller would then clear a confirmed suite-2
        // identity and start a pairing 0.15.0 no longer accepts. null is
        // reserved for a genuinely missing characteristic.
        const first = await readFirstIdentityChunk((uuid) => tp.read(uuid));
        if (!first) return null;
        chunks.push(first);
        for (const uuid of IDENTITY_CHUNK_UUIDS.slice(1)) {
            chunks.push(await tp.read(uuid));
        }
        const total = chunks.reduce((sum, chunk) => sum + chunk.length, 0);
        if (total < V3_PROTOCOL.identityHeaderBytes) {
            throw new Error("Device identity chunks are empty");
        }
        const all = new Uint8Array(total);
        let offset = 0;
        for (const chunk of chunks) {
            all.set(chunk, offset);
            offset += chunk.length;
        }
        const pkLen = all[8] | (all[9] << 8);
        const packageLen = V3_PROTOCOL.identityHeaderBytes + pkLen;
        if (packageLen > all.length) {
            throw new Error("Device identity package is truncated");
        }
        const packageBytes = all.slice(0, packageLen);
        parseIdentityPackage(packageBytes);
        return packageBytes;
    };

    // The pairing code is base64(SHA-256(package)); a Caps Lock left on flips
    // the letters, so accept the inverted form too.
    const commitmentMatches = async (packageBytes: Uint8Array, input: string): Promise<boolean> => {
        const expected = await identityCommitment(packageBytes);
        const trimmed = input.trim();
        return trimmed === expected || invertKeyCase(trimmed) === expected;
    };

    // Pair with a suite-2 device. Returns false when the device exposes no
    // identity chunks; the caller then runs the legacy P-256 pairing flow.
    const pairPqcDevice = async (commitment: string): Promise<boolean> => {
        const tp = transportRef.current;
        const dev = device;
        if (!tp || !dev) throw new Error("Not connected");

        const boardPackage = await readBoardIdentityPackage(tp);
        if (!boardPackage) return false;

        if (!(await commitmentMatches(boardPackage, commitment))) {
            // Not a connection failure: the pairing dialog shows this inline and
            // keeps the link up. Log the step so the log names the branch, and
            // keep the typed error for the caller's localized message. Writing
            // it into the context would overwrite why the link actually failed.
            logFailure("pair.commitment_mismatch");
            throw new PairingCodeMismatchError();
        }

        await createPqcIdentity(dev.macAddress, boardPackage);
        await saveBase64(dev.macAddress, "IdentityScheme", "pending");
        // An attempt that never completes must not look like a pairing from
        // before the SHA-256 label migration: classifyPairingLabel() treats
        // "pending" as "not confirmed yet", while a missing record turns into
        // "legacy" and shows the misleading "device identity changed" banner.
        await saveBase64(dev.macAddress, "LabelScheme", PAIRING_LABEL_PENDING);
        forgetKnownCaps(dev.macAddress);

        const label = await pqcIdentityLabel();
        v3IntentRef.current = true;
        v2IntentRef.current = false;
        await sendUnencrypted(label, V3_PROTOCOL.suite);
        console.log("[v3] suite-2 pairing started");
        return true;
    };

    // Suite 2 begins with the transmitter's identity package; the board answers
    // with its ephemeral KEM key and a signature over the whole exchange.
    const startV3Handshake = async (
        deviceObj: ClipboardDevice,
        salt: Uint8Array<ArrayBuffer>,
        announcedFragmentBytes: number
    ): Promise<void> => {
        const tp = transportRef.current;
        if (!tp) {
            failV3("v3.start.no_transport");
            return;
        }
        clearVerifyTimer();
        resetV3Runtime();
        // A suite-2 board emits KEM_PUB and BOARD_SIG back to back (3309 B of
        // signature is 32 fragments at the 104 B minimum), retrying transient
        // notify-queue exhaustion in sendResponse(). The transport deadline
        // (5 s per message, not renewed) plus this 20 s overall guard leaves
        // room on slow links.
        const boardMessageTimeoutMs = 20000;
        v3StateRef.current = "waiting-board";
        v3SaltRef.current = salt;
        setStatus(ConnectionStatus.verifying);
        const generation = connectionGenerationRef.current;

        const mtu = tp.mtu();
        const fragmentChoice = chooseV3HandshakeFragmentBytes(
            announcedFragmentBytes,
            mtu,
        );
        const fragmentBytes = fragmentChoice.bytes;
        diag("info", "v3", "v3.handshake.fragment_size", {
            bytes: fragmentBytes,
            source: fragmentChoice.source,
        });
        if (fragmentBytes < V3_MIN_FRAGMENT_BYTES) {
            failMtuTooSmall("v3.start.mtu_too_small", {
                ...(mtu ? { mtu } : {}),
                len: fragmentBytes,
            });
            return;
        }
        v3ClientFragmentSizeRef.current = fragmentBytes;

        // Read the identity package this connection will authenticate before
        // sending CLIENT_IDENTITY. Doing it first means the package is in hand
        // when KEM_PUB/BOARD_SIG arrive; doing it later raced with the
        // notification handler. A board that lost its NVS is reported as
        // "identity changed" instead of failing signature verification
        // against the package pinned at pairing time.
        let currentBoardPackage: Uint8Array | null;
        try {
            currentBoardPackage = await readBoardIdentityPackage(tp);
        } catch (error) {
            if (generation !== connectionGenerationRef.current) return;
            failV3("v3.rx.board_identity.read_failed", { reason: getErrorMessage(error) });
            return;
        }
        if (generation !== connectionGenerationRef.current) return;
        if (!currentBoardPackage) {
            failV3("v3.rx.board_identity.missing");
            return;
        }
        v3BoardPackageRef.current = currentBoardPackage;

        try {
            const clientPackage = await loadPqcIdentity(deviceObj.macAddress);
            if (generation !== connectionGenerationRef.current) return;
            for await (const packet of createPlaintextHandshakePackets(
                V3_HANDSHAKE_TYPE.CLIENT_IDENTITY, clientPackage, fragmentBytes)) {
                await writeHandshakeFragmentQueued(tp,
                    toBinary(ToothPacketPB.DataPacketSchema, packet));
            }
        } catch (error) {
            if (generation !== connectionGenerationRef.current) return;
            if (isMtuWriteRejection(error)) {
                const mtu = tp.mtu();
                failMtuTooSmall("v3.tx.client_identity.mtu_rejected", {
                    ...(mtu ? { mtu } : {}),
                    reason: getErrorMessage(error),
                });
            } else {
                failV3("v3.tx.client_identity.failed", { reason: getErrorMessage(error) });
            }
            return;
        }
        // The link may have been replaced while the identity was being read
        // and written. Never arm a timer that belongs to a dead connection:
        // it would overwrite the new session's timer slot.
        if (generation !== connectionGenerationRef.current) return;
        v3TimerRef.current = setTimeout(() => {
            if (generation !== connectionGenerationRef.current) return;
            failV3("v3.rx.board_message_timeout");
        }, boardMessageTimeoutMs);
    };

    const completeV3 = async (): Promise<void> => {
        const salt = v3SaltRef.current;
        const kemPub = v3KemPubRef.current;
        const boardSig = v3BoardSigRef.current;
        const tp = transportRef.current;
        if (!salt || !kemPub || !boardSig || !tp) {
            failV3("v3.complete.state_missing");
            return;
        }
        const generation = connectionGenerationRef.current;
        try {
            const boardPackage = v3BoardPackageRef.current;
            if (!boardPackage) {
                failV3("v3.complete.board_identity_missing");
                return;
            }
            const { kemCt, clientSig, transcriptHash } = await finishV3Handshake(
                kemPub, boardSig, salt, boardPackage);
            if (generation !== connectionGenerationRef.current) return;
            // Keep both our own size and the board's notified fragment size:
            // the smaller one fits both directions even when the host hides
            // its MTU and we started from the 104 B fallback.
            const clientFragment = v3ClientFragmentSizeRef.current || V3_CONSERVATIVE_FRAGMENT_BYTES;
            const boardFragment = v3KemPubFragmentSizeRef.current || clientFragment;
            const fragmentSize = Math.min(clientFragment, boardFragment);
            for await (const packet of createPlaintextHandshakePackets(
                V3_HANDSHAKE_TYPE.KEM_CT, kemCt, fragmentSize)) {
                await writeHandshakeFragmentQueued(tp,
                    toBinary(ToothPacketPB.DataPacketSchema, packet));
            }
            for await (const packet of createPlaintextHandshakePackets(
                V3_HANDSHAKE_TYPE.CLIENT_SIG, clientSig, fragmentSize)) {
                await writeHandshakeFragmentQueued(tp,
                    toBinary(ToothPacketPB.DataPacketSchema, packet));
            }
            v3StateRef.current = "waiting-pong";
            clearV3Timer();
            sendVerifyPacket(transcriptHash);
        } catch (error) {
            if (generation !== connectionGenerationRef.current) return;
            if (error instanceof BoardIdentityChangedError) {
                // The board was re-keyed (NVS cleared): the pinned identity
                // cannot verify anything anymore. That is a re-pair, not a
                // signature failure, and the legacyPairing banner says so.
                failConnection(ConnectionStatus.legacyPairing, "v3.complete.board_identity_changed");
                resetV3Runtime();
                resetSession();
            } else if (isMtuWriteRejection(error)) {
                const mtu = tp.mtu();
                failMtuTooSmall("v3.tx.kem_ct_client_sig.mtu_rejected", {
                    ...(mtu ? { mtu } : {}),
                    reason: getErrorMessage(error),
                });
            } else {
                failV3("v3.tx.kem_ct_client_sig.failed", { reason: getErrorMessage(error) });
            }
        }
    };

    // Plaintext HANDSHAKE_FRAGMENT notify from a suite-2 board.
    const handleV3Response = async (payload: Uint8Array): Promise<void> => {
        if (v3StateRef.current !== "waiting-board") return;
        try {
            const fragment = fromBinary(ToothPacketPB.HandshakePacketSchema, payload);
            if (v3KemPubFragmentSizeRef.current === 0 && fragment.data.length > 0) {
                v3KemPubFragmentSizeRef.current = fragment.data.length;
                // The board's fragment size is the link's effective MTU minus
                // its own headroom. Below 104 B it cannot fit BOARD_SIG into
                // the 32-fragment cap, so waiting for the 20 s timeout would
                // only turn a host limitation into a bogus key mismatch.
                if (v3KemPubFragmentSizeRef.current < V3_MIN_FRAGMENT_BYTES) {
                    failMtuTooSmall("v3.rx.board_fragment_too_small", {
                        len: v3KemPubFragmentSizeRef.current,
                    });
                    return;
                }
            }
            const result = handshakeReassembler.push(fragment);
            if (result.status === "error") {
                failV3("v3.rx.fragment.rejected", { reason: result.reason });
                return;
            }
            if (result.status !== "complete") return;

            const message = result.message;
            if (message.type === V3_HANDSHAKE_TYPE.KEM_PUB) {
                if (message.data.length !== V3_PROTOCOL.kemPublicKeyBytes) {
                    failV3("v3.rx.kem_pub.bad_length", { len: message.data.length });
                    return;
                }
                v3KemPubRef.current = message.data;
                console.log("[v3] KEM_PUB received");
                return;
            }
            if (message.type === V3_HANDSHAKE_TYPE.BOARD_SIG) {
                if (message.data.length !== V3_PROTOCOL.signatureBytes) {
                    failV3("v3.rx.board_sig.bad_length", { len: message.data.length });
                    return;
                }
                v3BoardSigRef.current = message.data;
                await completeV3();
                return;
            }
            failV3("v3.rx.unexpected_message", { reason: `type=${message.type}` });
        } catch (error) {
            failV3("v3.rx.decode_failed", { reason: getErrorMessage(error) });
        }
    };

        // Subscribe to the response notification and dispatch its packets
    const subscribeToResponse = async (tp: Transport, deviceObj: ClipboardDevice): Promise<void> => {
        // The generation this subscription belongs to. A transport can outlive
        // its session by a few events (BT stack latency, a leaked listener, a
        // reconnect in flight); those packets must never reach the new
        // session's handshake state.
        const generation = connectionGenerationRef.current;
        // One fallback per connection: after dropping a rejected pending
        // identity, present the committed one once. If that is also rejected,
        // end in "not paired" instead of bouncing AUTH forever.
        let rejectedPendingRetry = false;
        try {
            await tp.subscribe(SEMAPHORE_CHARACTERISTIC_UUID, async (bytesArray) => {
                if (generation !== connectionGenerationRef.current) return;
                var responsePacket = unpackResponsePacket(bytesArray);

                if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.CHALLENGE) {
                    // Capability bitfield: absent/0 means v1 firmware (< 0.12.0)
                    const deviceCaps = responsePacket.caps ?? 0;
                    capsRef.current = deviceCaps;
                    setCaps(deviceCaps);
                    const salt = responsePacket.challengeData as Uint8Array<ArrayBuffer>;

                    const intent: HandshakeIntent = v3IntentRef.current
                        ? "v3"
                        : v2IntentRef.current ? "v2" : "v1";
                    const action = chooseHandshake(
                        intent,
                        knownCapsRef.current,
                        deviceCaps,
                        v3IntentRef.current
                    );

                    switch (action.kind) {
                        case "v3":
                            await startV3Handshake(
                                deviceObj,
                                salt,
                                responsePacket.maxHandshakeFragmentBytes ?? 0,
                            );
                            break;
                        case "v2":
                            if (action.reason === "no-local-identity") {
                                console.warn(
                                    "[v2] no local suite-2 identity; staying on the hybrid handshake"
                                );
                            }
                            await startV2Handshake(deviceObj, salt);
                            break;
                        case "v1":
                            if (intent === "v2") {
                                console.warn("[v2] device does not offer the hybrid handshake; using v1");
                            }
                            if (supportsVerify(responsePacket.firmwareVersion)) {
                                // Firmware >= 0.10.0: verify the derived key via
                                // VERIFY/PONG before trusting the connection.
                                await startVerification(deviceObj, salt);
                            } else {
                                await loadKeys(deviceObj.macAddress, salt);
                                setStatus(ConnectionStatus.ready);
                            }
                            break;
                        case "downgrade":
                            console.error(
                                `[${intent}] capability downgrade detected: device previously offered a stronger handshake`,
                                `(seen=0x${action.seen.toString(16)}, now=0x${action.now.toString(16)})`
                            );
                            resetV2Runtime();
                            resetV3Runtime();
                            setStatus(ConnectionStatus.downgrade);
                            break;
                        case "refuse":
                            // A stored ML-DSA identity exists but this device
                            // offers no suite 2. That pairing could only have
                            // been created with suite-2 firmware, so this is a
                            // firmware rollback or a different board — not a
                            // link failure. Reconnecting cannot help; updating
                            // the firmware or re-pairing can.
                            console.error(
                                `[v3] device does not offer suite 2 (caps=0x${deviceCaps.toString(16)})`
                            );
                            resetV3Runtime();
                            resetSession();
                            setStatus(ConnectionStatus.downgrade);
                            break;
                        default: {
                            const exhaustive: never = action;
                            console.error("[handshake] unhandled action", exhaustive);
                            failV3("v3.rx.unhandled_action", { reason: "no handler for chooseHandshake action" });
                        }
                    }
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.PEER_KNOWN) {
                    if (supportsVerify(responsePacket.firmwareVersion)) {
                        await startVerification(deviceObj);
                    } else {
                        console.log("Authentication successful");
                        setStatus(ConnectionStatus.ready);
                    }
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.PEER_UNKNOWN) {
                    console.log("Peer declined auth, authentication failed");
                    // Batch 3: firmware >= 0.14.0 registers transmitters under
                    // SHA-256 labels, so a pairing from before the upgrade is
                    // not recognized. Tell the user to re-pair instead of
                    // showing the generic "pair this device" prompt.
                    let labelScheme: string | null = null;
                    try {
                        const stored = await loadBase64(deviceObj.macAddress, "LabelScheme");
                        labelScheme = typeof stored === "string" ? stored : null;
                    } catch {
                        labelScheme = null;
                    }
                    let identityScheme: string | null = null;
                    try {
                        const stored = await loadBase64(deviceObj.macAddress, "IdentityScheme");
                        identityScheme = typeof stored === "string" ? stored : null;
                    } catch {
                        identityScheme = null;
                    }
                    // A pairing attempt that the board did not accept (it was
                    // not in pairing mode) must not keep the pending identity:
                    // the committed pair is still registered and is what the
                    // next connect has to present.
                    if (identityScheme === "pending") {
                        console.warn("[v3] pairing attempt rejected; dropping the pending identity");
                        await discardPendingPqcIdentity(deviceObj.macAddress).catch((error) =>
                            console.warn("[v3] failed to drop the pending identity", error));
                        identityScheme = null;
                        await deleteBase64(deviceObj.macAddress, "IdentityScheme").catch((error) =>
                            console.warn("[v3] failed to clear the pending identity scheme", error));
                        // The committed pairing (if any) is still registered on
                        // the board. Present it on this same link instead of
                        // ending in "not paired" and making the user
                        // disconnect/reconnect to fall back to it.
                        if (!rejectedPendingRetry && await hasPqcIdentity(deviceObj.macAddress)) {
                            rejectedPendingRetry = true;
                            console.warn("[v3] retrying AUTH with the committed identity");
                            await sendAuth(deviceObj);
                            return;
                        }
                    }
                    if (identityScheme === "pqc-mldsa65") {
                        console.warn("[v3] device no longer recognizes this ML-DSA identity");
                        // A stored suite-2 identity the board does not know: the
                        // pairing is stale, not the link. Attributed so the
                        // banner describes this branch instead of whatever
                        // failure the dialog opened from.
                        failConnection(
                            ConnectionStatus.legacyPairing,
                            "v3.rx.peer_unknown.identity_unrecognized",
                        );
                    } else if (hasCapability(knownCapsRef.current, CAPS.PQC_IDENTITY)
                        && !supportsPqcIdentity(responsePacket.caps)) {
                        // The device used to offer suite 2 but now cannot even
                        // name it in PEER_UNKNOWN: do not let this pass as a
                        // routine re-pair.
                        console.error("[v3] suite-2 capability disappeared");
                        setStatus(ConnectionStatus.downgrade);
                    } else if (classifyPairingLabel(labelScheme, responsePacket.caps) === "legacy") {
                        console.warn("[label] saved pairing predates the SHA-256 label migration");
                        failConnection(
                            ConnectionStatus.legacyPairing,
                            "v3.rx.peer_unknown.legacy_label",
                        );
                    } else {
                        // Not a connection failure: the device simply does not
                        // know this transmitter yet. Drop a stale attribution
                        // left by an earlier attempt on this link.
                        setFailure(null);
                        setStatus(ConnectionStatus.connected);
                    }
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.PONG) {
                    // Only a PONG echoing our in-flight nonce proves the key match
                    const expected = verifyNonceRef.current;
                    const echoed = responsePacket.challengeData;
                    if (expected && echoed && expected.length === echoed.length
                        && expected.every((byte, i) => byte === echoed[i])) {
                        clearVerifyTimer();
                        if (v3StateRef.current === "waiting-pong") {
                            saveKnownCaps(deviceObj.macAddress, capsRef.current);
                            v3StateRef.current = "idle";
                            // The board accepted this identity, so the pending
                            // pair becomes the committed one. Without this a
                            // reconnect would keep presenting a "pending"
                            // label the board now knows but the store never
                            // promoted.
                            try {
                                await commitPqcIdentity(deviceObj.macAddress);
                                // commitPendingPqcIdentity() returns false when
                                // there was no pending pair to promote (the
                                // normal reconnect path). The board accepted the
                                // presented identity either way, so record the
                                // scheme whenever the commit call resolves; a
                                // throw leaves the pending record and the
                                // "pending" scheme in place for a retry.
                                void saveBase64(deviceObj.macAddress, "IdentityScheme", "pqc-mldsa65")
                                    .catch((error) => console.warn("[v3] failed to record identity scheme", error));
                            } catch (error) {
                                console.warn("[v3] failed to commit the pending identity", error);
                            }
                            console.log("[v3] suite-2 pure-PQC handshake complete");
                        } else if (v2StateRef.current === "waiting-pong") {
                            // Successful v2 connection: remember the device's
                            // capabilities so a later v1-only answer is refused.
                            saveKnownCaps(deviceObj.macAddress, capsRef.current);
                            v2StateRef.current = "idle";
                            console.log("[v2] hybrid handshake complete");
                        }
                        // The device proved it can use the pairing, so record
                        // which label scheme it registered us under. A later
                        // PEER_UNKNOWN from the same firmware can then be told
                        // apart from a pre-migration pairing: firmware without
                        // the cap bit stores "legacy", which becomes a
                        // migration prompt after it upgrades.
                        const labelScheme = hasCapability(responsePacket.caps, CAPS.PAIRING_LABEL_SHA256)
                            ? PAIRING_LABEL_SCHEME
                            : PAIRING_LABEL_LEGACY;
                        void saveBase64(deviceObj.macAddress, "LabelScheme", labelScheme)
                            .catch((error) => console.warn("[label] failed to record scheme", error));
                        setFailure(null);
                        setStatus(ConnectionStatus.ready);
                    }
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.UNSUPPORTED_SUITE) {
                    console.error("Device rejected the requested cryptoSuite");
                    if (v3IntentRef.current) {
                        // A stored suite-2 identity cannot fall back to ECDH.
                        console.error("[v3] device does not support cryptoSuite=2");
                        resetV3Runtime();
                        resetSession();
                        setStatus(ConnectionStatus.downgrade);
                    } else if (v2IntentRef.current) {
                        failV2("v2.rx.unsupported_suite", { caps: capsRef.current });
                    } else {
                        setStatus(ConnectionStatus.unsupported);
                    }
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.HANDSHAKE_MTU_TOO_SMALL) {
                    // The board refused the handshake because the link cannot
                    // carry it: fragmenting a signature into 32+ pieces is not
                    // possible, so no amount of retrying or re-pairing helps.
                    // detail = u16le ATT MTU + u8 max fragments.
                    const detail = responsePacket.handshakeData;
                    const boardMtu = detail.length >= 2 ? detail[0] | (detail[1] << 8) : 0;
                    failMtuTooSmall("v3.rx.board_report_mtu_too_small", {
                        ...(boardMtu ? { mtu: boardMtu } : {}),
                        reason: "device reported HANDSHAKE_MTU_TOO_SMALL",
                    });
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.DECRYPT_FAILED) {
                    if (v3StateRef.current !== "idle") {
                        failV3("v3.rx.decrypt_failed");
                    } else if (v2StateRef.current !== "idle") {
                        failV2("v2.rx.decrypt_failed");
                    } else {
                        clearVerifyTimer();
                        failConnection(ConnectionStatus.mismatch, "verify.decrypt_failed");
                    }
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.HANDSHAKE_FRAGMENT) {
                    if (responsePacket.handshakeData && responsePacket.handshakeData.length > 0) {
                        const payload = responsePacket.handshakeData;
                        handshakeFragmentQueue.current = handshakeFragmentQueue.current
                            .then(() => {
                                // The queue is shared across connections, so a
                                // fragment already queued by a superseded link
                                // has to be dropped here as well.
                                if (generation !== connectionGenerationRef.current) return;
                                return v3StateRef.current !== "idle"
                                    ? handleV3Response(payload)
                                    : handleHandshakeResponse(payload);
                            })
                            .catch((error) => {
                                console.error("[handshake] fragment handler threw", error);
                            });
                    }
                }

                else if (
                    responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_ACK ||
                    responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_CAPS ||
                    responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_OK ||
                    responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_ERROR ||
                    responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_CLEARED ||
                    responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_FORMATTED
                ) {
                    const fd = responsePacket.fileData;
                    if (fd && fd.length > 0) {
                        const view = new DataView(fd.buffer, fd.byteOffset, fd.byteLength);

                        if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_CAPS) {
                            const caps = parseFileCaps(fd);
                            if (caps) {
                                setFileCaps(caps);
                                fileCapsWaiter.current?.resolve(caps);
                                fileCapsWaiter.current = null;
                            }
                        }

                        else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_ACK && fd.length >= 9) {
                            const id = view.getUint32(0, true);
                            if (id === fileXferIdRef.current) {
                                const received = view.getUint32(4, true);
                                const status = fd[8];
                                if (status === 1) {
                                    fileBeginOffsetRef.current = received;
                                    fileBeginWaiter.current?.resolve();
                                    fileBeginWaiter.current = null;
                                } else {
                                    fileAckRef.current.received = received;
                                    const keep: AckWaiter[] = [];
                                    for (const waiter of fileAckRef.current.waiters) {
                                        if (received >= waiter.min) waiter.resolve();
                                        else keep.push(waiter);
                                    }
                                    fileAckRef.current.waiters = keep;
                                }
                            }
                        }

                        else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_OK && fd.length >= 4) {
                            const id = view.getUint32(0, true);
                            if (id === fileXferIdRef.current) {
                                fileDoneWaiter.current?.resolve();
                                fileDoneWaiter.current = null;
                            }
                        }

                        else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_ERROR && fd.length >= 6) {
                            const info = parseFileError(fd);
                            // Errors naming another transfer (leftover chunks,
                            // a late 0x10, or a 0x11 "nothing to cancel" after
                            // the store already finished) must not reject the
                            // waiters the current transfer just armed.
                            if (info && !isStaleFileError(info, fileXferIdRef.current)) {
                                const error = fileErrorToError(info);
                                fileBeginWaiter.current?.reject(error);
                                fileBeginWaiter.current = null;
                                fileDoneWaiter.current?.reject(error);
                                fileDoneWaiter.current = null;
                                for (const waiter of fileAckRef.current.waiters) waiter.reject(error);
                                fileAckRef.current.waiters = [];
                            }
                        }

                        else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_CLEARED) {
                            fileClearWaiter.current?.resolve(fd[0] === 0);
                            fileClearWaiter.current = null;
                        }

                        else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.FILE_FORMATTED) {
                            const result = parseFileFormatted(fd);
                            if (result) {
                                fileFormatWaiter.current?.resolve(result);
                                fileFormatWaiter.current = null;
                            }
                        }
                    }
                }


                console.log("Firmware version:", responsePacket.firmwareVersion);
                const firmwareCompatible = isVersionCompatible(
                    responsePacket.firmwareVersion,
                    supportedFirmwareVersions
                );
                if (!firmwareCompatible) {
                    // The device is newer than this App knows how to talk to (or
                    // far too old). Keep the version so the views can name the
                    // floor the user has to reach instead of a bare "unsupported".
                    console.error("Incompatible firmware version:", responsePacket.firmwareVersion);
                    setDeviceFirmwareVersion(responsePacket.firmwareVersion);
                    setStatus(ConnectionStatus.unsupported);
                } else {
                    setDeviceFirmwareVersion(null);
                }


                // If there is a promise to be resolved, resolve it
                if (readyToReceive.current.resolve) {
                    readyToReceive.current.resolve(); // Signal the next packet can send
                    readyToReceive.current.promise = null; // Reset
                    readyToReceive.current.resolve = null; // Reset
                }
            });
        } catch (err) {
            console.error(
                "Failed to subscribe to semaphore notifications:",
                err
            );
        }
    };

    // Connect to the chosen device over the given transport and run the
    // post-connection auth/key flow
    const connectWithTransport = async (tp: Transport, deviceId: string): Promise<void> => {
        // Only one transport may be live: a leftover from a superseded attempt
        // would keep its listeners registered and dispatch every notification
        // of the new link a second time.
        const previous = transportRef.current;
        if (previous && previous !== tp) {
            await previous.disconnect().catch(() => {});
        }
        // Every link gets a generation of its own; callbacks armed by the
        // previous one can no longer write into this session.
        connectionGenerationRef.current++;
        diag("info", "ble", "connect started", { device: deviceId });
        // A failed attempt must not keep writing the previous link's session
        // id into the log; a successful connect publishes the new one below.
        setDiagnosticSession(null);
        sessionIdRef.current = null;
        transportRef.current = tp;
        // A new link starts without an attribution: the previous failure
        // described a session that no longer exists, and it may belong to a
        // different device. The board gets the id in AUTH (see sendUnencrypted).
        setFailure(null);
        setLastFailure(null);

        // Shared by the transport's unexpected-disconnect event and the
        // explicit disconnect() action. The transport check keeps a late
        // event from a superseded link from wiping the current session.
        const sessionLost = (reason: SessionEnd) => {
            if (transportRef.current !== tp) return;
            // `link lost` is a warning because it means the board rebooted, the
            // link dropped or a stale link won. A disconnect the user asked for
            // is ordinary, and logging it as a warning would put a false fault
            // line on the most common path.
            if (reason === "lost") diag("warn", "ble", "link lost");
            // The user-requested close is logged by disconnect() while the
            // session scope is still published; repeating it here would write
            // the same teardown twice, and the second line would carry no
            // `[web s<n>]` because the scope is gone by now.
            setDiagnosticSession(null);
            sessionIdRef.current = null;
            connectionGenerationRef.current++;
            clearVerifyTimer(); // Cancel any in-flight VERIFY exchange
            verifyTranscriptRef.current = null;
            verifyNeedsTranscriptRef.current = false;
            resetV2Runtime();
            resetV3Runtime();
            v3IntentRef.current = false;
            v2IntentRef.current = false;
            resetSession(); // Wipe SS/K0/K_sess from this connection
            capsRef.current = 0;
            setCaps(0);
            failFileWaiters("Device disconnected");
            fileXferIdRef.current = 0;
            setFileCaps(null);
            // The version verdict belongs to the link that just ended. Keeping
            // it would show "firmware too old" on the next, healthy connection.
            setDeviceFirmwareVersion(null);
            sendErrorShownRef.current = false; // Re-arm the send-failure toast
            // `failure` describes the live state and is gone with the link.
            // `lastFailure` stays: a handshake that fails and then drops must
            // still be readable once the link is up no more.
            setFailure(null);
            setStatus(ConnectionStatus.disconnected);
            setDevice(null); // Clear the device object, not doing this causes inconsistent connections when trying to reconnect
            setTransport(null);
            transportRef.current = null;

            console.log("Clipboard Disconnected");
        };
        sessionLostRef.current = sessionLost;
        tp.onDisconnected(() => sessionLost("lost"));

        const connected = await tp.connect(deviceId);
        // Rust assigned the session id; every `[ble s<n>]` line and every event
        // of this link carries it, so the client log joins them without a
        // second counter.
        setDiagnosticSession(connected.sessionId);
        sessionIdRef.current = connected.sessionId;
        const effectiveMtu = tp.mtu() ?? connected.mtu;
        diag("info", "ble", "link up", effectiveMtu ? { mtu: effectiveMtu } : {});
        if (effectiveMtu) {
            console.log("Negotiated ATT MTU:", effectiveMtu);
        }
        const deviceObj: ClipboardDevice = {
            id: connected.id,
            name: connected.name,
            macAddress: connected.macAddress,
        };
        // Remember what a later failure needs to name the device: `device` is
        // cleared with the link, the banner is not.
        failureDeviceNameRef.current = connected.name;

        knownCapsRef.current = loadKnownCaps(connected.macAddress);
        v2IntentRef.current = false;
        v3IntentRef.current = false;
        resetV2Runtime();
        resetV3Runtime();

        setTransport(tp);
        setDevice(deviceObj);

        console.log("Connected to device:", deviceObj.name, "MAC:", deviceObj.macAddress);
        await subscribeToResponse(tp, deviceObj); // Subscribe to the BLE characteristic that notifies when a HID message has finished sending

        // Get the MAC : key mapping from storage. Suite-2 pairings store an
        // ML-DSA identity instead of an ECDH key, so both count.
        const legacyPaired = await keyExists(deviceObj.macAddress);
        const pqcPaired = await hasPqcIdentity(deviceObj.macAddress);
        if (!legacyPaired && !pqcPaired) {
            console.error("No stored identity for device", deviceObj.macAddress);
            setStatus(ConnectionStatus.connected);
        }

        // Else send auth and wait for semaphore to receive salt before loading keys
        else {
            await sendAuth(deviceObj);
        }
    };

    // Scan for devices and connect. On the web host the browser shows its own
    // device picker; on desktop the scan result list comes back and, when more
    // than one device was found, the user chooses via scanChoices/selectDevice.
    const connectToDevice = async (): Promise<void> => {
        // Re-entry while a link is live used to open the picker on top of an
        // already-subscribed transport; the retry then stacked listeners and
        // every notification was dispatched twice. Disconnect first.
        if (status !== ConnectionStatus.disconnected) {
            console.warn("[ble] connect ignored in status", status);
            return;
        }
        // `status` is a render-time value: two clicks in the same tick both
        // saw `disconnected` and each opened a transport. Serialize them.
        if (connectInFlightRef.current) {
            console.warn("[ble] connect already in progress");
            return;
        }
        connectInFlightRef.current = true;

        let tp: Transport | null = null;
        let parked = false;
        let connected = false;
        const scanTimeout = setTimeout(() => {
            // The browser picker has no timeout of its own; if the user leaves
            // it open, fall back to disconnected instead of blocking input.
            setStatus((prev) => prev === ConnectionStatus.scanning ? ConnectionStatus.disconnected : prev);
        }, SCAN_STATE_TIMEOUT_MS);

        try {
            tp = transportRef.current ?? await createTransport();

            setStatus(ConnectionStatus.scanning);
            const found = await tp.scan(SERVICE_UUID, SCAN_TIMEOUT_MS);

            if (found.length === 0) return;

            if (found.length === 1 || tp.kind === "web") {
                await connectWithTransport(tp, found[0].id);
                connected = true;
            } else {
                // Park the transport and let the UI ask the user which device
                parked = true;
                transportRef.current = tp;
                setScanChoices(found);
            }

        } catch (error) {
            console.error("Connection failed:", getErrorMessage(error));
        } finally {
            connectInFlightRef.current = false;
            clearTimeout(scanTimeout);
            if (!parked && !connected) {
                // Cancelled picker or a failed connect: release the transport
                // so the next attempt starts clean.
                if (tp) {
                    await tp.disconnect().catch(() => {});
                    if (transportRef.current === tp) transportRef.current = null;
                }
                setStatus((prev) => prev === ConnectionStatus.scanning ? ConnectionStatus.disconnected : prev);
            }
        }
    };

    // Desktop device picker callbacks
    const selectDevice = (id: string) => {
        const tp = transportRef.current;
        setScanChoices(null);
        if (!tp) return;
        // The picker unmounts on setScanChoices(null), but a double click in
        // the same tick can still reach this twice on the same parked
        // transport. The second connectWithTransport would then bump the
        // generation and start a second session over the first one's tail.
        if (connectInFlightRef.current) {
            console.warn("[ble] connect already in progress");
            return;
        }
        connectInFlightRef.current = true;
        void connectWithTransport(tp, id)
            .catch((error) => {
                console.error("Connection failed:", getErrorMessage(error));
                void tp.disconnect().catch(() => {});
                if (transportRef.current === tp) transportRef.current = null;
                setStatus(ConnectionStatus.disconnected);
            })
            .finally(() => {
                connectInFlightRef.current = false;
            });
    };

    const cancelDeviceSelection = () => {
        const tp = transportRef.current;
        setScanChoices(null);
        transportRef.current = null;
        // A parked transport already registered its Tauri listeners during
        // scan(). Dropping the reference without releasing them leaked one
        // listener per cancelled picker, and a later connection then handled
        // every notification twice.
        if (tp) void tp.disconnect().catch(() => {});
        // Leaving status on `scanning` disabled every input view with no way
        // back except another successful connect.
        setStatus((prev) => prev === ConnectionStatus.scanning ? ConnectionStatus.disconnected : prev);
    };

    // Close the link on the user's request (the update flow needs an idle
    // link, and a stale handshake needs an escape hatch).
    const disconnect = useCallback(async (): Promise<void> => {
        const tp = transportRef.current;
        diag("info", "ble", "disconnect requested");
        // Only a link that was opened has something to close. A parked
        // transport from the device picker is live but never connected, and the
        // handshake-failed banner offers this button with no link at all.
        // Claiming a close in either case writes a lifecycle line for an event
        // that did not happen.
        const closingLink = tp !== null && sessionIdRef.current !== null;
        if (closingLink) {
            // Write the lifecycle line before the session scope is cleared:
            // this is the line a reader filters by `[web s<n>]`, and the scope
            // is what ties it to the link it closes. sessionLost("requested")
            // then only tears down state.
            diag("info", "ble", "link closed on request");
        }
        setDiagnosticSession(null);
        sessionIdRef.current = null;
        if (!tp) {
            // No live transport, but leave no terminal status behind: the
            // handshakeFailed banner offers this button, and connectToDevice()
            // refuses to start from anything but `disconnected`.
            setStatus(ConnectionStatus.disconnected);
            setDevice(null);
            setScanChoices(null);
            setFailure(null);
            return;
        }
        try {
            await tp.disconnect();
        } catch (error) {
            console.error("Disconnect failed:", getErrorMessage(error));
        } finally {
            sessionLostRef.current?.("requested");
            // Also covers a transport that was only parked for device
            // selection: there is no session to tear down, but the reference
            // and the scanning state must still be cleared.
            if (transportRef.current === tp) transportRef.current = null;
            setScanChoices(null);
            setFailure(null);
            setStatus(ConnectionStatus.disconnected);
        }
    }, []);

    const contextValue: BLEContextValue = useMemo(() => ({
        device,
        server: transport,
        pktCharacteristic: device,
        status,
        failure,
        lastFailure,
        caps,
        connectToDevice,
        disconnect,
        readyToReceive,
        sendEncrypted,
        sendUnencrypted,
        forgetKnownCaps,
        pairPqcDevice,
        retryVerify,
        dismissFailure,
        lastSendError,
        dismissSendError,
        fileCaps,
        requestFileCaps,
        sendFile,
        cancelFileTransfer,
        clearUploads,
        formatSd,
        fileTransferActive,
        scanChoices,
        selectDevice,
        cancelDeviceSelection,
        unsupportedFirmwareVersion,
    }), [device, transport, status, failure, lastFailure, caps, forgetKnownCaps, pairPqcDevice, connectToDevice, disconnect, readyToReceive, sendEncrypted, sendUnencrypted, retryVerify, dismissFailure, lastSendError, dismissSendError, fileCaps, requestFileCaps, sendFile, cancelFileTransfer, clearUploads, formatSd, fileTransferActive, scanChoices, unsupportedFirmwareVersion]);

    return (
        <BLEContext.Provider value={contextValue}>
            {children}
        </BLEContext.Provider>
    );
}
