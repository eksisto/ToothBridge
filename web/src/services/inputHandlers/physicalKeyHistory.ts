export const KEY_DEBOUNCE_MS = 300;
export const HELD_COMBO_COOLDOWN_MS = 200;

export interface PhysicalKeyHistoryState {
    activeKeys: Set<string>;
    pressTimes: Record<string, number>;
    comboTimestamps: Record<string, number>;
}

export interface PhysicalKeyLabels {
    labelFor: (code: string) => string;
    isModifier: (code: string) => boolean;
}

export function createPhysicalKeyHistoryState(): PhysicalKeyHistoryState {
    return { activeKeys: new Set(), pressTimes: {}, comboTimestamps: {} };
}

export function physicalKeyDown(state: PhysicalKeyHistoryState, code: string, now: number): void {
    // Only timestamp if not already held
    if (state.pressTimes[code] === undefined) {
        state.pressTimes[code] = now;
    }
    state.activeKeys.add(code);
}

export function physicalKeyUp(
    state: PhysicalKeyHistoryState,
    code: string,
    now: number,
    { labelFor, isModifier }: PhysicalKeyLabels
): string | null {
    const pressTime = state.pressTimes[code];
    const wasQuickTap = pressTime !== undefined && now - pressTime < KEY_DEBOUNCE_MS;

    delete state.pressTimes[code];
    state.activeKeys.delete(code);

    if (!wasQuickTap) return null;

    const modifiers = [...state.activeKeys].filter(isModifier);
    const comboKeys = [...modifiers, code].sort();
    const combo = comboKeys.map(labelFor).join("+");

    // Every quick tap is a separate press, so typing "aa" or pressing Ctrl+C
    // twice quickly records both entries. The cooldown only throttles debounced
    // held combos, whose timers keep firing while the same keys stay down.
    state.comboTimestamps[combo] = now;
    return combo;
}

export function debouncedCombo(
    state: PhysicalKeyHistoryState,
    code: string,
    now: number,
    { labelFor }: PhysicalKeyLabels
): string | null {
    const validKeys = [...state.activeKeys].filter(
        (key) => now - state.pressTimes[key] >= KEY_DEBOUNCE_MS
    );

    // Include this key if it just passed debounce
    if (now - state.pressTimes[code] >= KEY_DEBOUNCE_MS && !validKeys.includes(code)) {
        validKeys.push(code);
    }

    if (validKeys.length === 0) return null;

    const combo = validKeys.map(labelFor).sort().join("+");

    const isSubsetOfRecentCombo = Object.keys(state.comboTimestamps).some((recentCombo) => {
        if (now - state.comboTimestamps[recentCombo] > HELD_COMBO_COOLDOWN_MS) return false;

        const comboKeys = recentCombo.split("+");
        return validKeys.every((key) => comboKeys.includes(key)) && comboKeys.length > validKeys.length;
    });

    if (isSubsetOfRecentCombo) return null;

    const lastLogged = state.comboTimestamps[combo] ?? 0;
    if (now - lastLogged < HELD_COMBO_COOLDOWN_MS) return null;

    state.comboTimestamps[combo] = now;
    return combo;
}
