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
import type { DiscoveredDevice, ConnectedDevice, DeviceId, Transport, Unsubscribe } from "./types";

const WRITE_WINDOW = 1;

interface NotificationPayload {
    characteristic: string;
    data: number[];
}

export class TauriTransport implements Transport {
    readonly kind = "tauri" as const;

    private handlers = new Map<string, (data: Uint8Array) => void>();
    private unlistenNotification: UnlistenFn | null = null;
    private unlistenDisconnected: UnlistenFn | null = null;
    private disconnectCb: (() => void) | null = null;

    // Write-window state
    private writeQueue: Array<() => void> = [];
    private inFlight = 0;
    // btleplug 0.11 has no MTU accessor, so ble_connect reports null today.
    // Keep the value here so a backend that does report it needs no frontend
    // change.
    private connectedMtu: number | null = null;

    private async ensureListeners(): Promise<void> {
        if (this.unlistenNotification) return;
        this.unlistenNotification = await listen<NotificationPayload>("ble-notification", (event) => {
            const { characteristic, data } = event.payload;
            this.handlers.get(characteristic)?.(new Uint8Array(data));
        });
        this.unlistenDisconnected = await listen("ble-disconnected", () => {
            this.disconnectCb?.();
        });
    }

    async scan(serviceUUID: string, timeoutMs = 5000): Promise<DiscoveredDevice[]> {
        await this.ensureListeners();
        return invoke<DiscoveredDevice[]>("ble_scan", { serviceUuid: serviceUUID, timeoutMs });
    }

    async connect(id: DeviceId): Promise<ConnectedDevice> {
        await this.ensureListeners();
        const connected = await invoke<ConnectedDevice>("ble_connect", { deviceId: id });
        this.connectedMtu = connected.mtu;
        return connected;
    }

    mtu(): number | null {
        return this.connectedMtu;
    }

    async subscribe(characteristicUUID: string, handler: (data: Uint8Array) => void): Promise<Unsubscribe> {
        this.handlers.set(characteristicUUID, handler);
        await invoke("ble_subscribe", { characteristicUuid: characteristicUUID });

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
        this.connectedMtu = null;
        this.handlers.clear();
        this.unlistenNotification?.();
        this.unlistenNotification = null;
        this.unlistenDisconnected?.();
        this.unlistenDisconnected = null;
        await invoke("ble_disconnect");
    }
}
