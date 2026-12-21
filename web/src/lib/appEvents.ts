// Cross-view requests that only the navbar can fulfil, because it owns the
// auth gate and the browser's device picker. Views dispatch the event instead
// of calling connectToDevice() directly, so unlocking stays in one place.
export const REQUEST_CONNECT_EVENT = "toothbrush:request-connect";

export function requestConnect(): void {
    window.dispatchEvent(new Event(REQUEST_CONNECT_EVENT));
}

// Fired after the transport accepts an encrypted packet. The capture
// console's LinkRail listens for it to draw a packet crossing the link; this
// is purely client-side feedback and needs nothing from the firmware.
export const PACKET_SENT_EVENT = "toothbrush:packet-sent";

export function notifyPacketSent(): void {
    window.dispatchEvent(new Event(PACKET_SENT_EVENT));
}
