import {
    createContext,
    useContext,
    useState,
    useRef,
    useMemo,
    useCallback,
} from "react";
import type { RefObject, ReactNode } from "react";
import i18n from "../i18n";
import { keyExists, loadBase64 } from "../services/localSecurity/EncryptedStorage";
import { ECDHContext } from "./ECDHContext";
import { createUnencryptedPacket, unpackResponsePacket, createVerifyPacket, supportsVerify, isVersionCompatible } from "../services/packetService/packetFunctions";
import { PacketQueue } from "../services/packetService/PacketQueue";
import {
    createTransport,
    SERVICE_UUID,
    PACKET_CHARACTERISTIC_UUID,
    SEMAPHORE_CHARACTERISTIC_UUID,
} from "../services/transport";
import type { Transport, DiscoveredDevice } from "../services/transport";
import { toBinary } from "@bufbuild/protobuf";
import { getErrorMessage } from "../lib/utils";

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

export const ConnectionStatus = {
    disconnected: 0,
    ready: 1,
    connected: 2,
    unsupported: 3,
    verifying: 4, // keys derived, VERIFY sent, waiting for PONG
    mismatch: 5,  // DECRYPT_FAILED received or verification timed out
    scanning: 6,  // desktop: scanning for advertising devices (no UI feedback from a native picker)
} as const;
export type ConnectionStatus = typeof ConnectionStatus[keyof typeof ConnectionStatus];

// How long to wait for a PONG after sending a VERIFY packet before
// declaring a key mismatch
const VERIFY_TIMEOUT_MS = 3000;

// How long the desktop scan waits for advertising devices
const SCAN_TIMEOUT_MS = 5000;

interface ReadySignal {
    promise: Promise<void> | null;
    resolve: (() => void) | null;
}

export interface BLEContextValue {
    device: ClipboardDevice | null;
    server: Transport | null;
    pktCharacteristic: ClipboardDevice | null;
    status: ConnectionStatus;
    connectToDevice: () => Promise<void>;
    readyToReceive: RefObject<ReadySignal>;
    sendEncrypted: (inputPayload: unknown, prefix?: number) => Promise<void>;
    sendUnencrypted: (inputString: string) => Promise<void>;
    retryVerify: () => void;
    lastSendError: string | null;
    dismissSendError: () => void;
    // Desktop-only: scan found several devices and is waiting for the user to
    // pick one (the web host uses the browser's own device picker)
    scanChoices: DiscoveredDevice[] | null;
    selectDevice: (id: string) => void;
    cancelDeviceSelection: () => void;
}

export const BLEContext = createContext<BLEContextValue | null>(null);
export const useBLEContext = () => useContext(BLEContext);
export const supportedFirmwareVersions = ["0.9.0^"]; // Supported firmware versions for compatibility checks

export function BLEProvider({ children }: { children: ReactNode }) {

    // BLE Connection Variables
    const [status, setStatus] = useState<ConnectionStatus>(ConnectionStatus.disconnected); // 0 = disconnected, 1 = connected & paired, 2 = connected & not paired
    const [device, setDevice] = useState<ClipboardDevice | null>(null);
    const [scanChoices, setScanChoices] = useState<DiscoveredDevice[] | null>(null);
    const [transport, setTransport] = useState<Transport | null>(null);

    // VERIFY/PONG state: nonce of the in-flight VERIFY packet and its timeout timer
    const verifyNonceRef = useRef<Uint8Array | null>(null);
    const verifyTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
    // Send-failure toast is shown at most once per connection
    const sendErrorShownRef = useRef(false);
    const [lastSendError, setLastSendError] = useState<string | null>(null);

    const transportRef = useRef<Transport | null>(null);

    const { loadKeys, createEncryptedPackets } = useContext(ECDHContext)!;
    const readyToReceive = useRef<ReadySignal>({ promise: null, resolve: null });

    // Send a text string as a byte array without encryption
    const sendUnencrypted = async (inputString: string): Promise<void> => {
        try {
            const packetData = createUnencryptedPacket(inputString);
            await transportRef.current!.write(PACKET_CHARACTERISTIC_UUID, packetData);
        } catch (error) {
            console.error("Error sending AUTH packet", error);
        }
    };

    // Encrypt and send untyped data stream (string, array, etc.) with a random IV and GCM tag added, chunk data if too large
    // inputPayload can be a single payload or an array of payloads
    // Uses a FIFO queue where encryption produces packets and sending consumes them concurrently
    // (encoding into protobuf must be done by the calling function)
    const sendEncrypted = async (inputPayload: unknown, prefix = 0): Promise<void> => {
        const tp = transportRef.current;
        if (!tp) return;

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

                    // Each packet is a ToothPaste DataPacket object with encryptedData component
                    await tp.write(
                        PACKET_CHARACTERISTIC_UUID,
                        toBinary(ToothPacketPB.DataPacketSchema, packet)
                    );
                }
            })();

            // Wait for both producer and consumer to complete
            await Promise.all([producerTask, consumerTask]);

        } catch (error) {
            console.error("Error sending encrypted packet", error);
            // Surface the first failure per connection — sends are otherwise silent
            if (!sendErrorShownRef.current) {
                sendErrorShownRef.current = true;
                setLastSendError(i18n.t("ble.sendFailed", { message: getErrorMessage(error) }));
            }
        }
    };

    // Cancel any in-flight VERIFY exchange (timer + stored nonce)
    const clearVerifyTimer = () => {
        if (verifyTimerRef.current) {
            clearTimeout(verifyTimerRef.current);
            verifyTimerRef.current = null;
        }
        verifyNonceRef.current = null;
    };

    // Send an encrypted VERIFY packet with a fresh nonce and arm the timeout
    const sendVerifyPacket = () => {
        clearVerifyTimer();
        const nonce = crypto.getRandomValues(new Uint8Array(16));
        verifyNonceRef.current = nonce;
        setStatus(ConnectionStatus.verifying);
        void sendEncrypted(createVerifyPacket(nonce));
        verifyTimerRef.current = setTimeout(() => {
            verifyNonceRef.current = null;
            setStatus(ConnectionStatus.mismatch);
        }, VERIFY_TIMEOUT_MS);
    };

    // Load the stored keys, then start the VERIFY/PONG exchange that proves
    // both sides derived the same session key
    const startVerification = async (deviceObj: ClipboardDevice, salt?: Uint8Array<ArrayBuffer>): Promise<void> => {
        clearVerifyTimer();
        try {
            await loadKeys(deviceObj.macAddress, salt);
        } catch (error) {
            console.error("Failed to load keys for verification", error);
            setStatus(ConnectionStatus.mismatch);
            return;
        }
        sendVerifyPacket();
    };

    // Re-run the VERIFY/PONG exchange after a mismatch (keys stay loaded)
    const retryVerify = () => {
        sendVerifyPacket();
    };

    // Stable identity: SendErrorToast's auto-dismiss timer depends on this
    const dismissSendError = useCallback(() => setLastSendError(null), []);

    // Try to load the self public key from storage and send it unencrypted
    const sendAuth = async (device: ClipboardDevice): Promise<void> => {
        if (!transportRef.current) return;

        try {
            const selfPublicKey = await loadBase64(device.macAddress, "SelfPublicKey");

            // If the public key is found send it to verify auth
            if (selfPublicKey) {
                sendUnencrypted(selfPublicKey as string);
            }

        } catch (error) {
            console.error(error);
        }
    };

    // Subscribe to the response notification and dispatch its packets
    const subscribeToResponse = async (tp: Transport, deviceObj: ClipboardDevice): Promise<void> => {
        try {
            await tp.subscribe(SEMAPHORE_CHARACTERISTIC_UUID, async (bytesArray) => {
                var responsePacket = unpackResponsePacket(bytesArray);

                if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.CHALLENGE) {
                    // Firmware >= 0.10.0: verify the derived key via VERIFY/PONG
                    // before trusting the connection. Older firmware would drop
                    // the VERIFY and the timeout would false-positive a mismatch.
                    if (supportsVerify(responsePacket.firmwareVersion)) {
                        await startVerification(deviceObj, responsePacket.challengeData as Uint8Array<ArrayBuffer>);
                    } else {
                        await loadKeys(deviceObj.macAddress, responsePacket.challengeData as Uint8Array<ArrayBuffer>);
                        setStatus(ConnectionStatus.ready);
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
                    setStatus(ConnectionStatus.connected);
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.PONG) {
                    // Only a PONG echoing our in-flight nonce proves the key match
                    const expected = verifyNonceRef.current;
                    const echoed = responsePacket.challengeData;
                    if (expected && echoed && expected.length === echoed.length
                        && expected.every((byte, i) => byte === echoed[i])) {
                        clearVerifyTimer();
                        setStatus(ConnectionStatus.ready);
                    }
                }

                else if (responsePacket.responseType === ToothPacketPB.ResponsePacket_ResponseType.DECRYPT_FAILED) {
                    console.error("Device reports decryption failure (key mismatch)");
                    clearVerifyTimer();
                    setStatus(ConnectionStatus.mismatch);
                }


                console.log("Firmware version:", responsePacket.firmwareVersion);
                if (!isVersionCompatible(responsePacket.firmwareVersion, supportedFirmwareVersions)) {
                    console.error("Incompatible firmware version:", responsePacket.firmwareVersion);
                    setStatus(ConnectionStatus.unsupported);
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
        transportRef.current = tp;

        tp.onDisconnected(() => {
            clearVerifyTimer(); // Cancel any in-flight VERIFY exchange
            sendErrorShownRef.current = false; // Re-arm the send-failure toast
            setStatus(ConnectionStatus.disconnected);
            setDevice(null); // Clear the device object, not doing this causes inconsistent connections when trying to reconnect
            transportRef.current = null;

            console.log("Clipboard Disconnected");
        });

        const connected = await tp.connect(deviceId);
        if (connected.mtu) {
            console.log("Negotiated ATT MTU:", connected.mtu);
        }
        const deviceObj: ClipboardDevice = {
            id: connected.id,
            name: connected.name,
            macAddress: connected.macAddress,
        };

        setTransport(tp);
        setDevice(deviceObj);

        console.log("Connected to device:", deviceObj.name, "MAC:", deviceObj.macAddress);
        await subscribeToResponse(tp, deviceObj); // Subscribe to the BLE characteristic that notifies when a HID message has finished sending

        // Get the MAC : PubKey mapping from storage, if we don't have it we need to pair first
        if (!(await keyExists(deviceObj.macAddress))) {
            console.error("ECDH keys not found for device", deviceObj.macAddress);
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
        try {
            const tp = transportRef.current ?? await createTransport();

            setStatus(ConnectionStatus.scanning);
            const found = await tp.scan(SERVICE_UUID, SCAN_TIMEOUT_MS);

            if (found.length === 0) {
                setStatus(ConnectionStatus.disconnected);
                return;
            }

            if (found.length === 1 || tp.kind === "web") {
                setStatus(ConnectionStatus.disconnected); // connect flow sets the real state
                await connectWithTransport(tp, found[0].id);
            } else {
                // Park the transport and let the UI ask the user which device
                transportRef.current = tp;
                setScanChoices(found);
            }

        } catch (error) {
            console.error("Connection failed", error);

            // Only set status to disconnected if the device is not connected,
            // a ble scan cancel might fail but the device could still be connected
            if (!device) {
                setStatus(ConnectionStatus.disconnected);
            }
        }
    };

    // Desktop device picker callbacks
    const selectDevice = (id: string) => {
        const tp = transportRef.current;
        setScanChoices(null);
        if (!tp) return;
        void connectWithTransport(tp, id).catch((error) => {
            console.error("Connection failed", error);
            setStatus(ConnectionStatus.disconnected);
        });
    };

    const cancelDeviceSelection = () => {
        setScanChoices(null);
        transportRef.current = null;
    };

    const contextValue: BLEContextValue = useMemo(() => ({
        device,
        server: transport,
        pktCharacteristic: device,
        status,
        connectToDevice,
        readyToReceive,
        sendEncrypted,
        sendUnencrypted,
        retryVerify,
        lastSendError,
        dismissSendError,
        scanChoices,
        selectDevice,
        cancelDeviceSelection,
    }), [device, transport, status, connectToDevice, readyToReceive, sendEncrypted, sendUnencrypted, retryVerify, lastSendError, dismissSendError, scanChoices]);

    return (
        <BLEContext.Provider value={contextValue}>
            {children}
        </BLEContext.Provider>
    );
}
