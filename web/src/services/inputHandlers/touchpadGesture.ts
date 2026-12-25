import { BUTTON_PRESS, BUTTON_RELEASE } from "./mouseHandler";

export interface TouchPoint {
    clientX: number;
    clientY: number;
}

interface Point {
    x: number;
    y: number;
}

export const TAP_MAX_DURATION_MS = 250;
export const TAP_MOVE_TOLERANCE_PX = 10;
export const DOUBLE_TAP_WINDOW_MS = 300;
export const TAP_RELEASE_DELAY_MS = 50;

interface MouseOutput {
    addMotion(x: number, y: number): void;
    setButtons(left: number, right: number, middle?: number): void;
}

/**
 * Touchpad gesture state machine.
 *
 * Works like a laptop touchpad: a quick one-finger touch is a tap (press then
 * release after TAP_RELEASE_DELAY_MS), so two quick taps reach the host as a
 * double click. Touch again shortly after a tap and move, and the left button
 * is held until the finger lifts (tap-and-drag). A second finger turns the
 * gesture into a scroll and must not move the cursor.
 */
export class TouchpadGesture {
    private touchStartPos: Point | null = null;
    private isTouching = false;
    private gestureStartPos: Point | null = null;
    private gestureStartTime = 0;
    private gestureMoved = false;
    private gestureMultiTouch = false;
    private lastTapEndTime = 0;
    private dragCandidate = false;
    private dragHold = false;
    private tapReleaseTimer: ReturnType<typeof setTimeout> | null = null;

    constructor(private readonly mouse: MouseOutput) {}

    onTouchStart(touchCount: number, firstTouch: TouchPoint | null, captureMouse: boolean, now = Date.now()): void {
        if (touchCount > 1) {
            this.gestureMultiTouch = true; // Second finger down: a scroll, never a tap
            this.dragCandidate = false; // ...and not a tap-and-drag either
            this.lastTapEndTime = 0; // A scroll cannot be the drag half of a tap
            return;
        }
        if (!firstTouch) return;

        const currentPos = { x: firstTouch.clientX, y: firstTouch.clientY };
        this.touchStartPos = currentPos;
        this.gestureStartPos = currentPos;
        this.gestureStartTime = now;
        this.gestureMoved = false;
        this.gestureMultiTouch = false;
        this.isTouching = true;

        this.dragCandidate =
            captureMouse && this.lastTapEndTime !== 0 && now - this.lastTapEndTime <= DOUBLE_TAP_WINDOW_MS;
        this.lastTapEndTime = 0;
    }

    /**
     * Returns false when the event should be ignored entirely; true means the
     * caller should preventDefault (even for a multi-touch scroll, matching the
     * previous handler).
     */
    onTouchMove(touch: TouchPoint, captureMouse: boolean): boolean {
        if (!captureMouse || !this.isTouching || !this.touchStartPos) return false;

        // Once a second finger has joined, the gesture is a scroll: don't move the cursor
        // again until every finger lifts (the finger left behind would jump it otherwise)
        if (this.gestureMultiTouch) return true;

        // Hold the cursor still until the finger clearly leaves its landing spot, so jitter
        // during a tap doesn't nudge the cursor (which would also break double-click detection)
        if (!this.gestureMoved) {
            const distanceFromStart = Math.hypot(
                touch.clientX - this.gestureStartPos!.x,
                touch.clientY - this.gestureStartPos!.y,
            );
            if (distanceFromStart < TAP_MOVE_TOLERANCE_PX) return true;
            this.gestureMoved = true;

            // Tap-and-drag: hold the left button before any of this touch's motion goes out
            if (this.dragCandidate) {
                this.dragCandidate = false;
                // The previous tap's release may still be waiting: send it first so the host
                // sees the click end before the drag's press
                if (this.cancelPendingTapRelease()) {
                    this.mouse.setButtons(BUTTON_RELEASE, 0, 0);
                }
                this.mouse.setButtons(BUTTON_PRESS, 0, 0);
                this.dragHold = true;
            }
        }

        // touchStartPos is still the landing spot on the first move past the tolerance,
        // so the held-back distance is sent here in one go
        const displacementX = touch.clientX - this.touchStartPos.x;
        const displacementY = touch.clientY - this.touchStartPos.y;
        this.mouse.addMotion(displacementX, displacementY);
        this.touchStartPos = { x: touch.clientX, y: touch.clientY };
        return true;
    }

    onTouchEnd(remainingTouches: number, cancelled: boolean, captureMouse: boolean, now = Date.now()): void {
        if (remainingTouches > 0) return; // Wait until every finger is lifted

        const isTap =
            !cancelled && // A cancelled touch is never a tap
            this.isTouching &&
            !this.gestureMoved &&
            !this.gestureMultiTouch &&
            now - this.gestureStartTime <= TAP_MAX_DURATION_MS;

        this.isTouching = false;
        this.touchStartPos = null;
        this.gestureStartPos = null;
        this.dragCandidate = false;

        // End of a tap-and-drag (or a cancelled one): always let go of the held button
        if (this.dragHold) {
            this.dragHold = false;
            this.mouse.setButtons(BUTTON_RELEASE, 0, 0);
            return;
        }

        if (isTap && captureMouse) {
            // A fast second tap can finish before the previous tap's release timer
            // fires. Finish that click first instead of overwriting the timer handle,
            // otherwise the host sees one long press instead of two clicks.
            if (this.cancelPendingTapRelease()) {
                this.mouse.setButtons(BUTTON_RELEASE, 0, 0);
            }
            this.mouse.setButtons(BUTTON_PRESS, 0, 0); // Left click down
            const timer = setTimeout(() => {
                if (this.tapReleaseTimer !== timer) return;
                this.tapReleaseTimer = null;
                this.mouse.setButtons(BUTTON_RELEASE, 0, 0); // Left click up
            }, TAP_RELEASE_DELAY_MS);
            this.tapReleaseTimer = timer;
            // Opens the window for a tap-and-drag (including after a double click's second tap)
            this.lastTapEndTime = now;
        }
    }

    /** Drop pending timers and state on unmount; MouseHandler.reset() sends the release. */
    dispose(): void {
        this.cancelPendingTapRelease();
        this.isTouching = false;
        this.touchStartPos = null;
        this.gestureStartPos = null;
        this.gestureMoved = false;
        this.gestureMultiTouch = false;
        this.lastTapEndTime = 0;
        this.dragCandidate = false;
        this.dragHold = false;
    }

    private cancelPendingTapRelease(): boolean {
        if (!this.tapReleaseTimer) return false;
        clearTimeout(this.tapReleaseTimer);
        this.tapReleaseTimer = null;
        return true;
    }
}
