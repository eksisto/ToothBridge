// TauriTransport: each method is one invoke() into the Rust backend
// (src-tauri/src/ble.rs). Notifications arrive as the Tauri event
// "ble-notification" and are dispatched to the handler registered per
// characteristic UUID. The disconnect event is "ble-disconnected".
//
// File chunks are validated against a strictly sequential offset, and
// concurrent ble_write invokes can overtake each other inside the Tauri
// command layer. Keep one write in flight so arrival order matches send
// order; BLE airtime, not the IPC round-trip, is the throughput bottleneck.

import { invoke } from "@tauri-apps/api/core";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import {
    closeDiagnosticTransport,
    diag,
    openDiagnosticTransport,
} from "../../lib/diagnostics";
import type { DiscoveredDevice, ConnectedDevice, DeviceId, Transport, Unsubscribe } from "./types";

const WRITE_WINDOW = 1;

// --- runtime invariants ---------------------------------------------------
// One live transport and one listener set are the premise of the reconnect
// fix: a leftover instance receives the same notifications as the new one and
// every message is handled twice. Counting turns that regression into an
// immediate INVARIANT_VIOLATION instead of a bogus handshake error three
// layers down. The counters are module-wide on purpose, which also means a Vite
// hot reload resets them: listeners leaked across a reload are invisible here.
let liveTransports = 0;
let notificationListeners = 0;
let disconnectListeners = 0;

/** Test hook: the counters deliberately outlive a single test case. */
export function __resetTransportInvariantsForTests(): void {
    liveTransports = 0;
    notificationListeners = 0;
    disconnectListeners = 0;
}

function noteTransportOpened(): void {
    liveTransports++;
    if (liveTransports > 1) {
        diag("error", "transport", "INVARIANT_VIOLATION", {
            count: liveTransports,
            active_listeners: notificationListeners,
        });
    }
}

function noteTransportClosed(): void {
    liveTransports = Math.max(0, liveTransports - 1);
}

function noteNotificationListener(delta: 1 | -1): void {
    notificationListeners = Math.max(0, notificationListeners + delta);
    if (delta === 1 && notificationListeners > 1) {
        diag("error", "transport", "INVARIANT_VIOLATION", {
            active_listeners: notificationListeners,
        });
    }
}

function noteDisconnectListener(delta: 1 | -1): void {
    disconnectListeners = Math.max(0, disconnectListeners + delta);
    if (delta === 1 && disconnectListeners > 1) {
        diag("error", "transport", "INVARIANT_VIOLATION", {
            active_listeners: disconnectListeners,
        });
    }
}

interface NotificationPayload {
    characteristic: string;
    data: number[];
    // Assigned by ble_connect() and attached to every event of that link.
    sessionId?: number;
}

interface DisconnectedPayload {
    sessionId?: number;
}

export class TauriTransport implements Transport {
    readonly kind = "tauri" as const;

    private readonly diagId: number;
    // Rust's session id for the link this instance owns. Every notification and
    // the disconnect event must carry it; anything else belongs to a link that
    // was already torn down and is dropped.
    private sessionId: number | null = null;
    private closed = false;

    private handlers = new Map<string, (data: Uint8Array) => void>();
    private unlistenNotification: UnlistenFn | null = null;
    private unlistenDisconnected: UnlistenFn | null = null;
    // Both scan() and connect() call ensureListeners(); a concurrent pair used
    // to register the same Tauri events twice.
    private listenersReady: Promise<void> | null = null;
    // Bumped by releaseListeners(). The two listen() calls are two Tauri IPC
    // round trips; a disconnect delivered between them must not let the IIFE
    // install a handle after the transport was released (that handle would be
    // unreachable and could never be unlistened).
    private listenerEpoch = 0;
    private disconnectCb: (() => void) | null = null;

    // Write-window state
    private writeQueue: Array<() => void> = [];
    private inFlight = 0;
    // btleplug 0.11 has no MTU accessor, so ble_connect reports null today.
    // Keep the value here so a backend that does report it needs no frontend
    // change.
    private connectedMtu: number | null = null;

    constructor() {
        this.diagId = openDiagnosticTransport();
        noteTransportOpened();
    }

    /**
     * True when an event belongs to the link this instance owns. Events that
     * arrive before connect() resolved (no current session yet) or without a
     * sessionId (older backend) are accepted: the id is a correlation aid, not
     * a security boundary, and Rust starts forwarding before the invoke
     * returns.
     */
    private acceptsEvent(kind: string, eventSession: number | undefined): boolean {
        if (typeof eventSession !== "number" || this.sessionId === null) return true;
        if (eventSession === this.sessionId) return true;
        diag("warn", "transport", `STALE_EVENT_DROPPED ${kind}`, {
            expected_session: this.sessionId,
            actual_session: eventSession,
        });
        return false;
    }

    private ensureListeners(): Promise<void> {
        if (this.unlistenNotification) return Promise.resolve();
        if (!this.listenersReady) {
            const epoch = this.listenerEpoch;
            this.listenersReady = (async () => {
                const unlistenNotification = await listen<NotificationPayload>("ble-notification", (event) => {
                    if (!this.acceptsEvent("notification", event.payload?.sessionId)) return;
                    const { characteristic, data } = event.payload;
                    this.handlers.get(characteristic)?.(new Uint8Array(data));
                });
                noteNotificationListener(1);
                let unlistenDisconnected: UnlistenFn;
                try {
                    unlistenDisconnected = await listen<DisconnectedPayload>("ble-disconnected", (event) => {
                        if (!this.acceptsEvent("disconnected", event.payload?.sessionId)) return;
                        diag("warn", "transport", "LINK_LOST");
                        // The backend dropped this link on its own (board
                        // reboot, range loss). BLEContext replaces this
                        // transport on the next connect without calling
                        // disconnect(), so release both Tauri listeners here
                        // or the stale instance keeps receiving events
                        // alongside the new one. Every notification would
                        // then be handled twice: the duplicated trailing
                        // handshake fragment fails reassembly with "no message
                        // in progress" and the session ends as a bogus key
                        // mismatch.
                        this.releaseListeners();
                        this.disconnectCb?.();
                    });
                    noteDisconnectListener(1);
                } catch (error) {
                    // Do not leave the notification listener behind when the
                    // second registration fails; nothing would ever release it.
                    noteNotificationListener(-1);
                    unlistenNotification();
                    throw error;
                }
                if (epoch !== this.listenerEpoch) {
                    // The transport was released while the two listen() calls
                    // were in flight. Undo both and publish neither, so a
                    // newer registration owns the fields.
                    noteNotificationListener(-1);
                    noteDisconnectListener(-1);
                    unlistenNotification();
                    unlistenDisconnected();
                    return;
                }
                this.unlistenNotification = unlistenNotification;
                this.unlistenDisconnected = unlistenDisconnected;
            })();
        }
        return this.listenersReady;
    }

    private releaseListeners(): void {
        this.listenerEpoch++;
        if (!this.closed) {
            this.closed = true;
            this.sessionId = null;
            noteTransportClosed();
            closeDiagnosticTransport(this.diagId);
        }
        this.handlers.clear();
        if (this.unlistenNotification) {
            noteNotificationListener(-1);
            this.unlistenNotification();
            this.unlistenNotification = null;
        }
        if (this.unlistenDisconnected) {
            noteDisconnectListener(-1);
            this.unlistenDisconnected();
            this.unlistenDisconnected = null;
        }
        this.listenersReady = null;
    }

    async scan(serviceUUID: string, timeoutMs = 5000): Promise<DiscoveredDevice[]> {
        await this.ensureListeners();
        return invoke<DiscoveredDevice[]>("ble_scan", { serviceUuid: serviceUUID, timeoutMs });
    }

    async connect(id: DeviceId): Promise<ConnectedDevice> {
        if (this.closed) {
            // A released transport already decremented the counters above.
            // Registering listeners here again would do so uncounted, quietly
            // disabling the check this class exists to provide.
            throw new Error("connect() called on a released transport");
        }
        await this.ensureListeners();
        const connected = await invoke<ConnectedDevice>("ble_connect", { deviceId: id });
        this.connectedMtu = connected.mtu;
        this.sessionId = connected.sessionId ?? null;
        return connected;
    }

    mtu(): number | null {
        return this.connectedMtu;
    }

    async subscribe(characteristicUUID: string, handler: (data: Uint8Array) => void): Promise<Unsubscribe> {
        this.handlers.set(characteristicUUID, handler);
        try {
            await invoke("ble_subscribe", { characteristicUuid: characteristicUUID });
        } catch (error) {
            // The Tauri event was not wired up Rust-side; keeping the handler
            // would make a later subscription of the same UUID look active
            // while its events are silently dropped.
            if (this.handlers.get(characteristicUUID) === handler) {
                this.handlers.delete(characteristicUUID);
            }
            throw error;
        }

        return async () => {
            // Only the subscription that still owns the slot may clear it: a
            // later subscribe() on the same UUID already replaced this one.
            if (this.handlers.get(characteristicUUID) !== handler) return;
            this.handlers.delete(characteristicUUID);
            try {
                await invoke("ble_unsubscribe", { characteristicUuid: characteristicUUID });
            } catch {
                // The link may already be gone; the Rust side cleans up on disconnect
            }
        };
    }

    async read(characteristicUUID: string): Promise<Uint8Array> {
        const data = await invoke<number[]>("ble_read", { characteristicUuid: characteristicUUID });
        return new Uint8Array(data);
    }

    async write(characteristicUUID: string, data: Uint8Array): Promise<void> {
        await this.enqueueWrite(characteristicUUID, data, false);
    }

    async writeWithResponse(characteristicUUID: string, data: Uint8Array): Promise<void> {
        await this.enqueueWrite(characteristicUUID, data, true);
    }

    private async enqueueWrite(
        characteristicUUID: string,
        data: Uint8Array,
        withResponse: boolean
    ): Promise<void> {
        if (this.inFlight >= WRITE_WINDOW) {
            await new Promise<void>((resolve) => this.writeQueue.push(resolve));
        }
        this.inFlight++;
        try {
            // Serialize as plain array: Tauri IPC JSON-serializes; a plain
            // number[] survives the boundary unambiguouslly
            await invoke("ble_write", {
                characteristicUuid: characteristicUUID,
                data: Array.from(data),
                withResponse,
            });
        } finally {
            this.inFlight--;
            this.writeQueue.shift()?.();
        }
    }

    onDisconnected(cb: () => void): void {
        this.disconnectCb = cb;
    }

    async disconnect(): Promise<void> {
        // Read before releaseListeners(), which drops it. This is also the only
        // "did I open a link" signal needed: Rust returns the id only on a
        // successful connect, so a scanner-only transport and a connect that
        // failed both leave it null. Neither may call ble_disconnect: the next
        // ble_connect closes whatever the failed attempt left behind, and a
        // late request from this instance would close the newer link.
        const sessionId = this.sessionId;
        this.connectedMtu = null;
        this.releaseListeners();
        if (sessionId !== null) {
            await invoke("ble_disconnect", { expectedSessionId: sessionId });
        }
    }
}
