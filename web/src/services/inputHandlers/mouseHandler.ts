import { createMouseStream, MAX_MOUSE_FRAMES_PER_PACKET } from '../packetService/packetFunctions';

export interface MouseFrame {
    x: number;
    y: number;
}

export type SendEncrypted = (payload: unknown, prefix?: number) => void | Promise<unknown>;

/**
 * Mouse input handler service
 * Handles all mouse-related packet creation and sending
 * Pure backend logic - no UI updates
 */
export const mouseHandler = {
    /**
     * Send a mouse movement and click report.
     *
     * Batches over 20 frames are split: the firmware drops a whole
     * MousePacket whose `frames` array overflows, which used to lose the
     * movement and the click bundled with it. Clicks and wheel ride on the
     * last chunk so their order relative to the movement is preserved.
     */
    sendMouseReport(frames: MouseFrame[] = [], leftClick = 0, rightClick = 0, middleClick = 0, scrollDelta = 0, sendEncrypted: SendEncrypted) {
        if (frames.length <= MAX_MOUSE_FRAMES_PER_PACKET) {
            sendEncrypted(createMouseStream(frames, leftClick, rightClick, middleClick, scrollDelta));
            return;
        }

        for (let i = 0; i < frames.length; i += MAX_MOUSE_FRAMES_PER_PACKET) {
            const chunk = frames.slice(i, i + MAX_MOUSE_FRAMES_PER_PACKET);
            const isLast = i + MAX_MOUSE_FRAMES_PER_PACKET >= frames.length;
            sendEncrypted(createMouseStream(
                chunk,
                isLast ? leftClick : 0,
                isLast ? rightClick : 0,
                isLast ? middleClick : 0,
                isLast ? scrollDelta : 0
            ));
        }
    },

    /**
     * Send a single mouse click
     */
    sendMouseClick(leftClick = 0, rightClick = 0, middleClick = 0, sendEncrypted: SendEncrypted) {
        this.sendMouseReport([], leftClick, rightClick, middleClick, 0, sendEncrypted);
    },

    /**
     * Send mouse scroll event
     */
    sendMouseScroll(scrollDelta = 0, sendEncrypted: SendEncrypted) {
        this.sendMouseReport([], 0, 0, 0, scrollDelta, sendEncrypted);
    }
};
