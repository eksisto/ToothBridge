import { useEffect, useState, useRef } from "react";
import type { RefObject } from "react";
import { useTranslation } from "react-i18next";
import { CommandLineIcon, ChevronDownIcon, ChevronUpIcon } from "@heroicons/react/24/outline";
import { ConnectionStatus } from "../../context/BLEContext";
import { keyboardHandler } from "../../services/inputHandlers/keyboardHandler";
import type { SendEncrypted } from "../../services/inputHandlers/mouseHandler";
import {
    SCREEN_MODIFIER_BY_EVENT_CODE,
    screenKeyToKeyPress,
} from "../../services/inputHandlers/screenKeyboard";
import type { ScreenModifier } from "../../services/inputHandlers/screenKeyboard";

interface KeyDef {
    eventCode: string;
    label: string;
    width?: string;
}

const keys: KeyDef[][] = [
  [ // Row 0
    { eventCode: "Escape", label: "ESC", width: "w-12 mr-14" },
    { eventCode: "F1", label: "F1" }, { eventCode: "F2", label: "F2" }, { eventCode: "F3", label: "F3" },
    { eventCode: "F4", label: "F4", width: "w-12 mr-8" }, { eventCode: "F5", label: "F5" }, { eventCode: "F6", label: "F6" }, { eventCode: "F7", label: "F7" },
    { eventCode: "F8", label: "F8", width: "w-12 mr-8" }, { eventCode: "F9", label: "F9" }, { eventCode: "F10", label: "F10" }, { eventCode: "F11", label: "F11" },
    { eventCode: "F12", label: "F12" } // Backspace
  ],

  [ // Row 1
    { eventCode: "Backquote", label: "~" }, { eventCode: "Digit1", label: "1" }, { eventCode: "Digit2", label: "2" }, { eventCode: "Digit3", label: "3" },
    { eventCode: "Digit4", label: "4" }, { eventCode: "Digit5", label: "5" }, { eventCode: "Digit6", label: "6" }, { eventCode: "Digit7", label: "7" },
    { eventCode: "Digit8", label: "8" }, { eventCode: "Digit9", label: "9" }, { eventCode: "Digit0", label: "0" }, { eventCode: "Minus", label: "-" },
    { eventCode: "Equal", label: "=" }, { eventCode: "Backspace", label: "↼", width: "w-24" }, // Backspace
  ],

  [ // Row 2
    { eventCode: "Tab", label: "Tab", width: "w-16" }, { eventCode: "KeyQ", label: "Q" }, { eventCode: "KeyW", label: "W" },
    { eventCode: "KeyE", label: "E" }, { eventCode: "KeyR", label: "R" }, { eventCode: "KeyT", label: "T" }, { eventCode: "KeyY", label: "Y" },
    { eventCode: "KeyU", label: "U" }, { eventCode: "KeyI", label: "I" }, { eventCode: "KeyO", label: "O" }, { eventCode: "KeyP", label: "P" },
    { eventCode: "BracketLeft", label: "[" }, { eventCode: "BracketRight", label: "]" }, { eventCode: "Backslash", label: "\\", width: "w-20" } // Backslash
  ],

  [ // Row 3
    { eventCode: "CapsLock", label: "Caps", width: "w-24" },
    { eventCode: "KeyA", label: "A" }, { eventCode: "KeyS", label: "S" }, { eventCode: "KeyD", label: "D" }, { eventCode: "KeyF", label: "F" },
    { eventCode: "KeyG", label: "G" }, { eventCode: "KeyH", label: "H" }, { eventCode: "KeyJ", label: "J" }, { eventCode: "KeyK", label: "K" },
    { eventCode: "KeyL", label: "L" }, { eventCode: "Semicolon", label: ";" }, { eventCode: "Quote", label: "'" }, { eventCode: "Enter", label: "↩", width: "w-28" } // Enter
  ],

  [ // Row 4
    { eventCode: "ShiftLeft", label: "SHIFT", width: "w-32" }, { eventCode: "KeyZ", label: "Z" }, { eventCode: "KeyX", label: "X" },
    { eventCode: "KeyC", label: "C" }, { eventCode: "KeyV", label: "V" }, { eventCode: "KeyB", label: "B" }, { eventCode: "KeyN", label: "N" }, { eventCode: "KeyM", label: "M" },
    { eventCode: "Comma", label: "," }, { eventCode: "Period", label: "." }, { eventCode: "Slash", label: "/" }, { eventCode: "ShiftRight", label: "SHIFT", width: "w-36" },
    // { eventCode: "ArrowUp", label: "↑", width: "w-20" },
  ],

  [ // Row 5
    { eventCode: "ControlLeft", label:"CTRL", width: "w-20" }, { eventCode: "MetaLeft", label: "WIN", width: "w-20" }, { eventCode: "AltLeft", label: "ALT", width: "w-20" },
    { eventCode: "Space", label:"_", width: "w-[310px]" },
    { eventCode: "AltRight", label: "ALT", width: "w-20" }, { eventCode: "MetaRight", label: "WIN", width: "w-20" }, { eventCode: "ControlRight", label:"CTRL", width: "w-20" },
  ],
];

const clusterKeys: KeyDef[][] = [
  [ // Navigation block
    { eventCode: "Insert", label: "Ins", width: "w-16 mt-20" },
    { eventCode: "Home", label: "Home", width: "w-16 mt-20" },
    { eventCode: "PageUp", label: "PgUp", width: "w-16 mt-20" },
  ],
  [
    { eventCode: "Delete", label: "Del", width: "w-16" },
    { eventCode: "End", label: "End", width: "w-16" },
    { eventCode: "PageDown", label: "PgDn", width: "w-16" },
  ],
  [
    { eventCode: "ArrowUp", label: "↑", width: "w-16 mt-12" },
  ],
  [
    { eventCode: "ArrowLeft", label: "←", width: "w-16" },
    { eventCode: "ArrowDown", label: "↓", width: "w-16" },
    { eventCode: "ArrowRight", label: "→", width: "w-16" },
  ],
];

const numpadKeys: KeyDef[][] = [
  [ // Top row
    { eventCode: "NumLock", label: "Num", width:"w-12 mt-20"},
    { eventCode: "NumpadDivide", label: "/", width:"w-12 mt-20" },
    { eventCode: "NumpadMultiply", label: "*", width:"w-12 mt-20" },
    { eventCode: "NumpadSubtract", label: "-", width:"w-12 mt-20" },
  ],
  [
    { eventCode: "Numpad7", label: "7" },
    { eventCode: "Numpad8", label: "8" },
    { eventCode: "Numpad9", label: "9" },
    { eventCode: "NumpadSubtract", label: "-"},
  ],
  [
    { eventCode: "Numpad4", label: "4" },
    { eventCode: "Numpad5", label: "5" },
    { eventCode: "Numpad6", label: "6" },
    { eventCode: "NumpadMultiply", label: "*"},
  ],
  [
    { eventCode: "Numpad1", label: "1" },
    { eventCode: "Numpad2", label: "2" },
    { eventCode: "Numpad3", label: "3" },
    { eventCode: "NumpadDivide", label: "/"},
  ],
  [
    { eventCode: "Numpad0", label: "0"},
    { eventCode: "NumpadDecimal", label: "." },
    { eventCode: "NumpadAdd", label: "+", width: "w-[104px]" },
  ],
];

const modifierKeyCodes = [
    "ShiftLeft",
    "ShiftRight",
    "ControlLeft",
    "ControlRight",
    "AltLeft",
    "AltRight",
    "MetaLeft", // Windows key on Windows, Command key on macOS
    "MetaRight",
];

const keyLabelMap: Record<string, string> = {};
[keys, clusterKeys, numpadKeys].forEach((section) => {
    section.forEach((row) => {
        row.forEach(({ eventCode, label }) => {
            keyLabelMap[eventCode] = label || eventCode;
        });
    });
});

// History labels for latched modifiers, matching the labels drawn on the keys
const MODIFIER_LABELS: Record<ScreenModifier, string> = {
    Control: "CTRL",
    Shift: "SHIFT",
    Alt: "ALT",
    Meta: "WIN",
};

const MAX_HISTORY_LENGTH = 23;
const HISTORY_DURATION = 3000;
const COMBO_COOLDOWN = 200; // minimum ms before logging same combo again
const DEBOUNCE_DURATION = 300; // in ms

interface HistoryEntry {
    key: string;
    id: number;
}

interface ScreenKeyProps {
    eventCode: string;
    label: string;
    width?: string;
    extraClassName?: string;
    // Highlighted because the physical key is down or the modifier is latched
    active: boolean;
    // Modifier keys latch instead of firing on their own
    toggle: boolean;
    latched: boolean;
    background: string;
    disabled: boolean;
    onPress: (eventCode: string) => void;
}

function ScreenKey({
    eventCode,
    label,
    width = "w-12",
    extraClassName = "",
    active,
    toggle,
    latched,
    background,
    disabled,
    onPress,
}: ScreenKeyProps) {
    const [pressed, setPressed] = useState(false);

    const activate = () => {
        if (!disabled) onPress(eventCode);
    };

    return (
        <button
            type="button"
            aria-label={label}
            aria-pressed={toggle ? latched : undefined}
            aria-disabled={disabled}
            onPointerDown={(e) => {
                if (disabled || e.button !== 0) return;
                // Cancelling the default keeps focus in the hidden capture
                // input, so physical typing and mouse capture keep working
                e.preventDefault();
                e.currentTarget.setPointerCapture?.(e.pointerId);
                setPressed(true);
                activate();
            }}
            onPointerUp={() => setPressed(false)}
            onPointerCancel={() => setPressed(false)}
            onPointerLeave={() => setPressed(false)}
            onLostPointerCapture={() => setPressed(false)}
            onClick={(e) => {
                // Pointer presses fire on pointerdown; this path is only for
                // keyboard / assistive activation, which has no pointer detail
                if (e.detail === 0) activate();
            }}
            className={`${width} h-12 mx-1 p-0 rounded-md border flex items-center justify-center text-[13px] font-medium tracking-wide select-none touch-none transition-colors duration-100 shadow-[inset_0_-2px_0_rgba(0,0,0,0.35)] ${
                extraClassName
            } ${pressed || active ? `${background} border-transparent text-white` : "bg-background hover:border-graphite hover:bg-ash/30"} ${
                disabled ? "cursor-not-allowed opacity-50" : "cursor-pointer"
            }`}
        >
            {label}
        </button>
    );
}

interface KeyboardProps {
    listenerRef: RefObject<HTMLElement | null>;
    deviceStatus: ConnectionStatus;
    // Whether to show the "Keyboard" button that toggles the on-screen keyboard layout.
    showKeyboardToggle?: boolean;
    // Optional so the About demo can render the keyboard without a transport
    sendEncrypted?: SendEncrypted;
    // Printable keys join the same text buffer as the physical path, so a later
    // physical Backspace deletes what the user actually typed on the target.
    onTextInput?: (text: string) => void;
    // Backspace has no text representation; the buffer has to drop a character.
    onBackspace?: () => void;
}

const Keyboard = ({
    listenerRef,
    deviceStatus,
    showKeyboardToggle = true,
    sendEncrypted,
    onTextInput,
    onBackspace,
}: KeyboardProps) => {
    const { t } = useTranslation();
    const [activeKeys, setActiveKeys] = useState<Set<string>>(new Set());
    const [history, setHistory] = useState<HistoryEntry[]>([]);
    const timeoutsRef = useRef<Record<number, ReturnType<typeof setTimeout>>>({});
    const lastComboRef = useRef<string | null>(null);

    const [backgroundColor, setBackgroundColor] = useState("");
    const [showKeyboard, setShowKeyboard] = useState(false);

    const comboTimestamps = useRef<Record<string, number>>({});
    const activeKeysRef = useRef<Set<string>>(new Set());
    const keyPressTimestamps = useRef<Record<string, number>>({});
    const debounceTimer = useRef<ReturnType<typeof setTimeout> | null>(null);

    // Modifiers clicked on the on-screen keyboard. They stay latched until the
    // next key is sent (or the modifier is clicked again), because the
    // protocol sends press+release in one report and cannot hold a key down.
    const [latchedModifiers, setLatchedModifiers] = useState<Set<ScreenModifier>>(new Set());
    const latchedModifiersRef = useRef<Set<ScreenModifier>>(new Set());
    const historyIdRef = useRef(0);

    const canSend = deviceStatus === ConnectionStatus.ready && !!sendEncrypted;

    const pushHistoryEntry = (key: string) => {
        const id = ++historyIdRef.current;
        setHistory((prev) => [...prev, { key, id }].slice(-MAX_HISTORY_LENGTH));
        timeoutsRef.current[id] = setTimeout(() => {
            setHistory((prev) => prev.filter((entry) => entry.id !== id));
            delete timeoutsRef.current[id];
        }, HISTORY_DURATION);
    };

    const updateLatchedModifiers = (next: Set<ScreenModifier>) => {
        latchedModifiersRef.current = next;
        setLatchedModifiers(next);
    };

    const toggleModifier = (modifier: ScreenModifier) => {
        const next = new Set(latchedModifiersRef.current);
        if (next.has(modifier)) next.delete(modifier);
        else next.add(modifier);
        updateLatchedModifiers(next);
    };

    const handleScreenKeyPress = (eventCode: string) => {
        if (!canSend || !sendEncrypted) return;

        const modifier = SCREEN_MODIFIER_BY_EVENT_CODE[eventCode];
        if (modifier) {
            toggleModifier(modifier);
            return;
        }

        const modifiers = latchedModifiersRef.current;
        const keyPress = screenKeyToKeyPress(eventCode, modifiers);
        if (!keyPress) return;

        // Printable keys, Enter, Tab and Backspace go through the text buffer,
        // which the physical path also edits. Sending them as bare keycodes
        // left the buffer describing text the host no longer had, so mixing
        // both paths made physical Backspace delete the wrong characters.
        // Modified keys (Ctrl+A, Alt+Tab) stay on the keycode path.
        const plainKey = keyPress.modifiers.length === 0;
        const isPrintable = keyPress.key.length === 1 && keyPress.key.charCodeAt(0) < 0x7f;
        const bufferText = (): string | null => {
            if (!plainKey) return null;
            if (isPrintable) return keyPress.key;
            if (eventCode === "Enter") return "\n";
            if (eventCode === "Tab") return "\t";
            return null;
        };
        const text = bufferText();
        if (text !== null && onTextInput) {
            onTextInput(text);
        } else if (plainKey && eventCode === "Backspace" && onBackspace) {
            onBackspace();
        } else {
            keyboardHandler.sendKeyCode(keyPress.key, keyPress.modifiers, sendEncrypted);
        }

        const combo = [
            ...[...modifiers].map((m) => MODIFIER_LABELS[m]),
            keyLabelMap[eventCode] ?? eventCode,
        ]
            .sort()
            .join("+");
        pushHistoryEntry(combo);

        // One modifier applies to exactly one following key, matching the
        // KeyComposer's behavior and making the latched state easy to escape
        if (modifiers.size > 0) {
            updateLatchedModifiers(new Set());
        }
    };

    // Drop latched modifiers when the keyboard hides or the link is lost,
    // otherwise they would silently change the next input
    useEffect(() => {
        if (!showKeyboard || deviceStatus !== ConnectionStatus.ready) {
            updateLatchedModifiers(new Set());
        }
    }, [showKeyboard, deviceStatus]);

    useEffect(() => {
        switch (deviceStatus) {
            case 0:
                setBackgroundColor("bg-secondary");
                break;
            case 1:
                setBackgroundColor("bg-primary");
                break;
            case 2:
                setBackgroundColor("bg-orange");
                break;
            case 4: // verifying: waiting for the VERIFY/PONG round trip
                setBackgroundColor("bg-blueish");
                break;
            case 5: // mismatch: key verification failed
                setBackgroundColor("bg-secondary");
                break;
            default:
                setBackgroundColor("bg-dust");
        }
    }, [deviceStatus]);

    function ShowKeyboardButton() {
        const handleToggle = () => setShowKeyboard((prev) => !prev);

        return (
            <button
                onClick={handleToggle}
                aria-expanded={showKeyboard}
                className={`flex shrink-0 items-center gap-1.5 rounded-md border px-2.5 py-1 text-xs font-medium transition-colors cursor-pointer
                    ${showKeyboard
                        ? "border-primary/50 text-primary bg-primary/10"
                        : "border-ash text-dust hover:text-text hover:bg-ash/60"}`}
            >
                {showKeyboard ? t('liveCapture.keyboardHide') : t('liveCapture.keyboardShow')}
                {showKeyboard ? <ChevronUpIcon className="h-3.5 w-3.5" /> : <ChevronDownIcon className="h-3.5 w-3.5" />}
            </button>
        );
    }

    // Return a list of all keys that have been pressed for >= DEBOUNCE_DURATION
    const getDebouncedKeys = () => {
        const now = Date.now();
        return [...activeKeysRef.current].filter((k) => now - keyPressTimestamps.current[k] >= DEBOUNCE_DURATION);
    };

    // Handle keypresses
    useEffect(() => {
        // If component is not attached to anything, return
        const node = listenerRef?.current;
        if (!node) return;

        const handleKeyDown = (e: KeyboardEvent) => {
            const key = e.code; // Translate " " to "SPACE"

            // Only timestamp if not already held
            if (!keyPressTimestamps.current[key]) {
                keyPressTimestamps.current[key] = Date.now();
            }

            // Add a new key to active keys, ignore duplicates
            setActiveKeys((prevKeys) => {
                const updated = new Set(prevKeys);
                updated.add(key);

                activeKeysRef.current = new Set(updated);
                return updated;
            });

            // Short timeout to check for updated combo
            setTimeout(() => {
                const now = Date.now(); // Get the current time
                const validKeys = getDebouncedKeys(); // Get the list of all keys that have been pressed for >= DEBOUNCE_DURATION

                // Include this key if it just passed debounce
                if (now - keyPressTimestamps.current[key] >= DEBOUNCE_DURATION) {
                    if (!validKeys.includes(key)) validKeys.push(key);
                }

                // If there are no such keys, return
                if (validKeys.length === 0) return;

                const sortedCombo = validKeys
                    .map((code) => keyLabelMap[code] || code)
                    .sort()
                    .join("+");

                // Check if a bigger combo including this combo was recently logged
                const isSubsetOfRecentCombo = Object.keys(comboTimestamps.current).some((combo) => {
                    if (now - comboTimestamps.current[combo] > COMBO_COOLDOWN) return false;

                    const comboKeys = combo.split("+");

                    // Check if validKeys is a subset of comboKeys
                    return validKeys.every((k) => comboKeys.includes(k)) && comboKeys.length > validKeys.length;
                });

                if (isSubsetOfRecentCombo) return; // If we're still holding down other keys this event is not logged

                const lastLogged = comboTimestamps.current[sortedCombo] || 0;

                // If COMBO_COOLDOWN has elapsed, log this as a new combo event
                if (now - lastLogged >= COMBO_COOLDOWN) {
                    comboTimestamps.current[sortedCombo] = now;
                    pushHistoryEntry(sortedCombo);
                }
            }, DEBOUNCE_DURATION);
        };

        const handleKeyUp = (e: KeyboardEvent) => {
            const key = e.code;
            const pressTime = keyPressTimestamps.current[key];
            const now = Date.now();

            const wasQuickTap = pressTime && now - pressTime < DEBOUNCE_DURATION;

            delete keyPressTimestamps.current[key];

            // Snapshot active keys *before* deleting the current key
            const tempActiveKeys = new Set(activeKeysRef.current);
            tempActiveKeys.delete(key);
            

            // If it's a quick tap, record the combo using remaining modifiers
            if (wasQuickTap) {
                const modifiers = [...tempActiveKeys].filter((k) => modifierKeyCodes.includes(k));

                const comboKeys = [...modifiers, key].sort();
                const sortedCombo = comboKeys.map((k) => keyLabelMap[k] || k).join("+");

                if (now - (comboTimestamps.current[sortedCombo] || 0) >= COMBO_COOLDOWN) {
                    comboTimestamps.current[sortedCombo] = now;
                    pushHistoryEntry(sortedCombo);
                }
            }

            // Update the actual state afterward
            setActiveKeys((prevKeys) => {
                const updated = new Set(prevKeys);

                // CapsLock is not special-cased: mirroring the OS lock state
                // from key events desyncs (the state at startup is unknown,
                // and keyup reporting of the lock state is unreliable), so it
                // highlights while held like every other key
                updated.delete(key);

                activeKeysRef.current = new Set(updated); // keep ref in sync
                return updated;
            });

            // Optional: clear stale combo memory if no keys are held
            if (activeKeysRef.current.size === 0) {
                lastComboRef.current = null;
            }
        };

        node.addEventListener("keydown", handleKeyDown);
        node.addEventListener("keyup", handleKeyUp);


        // Clear all held keys and latched modifiers when focus leaves the page
        const clearInputState = () => {
            activeKeysRef.current = new Set();
            setActiveKeys(new Set());
            updateLatchedModifiers(new Set());
        };

        const handleWindowBlur = () => {
            clearInputState();
            console.log("Window blurred — keys cleared");
        };

        const handleVisibilityChange = () => {
            if (document.visibilityState === "hidden") {
                clearInputState();
                console.log("Tab hidden — keys cleared");
            }
        };

        window.addEventListener("blur", handleWindowBlur);
        document.addEventListener("visibilitychange", handleVisibilityChange);

        return () => {
            node.removeEventListener("keydown", handleKeyDown);
            node.removeEventListener("keyup", handleKeyUp);
            window.removeEventListener("blur", handleWindowBlur);
            document.removeEventListener("visibilitychange", handleVisibilityChange);
            Object.values(timeoutsRef.current).forEach(clearTimeout);
            if (debounceTimer.current) clearTimeout(debounceTimer.current);
        };
    }, [listenerRef]);



    const isKeyActive = (eventCode: string) => activeKeys.has(eventCode);

    const isModifierLatched = (eventCode: string) => {
        const modifier = SCREEN_MODIFIER_BY_EVENT_CODE[eventCode];
        return modifier ? latchedModifiers.has(modifier) : false;
    };

    const renderKey = (
        eventCode: string,
        label: string,
        width?: string,
        extraClassName = ""
    ) => (
        <ScreenKey
            key={eventCode}
            eventCode={eventCode}
            label={label}
            width={width}
            extraClassName={extraClassName}
            active={isKeyActive(eventCode) || isModifierLatched(eventCode)}
            toggle={SCREEN_MODIFIER_BY_EVENT_CODE[eventCode] !== undefined}
            latched={isModifierLatched(eventCode)}
            background={backgroundColor}
            disabled={!canSend}
            onPress={handleScreenKeyPress}
        />
    );

    return (
        <div id="keyboard-container" className="w-full overflow-hidden rounded-xl border border-ash bg-ink text-text">
            {/* Dock header: identity, key log, and the one toggle. The log shares
                the rail so a collapsed keyboard is still a working readout. */}
            <div className="flex h-11 items-center gap-3 border-b border-ash bg-face px-3.5">
                <CommandLineIcon className="h-4 w-4 shrink-0 text-dust" />
                <span className="shrink-0 font-display text-[10px] uppercase tracking-[0.2em] text-dust">
                    {t('liveCapture.keyboardTitle')}
                </span>
                <div className="flex min-w-0 flex-1 items-center gap-1.5 overflow-hidden" title={t('liveCapture.keyboardHint')}>
                    {history.length === 0 ? (
                        <span className="truncate font-header text-[11px] text-graphite">
                            {t('liveCapture.historyEmpty')} · {t('liveCapture.keyboardHint')}
                        </span>
                    ) : (
                        history.map((entry) => (
                            <div
                                key={entry.id}
                                className={`shrink-0 px-2 py-0.5 flex items-center justify-center rounded text-[11px] font-semibold text-white animate-fadeout ${backgroundColor}`}
                                style={{ animationDuration: `${HISTORY_DURATION}ms` }}
                            >
                                {entry.key}
                            </div>
                        ))
                    )}
                </div>
                {showKeyboardToggle && <ShowKeyboardButton />}
            </div>

            {/* Keyboard layouts. The outer spacing lives on this wrapper so it
                disappears with the layout (space-y on the panel would leave a gap). */}
            <div className={showKeyboard ? "overflow-x-auto px-3 py-4" : "hidden"}>
                <div className="flex flex-row justify-center space-x-8 min-w-fit mx-auto">
                    {/* TKL keys */}
                    <div className="flex flex-col space-y-2">
                        {keys.map((row, rowIndex) => (
                            <div key={rowIndex} className="flex justify-center">
                                {row.map(({ eventCode, width, label }) =>
                                    renderKey(eventCode, label, width, rowIndex === 0 ? "mb-5" : "")
                                )}
                            </div>
                        ))}
                    </div>

                    {/* Cluster keys */}
                    <div className="flex flex-col space-y-2 hidden lg:block">
                        {clusterKeys.map((row, rowIndex) => (
                            <div key={rowIndex} className="flex justify-center">
                                {row.map(({ eventCode, width, label }) => renderKey(eventCode, label, width))}
                            </div>
                        ))}
                    </div>

                    {/* Numpad keys */}
                    <div className="flex flex-col space-y-2 hidden xl:block">
                        {numpadKeys.map((row, rowIndex) => (
                            <div key={rowIndex} className="flex justify-center">
                                {row.map(({ eventCode, width, label }) => renderKey(eventCode, label, width))}
                            </div>
                        ))}
                    </div>
                </div>
            </div>
        </div>
    );
};

export default Keyboard;
