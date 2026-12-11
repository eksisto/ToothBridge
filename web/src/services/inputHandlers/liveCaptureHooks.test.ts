import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { createElement } from "react";
import { renderToStaticMarkup } from "react-dom/server";

// useInputController only reads status and sendEncrypted from BLEContext.
// Mocking the module keeps this test in the node environment (the real context
// pulls in i18n and browser storage on import) and lets the fake transport see
// exactly what would go out.
vi.mock("../../context/BLEContext", async () => {
    const { createContext } = await import("react");
    return {
        ConnectionStatus: { disconnected: 0, ready: 1, connected: 2 },
        BLEContext: createContext(null),
    };
});

import { BLEContext, ConnectionStatus } from "../../context/BLEContext";
import type { EncryptedData } from "../packetService/toothpacket/toothpacket_pb.js";
import { useInputController } from "./liveCaptureHooks";

// Mirrors ConnectionStatus.ready from the mocked module.
const READY = ConnectionStatus.ready;

// There is no DOM renderer in this suite. The server renderer still runs the
// hook once and returns its value, which is all the text send paths need (they
// are plain callbacks over refs). Effects do not run, so this covers the
// debounced diff send, not the replay-on-ready effect.
function mountController(status: number = READY) {
    const sent: unknown[] = [];
    const sendEncrypted = vi.fn(async (payload: unknown) => {
        sent.push(payload);
        return true;
    });

    let controller: ReturnType<typeof useInputController> | undefined;
    function Probe() {
        controller = useInputController();
        return null;
    }

    renderToStaticMarkup(
        createElement(
            BLEContext.Provider as never,
            { value: { status, sendEncrypted } as never },
            createElement(Probe),
        ),
    );
    if (!controller) throw new Error("hook did not run");
    return { controller, sent, sendEncrypted };
}

// sendDiff hands sendEncrypted an array of EncryptedData (one packet per chunk)
// for text and a single Uint8Array for the keycode path.
function keyboardMessages(payloads: unknown[]): string[] {
    const messages: string[] = [];
    for (const entry of payloads) {
        const packets = (Array.isArray(entry) ? entry : [entry]) as EncryptedData[];
        for (const packet of packets) {
            if (packet.packetData.case === "keyboardPacket") {
                messages.push(packet.packetData.value.message);
            }
        }
    }
    return messages;
}

function paste(controller: ReturnType<typeof useInputController>, text: string) {
    controller.handlePaste({
        preventDefault() {},
        clipboardData: { getData: () => text },
    } as never);
}

describe("useInputController text sends", () => {
    beforeEach(() => vi.useFakeTimers());
    afterEach(() => vi.useRealTimers());

    it("sends typeable text as keyboard packets", async () => {
        const { controller, sent } = mountController();
        controller.appendText("a");
        await vi.advanceTimersByTimeAsync(50);

        expect(keyboardMessages(sent)).toEqual(["a"]);
    });

    it("sends only the typeable part of a mixed paste", async () => {
        const { controller, sent } = mountController();
        paste(controller, "你好a");
        await vi.advanceTimersByTimeAsync(50);

        expect(keyboardMessages(sent)).toEqual(["a"]);
    });

    it("does not send when the ASCII filter drops the whole input", async () => {
        // Pasting "你好" leaves the buffer empty. The old empty-payload branch
        // handed sendEncrypted a bare Uint8Array, which is not an EncryptedData:
        // the protobuf encoder threw ForeignFieldError and the user got a red
        // "send failed" toast for input that was never supposed to go out.
        const { controller, sendEncrypted } = mountController();
        paste(controller, "你好");
        await vi.advanceTimersByTimeAsync(50);

        expect(sendEncrypted).not.toHaveBeenCalled();
    });

    it("keeps sending later ASCII input after a dropped paste", async () => {
        const { controller, sent, sendEncrypted } = mountController();
        paste(controller, "你好");
        await vi.advanceTimersByTimeAsync(50);
        controller.appendText("a");
        await vi.advanceTimersByTimeAsync(50);

        expect(sendEncrypted).toHaveBeenCalledTimes(1);
        expect(keyboardMessages(sent)).toEqual(["a"]);
    });

    it("holds the diff back while the link is not ready", async () => {
        const { controller, sendEncrypted } = mountController(ConnectionStatus.disconnected);
        controller.appendText("a");
        await vi.advanceTimersByTimeAsync(50);

        expect(sendEncrypted).not.toHaveBeenCalled();
    });
});
