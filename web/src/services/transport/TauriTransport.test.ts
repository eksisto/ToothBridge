import { beforeEach, describe, expect, it, vi } from "vitest";

type Listener = (event: { payload: unknown }) => void;

const h = vi.hoisted(() => {
    const bus = new Map<string, Set<Listener>>();
    return {
        bus,
        sessionId: 1,
        invoke: vi.fn(async (command: string) => {
            if (command === "ble_connect") {
                return {
                    id: "dev-1",
                    name: "Tooth",
                    macAddress: "aa:bb:cc:dd:ee:ff",
                    mtu: null,
                    sessionId: h.sessionId,
                };
            }
            return undefined;
        }),
        emit(name: string, payload: unknown) {
            for (const listener of [...(bus.get(name) ?? [])]) {
                listener({ payload });
            }
        },
        listenerCount(name: string) {
            return bus.get(name)?.size ?? 0;
        },
        reset() {
            bus.clear();
            this.sessionId = 1;
            this.invoke.mockClear();
        },
    };
});

vi.mock("@tauri-apps/api/core", () => ({ invoke: h.invoke }));

vi.mock("@tauri-apps/api/event", () => ({
    listen: async (name: string, listener: Listener) => {
        let listeners = h.bus.get(name);
        if (!listeners) {
            listeners = new Set();
            h.bus.set(name, listeners);
        }
        listeners.add(listener);
        return () => {
            listeners.delete(listener);
        };
    },
}));

import { TauriTransport, __resetTransportInvariantsForTests } from "./TauriTransport";
import { recentDiagnostics, resetDiagnostics } from "../../lib/diagnostics";

describe("TauriTransport listener lifecycle", () => {
    beforeEach(() => {
        h.reset();
        resetDiagnostics();
        __resetTransportInvariantsForTests();
    });

    it("releases its Tauri listeners when the backend reports a lost link", async () => {
        const transport = new TauriTransport();
        const onDisconnected = vi.fn();
        transport.onDisconnected(onDisconnected);
        await transport.connect("dev-1");
        const received: number[] = [];
        await transport.subscribe("char-1", (data) => received.push(data[0]));

        expect(h.listenerCount("ble-notification")).toBe(1);
        h.emit("ble-notification", { characteristic: "char-1", data: [1] });
        expect(received).toEqual([1]);

        h.emit("ble-disconnected", {});
        expect(onDisconnected).toHaveBeenCalledTimes(1);
        expect(h.listenerCount("ble-notification")).toBe(0);
        expect(h.listenerCount("ble-disconnected")).toBe(0);

        // A stale handler must not see anything after the link is gone.
        h.emit("ble-notification", { characteristic: "char-1", data: [2] });
        expect(received).toEqual([1]);
    });

    it("does not leave a leaked listener for the next connection", async () => {
        // BLEContext drops the transport on an unexpected disconnect without
        // calling disconnect(). A leaked listener would deliver every
        // notification of the next connection twice, which broke the v3
        // handshake reassembly ("no message in progress").
        const first = new TauriTransport();
        const firstHandler = vi.fn();
        await first.connect("dev-1");
        await first.subscribe("char-1", firstHandler);
        h.emit("ble-disconnected", {});

        const second = new TauriTransport();
        const secondHandler = vi.fn();
        await second.connect("dev-1");
        await second.subscribe("char-1", secondHandler);

        expect(h.listenerCount("ble-notification")).toBe(1);
        h.emit("ble-notification", { characteristic: "char-1", data: [3] });
        expect(firstHandler).not.toHaveBeenCalled();
        expect(secondHandler).toHaveBeenCalledTimes(1);
        // A normal reconnect must not look like a leak: the counters have to
        // come back to zero when the old instance releases its listeners.
        expect(
            recentDiagnostics().some((entry) => entry.message.startsWith("INVARIANT_VIOLATION"))
        ).toBe(false);
    });

    it("registers its Tauri listeners once when scan and connect race", async () => {
        // scan() and connect() both call ensureListeners(); two parallel
        // registrations would deliver every later notification twice.
        const transport = new TauriTransport();
        await Promise.all([transport.scan("svc"), transport.connect("dev-1")]);

        expect(h.listenerCount("ble-notification")).toBe(1);
        expect(h.listenerCount("ble-disconnected")).toBe(1);
    });

    it("drops the handler when Rust rejects the subscription", async () => {
        const transport = new TauriTransport();
        await transport.connect("dev-1");
        const handler = vi.fn();

        h.invoke.mockImplementationOnce(async (command: string) => {
            if (command === "ble_subscribe") throw new Error("subscribe failed");
            return undefined;
        });
        await expect(transport.subscribe("char-1", handler)).rejects.toThrow("subscribe failed");

        // No event was wired up Rust-side, so the handler must not be
        // dispatchable; a later successful subscribe must still work.
        h.emit("ble-notification", { characteristic: "char-1", data: [4] });
        expect(handler).not.toHaveBeenCalled();

        await transport.subscribe("char-1", handler);
        h.emit("ble-notification", { characteristic: "char-1", data: [5] });
        expect(handler).toHaveBeenCalledTimes(1);
    });

    it("does not close the Rust session when only scan() ran", async () => {
        // cancelDeviceSelection() disconnects a parked transport that never
        // connected, so it has no session id to name. Firing a close anyway
        // could land after the next ble_connect.
        const transport = new TauriTransport();
        await transport.scan("svc");
        h.invoke.mockClear();
        await transport.disconnect();
        expect(h.invoke).not.toHaveBeenCalled();
    });

    it("closes only the session it owns", async () => {
        // A superseded transport's disconnect used to close whatever link was
        // current. Naming the session keeps it aimed at its own link.
        h.sessionId = 7;
        const transport = new TauriTransport();
        await transport.connect("dev-1");
        h.invoke.mockClear();

        await transport.disconnect();

        expect(h.invoke).toHaveBeenCalledWith("ble_disconnect", { expectedSessionId: 7 });
    });

    it("does not send a close when connect never returned an id", async () => {
        h.invoke.mockImplementationOnce(async (command: string) => {
            if (command === "ble_connect") throw new Error("connect failed");
            return undefined;
        });
        const transport = new TauriTransport();
        await expect(transport.connect("dev-1")).rejects.toThrow("connect failed");
        h.invoke.mockClear();

        await transport.disconnect();

        expect(h.invoke).not.toHaveBeenCalled();
    });

    it("refuses a second connect after it released its listeners", async () => {
        // Re-registering here would do so without touching the invariant
        // counters, hiding exactly the leak those counters exist for.
        const transport = new TauriTransport();
        await transport.connect("dev-1");
        await transport.disconnect();

        await expect(transport.connect("dev-1")).rejects.toThrow(/released transport/);
        expect(h.listenerCount("ble-notification")).toBe(0);
    });

    it("drops notifications that belong to a superseded session", async () => {
        h.sessionId = 7;
        const transport = new TauriTransport();
        await transport.connect("dev-1");
        const received: number[] = [];
        await transport.subscribe("char-1", (data) => received.push(data[0]));

        h.emit("ble-notification", { characteristic: "char-1", data: [1], sessionId: 6 });
        expect(received).toEqual([]);
        expect(
            recentDiagnostics().some((entry) =>
                entry.message.startsWith("STALE_EVENT_DROPPED") &&
                entry.fields.expected_session === 7 &&
                entry.fields.actual_session === 6
            )
        ).toBe(true);

        h.emit("ble-notification", { characteristic: "char-1", data: [2], sessionId: 7 });
        expect(received).toEqual([2]);
    });

    it("ignores a disconnect event from a superseded session", async () => {
        h.sessionId = 7;
        const transport = new TauriTransport();
        const onDisconnected = vi.fn();
        transport.onDisconnected(onDisconnected);
        await transport.connect("dev-1");

        h.emit("ble-disconnected", { sessionId: 6 });
        expect(onDisconnected).not.toHaveBeenCalled();
        expect(h.listenerCount("ble-notification")).toBe(1);

        h.emit("ble-disconnected", { sessionId: 7 });
        expect(onDisconnected).toHaveBeenCalledTimes(1);
        expect(h.listenerCount("ble-notification")).toBe(0);
    });

    it("reports an invariant violation when a second transport is live", async () => {
        // The regression behind the 2026-12-11 pairing failure: an unexpected
        // disconnect left one transport (and its listener pair) alive, the next
        // connect added a second one, and every notification ran twice.
        const first = new TauriTransport();
        await first.connect("dev-1");

        const second = new TauriTransport();
        await second.connect("dev-1");

        const violations = recentDiagnostics().filter((entry) =>
            entry.message.startsWith("INVARIANT_VIOLATION")
        );
        expect(violations.length).toBeGreaterThan(0);
        expect(violations.some((entry) => entry.fields.active_listeners === 2)).toBe(true);
    });
});
