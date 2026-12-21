import React from "react";
import { useTranslation } from "react-i18next";
import {
    PowerIcon,
    PlayPauseIcon,
    SpeakerXMarkIcon,
    ForwardIcon,
    BackwardIcon,
    CursorArrowRaysIcon,
    ArrowUpOnSquareStackIcon,
    CursorArrowRippleIcon,
    EllipsisVerticalIcon,
    ChevronLeftIcon,
    ChevronRightIcon,
    ArrowUpIcon,
    ArrowDownIcon,
    ArrowLeftIcon,
    ArrowRightIcon,
    MusicalNoteIcon,
} from "@heroicons/react/24/outline";
import type { ComponentType, Dispatch, SetStateAction } from "react";
import { IconToggleButton } from "../shared/buttons";
import type { KeySequenceButton } from "../shared/buttons";
import { keyboardHandler } from "../../services/inputHandlers/keyboardHandler";
import type { SendEncrypted } from "../../services/inputHandlers/mouseHandler";
import { createMouseJigglePacket } from "../../services/packetService/packetFunctions";
import { ConnectionStatus } from "../../context/BLEContext";

// Heroicons has no volume up/down icons, so these draw its speaker (from SpeakerXMarkIcon)
// with a plus or minus in place of the X
const SPEAKER_PATH = "M6.75 8.25l4.72-4.72a.75.75 0 0 1 1.28.53v15.88a.75.75 0 0 1-1.28.53l-4.72-4.72H4.51c-.88 0-1.704-.507-1.938-1.354A9.009 9.009 0 0 1 2.25 12c0-.83.112-1.633.322-2.396C2.806 8.756 3.63 8.25 4.51 8.25H6.75Z";

function SpeakerIcon({ className, symbolPath }: { className?: string; symbolPath: string }) {
    return (
        <svg xmlns="http://www.w3.org/2000/svg" fill="none" viewBox="0 0 24 24" strokeWidth={1.5} stroke="currentColor" aria-hidden="true" className={className}>
            <path strokeLinecap="round" strokeLinejoin="round" d={`${symbolPath}${SPEAKER_PATH}`} />
        </svg>
    );
}

function SpeakerPlusIcon({ className }: { className?: string }) {
    return <SpeakerIcon className={className} symbolPath="M19.5 9.75v4.5M17.25 12h4.5" />;
}

function SpeakerMinusIcon({ className }: { className?: string }) {
    return <SpeakerIcon className={className} symbolPath="M17.25 12h4.5" />;
}

// Shortcut definitions
export const SHORTCUTS_MENU: KeySequenceButton[] = [
    { label: "Ctrl+A", keys: ["Control", "a"] },
    { label: "Ctrl+C", keys: ["Control", "c"] },
    { label: "Ctrl+V", keys: ["Control", "v"] },
    { label: "Ctrl+X", keys: ["Control", "x"] },
    { label: "Ctrl+Z", keys: ["Control", "z"] },
    { label: "Ctrl+Y", keys: ["Control", "y"] },
    { label: "Ctrl+S", keys: ["Control", "s"] },
    { label: "Ctrl+Alt+Del", keys: ["Control", "Alt", "Delete"] },
    { label: "Ctrl+Shift+Esc", keys: ["Control", "Shift", "Escape"] },
    { label: "Alt+Tab", keys: ["Alt", "Tab"] },
    { label: "Win+V", keys: ["Meta", "v"] },
    { label: "Win+Shift+S", keys: ["Meta", "Shift", "s"] },
];

interface KeyComposerButton {
    label: string;
    key: string;
    type: "modifier" | "common" | "navigation";
}

// Key composition buttons for building custom key combos
export const KEY_COMPOSER_BUTTONS: KeyComposerButton[] = [
    // Pg1
    { label: "Ctrl", key: "Control", type: "modifier" },
    { label: "Shift", key: "Shift", type: "modifier" },
    { label: "Alt", key: "Alt", type: "modifier" },
    { label: "Win", key: "Meta", type: "modifier" },
    { label: "Tab", key: "Tab", type: "common" },

    // Pg2
    { label: "↑", key: "ArrowUp", type: "navigation" },
    { label: "↓", key: "ArrowDown", type: "navigation" },
    { label: "←", key: "ArrowLeft", type: "navigation" },
    { label: "→", key: "ArrowRight", type: "navigation" },
    { label: "Esc", key: "Escape", type: "common" },

    // Pg3
    { label: "Home", key: "Home", type: "common" },
    { label: "End", key: "End", type: "common" },
    { label: "PgUp", key: "PageUp", type: "common" },
    { label: "PgDn", key: "PageDown", type: "common" },
    { label: "Del", key: "Delete", type: "common" },

    // Pg4
    { label: "Enter", key: "Enter", type: "common" },
];

/**
 * Key composition component that allows users to build custom key combinations
 * by selecting modifier and navigation keys, then sending them
 * Uses carousel-style swiping to limit buttons per slide
 * In direct mode each tap sends its key immediately instead of adding it to the combination
 */
export function KeyComposer({ onSendKeyboardShortcut }: { onSendKeyboardShortcut: (keySequence: string[]) => void }) {
    const { t } = useTranslation();
    const [selectedKeys, setSelectedKeys] = React.useState<string[]>([]);
    const [directMode, setDirectMode] = React.useState(false);
    const [currentSlide, setCurrentSlide] = React.useState(0);
    const pointerStart = React.useRef({ x: 0, y: 0 });
    const composerRef = React.useRef<HTMLDivElement | null>(null);
    const wasSwipe = React.useRef(false);
    const SWIPE_THRESHOLD = 50;
    const ASPECT_RATIO = 2;
    const BUTTONS_PER_SLIDE = 5;

    // Organize buttons into slides
    const buttonSlides = React.useMemo(() => {
        const slides: KeyComposerButton[][] = [];
        for (let i = 0; i < KEY_COMPOSER_BUTTONS.length; i += BUTTONS_PER_SLIDE) {
            slides.push(KEY_COMPOSER_BUTTONS.slice(i, i + BUTTONS_PER_SLIDE));
        }
        return slides;
    }, []);

    const toggleKey = (key: string) => {
        setSelectedKeys(prev => {
            if (prev.includes(key)) {
                return prev.filter(k => k !== key);
            } else {
                return [...prev, key];
            }
        });
    };

    const clearKeys = () => {
        setSelectedKeys([]);
    };

    const handleKeyTap = (key: string) => {
        if (wasSwipe.current) return; // Changing slides shouldn't also press the key under the finger
        if (directMode) {
            onSendKeyboardShortcut([key]);
        } else {
            toggleKey(key);
        }
    };

    const toggleDirectMode = () => {
        setDirectMode(prev => !prev);
        clearKeys(); // A half-built combination has no meaning in direct mode
    };

    const sendCombination = () => {
        if (selectedKeys.length > 0) {
            onSendKeyboardShortcut(selectedKeys);
            clearKeys();
        }
    };

    const getDisplayLabel = (key: string) => {
        const button = KEY_COMPOSER_BUTTONS.find(b => b.key === key);
        return button?.label || key;
    };

    const compositionDisplay = selectedKeys.length > 0
        ? selectedKeys.map(getDisplayLabel).join("+")
        : t('inputs.noKeysSelected');

    const handlePointerDown = (e: PointerEvent) => {
        pointerStart.current = {
            x: e.clientX,
            y: e.clientY
        };
        wasSwipe.current = false;
    };

    const handlePointerMove = (e: PointerEvent) => {
        const currentX = e.clientX;
        const currentY = e.clientY;

        const deltaX = Math.abs(currentX - pointerStart.current.x);
        const deltaY = Math.abs(currentY - pointerStart.current.y);

        if (deltaX > SWIPE_THRESHOLD && deltaX > deltaY * ASPECT_RATIO) {
            wasSwipe.current = true;
        }
    };

    const handlePointerUp = (e: PointerEvent) => {
        const endX = e.clientX;
        const diff = pointerStart.current.x - endX;

        if (wasSwipe.current) {
            if (diff > 0) {
                // Swiped left - go to next slide
                setCurrentSlide((prev) => (prev + 1) % buttonSlides.length);
            } else {
                // Swiped right - go to previous slide
                setCurrentSlide((prev) => (prev - 1 + buttonSlides.length) % buttonSlides.length);
            }
        }
    };

    // Attach pointer listeners
    React.useEffect(() => {
        const composer = composerRef.current;
        if (!composer) return;

        composer.addEventListener("pointerdown", handlePointerDown);
        composer.addEventListener("pointermove", handlePointerMove);
        composer.addEventListener("pointerup", handlePointerUp);

        return () => {
            composer.removeEventListener("pointerdown", handlePointerDown);
            composer.removeEventListener("pointermove", handlePointerMove);
            composer.removeEventListener("pointerup", handlePointerUp);
        };
    }, [buttonSlides.length]);

    return (
        <div 
            ref={composerRef}
            className="flex flex-col bg-none border border-2 border-ash border-b-0 border-x-0 relative select-none"
            style={{ touchAction: 'pan-y' }}
        >
            {/* Key Composer Buttons Carousel */}
            <div className="flex min-h-14 w-full overflow-hidden relative">
                {/* Left Chevron */}
                {buttonSlides.length > 1 && (
                    <button
                        onClick={() => setCurrentSlide((prev) => (prev - 1 + buttonSlides.length) % buttonSlides.length)}
                        className="absolute left-0 top-1/2 -translate-y-1/2 z-10 p-1 bg-none text-dust rounded transition-all cursor-pointer"
                    >
                        <ChevronLeftIcon className="h-5 w-5" />
                    </button>
                )}

                <div
                    className="flex transition-transform duration-300 ease-out w-full"
                    style={{ transform: `translateX(calc(-${currentSlide} * 100%))` }}
                >
                    {buttonSlides.map((slide, slideIdx) => (
                        <div key={slideIdx} className="flex flex-shrink-0 w-full overflow-hidden">
                            {slide.map((button, btnIdx) => (
                                <React.Fragment key={button.key}>
                                    <button
                                        onClick={() => handleKeyTap(button.key)}
                                        className={`min-h-14 flex justify-center items-center flex-1 min-w-0 transition-colors cursor-pointer select-none overflow-hidden ${
                                            selectedKeys.includes(button.key)
                                                ? "bg-primary text-white"
                                                : `bg-none text-text hover:bg-ash/50 ${directMode ? "active:bg-primary active:text-white" : ""}`
                                        }`}
                                    >
                                        <span className="text-sm font-medium text-center px-1 line-clamp-1">{button.label}</span>
                                    </button>
                                    
                                    {btnIdx < slide.length - 1 && (
                                        <div className="w-px bg-ash" />
                                    )}
                                </React.Fragment>
                            ))}
                        </div>
                    ))}
                </div>

                {/* Right Chevron */}
                {buttonSlides.length > 1 && (
                    <button
                        onClick={() => setCurrentSlide((prev) => (prev + 1) % buttonSlides.length)}
                        className="absolute right-0 top-1/2 -translate-y-1/2 z-10 p-1 bg-none text-dust rounded transition-all cursor-pointer"
                    >
                        <ChevronRightIcon className="h-5 w-5" />
                    </button>
                )}
            </div>

            {/* Slide indicators */}
            {buttonSlides.length > 1 && (
                <div className="absolute top-0 right-2 flex gap-1 py-1 pointer-events-none">
                    {buttonSlides.map((_, idx) => (
                        <div
                            key={idx}
                            className={`h-1 w-2 rounded-full transition-colors ${
                                idx === currentSlide ? "bg-text" : "bg-ash"
                            }`}
                        />
                    ))}
                </div>
            )}

            {/* Composition Display with Controls */}
            <div className="flex border-t border-ash rounded-b-xl">
                {/* Direct mode toggle */}
                <button
                    onClick={toggleDirectMode}
                    aria-pressed={directMode}
                    className={`h-12 px-4 flex justify-center items-center font-medium border-r border-background/60 transition-colors ${
                        directMode ? "bg-primary text-white" : "bg-ash text-text hover:bg-graphite"
                    }`}>{t('inputs.direct')}
                </button>

                {directMode ? (
                    <div className="flex-1 flex items-center justify-center px-3 py-2 bg-none text-dust font-mono text-md overflow-x-auto whitespace-nowrap">
                        {t('inputs.tapKeyToSend')}
                    </div>
                ) : (
                    <>
                        <button
                            onClick={clearKeys}
                            disabled={selectedKeys.length === 0}
                            className="h-12 px-4 flex justify-center items-center font-medium bg-ash disabled:opacity-50 disabled:cursor-not-allowed text-text hover:bg-graphite transition-colors">{t('inputs.clear')}
                        </button>

                        {/* Composition Text */}
                        <div className="flex-1 flex items-center justify-center px-3 py-2 bg-none text-dust font-mono text-md overflow-x-auto whitespace-nowrap">
                            {compositionDisplay}
                        </div>

                        <button
                            onClick={sendCombination}
                            disabled={selectedKeys.length === 0}
                            className={`h-12 px-5 flex justify-center items-center font-medium transition-colors ${
                                selectedKeys.length > 0
                                    ? "bg-primary text-white hover:bg-primary/85 cursor-pointer"
                                    : "bg-ash text-text cursor-not-allowed opacity-50"
                            }`}>{t('inputs.send')}
                        </button>
                    </>
                )}
            </div>
        </div>
    );
}

interface ArrowKeyPadProps {
    status: ConnectionStatus;
    sendEncrypted: SendEncrypted;
}

interface PresetButtonProps {
    title: string;
    enabled: boolean;
    onPress: () => void;
    Icon: ComponentType<{ className?: string }>;
    className: string;
}

/**
 * Button shared by the direction and media presets.
 *
 * `onMouseDown` cancels the default so the browser keeps focus in the hidden
 * capture input. Chromium and Firefox move focus to a clicked <button>, the
 * input then blurs, `isFocused` turns false and the whole capture surface stops
 * forwarding until the user clicks it again. Same pattern as IconToggleButton in
 * shared/buttons.tsx; the click still fires, so the action stays on onClick and
 * keyboard activation keeps working.
 */
function PresetButton({ title, enabled, onPress, Icon, className }: PresetButtonProps) {
    return (
        <button
            type="button"
            title={title}
            aria-label={title}
            aria-disabled={!enabled}
            onMouseDown={(event) => {
                if (enabled) event.preventDefault();
            }}
            onClick={enabled ? onPress : undefined}
            className={className}
        >
            <Icon className="h-5 w-5" />
        </button>
    );
}

interface ArrowKeyButtonProps {
    title: string;
    enabled: boolean;
    onPress: () => void;
    Icon: ComponentType<{ className?: string }>;
}

function ArrowKeyButton({ title, enabled, onPress, Icon }: ArrowKeyButtonProps) {
    return (
        <PresetButton
            title={title}
            enabled={enabled}
            onPress={onPress}
            Icon={Icon}
            className={`w-11 h-11 lg:w-10 lg:h-10 flex items-center justify-center rounded-lg border border-ash bg-ink text-text select-none transition-colors ${
                enabled
                    ? "cursor-pointer hover:border-graphite hover:bg-ash/40 active:bg-primary active:text-white active:border-transparent"
                    : "cursor-not-allowed opacity-50"
            }`}
        />
    );
}

/**
 * Direction presets in the inverted-T layout used on physical keyboards.
 * Arrow keys are the most-used remote input, so they take the corner that the
 * media presets used to occupy.
 */
export function ArrowKeyPad({ status, sendEncrypted }: ArrowKeyPadProps) {
    const { t } = useTranslation();
    const enabled = status === ConnectionStatus.ready;
    const sendArrow = (key: string) => keyboardHandler.sendKeyCode(key, [], sendEncrypted);

    return (
        <div className="grid grid-cols-3 gap-1 w-fit" role="group" aria-label={t('inputs.arrowKeys')}>
            <div />
            <ArrowKeyButton title={t('inputs.arrowUp')} enabled={enabled} onPress={() => sendArrow("ArrowUp")} Icon={ArrowUpIcon} />
            <div />
            <ArrowKeyButton title={t('inputs.arrowLeft')} enabled={enabled} onPress={() => sendArrow("ArrowLeft")} Icon={ArrowLeftIcon} />
            <ArrowKeyButton title={t('inputs.arrowDown')} enabled={enabled} onPress={() => sendArrow("ArrowDown")} Icon={ArrowDownIcon} />
            <ArrowKeyButton title={t('inputs.arrowRight')} enabled={enabled} onPress={() => sendArrow("ArrowRight")} Icon={ArrowRightIcon} />
        </div>
    );
}

// Consumer-control usage codes for the media presets, which now live in a collapsed
// menu (right column) instead of permanently taking up the capture surface.
const MEDIA_PRESETS: { titleKey: string; code: number; Icon: ComponentType<{ className?: string }> }[] = [
    { titleKey: "inputs.previous", code: 0x00b6, Icon: BackwardIcon },
    { titleKey: "inputs.playPauseMedia", code: 0x00cd, Icon: PlayPauseIcon },
    { titleKey: "inputs.next", code: 0x00b5, Icon: ForwardIcon },
    { titleKey: "inputs.volumeDown", code: 0x00ea, Icon: SpeakerMinusIcon },
    { titleKey: "inputs.mute", code: 0x00e2, Icon: SpeakerXMarkIcon },
    { titleKey: "inputs.volumeUp", code: 0x00e9, Icon: SpeakerPlusIcon },
];

const POWER_PRESET = { titleKey: "inputs.power", code: 0x0030, Icon: PowerIcon };

interface MediaPresetButtonProps {
    title: string;
    enabled: boolean;
    onPress: () => void;
    Icon: ComponentType<{ className?: string }>;
    className?: string;
}

function MediaPresetButton({ title, enabled, onPress, Icon, className = "w-11 lg:w-10" }: MediaPresetButtonProps) {
    const [pressed, setPressed] = React.useState(false);

    const handleClick = () => {
        setPressed(true);
        onPress();
        setTimeout(() => setPressed(false), 100);
    };

    return (
        <PresetButton
            title={title}
            enabled={enabled}
            onPress={handleClick}
            Icon={Icon}
            className={`h-11 lg:h-10 flex items-center justify-center rounded-lg border border-ash select-none transition-colors ${
                pressed ? "bg-primary text-white border-transparent" : "bg-ink text-text hover:border-graphite hover:bg-ash/40"
            } ${enabled ? "cursor-pointer" : "cursor-not-allowed opacity-50"} ${className}`}
        />
    );
}

interface MediaPresetMenuProps {
    status: ConnectionStatus;
    sendEncrypted: SendEncrypted;
    compact?: boolean;
}

/**
 * Media presets are rarely used, so they hide behind one button instead of a
 * permanent column. The panel stays open for repeated taps (e.g. volume) and
 * dismisses on an outside pointer down.
 */
export function MediaPresetMenu({ status, sendEncrypted, compact = false }: MediaPresetMenuProps) {
    const { t } = useTranslation();
    const [isOpen, setIsOpen] = React.useState(false);
    const menuRef = React.useRef<HTMLDivElement | null>(null);
    const enabled = status === ConnectionStatus.ready;

    React.useEffect(() => {
        if (!isOpen) return;

        const handlePointerDown = (event: PointerEvent) => {
            if (menuRef.current && !menuRef.current.contains(event.target as Node)) {
                setIsOpen(false);
            }
        };

        document.addEventListener("pointerdown", handlePointerDown);
        return () => document.removeEventListener("pointerdown", handlePointerDown);
    }, [isOpen]);

    return (
        <div ref={menuRef} className="relative">
            <IconToggleButton
                title={t('inputs.mediaControls')}
                toggled={isOpen}
                onClick={() => setIsOpen(prev => !prev)}
                Icon={MusicalNoteIcon}
                hoverText={t('inputs.mediaControls')}
                connectionStatus={status}
                size={compact ? "sm" : "md"}
            />
                {isOpen && (
                    <div className="absolute right-12 top-0 z-50 rounded-lg border border-ash bg-ink shadow-panel p-2">
                        <div className="grid grid-cols-[repeat(3,2.75rem)] gap-1 lg:grid-cols-[repeat(3,2.5rem)]">
                        {MEDIA_PRESETS.map(({ titleKey, code, Icon }) => (
                            <MediaPresetButton
                                key={code}
                                title={t(titleKey)}
                                enabled={enabled}
                                onPress={() => keyboardHandler.sendControlCode(code, sendEncrypted)}
                                Icon={Icon}
                            />
                        ))}
                        <MediaPresetButton
                            title={t(POWER_PRESET.titleKey)}
                            enabled={enabled}
                            onPress={() => keyboardHandler.sendControlCode(POWER_PRESET.code, sendEncrypted)}
                            Icon={POWER_PRESET.Icon}
                            className="col-span-3 w-full"
                        />
                    </div>
                </div>
            )}
        </div>
    );
}

interface RightButtonColumnProps {
    captureMouse: boolean;
    setCaptureMouse: Dispatch<SetStateAction<boolean>>;
    commandPassthrough: boolean;
    setCommandPassthrough: Dispatch<SetStateAction<boolean>>;
    jiggling: boolean;
    setJiggling: Dispatch<SetStateAction<boolean>>;
    status: ConnectionStatus;
    sendEncrypted: SendEncrypted;
    sendKeyboardShortcut: (keySequence: string[]) => void;
    compact?: boolean;
}

export function RightButtonColumn({
    captureMouse,
    setCaptureMouse,
    commandPassthrough,
    setCommandPassthrough,
    jiggling,
    setJiggling,
    status,
    sendEncrypted,
    sendKeyboardShortcut,
    compact = false,
}: RightButtonColumnProps) {
    const { t } = useTranslation();
    const [isMenuOpen, setIsMenuOpen] = React.useState(false);

    function CaptureMouseButton() {
        const handleToggle = () => setCaptureMouse((prev) => !prev);

        return (
            <IconToggleButton
                title={t('inputs.mouseCaptureToggle')}
                toggled={captureMouse}
                onClick={handleToggle}
                Icon={CursorArrowRaysIcon}
                hoverText={t('inputs.mouseCaptureToggle')}
                connectionStatus={status}
                size={compact ? "sm" : "md"}
            />
        );
    }

    function CommandPassthroughButton() {
        const handleToggle = () => setCommandPassthrough((prev) => !prev);
        return (
            <IconToggleButton
                title={t('inputs.captureShortcuts')}
                toggled={commandPassthrough}
                onClick={handleToggle}
                Icon={ArrowUpOnSquareStackIcon}
                hoverText={t('inputs.captureShortcutsHover')}
                connectionStatus={status}
                size={compact ? "sm" : "md"}
            />
        );
    }

    function MouseJiggleButton() {
        const handleToggle = () => {
            const mouseJigglePacket = createMouseJigglePacket(!jiggling);
            sendEncrypted(mouseJigglePacket);
            setJiggling((prev) => !prev);
        };

        return (
            <IconToggleButton
                title={t('inputs.mouseJiggle')}
                toggled={jiggling}
                onClick={handleToggle}
                Icon={CursorArrowRippleIcon}
                hoverText={t('inputs.mouseJiggle')}
                connectionStatus={status}
                size={compact ? "sm" : "md"}
            />
        );
    }

    function ShortcutsMenuButton() {
        return (
            <div className="relative">
                <IconToggleButton
                    title={t('inputs.shortcutsMenu')}
                    toggled={isMenuOpen}
                    onClick={() => setIsMenuOpen((prev) => !prev)}
                    Icon={EllipsisVerticalIcon}
                    hoverText={t('inputs.shortcutsHover')}
                    connectionStatus={status}
                    size={compact ? "sm" : "md"}
                />
                {isMenuOpen && (
                    <div
                        className="absolute right-0 top-12 rounded-lg z-50 w-48 max-h-80 overflow-y-auto p-2 border border-ash bg-ink shadow-panel"
                        style={{ scrollbarColor: "var(--chrome-thumb) transparent" }}
                    >
                        <div className="flex flex-col gap-2">
                            {SHORTCUTS_MENU.map((shortcut, idx) => (
                                <button
                                    key={idx}
                                    // Same reason as PresetButton: the click
                                    // must not pull focus out of the hidden
                                    // capture input, or capture stops silently
                                    // and the bed shows "click to start".
                                    onMouseDown={(event) => event.preventDefault()}
                                    onClick={() => {
                                        sendKeyboardShortcut(shortcut.keys);
                                        setIsMenuOpen(false);
                                    }}
                                    className="w-full min-h-11 lg:min-h-0 font-header px-4 py-2 text-left text-sm font-medium bg-transparent text-text rounded-lg border border-transparent hover:border-ash hover:bg-ash/50 transition-colors"
                                >
                                    {shortcut.label}
                                </button>
                            ))}
                        </div>
                    </div>
                )}
            </div>
        );
    }

    return (
        <div className={`flex flex-col ${compact ? "space-y-1" : "space-y-2"}`}>
            <div>
                <CaptureMouseButton />
            </div>
            <div>
                <CommandPassthroughButton />
            </div>
            <div>
                <MouseJiggleButton />
            </div>
            <div>
                <MediaPresetMenu status={status} sendEncrypted={sendEncrypted} compact={compact} />
            </div>
            <div>
                <ShortcutsMenuButton />
            </div>
        </div>
    );
}
