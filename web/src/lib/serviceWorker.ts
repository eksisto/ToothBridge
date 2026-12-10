// Service worker policy: the browser page registers one, the desktop window
// never does.
//
// VitePWA runs with `injectRegister: false` so this module decides. The desktop
// window loads its bundle through the Tauri custom protocol (tauri://localhost),
// and WebKit refuses a service worker whose script URL is not HTTP(S):
//
//   TypeError: serviceWorker.register() must be called with a script URL whose
//   protocol is either HTTP or HTTPS
//
// Verified on WebKitGTK 2.54.3 behind Tauri 2.12.5 (docs/WEBAPP.md has the
// probe). Registration cannot succeed there, so there is also nothing for an
// older build to have left behind. The host check exists so every desktop launch
// does not throw that error for a feature the window can never have.

import { isTauriHost } from "../services/transport";

// Pure on purpose: the policy is worth a test, and a test needs no DOM
// (src/lib/serviceWorker.test.ts).
export function shouldRegisterServiceWorker(desktopHost: boolean, supportsServiceWorker: boolean): boolean {
    return supportsServiceWorker && !desktopHost;
}

export function registerServiceWorker(): void {
    if (!shouldRegisterServiceWorker(isTauriHost(), hasServiceWorkerSupport())) return;

    void import("virtual:pwa-register")
        .then(({ registerSW }) => {
            registerSW({ immediate: true });
        })
        .catch((error) => {
            // Offline support is optional; never let it break the app load.
            console.warn("[pwa] service worker registration failed", error);
        });
}

function hasServiceWorkerSupport(): boolean {
    return typeof navigator !== "undefined" && "serviceWorker" in navigator;
}
