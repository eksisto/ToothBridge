// Global input capture (desktop only).
//
// While the Rust grab is active, system-wide keyboard/mouse events arrive as
// "input-event" Tauri events and are mapped here onto the same
// packet-building handlers the DOM capture path uses. Because the grab
// swallows events at OS level, the WebView never sees them, so no double
// sends are possible while global capture is on.
//
// Capture modes reported by the backend: "x11" (Linux X11 grab) and
// "windows" (Win32 low-level hooks) = full grab; "wayland"/"none" =
// unavailable; "uncompiled" = built without the global-input feature. In the
// unavailable modes the UI stays on window-focused DOM capture and labels the
// mode.

import { useCallback, useEffect, useRef, useState } from "react";
import type { UnlistenFn } from "@tauri-apps/api/event";
import { keyboardHandler } from "./keyboardHandler";
import { createMouseStream, MAX_MOUSE_FRAMES_PER_PACKET } from "../packetService/packetFunctions";
import { HIDMap } from "./HIDMap";
import type { SendEncrypted } from "./mouseHandler";
import { isTauriHost } from "../transport";
import { getErrorMessage } from "../../lib/utils";

interface InputEventPayload {
    kind: "key_down" | "mouse_frames" | "mouse_down" | "mouse_up" | "wheel";
    key: string | null;
    modifiers: string[];
    button: number | null;
    frames: Array<{ x: number; y: number }> | null;
    deltaY: number | null;
}

export type { InputEventPayload };

// Field names above must match src-tauri/src/input_event.rs; the Rust side
// serialises with #[serde(rename_all = "camelCase")] and both tests compare
// against shared/input_event_contract.json. `delta_y` on the Rust struct is
// `deltaY` here — that mismatch silently dropped every wheel event once.

/**
 * Map one grab event onto the same packet handlers the DOM capture path uses.
 * Pure (except for the handler call) so the wheel/click mapping is testable
 * without a WebView.
 */
export function dispatchInputEvent(e: InputEventPayload, send: SendEncrypted): void {
    switch (e.kind) {
        case "key_down": {
            const key = e.key ?? "";
            const mods = e.modifiers ?? [];
            if (key.length === 1) {
                // Printable: mirror the DOM capture path — Shift+char and
                // real combos go as keycodes (preserves capitalization and
                // shortcuts), bare characters as text stream
                if (mods.length > 0) {
                    keyboardHandler.sendKeyCode(key, mods, send);
                } else {
                    keyboardHandler.sendKeyboardString(key, send);
                }
            } else if (HIDMap[key] !== undefined) {
                keyboardHandler.sendKeyCode(key, mods, send);
            }
            break;
        }
        case "mouse_frames":
            if (e.frames && e.frames.length > 0) {
                for (let i = 0; i < e.frames.length; i += MAX_MOUSE_FRAMES_PER_PACKET) {
                    send(createMouseStream(e.frames.slice(i, i + MAX_MOUSE_FRAMES_PER_PACKET), 0, 0, 0, 0));
                }
            }
            break;
        case "mouse_down":
        case "mouse_up": {
            // Click reports use 1 = down, 2 = release (matches the DOM path)
            const v = e.kind === "mouse_down" ? 1 : 2;
            if (e.button === 1) send(createMouseStream([], v, 0, 0, 0));
            else if (e.button === 2) send(createMouseStream([], 0, v, 0, 0));
            else if (e.button === 3) send(createMouseStream([], 0, 0, v, 0));
            break;
        }
        case "wheel":
            if (typeof e.deltaY === "number" && e.deltaY !== 0) {
                send(createMouseStream([], 0, 0, 0, e.deltaY > 0 ? -1 : 1));
            }
            break;
    }
}

export type CaptureMode = "x11" | "windows" | "wayland" | "none" | "uncompiled";

/** Modes in which the backend can grab keyboard and mouse system-wide. */
export function captureModeSupported(mode: CaptureMode | null): boolean {
    return mode === "x11" || mode === "windows";
}

/** i18n key for the capture-mode label in the Live Capture bar. */
export function captureModeLabelKey(mode: CaptureMode | null, active: boolean): string {
    if (captureModeSupported(mode)) {
        return active ? "liveCapture.globalActive" : "liveCapture.globalInactive";
    }
    if (mode === "wayland") return "liveCapture.globalUnsupportedWayland";
    if (mode === "uncompiled") return "liveCapture.globalUnsupportedNotCompiled";
    return "liveCapture.globalUnsupported";
}

export interface GlobalCaptureController {
    /** null while probing, then the backend's capture capability */
    mode: CaptureMode | null;
    active: boolean;
    error: string | null;
    start: () => void;
    stop: () => void;
}

export function useGlobalCapture(sendEncrypted: SendEncrypted, enabled = true): GlobalCaptureController {
    const [mode, setMode] = useState<CaptureMode | null>(null);
    const [active, setActive] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const unlistenRef = useRef<UnlistenFn | null>(null);
    const unlistenStoppedRef = useRef<UnlistenFn | null>(null);
    const sendRef = useRef(sendEncrypted);
    sendRef.current = sendEncrypted;
    // The grab keeps swallowing OS events while the link is down; without
    // this gate those keys never reach the target and never reach the local
    // window either.
    const enabledRef = useRef(enabled);
    enabledRef.current = enabled;

    // Probe the capture capability once on the desktop host. The grab thread
    // outlives the page, so a reloaded webview can inherit an active grab that
    // has no listener left: every key is then swallowed with nowhere to go.
    // Releasing it here is the only safe recovery.
    useEffect(() => {
        if (!isTauriHost()) return;
        let cancelled = false;
        void (async () => {
            try {
                const { invoke } = await import("@tauri-apps/api/core");
                const [captureMode, backendActive] = await Promise.all([
                    invoke<CaptureMode>("input_capture_mode"),
                    invoke<boolean>("input_grab_active").catch(() => false),
                ]);
                if (cancelled) return;
                setMode(captureMode ?? "none");
                if (backendActive) {
                    console.warn("[capture] releasing a grab left running by a previous page");
                    await invoke("input_stop_grab");
                }
            } catch {
                if (!cancelled) setMode("none");
            }
        })();
        return () => { cancelled = true; };
    }, []);

    const dispatch = useCallback((e: InputEventPayload) => {
        if (!enabledRef.current) return;
        dispatchInputEvent(e, sendRef.current);
    }, []);

    const teardown = useCallback(() => {
        unlistenRef.current?.();
        unlistenRef.current = null;
        unlistenStoppedRef.current?.();
        unlistenStoppedRef.current = null;
    }, []);

    // The backend flag is the authority on whether capture is running. It used
    // to live only in this component, so a backend-side stop (grab thread
    // exit, hotkey, link loss) left the toggle showing "capturing" while
    // Ctrl+F12 had already stopped working. Poll while active and follow it.
    useEffect(() => {
        if (!isTauriHost() || !active) return;
        let cancelled = false;
        const id = setInterval(() => {
            void (async () => {
                try {
                    const { invoke } = await import("@tauri-apps/api/core");
                    const running = await invoke<boolean>("input_grab_active");
                    if (cancelled || running) return;
                    setActive(false);
                    setError("Global input capture stopped; using window-focused capture.");
                    teardown();
                } catch {
                    // A failed probe is not evidence of a stop; retry next tick.
                }
            })();
        }, 1000);
        return () => {
            cancelled = true;
            clearInterval(id);
        };
    }, [active, teardown]);

    const start = useCallback(() => {
        setError(null);
        if (!isTauriHost()) return;
        if (mode !== null && !captureModeSupported(mode)) {
            // The button is disabled in this state too; this guards other
            // callers (and makes the failure visible instead of claiming
            // that capture is running).
            setError("Global input capture is unavailable in this session; using window-focused capture.");
            return;
        }
        void (async () => {
            try {
                const { invoke } = await import("@tauri-apps/api/core");
                const { listen } = await import("@tauri-apps/api/event");
                await invoke("input_start_grab");
                // The start command only resolves once the grab loop is
                // actually running; an immediate failure (Wayland, missing
                // /dev/input permission) comes back as an Err instead of a
                // silently inactive capture.
                if (!unlistenRef.current) {
                    unlistenRef.current = await listen<InputEventPayload>("input-event", (ev) => dispatch(ev.payload));
                    // Escape hotkey (Ctrl+F12) stops the grab on the Rust side
                    unlistenStoppedRef.current = await listen("input-capture-stopped", () => setActive(false));
                }
                setActive(true);
            } catch (e) {
                setError(getErrorMessage(e));
            }
        })();
    }, [dispatch, mode]);

    const stop = useCallback(() => {
        setActive(false);
        teardown();
        if (!isTauriHost()) return;
        void (async () => {
            try {
                const { invoke } = await import("@tauri-apps/api/core");
                await invoke("input_stop_grab");
            } catch {
                // grab already stopped
            }
        })();
    }, [teardown]);

    useEffect(() => teardown, [teardown]);

    // Stop the OS grab when the link drops or the view unmounts: the grab
    // swallows every key locally, so leaving it running with no target makes
    // the whole machine look like it stopped accepting input.
    useEffect(() => {
        if (!enabled && active) {
            setActive(false);
            teardown();
            if (!isTauriHost()) return;
            void (async () => {
                try {
                    const { invoke } = await import("@tauri-apps/api/core");
                    await invoke("input_stop_grab");
                } catch {
                    // grab already stopped
                }
            })();
        }
    }, [enabled, active, teardown]);

    return { mode, active, error, start, stop };
}
