import { afterEach, describe, expect, it, vi } from "vitest";

import { WebTransport } from "./WebTransport";

interface FakeGatt {
    connected: boolean;
    connect: () => Promise<void>;
    getPrimaryService: () => Promise<unknown>;
}

function fakeDevice() {
    const device = new EventTarget() as EventTarget & {
        id: string;
        name: string;
        macAddress?: string;
        gatt: FakeGatt;
    };
    device.id = "dev-1";
    device.name = "Tooth";

    const macCharacteristic = {
        readValue: async () => new DataView(new Uint8Array([1, 2, 3, 4, 5, 6]).buffer),
    };
    const service = {
        getCharacteristic: async () => macCharacteristic,
    };
    const gatt: FakeGatt = {
        connected: false,
        connect: async () => {
            gatt.connected = true;
        },
        getPrimaryService: async () => service,
    };
    device.gatt = gatt;
    return device;
}

describe("WebTransport disconnect listener", () => {
    afterEach(() => {
        vi.unstubAllGlobals();
        vi.restoreAllMocks();
    });

    it("detaches its gatt listener when the link drops", async () => {
        const device = fakeDevice();
        vi.stubGlobal("navigator", {
            bluetooth: {
                requestDevice: vi.fn(async () => device as unknown as BluetoothDevice),
            },
        });

        const transport = new WebTransport();
        const onDisconnected = vi.fn();
        transport.onDisconnected(onDisconnected);
        await transport.connect(device.id);

        const removeSpy = vi.spyOn(device, "removeEventListener");
        device.dispatchEvent(new Event("gattserverdisconnected"));

        expect(onDisconnected).toHaveBeenCalledTimes(1);
        expect(removeSpy).toHaveBeenCalledWith(
            "gattserverdisconnected",
            expect.any(Function)
        );

        // The listener removed itself, so a second event cannot call the
        // callback again (and cannot tear down a newer session).
        device.dispatchEvent(new Event("gattserverdisconnected"));
        expect(onDisconnected).toHaveBeenCalledTimes(1);
    });
});
