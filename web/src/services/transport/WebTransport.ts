// WebTransport: the navigator.bluetooth logic extracted verbatim from the old
// BLEContext.tsx, wrapped in the Transport interface. Browser-only.

import type { DiscoveredDevice, ConnectedDevice, DeviceId, Transport, Unsubscribe } from "./types";

type ClipboardDevice = BluetoothDevice & { macAddress?: string };

export const SERVICE_UUID = "19b10000-e8f2-537e-4f6c-d104768a1214";
export const PACKET_CHARACTERISTIC_UUID = "6856e119-2c7b-455a-bf42-cf7ddd2c5907";
export const SEMAPHORE_CHARACTERISTIC_UUID = "6856e119-2c7b-455a-bf42-cf7ddd2c5908";
export const MAC_CHARACTERISTIC_UUID = "19b10002-e8f2-537e-4f6c-d104768a1214";

// Generic retry wrapper for async BLE calls
const retryAsyncCall = async <TParam, TResult>(
    fn: (param: TParam) => Promise<TResult>,
    param: TParam,
    attempts = 3,
    warnMsg = "Retrying..."
): Promise<TResult> => {
    for (let i = 0; i < attempts; i++) {
        try {
            return await fn(param);
        } catch (err) {
            if (i < attempts - 1) {
                console.warn(warnMsg, err);
                await new Promise((r) => setTimeout(r, 300));
            } else {
                throw err;
            }
        }
    }
    throw new Error("retryAsyncCall: exhausted attempts");
};

interface Subscription {
    char: BluetoothRemoteGATTCharacteristic;
    listener: (event: Event) => void;
}

export class WebTransport implements Transport {
    readonly kind = "web" as const;

    private device: ClipboardDevice | null = null;
    private service: BluetoothRemoteGATTService | null = null;
    // One listener per characteristic: re-subscribing replaces the previous
    // one instead of stacking a second listener on the same GATT attribute.
    // A stacked listener used to dispatch every notification N times after
    // the user pressed "connect" while already connected, which made the
    // v2/suite-2 fragment reassembler reject its own fragments.
    private subscriptions = new Map<string, Subscription>();
    // Device the disconnect listener is attached to. Kept separately from
    // `device` because the event handler clears that field while the listener
    // still has to be removable on the next connect()/disconnect().
    private gattDevice: BluetoothDevice | null = null;
    private gattListener: (() => void) | null = null;
    private disconnectCb: (() => void) | null = null;

    async scan(serviceUUID: string): Promise<DiscoveredDevice[]> {
        const device = await navigator.bluetooth.requestDevice({
            filters: [{ services: [serviceUUID] }],
        }) as ClipboardDevice;
        this.device = device; // connect(id) reuses it instead of reopening the picker
        return [{ id: device.id, name: device.name ?? null, mac: null }];
    }

    async connect(id: DeviceId): Promise<ConnectedDevice> {
        // Web Bluetooth only hands out devices through requestDevice(); reuse
        // the one from scan() when it matches, otherwise ask again.
        let device = this.device?.id === id ? this.device : await navigator.bluetooth.requestDevice({
            filters: [{ services: [SERVICE_UUID] }],
        }) as ClipboardDevice;

        // A reconnect reuses the same device object; drop the previous
        // disconnect listener before adding the new one.
        if (this.gattListener) {
            this.gattDevice?.removeEventListener("gattserverdisconnected", this.gattListener);
        }
        this.gattDevice = device;
        this.gattListener = () => {
            // The link is gone for good: detach this instance's listeners so
            // it cannot keep observing the next connection on the same
            // BluetoothDevice object (BLEContext creates a new transport per
            // connect and drops this one without calling disconnect()).
            if (this.gattDevice && this.gattListener) {
                this.gattDevice.removeEventListener("gattserverdisconnected", this.gattListener);
            }
            this.gattDevice = null;
            this.gattListener = null;
            this.device = null;
            this.service = null;
            void this.unsubscribeAll();
            this.disconnectCb?.();
        };
        device.addEventListener("gattserverdisconnected", this.gattListener);

        if (!device.gatt!.connected) {
            await device.gatt!.connect();
        }

        const server = device.gatt!;
        await new Promise<void>(r => setTimeout(r, 200)); // Wait a bit before getting any GATT information

        this.service = await retryAsyncCall(
            (uuid: BluetoothServiceUUID) => server.getPrimaryService(uuid),
            SERVICE_UUID,
            3,
            "Retrying service discovery..."
        );

        // Discover all characteristics up front so read/write/subscribe work
        // without further discovery
        await retryAsyncCall(
            (uuid: BluetoothCharacteristicUUID) => this.service!.getCharacteristic(uuid),
            PACKET_CHARACTERISTIC_UUID,
            3,
            "Retrying characteristic discovery..."
        );
        await retryAsyncCall(
            (uuid: BluetoothCharacteristicUUID) => this.service!.getCharacteristic(uuid),
            SEMAPHORE_CHARACTERISTIC_UUID,
            3,
            "Retrying characteristic discovery..."
        );
        const macChar = await retryAsyncCall(
            (uuid: BluetoothCharacteristicUUID) => this.service!.getCharacteristic(uuid),
            MAC_CHARACTERISTIC_UUID,
            3,
            "Retrying characteristic discovery..."
        );

        const macBytes = await this.read(MAC_CHARACTERISTIC_UUID);
        let macStr = '';
        for (let i = 0; i < macBytes.byteLength; i++) {
            macStr += macBytes[i].toString(16).padStart(2, '0');
        }
        device.macAddress = macStr;
        this.device = device;

        return { id: device.id, name: device.name ?? null, macAddress: macStr, mtu: null, sessionId: null };
    }

    // Web Bluetooth deliberately hides the negotiated ATT MTU. The handshake
    // layer falls back to its conservative fragment size.
    mtu(): number | null {
        return null;
    }

    async subscribe(characteristicUUID: string, handler: (data: Uint8Array) => void): Promise<Unsubscribe> {
        // Replace, don't stack: the same characteristic can be subscribed
        // again after a reconnect without duplicating dispatches.
        await this.unsubscribe(characteristicUUID);

        const char = await this.getChar(characteristicUUID);
        await char.startNotifications();

        const listener = (event: Event) => {
            const target = event.target as BluetoothRemoteGATTCharacteristic;
            const value = target.value;
            if (!value) return;
            handler(new Uint8Array(value.buffer, value.byteOffset, value.byteLength));
        };
        char.addEventListener("characteristicvaluechanged", listener);
        this.subscriptions.set(characteristicUUID, { char, listener });

        return () => this.unsubscribe(characteristicUUID);
    }

    async unsubscribe(characteristicUUID: string): Promise<void> {
        const subscription = this.subscriptions.get(characteristicUUID);
        if (!subscription) return;
        this.subscriptions.delete(characteristicUUID);
        subscription.char.removeEventListener("characteristicvaluechanged", subscription.listener);
        try {
            await subscription.char.stopNotifications();
        } catch {
            // The GATT link may already be gone; the listener is removed either way
        }
    }

    async read(characteristicUUID: string): Promise<Uint8Array> {
        const char = await this.getChar(characteristicUUID);
        const dataView = await char.readValue();
        return new Uint8Array(dataView.buffer, dataView.byteOffset, dataView.byteLength);
    }

    async write(characteristicUUID: string, data: Uint8Array): Promise<void> {
        const char = await this.getChar(characteristicUUID);
        // Copy so the buffer is standalone: Web Bluetooth detaches transferred
        // buffers and callers reuse their source arrays
        const copy = new Uint8Array(data.byteLength);
        copy.set(data);
        await char.writeValueWithoutResponse(copy);
    }

    // Handshake fragments: one message spans up to 32 writes, so each one must
    // be acknowledged before the next. Web Bluetooth exposes this directly.
    async writeWithResponse(characteristicUUID: string, data: Uint8Array): Promise<void> {
        const char = await this.getChar(characteristicUUID);
        const copy = new Uint8Array(data.byteLength);
        copy.set(data);
        await char.writeValueWithResponse(copy);
    }

    onDisconnected(cb: () => void): void {
        this.disconnectCb = cb;
    }

    async disconnect(): Promise<void> {
        await this.unsubscribeAll();
        if (this.gattDevice && this.gattListener) {
            this.gattDevice.removeEventListener("gattserverdisconnected", this.gattListener);
        }
        this.gattDevice = null;
        this.gattListener = null;
        this.device?.gatt?.disconnect();
        this.device = null;
        this.service = null;
    }

    private async unsubscribeAll(): Promise<void> {
        const uuids = [...this.subscriptions.keys()];
        await Promise.all(uuids.map((uuid) => this.unsubscribe(uuid)));
    }

    private async getChar(uuid: string): Promise<BluetoothRemoteGATTCharacteristic> {
        if (!this.service) {
            throw new Error("WebTransport: not connected");
        }
        return this.service.getCharacteristic(uuid);
    }
}
