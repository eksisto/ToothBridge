import { describe, expect, it } from "vitest";
import { shouldRegisterServiceWorker } from "./serviceWorker";

// The desktop window loads the bundle from tauri://localhost, where WebKit
// rejects service workers outright (script URL must be HTTP(S)), so the desktop
// branch must never call register(). Browser pages keep theirs for offline use.
describe("shouldRegisterServiceWorker", () => {
    it("registers in a browser page", () => {
        expect(shouldRegisterServiceWorker(false, true)).toBe(true);
    });

    it("never registers in the desktop window", () => {
        expect(shouldRegisterServiceWorker(true, true)).toBe(false);
    });

    it("stays out of the way where the platform has no worker support", () => {
        expect(shouldRegisterServiceWorker(false, false)).toBe(false);
        expect(shouldRegisterServiceWorker(true, false)).toBe(false);
    });
});
