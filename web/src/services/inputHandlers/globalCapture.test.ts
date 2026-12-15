import { describe, it, expect } from "vitest";

import { captureModeLabelKey, captureModeSupported } from "./globalCapture";

describe("global capture mode gating", () => {
    it("enables system-wide capture on Linux X11 and Windows", () => {
        expect(captureModeSupported("x11")).toBe(true);
        expect(captureModeSupported("windows")).toBe(true);
    });

    it("keeps window-focused capture for unsupported sessions", () => {
        expect(captureModeSupported("wayland")).toBe(false);
        expect(captureModeSupported("none")).toBe(false);
        expect(captureModeSupported("uncompiled")).toBe(false);
        expect(captureModeSupported(null)).toBe(false);
    });
});

describe("global capture mode label", () => {
    it("labels supported modes by whether the grab is active", () => {
        for (const mode of ["x11", "windows"] as const) {
            expect(captureModeLabelKey(mode, false)).toBe("liveCapture.globalInactive");
            expect(captureModeLabelKey(mode, true)).toBe("liveCapture.globalActive");
        }
    });

    it("names the reason a mode cannot grab", () => {
        expect(captureModeLabelKey("wayland", false)).toBe("liveCapture.globalUnsupportedWayland");
        expect(captureModeLabelKey("uncompiled", false)).toBe("liveCapture.globalUnsupportedNotCompiled");
        expect(captureModeLabelKey("none", false)).toBe("liveCapture.globalUnsupported");
        expect(captureModeLabelKey(null, false)).toBe("liveCapture.globalUnsupported");
    });
});
