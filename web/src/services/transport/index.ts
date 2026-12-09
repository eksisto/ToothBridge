// Host detection: pick the Transport implementation for the current host.
// The Tauri WebView exposes window.__TAURI_INTERNALS__ before any bundle code
// runs, so a synchronous check is safe at module scope.

import type { Transport } from "./types";
import { WebTransport } from "./WebTransport";

export type { Transport, DiscoveredDevice, ConnectedDevice, DeviceId, Unsubscribe } from "./types";
export {
    SERVICE_UUID,
    PACKET_CHARACTERISTIC_UUID,
    SEMAPHORE_CHARACTERISTIC_UUID,
    MAC_CHARACTERISTIC_UUID,
} from "./WebTransport";

export function isTauriHost(): boolean {
    return typeof window !== "undefined" && "__TAURI_INTERNALS__" in window;
}

export async function createTransport(): Promise<Transport> {
    if (isTauriHost()) {
        const { TauriTransport } = await import("./TauriTransport");
        return new TauriTransport();
    }
    return new WebTransport();
}
