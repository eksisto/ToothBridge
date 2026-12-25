import { createMouseStream } from '../packetService/packetFunctions';

export interface MouseFrame {
    x: number;
    y: number;
}

export type SendEncrypted = (payload: unknown, prefix?: number) => void | Promise<unknown>;

// Minimum gap between motion packets (~66 Hz): smooth cursor updates without
// flooding the firmware's 20-slot packet queue
const MIN_SEND_INTERVAL_MS = 15;

// Button state values understood by the firmware
export const BUTTON_NONE = 0;
export const BUTTON_PRESS = 1;
export const BUTTON_RELEASE = 2;

interface ButtonEvent {
    left: number;
    right: number;
    middle: number;
    // Motion that happened before this event. The firmware applies frames
    // before clicks, so it rides on the same packet without reordering.
    motionX: number;
    motionY: number;
    motionWheel: number;
}

/**
 * Streams mouse input to the device.
 *
 * Motion and scroll are accumulated (never dropped) and sent as one summed delta
 * per packet; sub-pixel remainders carry over to the next packet. Only one packet
 * is in flight at a time, so a slow BLE link coalesces motion instead of queueing
 * stale packets. Button changes skip the pacing delay and carry any motion that
 * happened before them, so clicks land where the cursor was.
 */
export class MouseHandler {
    private dx = 0;
    private dy = 0;
    private wheel = 0;
    private buttonEvents: ButtonEvent[] = [];
    private sending = false;
    private timer: ReturnType<typeof setTimeout> | null = null;
    private lastSendAt = 0;
    private touched = false;

    // getSend is called per packet so the latest sendEncrypted is always used
    constructor(private readonly getSend: () => SendEncrypted) {}

    // Add relative pointer motion (CSS pixels, may be fractional)
    addMotion(x: number, y: number): void {
        this.touched = true;
        this.dx += x;
        this.dy += y;
        // A queued button event already has a send scheduled; this motion is
        // captured by the next button event or sent after the queued ones
        if (this.buttonEvents.length === 0) {
            this.schedule(false);
        }
    }

    // Add wheel movement in report units (may be fractional)
    addScroll(delta: number): void {
        this.touched = true;
        this.wheel += delta;
        if (this.buttonEvents.length === 0) {
            this.schedule(false);
        }
    }

    // Queue a button change (BUTTON_PRESS / BUTTON_RELEASE / BUTTON_NONE per button)
    setButtons(left: number, right: number, middle = BUTTON_NONE): void {
        if (left === BUTTON_NONE && right === BUTTON_NONE && middle === BUTTON_NONE) return;
        this.touched = true;
        const x = Math.trunc(this.dx);
        const y = Math.trunc(this.dy);
        const wheel = Math.trunc(this.wheel);
        this.dx -= x;
        this.dy -= y;
        this.wheel -= wheel;
        this.buttonEvents.push({ left, right, middle, motionX: x, motionY: y, motionWheel: wheel });
        this.schedule(true);
    }

    // Drop pending input and stop any scheduled send (e.g. on unmount). If the
    // handler sent anything, release every button so leaving the page cannot
    // leave the host holding one down (a pending tap release or an active drag).
    reset(): void {
        if (this.timer) clearTimeout(this.timer);
        this.timer = null;
        this.dx = this.dy = this.wheel = 0;
        this.buttonEvents = [];
        if (this.touched) {
            // setButtons() marks the handler touched again; clear it afterwards so
            // a repeated reset does not send a second release.
            this.setButtons(BUTTON_RELEASE, BUTTON_RELEASE, BUTTON_RELEASE);
            this.touched = false;
        }
    }

    private hasPending(): boolean {
        return Math.abs(this.dx) >= 1 || Math.abs(this.dy) >= 1 || Math.abs(this.wheel) >= 1 || this.buttonEvents.length > 0;
    }

    // Arrange for the next packet to go out; an in-flight send reschedules itself when done
    private schedule(urgent: boolean): void {
        if (this.sending || !this.hasPending()) return;

        const wait = urgent ? 0 : Math.max(0, MIN_SEND_INTERVAL_MS - (performance.now() - this.lastSendAt));
        if (this.timer) {
            if (!urgent) return; // Already scheduled, motion will ride along
            clearTimeout(this.timer);
        }
        this.timer = setTimeout(() => {
            this.timer = null;
            void this.sendNext();
        }, wait);
    }

    // Take the integer part of the pending input (or a queued button event with
    // the motion captured before it) and send it as one packet
    private async sendNext(): Promise<void> {
        if (this.sending || !this.hasPending()) return;
        this.sending = true;

        // One button event per packet so press/release pairs are never collapsed
        const event = this.buttonEvents.shift();
        let x: number;
        let y: number;
        let wheel: number;
        if (event) {
            x = event.motionX;
            y = event.motionY;
            wheel = event.motionWheel;
        } else {
            x = Math.trunc(this.dx);
            y = Math.trunc(this.dy);
            wheel = Math.trunc(this.wheel);
            this.dx -= x;
            this.dy -= y;
            this.wheel -= wheel;
        }

        const frames: MouseFrame[] = (x !== 0 || y !== 0) ? [{ x, y }] : [];
        const left = event?.left ?? BUTTON_NONE;
        const right = event?.right ?? BUTTON_NONE;
        const middle = event?.middle ?? BUTTON_NONE;

        this.lastSendAt = performance.now();
        try {
            await this.getSend()(createMouseStream(frames, left, right, middle, wheel));
        } finally {
            this.sending = false;
            // Remaining button events go out immediately, motion waits for the pacing gap
            this.schedule(this.buttonEvents.length > 0);
        }
    }
}
