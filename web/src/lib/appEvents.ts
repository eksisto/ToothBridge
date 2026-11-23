// Cross-view requests that only the navbar can fulfil, because it owns the
// auth gate and the browser's device picker. Views dispatch the event instead
// of calling connectToDevice() directly, so unlocking stays in one place.
export const REQUEST_CONNECT_EVENT = "toothbrush:request-connect";

export function requestConnect(): void {
    window.dispatchEvent(new Event(REQUEST_CONNECT_EVENT));
}
