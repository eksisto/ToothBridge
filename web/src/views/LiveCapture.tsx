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

import { mouseHandler } from "../services/inputHandlers/mouseHandler";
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
        mouseHandler.sendMouseClick(2, 2, 2, sendEncrypted);
    };

    // Mouse Vars
    const mouseStartPos = useRef<Point | null>(null);
    const isMouseTracking = useRef(false);
    const REPORT_INTERVAL_MS = 100;
    const [captureMouse, setCaptureMouse] = useState(false);

    // Touch Vars
    const touchStartPos = useRef<Point | null>(null);
    const isTouching = useRef(false);
    const gestureStartPos = useRef<Point | null>(null); // Where the finger first landed
    const gestureStartTime = useRef(0);
    const gestureMoved = useRef(false); // Finger travelled past TAP_MOVE_TOLERANCE, so it's a drag
    const gestureMultiTouch = useRef(false); // A second finger joined, so it's a scroll
    const TAP_MAX_DURATION = 250; // ms - longer presses aren't taps
    const TAP_MOVE_TOLERANCE = 10; // pixels - finger jitter within this still counts as a tap



    const displacementList = useRef<Point[]>([]);

    // Mouse polling logic - wrapped in useEffect to prevent memory leaks in React 19
    useEffect(() => {
        const intervalId = setInterval(() => {
            //if (captureMouse && (tDisplacement.current.x !== 0 || tDisplacement.current.y !== 0)) {
            if (displacementList.current.length > 0) {
                //sendMouseReport(tDisplacement.current.x, tDisplacement.current.y, false, false);
                sendMouseReport(0, 0);
            }
        }, REPORT_INTERVAL_MS);

        return () => clearInterval(intervalId);
    }, [captureMouse, sendMouseReport]);

    // On click logic
    function onMouseDown(e: MouseEvent<HTMLInputElement>) {
        if (!isFocused) return; // Only capture when focused
        mouseStartPos.current = { x: e.clientX, y: e.clientY };
        isMouseTracking.current = true;

        if (captureMouse) {
            if (e.button == 0) mouseHandler.sendMouseClick(1, 0, 0, sendEncrypted); // Send left click
            if (e.button == 1) {
                e.preventDefault();
                mouseHandler.sendMouseClick(0, 0, 1, sendEncrypted);
            }
            if (e.button == 2) {
                e.preventDefault();
                mouseHandler.sendMouseClick(0, 1, 0, sendEncrypted);
            }
        }
    }

    function onMouseUp(e: MouseEvent<HTMLInputElement>) {
        if (!isFocused) return; // Only capture when focused
        if (e.button == 0) mouseHandler.sendMouseClick(2, 0, 0, sendEncrypted); // Send left click
        if (e.button == 1) {
            e.preventDefault();
            mouseHandler.sendMouseClick(0, 0, 2, sendEncrypted);
        }
        if (e.button == 2) {
            e.preventDefault();
            mouseHandler.sendMouseClick(0, 2, 0, sendEncrypted);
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

        // Calculate displacement and add to list
        const displacementX = e.clientX - mouseStartPos.current!.x;
        const displacementY = e.clientY - mouseStartPos.current!.y;
        displacementList.current.push({ x: displacementX, y: displacementY });

        // Update start position for next calculation
        mouseStartPos.current = { x: e.clientX, y: e.clientY };
    }


    function onWheel(e: WheelEvent<HTMLInputElement>) {
        if (!isFocused || !captureMouse) return; // Only capture when focused and enabled  
        e.preventDefault(); // Prevent page scrolling

        var reportDelta = -e.deltaY * 0.01; // Scale down the scroll delta
        mouseHandler.sendMouseScroll(reportDelta, sendEncrypted);
    }

    // Handle scroll from touch pinch gesture
    function onTouchScroll(scrollAmount: number) {
        if (!captureMouse) return;
        const reportDelta = scrollAmount * 0.01; // Scale touch scroll amount to report delta
        mouseHandler.sendMouseScroll(reportDelta, sendEncrypted);
    }

    // Touch event handlers for mobile touchpad.
    // Works like a laptop touchpad: each tap sends one click, so two quick taps reach the
    // host as a double click. A tap is one finger, lifted quickly, that barely moved.
    function onTouchStart(e: TouchEvent) {
        if (e.touches.length > 1) {
            gestureMultiTouch.current = true; // Second finger down: a scroll, never a tap
            return;
        }

        const touch = e.touches[0];
        const currentPos = { x: touch.clientX, y: touch.clientY };
        touchStartPos.current = currentPos;
        gestureStartPos.current = currentPos;
        gestureStartTime.current = Date.now();
        gestureMoved.current = false;
        gestureMultiTouch.current = false;
        isTouching.current = true;
    }

    function onTouchMove(e: TouchEvent) {
        if (!captureMouse || !isTouching.current || !touchStartPos.current) return;
        e.preventDefault();

        const touch = e.touches[0];

        // Hold the cursor still until the finger clearly leaves its landing spot, so jitter
        // during a tap doesn't nudge the cursor (which would also break double-click detection)
        if (!gestureMoved.current) {
            const distanceFromStart = Math.hypot(
                touch.clientX - gestureStartPos.current!.x,
                touch.clientY - gestureStartPos.current!.y
            );
            if (distanceFromStart < TAP_MOVE_TOLERANCE) return;
            gestureMoved.current = true;
        }

        // touchStartPos is still the landing spot on the first move past the tolerance,
        // so the held-back distance is sent here in one go
        const displacementX = touch.clientX - touchStartPos.current.x;
        const displacementY = touch.clientY - touchStartPos.current.y;

        // Add displacement to list for batched reporting
        displacementList.current.push({ x: displacementX, y: displacementY });

        // Update position for next calculation
        touchStartPos.current = { x: touch.clientX, y: touch.clientY };
    }

    function onTouchEnd(e: TouchEvent) {
        if (e.touches.length > 0) return; // Wait until every finger is lifted

        const isTap =
            e.type === "touchend" && // A cancelled touch is never a tap
            isTouching.current &&
            !gestureMoved.current &&
            !gestureMultiTouch.current &&
            Date.now() - gestureStartTime.current <= TAP_MAX_DURATION;

        isTouching.current = false;
        touchStartPos.current = null;
        gestureStartPos.current = null;

        if (isTap && captureMouse) {
            mouseHandler.sendMouseClick(1, 0, 0, sendEncrypted); // Left click down
            setTimeout(() => mouseHandler.sendMouseClick(2, 0, 0, sendEncrypted), 50); // Left click up
        }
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

    // Make a mouse packet and send it
    function sendMouseReport(LClick: number, RClick: number, middleClick = 0, scrollDelta = 0) {
        const mouseFrames = displacementList.current.slice(0, 8);
        mouseHandler.sendMouseReport(mouseFrames, LClick, RClick, middleClick, scrollDelta, sendEncrypted);
        displacementList.current = []; // reset list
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
