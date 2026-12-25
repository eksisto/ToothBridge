import { useEffect, useRef, useState, useContext } from "react";
import type { MouseEvent, PointerEvent, WheelEvent } from "react";
import { useTranslation } from "react-i18next";

import { CommandLineIcon } from "@heroicons/react/24/outline";
import { BLEContext, ConnectionStatus } from "../context/BLEContext";
import Keyboard from "../components/Keyboard/Keyboard";
import Touchpad from "../components/inputComponents/touchpad";
import KeyboardMouse from "../components/inputComponents/keyboardMouse";
import { ArrowKeyPad, RightButtonColumn } from "../components/inputComponents/sharedComponents";
import { Button } from "../components/ui/button";
import { Notice } from "../components/shared/Notice";
import { StatusDot } from "../components/shared/console";
import { useInputController } from "../services/inputHandlers/liveCaptureHooks";

import { MouseHandler, BUTTON_PRESS, BUTTON_RELEASE } from "../services/inputHandlers/mouseHandler";
import { TouchpadGesture } from "../services/inputHandlers/touchpadGesture";
import { keyboardHandler } from "../services/inputHandlers/keyboardHandler";
import { captureModeLabelKey, captureModeSupported, useGlobalCapture } from "../services/inputHandlers/globalCapture";

interface Point {
    x: number;
    y: number;
}

export default function LiveCapture() {
    const { t } = useTranslation();
    // Input controller hooks
    const {
        inputRef,
        ctrlPressed,
        commandPassthrough,
        setCommandPassthrough,
        handleKeyDown,
        handleKeyUp,
        handlePaste,
        handleOnBeforeInput,
        handleCompositionStart,
        handleCompositionEnd,
        handleOnChange,
        appendText,
        deleteBackward,
        nonAsciiDropped,
    } = useInputController();

    const [macMode, setMacMode] = useState(false); // Does WIN key send WIN or COMMAND key
    const [jiggling, setJiggling] = useState(false);
    const [isFocused, setIsFocused] = useState(false); // Track if input is focused
    const [isAutofillFocused, setIsAutofillFocused] = useState(false); // Track if autofill input is focused
    const mobileInputRef = useRef<HTMLInputElement | null>(null); // Ref for mobile input

    // Contexts
    const { status, sendEncrypted, device } = useContext(BLEContext)!;

    // Safety release: the host keeps a mouse button held until it sees a
    // release report. Capture ending, focus leaving the window, or the link
    // dropping must not leave the target stuck mid-drag. The firmware also
    // releases on disconnect; both paths are idempotent.
    const releaseMouseButtons = () => {
        mouseHandler.setButtons(BUTTON_RELEASE, BUTTON_RELEASE, BUTTON_RELEASE);
    };

    // Streams motion, scroll and clicks to the device; reads sendEncrypted through a ref
    // so the streamer (and its pacing state) survives re-renders
    const sendEncryptedRef = useRef(sendEncrypted);
    sendEncryptedRef.current = sendEncrypted;
    const mouseHandlerRef = useRef<MouseHandler | null>(null);
    if (!mouseHandlerRef.current) {
        mouseHandlerRef.current = new MouseHandler(() => sendEncryptedRef.current);
    }
    const mouseHandler = mouseHandlerRef.current;

    const touchGestureRef = useRef<TouchpadGesture | null>(null);
    if (!touchGestureRef.current) {
        touchGestureRef.current = new TouchpadGesture(mouseHandler);
    }
    const touchGesture = touchGestureRef.current;

    // Mouse Vars
    const mouseStartPos = useRef<Point | null>(null);
    const isMouseTracking = useRef(false);
    const [captureMouse, setCaptureMouse] = useState(false);

    // Drop any pending mouse input when leaving the page; reset() also sends a
    // button release if this handler sent anything, so nothing stays held
    useEffect(() => () => {
        touchGesture.dispose();
        mouseHandler.reset();
    }, [mouseHandler, touchGesture]);

    // On click logic
    function onMouseDown(e: MouseEvent<HTMLInputElement>) {
        if (!isFocused) return; // Only capture when focused
        mouseStartPos.current = { x: e.clientX, y: e.clientY };
        isMouseTracking.current = true;

        if (captureMouse) {
            if (e.button == 0) mouseHandler.setButtons(BUTTON_PRESS, 0, 0); // Left press
            if (e.button == 1) {
                e.preventDefault();
                mouseHandler.setButtons(0, 0, BUTTON_PRESS); // Middle press
            }
            if (e.button == 2) {
                e.preventDefault();
                mouseHandler.setButtons(0, BUTTON_PRESS, 0); // Right press
            }
        }
    }

    function onMouseUp(e: MouseEvent<HTMLInputElement>) {
        if (!isFocused) return; // Only capture when focused
        if (e.button == 0) mouseHandler.setButtons(BUTTON_RELEASE, 0, 0); // Left release
        if (e.button == 1) {
            e.preventDefault();
            mouseHandler.setButtons(0, 0, BUTTON_RELEASE); // Middle release
        }
        if (e.button == 2) {
            e.preventDefault();
            mouseHandler.setButtons(0, BUTTON_RELEASE, 0); // Right release
        }
    }

    function onPointerCancel() {
        isMouseTracking.current = false;
        mouseStartPos.current = null;
        releaseMouseButtons();
    }

    // When a pointer moves
    function onPointerMove(e: PointerEvent<HTMLInputElement>) {
        if (!isFocused || !captureMouse) return; // Only capture when focused and enabled

        const rect = inputRef.current!.getBoundingClientRect();
        const inside =
            e.clientX >= rect.left && e.clientX <= rect.right && e.clientY >= rect.top && e.clientY <= rect.bottom;

        if (!inside || ctrlPressed.current) {
            isMouseTracking.current = false;
            return;
        }

        // If not tracking yet, start tracking
        if (!isMouseTracking.current) {
            mouseStartPos.current = { x: e.clientX, y: e.clientY };
            isMouseTracking.current = true;
            return;
        }

        // Calculate displacement and hand it to the streamer
        const displacementX = e.clientX - mouseStartPos.current!.x;
        const displacementY = e.clientY - mouseStartPos.current!.y;
        mouseHandler.addMotion(displacementX, displacementY);

        // Update start position for next calculation
        mouseStartPos.current = { x: e.clientX, y: e.clientY };
    }


    function onWheel(e: WheelEvent<HTMLInputElement>) {
        if (!isFocused || !captureMouse) return; // Only capture when focused and enabled
        e.preventDefault(); // Prevent page scrolling

        // Scale down the scroll delta; fractions accumulate in the streamer
        mouseHandler.addScroll(-e.deltaY * 0.01);
    }

    // Handle scroll from touch pinch gesture
    function onTouchScroll(scrollAmount: number) {
        if (!captureMouse) return;
        const reportDelta = scrollAmount * 0.01; // Scale touch scroll amount to report delta
        mouseHandler.addScroll(reportDelta);
    }

    // Touch event handlers for mobile touchpad; the gesture state machine lives
    // in TouchpadGesture so tap, double tap, tap-and-drag and scroll are testable.
    function onTouchStart(e: TouchEvent) {
        touchGesture.onTouchStart(e.touches.length, e.touches[0] ?? null, captureMouse);
    }

    function onTouchMove(e: TouchEvent) {
        const touch = e.touches[0];
        if (!touch) return;
        if (!touchGesture.onTouchMove(touch, captureMouse)) return;
        e.preventDefault();
    }

    function onTouchEnd(e: TouchEvent) {
        touchGesture.onTouchEnd(e.touches.length, e.type !== "touchend", captureMouse);
    }

    // Release held buttons when the capture toggle goes off or the link stops
    // being ready (the UI disables the toggle, but a disconnect can also flip
    // it from under the user).
    const wasCapturingMouse = useRef(false);
    useEffect(() => {
        if (wasCapturingMouse.current && !captureMouse) {
            releaseMouseButtons();
        }
        wasCapturingMouse.current = captureMouse;
    }, [captureMouse, sendEncrypted]);

    useEffect(() => {
        if (status !== ConnectionStatus.ready && captureMouse) {
            setCaptureMouse(false);
        }
    }, [status, captureMouse]);

    // A mouseup outside the capture bed never reaches the input's own handler;
    // observe it at the window and release whatever is still held.
    useEffect(() => {
        if (!captureMouse) return;
        const onPointerUp = (e: Event) => {
            if (e.target === inputRef.current) return; // handled by onMouseUp
            isMouseTracking.current = false;
            mouseStartPos.current = null;
            releaseMouseButtons();
        };
        const onWindowBlur = () => releaseMouseButtons();
        window.addEventListener("pointerup", onPointerUp, true);
        window.addEventListener("blur", onWindowBlur);
        return () => {
            window.removeEventListener("pointerup", onPointerUp, true);
            window.removeEventListener("blur", onWindowBlur);
        };
    }, [captureMouse, sendEncrypted]);

    // Button/scroll report from the on-screen mouse buttons
    function sendMouseReport(LClick: number, RClick: number, middleClick = 0, scrollDelta = 0) {
        mouseHandler.setButtons(LClick, RClick, middleClick);
        if (scrollDelta) mouseHandler.addScroll(scrollDelta);
    }

    // Helper function to send keyboard shortcuts
    function sendKeyboardShortcut(keySequence: string[]) {
        keyboardHandler.sendKeyboardShortcut(keySequence, sendEncrypted);
    }

    // Desktop-only global capture (phase 3). While the grab is active the OS
    // never delivers input to this window, so the DOM capture path below is
    // naturally muted. Under Wayland (and without the global-input feature)
    // the grab is unavailable and the bar reports window-focused capture as
    // the fallback mode.
    const globalCapture = useGlobalCapture(sendEncrypted, status === ConnectionStatus.ready);

    // Ending a global capture leaves focus on the toggle button (or on the
    // window, for the Ctrl+F12 hotkey). The hidden input is where the
    // window-focused keyboard path listens, so hand it back: otherwise the
    // board's own output has nowhere to land and the UI looks dead.
    const wasGlobalCapturing = useRef(false);
    useEffect(() => {
        if (wasGlobalCapturing.current && !globalCapture.active
            && status === ConnectionStatus.ready) {
            inputRef.current?.focus();
        }
        wasGlobalCapturing.current = globalCapture.active;
    }, [globalCapture.active, status, inputRef]);

    return (
        <div className="flex flex-col flex-1 w-full gap-3 p-3 md:p-4 bg-transparent text-text z-10 min-h-0 overflow-y-auto">
            {globalCapture.mode !== null && (
                <div className="flex shrink-0 flex-wrap items-center gap-3 rounded-lg border border-ash bg-face px-3 py-2 text-xs">
                    <span className="font-body text-xs font-medium text-dust">
                        {t('liveCapture.globalCaptureLabel')}
                    </span>
                    <Button
                        size="sm"
                        variant="secondary"
                        onClick={() => (globalCapture.active ? globalCapture.stop() : globalCapture.start())}
                        disabled={!captureModeSupported(globalCapture.mode) || status !== ConnectionStatus.ready}
                        className={globalCapture.active ? "border-primary/60 bg-primary/10 text-primary hover:bg-primary/15" : ""}
                    >
                        {globalCapture.active ? t('liveCapture.stopGlobalCapture') : t('liveCapture.startGlobalCapture')}
                    </Button>
                    <span className="text-dust">
                        {t(captureModeLabelKey(globalCapture.mode, globalCapture.active))}
                    </span>
                    {globalCapture.error && <span className="text-secondary">{globalCapture.error}</span>}
                </div>
            )}

            {/* The HID text path is US ASCII only; say so instead of letting
                typed CJK/accented text disappear without feedback. */}
            {nonAsciiDropped && (
                <Notice tone="warning" className="shrink-0">
                    {t('inputs.asciiOnly')}
                </Notice>
            )}

            {/* Mobile capture bed - Visible only on small screens. Same panel
                and viewfinder language as the desktop capture surface. */}
            <div className="lg:hidden group relative shrink-0 flex min-h-[56px] flex-row rounded-xl border border-ash bg-ink transition-colors focus-within:border-primary/40">
                <span className="pointer-events-none absolute top-2 left-2 z-20 h-4 w-4 rounded-tl-sm border-l border-t border-graphite/60 transition-colors group-focus-within:border-primary/70" aria-hidden="true" />
                <span className="pointer-events-none absolute top-2 right-2 z-20 h-4 w-4 rounded-tr-sm border-r border-t border-graphite/60 transition-colors group-focus-within:border-primary/70" aria-hidden="true" />
                <span className="pointer-events-none absolute bottom-2 left-2 z-20 h-4 w-4 rounded-bl-sm border-l border-b border-graphite/60 transition-colors group-focus-within:border-primary/70" aria-hidden="true" />
                <span className="pointer-events-none absolute bottom-2 right-2 z-20 h-4 w-4 rounded-br-sm border-r border-b border-graphite/60 transition-colors group-focus-within:border-primary/70" aria-hidden="true" />

                <div
                    className="flex items-center justify-center gap-2.5 pointer-events-none select-none text-text/80 p-4 whitespace-pre-wrap absolute inset-0 z-0 group-focus-within:hidden transition-colors"
                    aria-hidden="true"
                >
                    <span className="inline-block h-1.5 w-1.5 rounded-full bg-graphite" />
                    <span className="font-display text-sm font-medium">{t('liveCapture.tapToFocus')}</span>
                    <CommandLineIcon className="h-4 w-4 opacity-50" />
                </div>

                <div
                    className="hidden group-focus-within:flex items-center justify-center gap-2.5 pointer-events-none select-none text-success p-4 whitespace-pre-wrap absolute inset-0 z-0"
                    aria-hidden="true"
                >
                    <StatusDot status={status} pulse />
                    <span className="font-display text-sm font-medium">
                        {isAutofillFocused ? t('liveCapture.waitingPasswordManager') : t('liveCapture.capturing')}
                    </span>
                </div>

                <div className="flex-1 flex flex-col justify-center items-center">
                    {/* Mobile input for keyboard capture */}
                    <input
                        id="mobile-capture-input"
                        autoCapitalize="none"
                        type="password"
                        inputMode="text"
                        name="user_input"
                        autoComplete="off"
                        autoCorrect="off"
                        spellCheck="false"
                        ref={mobileInputRef}

                        // Focus handlers
                        onFocus={() => setIsFocused(true)}
                        onBlur={() => setIsFocused(false)}
                        // Keyboard event handlers
                        onKeyDown={(e) => {
                            // Default to backspace for unidentified keys to handle mobile keyboard quirks
                            handleKeyDown(e);
                            // Leave the field alone during an IME composition;
                            // wiping it would discard the preedit text.
                            if (!e.nativeEvent.isComposing) mobileInputRef.current!.value = "";
                        }}
                        // Text reaches the buffer through beforeinput/compositionend;
                        // the control value is cleared instead of re-sent.
                        onBeforeInput={handleOnBeforeInput}
                        onCompositionStart={handleCompositionStart}
                        onCompositionEnd={handleCompositionEnd}
                        // IME event handlers
                        onChange={handleOnChange}
                        className="absolute inset-0 opacity-0 cursor-text pointer-events-auto"
                    ></input>

                    {/* Event routing overlay div */}
                    <div
                        className="absolute inset-0 rounded-xl z-5 pointer-events-none"
                    />
                </div>

                {/* Autofill input for password managers */}
                {/* <div className="relative w-10 h-12 flex items-center justify-center border-l border-ash bg-ash focus-within:bg-background">
                    <LockOpenIcon className="h-6 w-6 text-white opacity-50 absolute pointer-events-none z-0" />
                    <input
                        id="mobile-autofill-input"
                        type="password"
                        name="autofill_helper"
                        autoComplete="on"
                        spellCheck="false"

                        onFocus={() => setIsAutofillFocused(true)}
                        onBlur={() => setIsAutofillFocused(false)}
                        onKeyDown={handleKeyDown}
                        onKeyUp={handleKeyUp}
                        onPaste={handlePaste}
                        onBeforeInput={handleOnBeforeInput}
                        onChange={handleOnChange}
                        onCompositionStart={handleCompositionStart}
                        onCompositionEnd={handleCompositionEnd}
                        className="absolute inset-0 opacity-0 cursor-text pointer-events-auto"
                        placeholder=""
                    ></input>
                </div> */}
            </div>

            {/* Desktop capture console - the primary surface */}
            <KeyboardMouse
                inputRef={inputRef}
                handleKeyDown={handleKeyDown}
                handleKeyUp={handleKeyUp}
                handlePaste={handlePaste}
                handleOnBeforeInput={handleOnBeforeInput}
                handleCompositionStart={handleCompositionStart}
                handleCompositionEnd={handleCompositionEnd}
                handleOnChange={handleOnChange}
                captureMouse={captureMouse}
                setCaptureMouse={setCaptureMouse}
                commandPassthrough={commandPassthrough}
                setCommandPassthrough={setCommandPassthrough}
                jiggling={jiggling}
                setJiggling={setJiggling}
                isFocused={isFocused}
                setIsFocused={setIsFocused}
                status={status}
                deviceName={device?.name}
                sendEncrypted={sendEncrypted}
                onMouseDown={onMouseDown}
                onMouseUp={onMouseUp}
                onPointerCancel={onPointerCancel}
                onPointerMove={onPointerMove}
                onWheel={onWheel}
                ctrlPressed={ctrlPressed}
                sendKeyboardShortcut={sendKeyboardShortcut}
                sendMouseReport={sendMouseReport}
            />

            {/* On-screen keyboard dock, below the capture console */}
            <div className="hidden lg:block shrink-0">
                <Keyboard
                    listenerRef={inputRef}
                    deviceStatus={status}
                    sendEncrypted={sendEncrypted}
                    onTextInput={appendText}
                    onBackspace={deleteBackward}
                ></Keyboard>
            </div>

            {/* Mobile Touchpad Layout - Visible only on small screens */}
            <Touchpad
                captureMouse={captureMouse}
                commandPassthrough={commandPassthrough}
                onTouchStart={onTouchStart}
                onTouchMove={onTouchMove}
                onTouchEnd={onTouchEnd}
                onSendMouseClick={sendMouseReport}
                onSendKeyboardShortcut={sendKeyboardShortcut}
                onSendScroll={onTouchScroll}
                status={status}
                deviceName={device?.name}
                leftButtonColumn={<ArrowKeyPad status={status} sendEncrypted={sendEncrypted} />}
                rightButtonColumn={<RightButtonColumn
                    captureMouse={captureMouse}
                    setCaptureMouse={setCaptureMouse}
                    commandPassthrough={commandPassthrough}
                    setCommandPassthrough={setCommandPassthrough}
                    jiggling={jiggling}
                    setJiggling={setJiggling}
                    status={status}
                    sendEncrypted={sendEncrypted}
                    sendKeyboardShortcut={sendKeyboardShortcut}
                />}
            />
        </div>
    );
}
