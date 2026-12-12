// Transport abstraction over the BLE link.
// Two implementations: WebTransport (navigator.bluetooth) and TauriTransport
// (invoke() into the Rust backend). The connection state machine in BLEContext
// sits on top of this interface and is shared by both hosts.

export type DeviceId = string;

// Removes a notification listener. Idempotent: a second call is a no-op.
export type Unsubscribe = () => Promise<void>;

// A device as reported by scan(). There is no MAC here: the browser obfuscates
// it and the desktop backend only has btleplug's opaque id, so both hosts read
// the address from the GATT characteristic after connecting. A picker that
// wants to show it has to connect first.
export interface DiscoveredDevice {
    id: DeviceId;
    name: string | null;
}

// A connected device. macAddress comes from the device's MAC GATT
// characteristic on both hosts, bypassing Web Bluetooth's MAC obfuscation.
export interface ConnectedDevice {
    id: DeviceId;
    name: string | null;
    macAddress: string;
    // Effective ATT MTU if the host reports it (may be null); see mtu().
    mtu: number | null;
    // Session id assigned by the Rust backend at ble_connect(). It is the one
    // number every Rust log line and event of this link carries, so a client
    // log can be joined with `[ble s<n>]` without a second counter. Null on the
    // browser host, which has no Rust side; diagnostics then print `[web t<n>]`.
    sessionId: number | null;
}

export interface Transport {
    readonly kind: "web" | "tauri";

    // Web: opens the browser's device picker and resolves with 0 or 1 device.
    // Tauri: runs a scan for `timeoutMs` and resolves with every device
    // advertising the ToothBridge service found in that window.
    scan(serviceUUID: string, timeoutMs?: number): Promise<DiscoveredDevice[]>;

    // Connect, discover the ToothBridge service/characteristics and read the MAC
    // characteristic. Throws on failure.
    connect(id: DeviceId): Promise<ConnectedDevice>;

    // Effective ATT MTU of the current link, or null when the host hides it
    // (Web Bluetooth has no API; btleplug 0.11 does not expose one either).
    // Callers fall back to a conservative handshake fragment size on null.
    mtu(): number | null;

    // Forward notifications for a characteristic to the handler. Resolves
    // with the matching unsubscribe function; subscribing twice to the same
    // characteristic replaces the previous subscription instead of stacking
    // a second listener on the GATT attribute.
    subscribe(
        characteristicUUID: string,
        handler: (data: Uint8Array) => void
    ): Promise<Unsubscribe>;

    // Read a characteristic once (used for the MAC characteristic on Web).
    read(characteristicUUID: string): Promise<Uint8Array>;

    // Write-without-response to a characteristic. Implementations may keep
    // several writes in flight; the promise resolves once the write completed.
    write(characteristicUUID: string, data: Uint8Array): Promise<void>;

    // Write-with-response (ATT-level acknowledgement) to a characteristic.
    // Handshake fragments use this: they are a single message spread over up to
    // 32 writes, and a single dropped fragment makes the board discard the whole
    // reassembly. Hosts that cannot request it may omit the method; callers then
    // fall back to write() plus an inter-fragment delay.
    writeWithResponse?(characteristicUUID: string, data: Uint8Array): Promise<void>;

    // Register a callback fired exactly once when the link drops unexpectedly.
    onDisconnected(cb: () => void): void;

    disconnect(): Promise<void>;
}
