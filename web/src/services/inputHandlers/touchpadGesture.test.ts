import { describe, it, expect, vi, beforeEach, afterEach } from "vitest";

import { TouchpadGesture, TAP_RELEASE_DELAY_MS, TAP_MAX_DURATION_MS } from "./touchpadGesture";
import { BUTTON_PRESS, BUTTON_RELEASE } from "./mouseHandler";

function collect() {
    const buttons: number[][] = [];
    const motions: Array<[number, number]> = [];
    const mouse = {
        addMotion: vi.fn((x: number, y: number) => {
            motions.push([x, y]);
        }),
        setButtons: vi.fn((left: number, right: number, middle = 0) => {
            buttons.push([left, right, middle]);
        }),
    };
    return { gesture: new TouchpadGesture(mouse), mouse, buttons, motions };
}

function at(clientX: number, clientY: number) {
    return { clientX, clientY };
}

describe("TouchpadGesture", () => {
    beforeEach(() => {
        vi.useFakeTimers();
        vi.setSystemTime(1000);
    });
    afterEach(() => vi.useRealTimers());

    it("sends a tap as a press followed by a delayed release", () => {
        const { gesture, buttons } = collect();

        gesture.onTouchStart(1, at(10, 10), true);
        gesture.onTouchEnd(0, false, true);
        expect(buttons).toEqual([[BUTTON_PRESS, 0, 0]]);

        vi.advanceTimersByTime(TAP_RELEASE_DELAY_MS - 1);
        expect(buttons).toHaveLength(1);
        vi.advanceTimersByTime(1);
        expect(buttons).toEqual([[BUTTON_PRESS, 0, 0], [BUTTON_RELEASE, 0, 0]]);
    });

    it("holds the cursor until the finger leaves the tap tolerance", () => {
        const { gesture, motions, buttons } = collect();

        gesture.onTouchStart(1, at(10, 10), true);
        expect(gesture.onTouchMove(at(15, 12), true)).toBe(true);
        expect(motions).toEqual([]);

        gesture.onTouchEnd(0, false, true);
        expect(buttons[0]).toEqual([BUTTON_PRESS, 0, 0]);
    });

    it("finishes a pending tap release before pressing a fast second tap", () => {
        const { gesture, buttons } = collect();

        gesture.onTouchStart(1, at(10, 10), true);
        gesture.onTouchEnd(0, false, true); // press, release due at 1050
        vi.advanceTimersByTime(20);
        gesture.onTouchStart(1, at(14, 14), true);
        gesture.onTouchEnd(0, false, true); // finish the first click, then press again

        expect(buttons).toEqual([
            [BUTTON_PRESS, 0, 0],
            [BUTTON_RELEASE, 0, 0],
            [BUTTON_PRESS, 0, 0],
        ]);

        // The replaced timer must not fire or clear the new handle.
        vi.advanceTimersByTime(TAP_RELEASE_DELAY_MS - 1);
        expect(buttons).toHaveLength(3);
        vi.advanceTimersByTime(1);
        expect(buttons).toHaveLength(4);
        expect(buttons[3]).toEqual([BUTTON_RELEASE, 0, 0]);
        vi.advanceTimersByTime(100);
        expect(buttons).toHaveLength(4);
    });

    it("presses and holds the left button for tap-and-drag", () => {
        const { gesture, buttons, motions } = collect();

        gesture.onTouchStart(1, at(10, 10), true);
        gesture.onTouchEnd(0, false, true);
        vi.advanceTimersByTime(100); // first tap click completed; still in the tap window

        gesture.onTouchStart(1, at(10, 10), true);
        expect(gesture.onTouchMove(at(30, 10), true)).toBe(true);
        expect(buttons.slice(2)).toEqual([[BUTTON_PRESS, 0, 0]]);
        expect(motions).toEqual([[20, 0]]);

        gesture.onTouchEnd(0, false, true);
        expect(buttons[buttons.length - 1]).toEqual([BUTTON_RELEASE, 0, 0]);
    });

    it("releases a pending tap before pressing for an immediate tap-and-drag", () => {
        const { gesture, buttons, motions } = collect();

        gesture.onTouchStart(1, at(10, 10), true);
        gesture.onTouchEnd(0, false, true);
        vi.advanceTimersByTime(20);

        gesture.onTouchStart(1, at(10, 10), true);
        gesture.onTouchMove(at(25, 10), true);
        expect(buttons).toEqual([
            [BUTTON_PRESS, 0, 0],
            [BUTTON_RELEASE, 0, 0],
            [BUTTON_PRESS, 0, 0],
        ]);
        expect(motions).toEqual([[15, 0]]);

        gesture.onTouchEnd(0, false, true);
        expect(buttons).toHaveLength(4);
        expect(buttons[3]).toEqual([BUTTON_RELEASE, 0, 0]);
    });

    it("does not move the cursor or click after a second finger joins", () => {
        const { gesture, motions, buttons } = collect();

        gesture.onTouchStart(1, at(10, 10), true);
        gesture.onTouchStart(2, at(20, 20), true);
        expect(gesture.onTouchMove(at(40, 40), true)).toBe(true);
        expect(motions).toEqual([]);

        gesture.onTouchEnd(1, false, true); // one finger still down
        gesture.onTouchEnd(0, false, true);
        expect(buttons).toEqual([]);
    });

    it("ignores moves when capture is off or no touch is active", () => {
        const { gesture } = collect();

        expect(gesture.onTouchMove(at(1, 1), true)).toBe(false);
        gesture.onTouchStart(1, at(10, 10), true);
        expect(gesture.onTouchMove(at(20, 10), false)).toBe(false);
    });

    it("does not click for a cancelled, long, or uncaptured touch", () => {
        const cancelled = collect();
        cancelled.gesture.onTouchStart(1, at(10, 10), true);
        cancelled.gesture.onTouchEnd(0, true, true);
        expect(cancelled.buttons).toEqual([]);

        const held = collect();
        held.gesture.onTouchStart(1, at(10, 10), true);
        vi.advanceTimersByTime(TAP_MAX_DURATION_MS + 1);
        held.gesture.onTouchEnd(0, false, true);
        expect(held.buttons).toEqual([]);

        const uncaptured = collect();
        uncaptured.gesture.onTouchStart(1, at(10, 10), false);
        uncaptured.gesture.onTouchEnd(0, false, false);
        expect(uncaptured.buttons).toEqual([]);
    });

    it("drops a pending tap release timer on dispose", () => {
        const { gesture, buttons } = collect();

        gesture.onTouchStart(1, at(10, 10), true);
        gesture.onTouchEnd(0, false, true);
        gesture.dispose();
        vi.advanceTimersByTime(TAP_RELEASE_DELAY_MS * 2);
        expect(buttons).toEqual([[BUTTON_PRESS, 0, 0]]);
    });
});
