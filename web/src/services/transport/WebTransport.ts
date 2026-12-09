// WebTransport: the navigator.bluetooth logic extracted verbatim from the old
// BLEContext.tsx, wrapped in the Transport interface. Browser-only.

import type { DiscoveredDevice, ConnectedDevice, DeviceId, Transport } from "./types";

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

export class WebTransport implements Transport {
    readonly kind = "web" as const;

    private device: ClipboardDevice | null = null;
    private service: BluetoothRemoteGATTService | null = null;
    private notifyChar: BluetoothRemoteGATTCharacteristic | null = null;
    private notifyHandler: ((data: Uint8Array) => void) | null = null;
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

        device.addEventListener("gattserverdisconnected", () => {
            this.device = null;
            this.service = null;
            this.notifyChar = null;
            this.disconnectCb?.();
        });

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
        this.notifyChar = await retryAsyncCall(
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

        return { id: device.id, name: device.name ?? null, macAddress: macStr, mtu: null };
    }

    // Web Bluetooth deliberately hides the negotiated ATT MTU. The handshake
    // layer falls back to its conservative fragment size.
    mtu(): number | null {
        return null;
    }

    async subscribe(characteristicUUID: string, handler: (data: Uint8Array) => void): Promise<void> {
        const char = await this.getChar(characteristicUUID);
        await char.startNotifications();
        this.notifyHandler = handler;
        char.addEventListener("characteristicvaluechanged", (event: Event) => {
            const target = event.target as BluetoothRemoteGATTCharacteristic;
            const value = target.value!;
            this.notifyHandler?.(new Uint8Array(value.buffer, value.byteOffset, value.byteLength));
        });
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

    onDisconnected(cb: () => void): void {
        this.disconnectCb = cb;
    }

    async disconnect(): Promise<void> {
        this.device?.gatt?.disconnect();
        this.device = null;
        this.service = null;
        this.notifyChar = null;
    }

    private async getChar(uuid: string): Promise<BluetoothRemoteGATTCharacteristic> {
        if (!this.service) {
            throw new Error("WebTransport: not connected");
        }
        return this.service.getCharacteristic(uuid);
    }
}
