import type {
    Dispatch,
    SetStateAction,
    ReactNode,
    RefObject,
    KeyboardEvent,
    ClipboardEvent,
    ChangeEvent,
    CompositionEvent,
    InputEvent as ReactInputEvent,
    MouseEventHandler,
    PointerEventHandler,
    WheelEventHandler,
} from "react";
import { useTranslation } from "react-i18next";
import { ArrowKeyPad, RightButtonColumn } from "./sharedComponents";
import { ConnectionStatus, isFailureStatus } from "../../context/BLEContext";
import {
    ArrowPathIcon,
    CheckIcon,
    CursorArrowRaysIcon,
    ArrowUpOnSquareStackIcon,
    CursorArrowRippleIcon,
    ArrowDownOnSquareStackIcon,
    ExclamationTriangleIcon,
    LinkIcon,
    SignalSlashIcon,
} from "@heroicons/react/24/outline";
import {
    LinkRail,
    LinkStatusReadout,
    StatusDot,
    linkTone,
    useLinkLabel,
} from "../shared/console";
import { Button } from "../ui/button";
import { requestConnect } from "../../lib/appEvents";

interface StatusMessage {
    textKey: string;
    icon: ReactNode;
    active?: boolean;
}

// Texts are i18n keys, translated at render time so the display follows
// language switches (the icon JSX is language-independent)
const STATUS_MESSAGES: Record<string, StatusMessage> = {
    MOUSE_CAPTURE: {
        textKey: "inputs.statusMouseCapture",
        icon: <CursorArrowRaysIcon className="w-3.5 h-3.5" />,
    },
    COMMAND_PASSTHROUGH_ON: {
        textKey: "inputs.statusPassthroughOn",
        icon: <ArrowUpOnSquareStackIcon className="w-3.5 h-3.5" />,
        active: true,
    },
    COMMAND_PASSTHROUGH_OFF: {
        textKey: "inputs.statusPassthroughOff",
        icon: <ArrowDownOnSquareStackIcon className="w-3.5 h-3.5" />,
    },
    MOUSE_JIGGLE: {
        textKey: "inputs.statusMouseJiggle",
        icon: <CursorArrowRippleIcon className="w-3.5 h-3.5" />,
        active: true,
    },
};

interface KeyboardMouseProps {
    inputRef: RefObject<HTMLInputElement | null>;
    handleKeyDown: (e: KeyboardEvent<HTMLInputElement>) => void;
    handleKeyUp: (e: KeyboardEvent<HTMLInputElement>) => void;
    handlePaste: (e: ClipboardEvent<HTMLInputElement>) => void;
    handleOnBeforeInput: (e: ReactInputEvent<HTMLInputElement>) => void;
    handleCompositionStart: (e: CompositionEvent<HTMLInputElement>) => void;
    handleCompositionEnd: (e: CompositionEvent<HTMLInputElement>) => void;
    handleOnChange: (e: ChangeEvent<HTMLInputElement>) => void;
    captureMouse: boolean;
    setCaptureMouse: Dispatch<SetStateAction<boolean>>;
    commandPassthrough: boolean;
    setCommandPassthrough: Dispatch<SetStateAction<boolean>>;
    jiggling: boolean;
    setJiggling: Dispatch<SetStateAction<boolean>>;
    isFocused: boolean;
    setIsFocused: Dispatch<SetStateAction<boolean>>;
    status: ConnectionStatus;
    deviceName?: string | null;
    sendEncrypted: (payload: unknown, prefix?: number) => Promise<unknown>;
    onMouseDown: MouseEventHandler<HTMLInputElement>;
    onMouseUp: MouseEventHandler<HTMLInputElement>;
    onPointerCancel: PointerEventHandler<HTMLInputElement>;
    onPointerMove: PointerEventHandler<HTMLInputElement>;
    onWheel: WheelEventHandler<HTMLInputElement>;
    ctrlPressed: RefObject<boolean>;
    sendKeyboardShortcut: (keySequence: string[]) => void;
    sendMouseReport: (leftClick: number, rightClick: number, middleClick?: number, scrollDelta?: number) => void;
    // The About demo crops the console into a fixed 16:10 mock screen, where
    // the page-level minimum height would push the status rail out of frame.
    minHeightClassName?: string;
    // The demo panel is too narrow for both the readout and a centered rail;
    // it hides the readout (the mock navbar already names the device) so the
    // transport schematic can own the header centre.
    showStatusReadout?: boolean;
    // Scaled-down tool buttons for the demo, where the full 40px column would
    // run into the footer once it is dropped clear of the corner bracket.
    compactTools?: boolean;
}

export default function KeyboardMouse({
    inputRef,
    handleKeyDown,
    handleKeyUp,
    handlePaste,
    handleOnBeforeInput,
    handleCompositionStart,
    handleCompositionEnd,
    handleOnChange,
    captureMouse,
    setCaptureMouse,
    commandPassthrough,
    setCommandPassthrough,
    jiggling,
    setJiggling,
    isFocused,
    setIsFocused,
    status,
    deviceName,
    sendEncrypted,
    onMouseDown,
    onMouseUp,
    onPointerCancel,
    onPointerMove,
    onWheel,
    ctrlPressed,
    sendKeyboardShortcut,
    sendMouseReport,
    minHeightClassName = "min-h-[360px]",
    showStatusReadout = true,
    compactTools = false,
}: KeyboardMouseProps) {
    const { t } = useTranslation();
    const ready = status === ConnectionStatus.ready;
    const linkLabel = useLinkLabel(status);

    const StatusMessagesDisplay = () => {
        const messages: StatusMessage[] = [];

        if (captureMouse) messages.push(STATUS_MESSAGES.MOUSE_CAPTURE);
        messages.push(commandPassthrough ? STATUS_MESSAGES.COMMAND_PASSTHROUGH_ON : STATUS_MESSAGES.COMMAND_PASSTHROUGH_OFF);
        if (jiggling) messages.push(STATUS_MESSAGES.MOUSE_JIGGLE);

        return (
            <div className="flex flex-wrap items-center justify-center gap-x-4 gap-y-1">
                {messages.map((msgObj, idx) => (
                    <span
                        key={idx}
                        className={`inline-flex items-center gap-1.5 ${msgObj.active ? "text-text/85" : ""}`}
                    >
                        {msgObj.icon}
                        <span aria-hidden="true">{t(msgObj.textKey)}</span>
                    </span>
                ))}
            </div>
        );
    };

    // Crosshair mark drawn with CSS so it scales crisply at any zoom
    const Reticle = ({ className = "" }: { className?: string }) => (
        <span className={`relative block w-8 h-8 ${className}`} aria-hidden="true">
            <span className="absolute left-1/2 top-0 bottom-0 w-px bg-current -translate-x-1/2" />
            <span className="absolute top-1/2 left-0 right-0 h-px bg-current -translate-y-1/2" />
            <span className="absolute left-1/2 top-1/2 h-1.5 w-1.5 -translate-x-1/2 -translate-y-1/2 rounded-full border border-current" />
        </span>
    );

    // Viewfinder corner brackets — the capture surface's live indicator
    const bracketClass = (corner: string) =>
        `absolute w-5 h-5 pointer-events-none transition-colors duration-300 ${corner} ${
            isFocused ? "border-primary/70" : "border-graphite/70"
        }`;

    // The empty state mirrors the connection state machine. Step 1 is connect,
    // step 2 pairing/verification, step 3 typing. A failure lands on step 2 in
    // its tone colour; scanning/connected/verifying light the step that is
    // actually in progress instead of showing one static list.
    const tone = linkTone(status);
    const offline = status === ConnectionStatus.disconnected;
    const scanning = status === ConnectionStatus.scanning;
    const verifying = status === ConnectionStatus.verifying;
    const failed = isFailureStatus(status);
    const activeStep = offline || scanning ? 0 : 1;
    const stepLabels = [
        t('liveCapture.offlineStep1'),
        t('liveCapture.offlineStep2'),
        t('liveCapture.offlineStep3'),
    ];
    const stepState = (index: number): "done" | "active" | "error" | "todo" => {
        if (failed && index === 1) return "error";
        if (activeStep > index) return "done";
        if (activeStep === index) return "active";
        return "todo";
    };
    const statusRingClass = {
        ready: "border-success/40 bg-success/10 text-success",
        verifying: "border-blueish/40 bg-blueish/10 text-blueish",
        caution: "border-orange/40 bg-orange/10 text-orange",
        mismatch: "border-secondary/40 bg-secondary/10 text-secondary",
        offline: "border-ash bg-well text-dust",
    }[tone];
    const StatusIcon = offline
        ? SignalSlashIcon
        : failed
            ? ExclamationTriangleIcon
            : scanning || verifying
                ? ArrowPathIcon
                : LinkIcon;

    return (
        <div
            data-capture-console=""
            className={`group hidden lg:flex flex-col flex-1 ${minHeightClassName} rounded-xl border bg-ink overflow-hidden transition-colors duration-300 ${
                isFocused ? "border-primary/40" : "border-ash"
            }`}
        >
            {/* Header rail: link state on the left, transport schematic centered
                against the panel itself (not the leftover space beside the
                readout), so the pulse always runs through the middle. */}
            <div className="relative z-20 flex h-12 shrink-0 items-center border-b border-ash bg-face px-3.5">
                {showStatusReadout && (
                    <LinkStatusReadout status={status} deviceName={deviceName} className="min-w-0 max-w-[320px]" />
                )}
                {/* Hidden below xl: the rail takes half the panel width and would
                    overlap the status readout on narrower desktop panels. */}
                <div className="pointer-events-none absolute inset-y-0 left-1/2 hidden w-1/2 max-w-lg -translate-x-1/2 items-center xl:flex">
                    <LinkRail status={status} className="w-full" />
                </div>
            </div>

            {/* Capture bed */}
            <div className="relative flex-1 min-h-0">
                {/* Viewfinder brackets */}
                <span className={bracketClass("top-2.5 left-2.5 border-l border-t rounded-tl-sm")} />
                <span className={bracketClass("top-2.5 right-2.5 border-r border-t rounded-tr-sm")} />
                <span className={bracketClass("bottom-2.5 left-2.5 border-l border-b rounded-bl-sm")} />
                <span className={bracketClass("bottom-2.5 right-2.5 border-r border-b rounded-br-sm")} />

                <div className="absolute top-3 left-3 z-30">
                    <ArrowKeyPad status={status} sendEncrypted={sendEncrypted} />
                </div>

                {/* Drop the tool column clear of the top-right corner bracket.
                    The About demo additionally compacts the buttons so the
                    column still fits its cropped 16:10 mock screen. */}
                <div className="absolute top-9 right-5 z-30">
                    <RightButtonColumn
                        captureMouse={captureMouse}
                        setCaptureMouse={setCaptureMouse}
                        commandPassthrough={commandPassthrough}
                        setCommandPassthrough={setCommandPassthrough}
                        jiggling={jiggling}
                        setJiggling={setJiggling}
                        status={status}
                        sendEncrypted={sendEncrypted}
                        sendKeyboardShortcut={sendKeyboardShortcut}
                        compact={compactTools}
                    />
                </div>

                {/* Not ready: explain the missing link and offer the one action
                    that fixes it. The steps track the connection state machine
                    so scanning / pairing / verifying / failure all read as
                    progress rather than one static empty state. */}
                {!ready && (
                    <div className="absolute inset-0 z-10 flex flex-col items-center justify-center gap-3 px-24 py-4 text-center select-none">
                        <span className={`flex h-10 w-10 items-center justify-center rounded-full border ${statusRingClass}`}>
                            <StatusIcon className={`h-4 w-4 ${scanning || verifying ? "animate-spin" : ""}`} />
                        </span>
                        <div>
                            <div className="font-display text-base font-semibold text-text">
                                {offline ? t('liveCapture.offlineTitle') : linkLabel}
                            </div>
                            <p className="mx-auto mt-1.5 max-w-md text-sm leading-relaxed text-dust">
                                {offline ? t('liveCapture.offlineBody') : t('liveCapture.fixLink')}
                            </p>
                        </div>
                        {offline && (
                            <Button
                                type="button"
                                size="md"
                                // Keep the hidden input focused: clicking this
                                // CTA while capture was already live used to
                                // hand the surface back to "click to start".
                                onMouseDown={(event) => event.preventDefault()}
                                onClick={requestConnect}
                                className="pointer-events-auto"
                            >
                                <LinkIcon className="h-4 w-4" />
                                {t('liveCapture.connectAction')}
                            </Button>
                        )}
                        <ol className="mt-1 hidden max-w-sm flex-col gap-1.5 text-left font-body text-xs leading-snug md:flex">
                            {stepLabels.map((step, i) => {
                                const state = stepState(i);
                                const rowClass = state === "active"
                                    ? "text-text"
                                    : state === "done"
                                        ? "text-dust"
                                        : state === "error"
                                            ? tone === "caution" ? "text-orange" : "text-secondary"
                                            : "text-dust/70";
                                return (
                                    <li key={i} className={`flex items-start gap-2.5 ${rowClass}`}>
                                        <span className={`mt-px flex h-4 w-4 shrink-0 items-center justify-center ${
                                            state === "done"
                                                ? "text-success"
                                                : state === "active"
                                                    ? "font-semibold text-primary"
                                                    : state === "error"
                                                        ? tone === "caution" ? "text-orange" : "text-secondary"
                                                        : "text-graphite"
                                        }`}>
                                            {state === "done" ? (
                                                <CheckIcon className="h-3.5 w-3.5" />
                                            ) : state === "error" ? (
                                                <ExclamationTriangleIcon className="h-3.5 w-3.5" />
                                            ) : (
                                                `0${i + 1}`
                                            )}
                                        </span>
                                        <span className={state === "active" ? "font-medium" : ""}>{step}</span>
                                    </li>
                                );
                            })}
                        </ol>
                    </div>
                )}

                {/* Ready, not focused: the capture bed is an invitation */}
                {ready && !isFocused && (
                    <div className="absolute inset-0 z-0 flex flex-col items-center justify-center gap-4 px-24 py-10 text-center pointer-events-none select-none">
                        <Reticle className="text-primary/70" />
                        <span className="capture-hint font-display text-lg font-medium text-text">
                            {t('inputs.clickToStart')}
                        </span>
                        <span className="capture-hint font-header text-xs text-dust">
                            {t('liveCapture.captureTarget', { name: deviceName || t('link.noDevice') })}
                        </span>
                    </div>
                )}

                {/* Ready + focused: a quiet live indicator instead of a dashed hint */}
                {ready && isFocused && (
                    <div className="absolute inset-0 z-0 flex flex-col items-center justify-center gap-3 px-24 py-10 text-center pointer-events-none select-none">
                        <div className="flex items-center gap-2.5">
                            <StatusDot status={status} pulse />
                            <span className="capture-hint font-display text-base font-medium text-success">
                                {t('liveCapture.capturing')}
                            </span>
                        </div>
                        <span className="capture-hint font-header text-xs text-dust">
                            {t('liveCapture.captureTarget', { name: deviceName || t('link.noDevice') })}
                        </span>
                    </div>
                )}

                {/* Hidden input for event capture. Sits under the header, tools and
                    empty-state CTA (which are stacked above it), and over the
                    rest of the bed, so a click anywhere else starts capture. */}
                <input
                    id="live-capture-input"
                    ref={inputRef}
                    autoCapitalize="none"
                    type="text"
                    inputMode="text"
                    name="user_input"
                    autoComplete="off"
                    spellCheck="false"
                    data-lpignore="true"
                    // Focus handlers
                    onFocus={() => setIsFocused(true)}
                    onBlur={(event) => {
                        // Capture is live only while this input holds focus.
                        // Buttons in the console (tool toggles, presets, the
                        // shortcut menu, the connect CTA) move focus to
                        // themselves, and giving it back here keeps `isFocused`
                        // honest. The old `setIsFocused(false)` also stopped
                        // capture, but the UI kept showing "click to start"
                        // even when the input was still the focused element.
                        const next = event.relatedTarget as HTMLElement | null;
                        const consoleEl = event.currentTarget.closest('[data-capture-console]');
                        if (next && consoleEl?.contains(next)) {
                            event.currentTarget.focus();
                            return;
                        }
                        setIsFocused(false);
                    }}
                    // Keyboard event handlers
                    onKeyDown={handleKeyDown}
                    onKeyUp={handleKeyUp}
                    onPaste={handlePaste}
                    // Mouse event handlers
                    onMouseDown={onMouseDown}
                    onMouseUp={onMouseUp}
                    onPointerMove={onPointerMove}
                    onPointerCancel={onPointerCancel}
                    onLostPointerCapture={onPointerCancel}
                    onBeforeInput={handleOnBeforeInput}
                    onWheel={onWheel}
                    onContextMenu={(e) => e.preventDefault()}
                    // IME event handlers
                    onChange={handleOnChange}
                    onCompositionStart={handleCompositionStart}
                    onCompositionUpdate={() => {}}
                    onCompositionEnd={handleCompositionEnd}
                    className="absolute inset-0 z-0 opacity-0 cursor-text"
                ></input>
            </div>

            {/* Status rail: modes currently held, repeated state as text */}
            <div className="shrink-0 border-t border-ash/80 bg-well/40 px-3.5 py-2 font-header text-xs text-dust">
                <StatusMessagesDisplay />
            </div>
        </div>
    );
}
