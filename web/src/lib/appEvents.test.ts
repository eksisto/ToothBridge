import { afterEach, describe, expect, it, vi } from "vitest";
import { PACKET_SENT_EVENT, notifyPacketSent } from "./appEvents";

describe("notifyPacketSent", () => {
    afterEach(() => {
        vi.unstubAllGlobals();
    });

    it("dispatches the packet-sent event on window", () => {
        const target = new EventTarget();
        vi.stubGlobal("window", target);
        const listener = vi.fn();
        target.addEventListener(PACKET_SENT_EVENT, listener);

        notifyPacketSent();

        expect(listener).toHaveBeenCalledTimes(1);
    });
});
