import { describe, expect, it } from "vitest";

import {
    HELD_COMBO_COOLDOWN_MS,
    KEY_DEBOUNCE_MS,
    createPhysicalKeyHistoryState,
    debouncedCombo,
    physicalKeyDown,
    physicalKeyUp,
} from "./physicalKeyHistory";

const LABELS = {
    labelFor: (code: string) =>
        ({
            KeyA: "A",
            KeyB: "B",
            KeyC: "C",
            ControlLeft: "CTRL",
            ShiftLeft: "SHIFT",
        })[code] ?? code,
    isModifier: (code: string) => code === "ControlLeft" || code === "ShiftLeft",
};

describe("physical key history", () => {
    it("records two quick taps of the same key", () => {
        const state = createPhysicalKeyHistoryState();

        physicalKeyDown(state, "KeyA", 1000);
        expect(physicalKeyUp(state, "KeyA", 1050, LABELS)).toBe("A");

        physicalKeyDown(state, "KeyA", 1100);
        expect(physicalKeyUp(state, "KeyA", 1150, LABELS)).toBe("A");
    });

    it("records the same quick combo twice", () => {
        const state = createPhysicalKeyHistoryState();
        physicalKeyDown(state, "ControlLeft", 1000);

        physicalKeyDown(state, "KeyC", 1010);
        expect(physicalKeyUp(state, "KeyC", 1030, LABELS)).toBe("CTRL+C");

        physicalKeyDown(state, "KeyC", 1080);
        expect(physicalKeyUp(state, "KeyC", 1100, LABELS)).toBe("CTRL+C");
    });

    it("does not record a held key as a quick tap", () => {
        const state = createPhysicalKeyHistoryState();
        physicalKeyDown(state, "KeyA", 1000);

        expect(physicalKeyUp(state, "KeyA", 1000 + KEY_DEBOUNCE_MS, LABELS)).toBeNull();
        expect(state.activeKeys.size).toBe(0);
    });

    it("logs a held key once per cooldown window", () => {
        const state = createPhysicalKeyHistoryState();
        physicalKeyDown(state, "KeyA", 1000);

        expect(debouncedCombo(state, "KeyA", 1000 + KEY_DEBOUNCE_MS, LABELS)).toBe("A");
        expect(debouncedCombo(state, "KeyA", 1000 + KEY_DEBOUNCE_MS + 50, LABELS)).toBeNull();
        expect(
            debouncedCombo(state, "KeyA", 1000 + KEY_DEBOUNCE_MS + HELD_COMBO_COOLDOWN_MS, LABELS)
        ).toBe("A");
    });
});
