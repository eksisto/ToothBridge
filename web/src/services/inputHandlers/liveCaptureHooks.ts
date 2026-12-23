import { useRef, useState, useCallback, useContext, useEffect } from 'react';
import type { KeyboardEvent, ClipboardEvent, ChangeEvent, CompositionEvent, InputEvent as ReactInputEvent } from 'react';
import { BLEContext, ConnectionStatus } from "../../context/BLEContext";

import { createKeyboardStream } from '../packetService/packetFunctions';
import { keyboardHandler } from './keyboardHandler';
import { toHidAscii } from '../../lib/hidText';

/**
 * KeyboardEvent.key already has the source OS's Caps Lock applied. The
 * physical CapsLock key is forwarded too, so the target toggles its own lock
 * state; passing the cached case as well applies Caps Lock on both ends and
 * cancels out (press Caps Lock, letters keep their old case). Physical letter
 * keys therefore travel unshifted, with Shift carried only in the modifier.
 * Soft keyboards have no KeyA..KeyZ code and keep the character they produced.
 */
function physicalKeyForHid(e: KeyboardEvent<HTMLInputElement>): string {
    if (/^Key[A-Z]$/.test(e.code) && /^[A-Za-z]$/.test(e.key)) {
        return e.key.toLowerCase();
    }
    return e.key;
}


export function useInputController() {
    // BLE and ECDH contexts
    const { status, sendEncrypted } = useContext(BLEContext)!;

    // Text input handler variables
    const DEBOUNCE_INTERVAL_MS = 20; // Interval to wait before sending input data
    const inputRef = useRef<HTMLInputElement | null>(null); // The input DOM element reference
    const ctrlPressed = useRef(false); // Flag to indicate if Ctrl is pressed
    const debounceTimeout = useRef<ReturnType<typeof setTimeout> | null>(null); // Holds the promise to send the buffer data after DEBOUNCE_INTERVAL_MS
    const specialEvents = useRef<string[]>([]); // store special keys pressed but not modifying buffer
    const [commandPassthrough, setCommandPassthrough] = useState(false);
    
    // Each event within a DEBOUNCE_INTERVAL_MS period is added to a buffer
    const bufferRef = useRef(""); // Tracks the current input buffer
    const lastSentBuffer = useRef(""); // tracks last sent buffer to aggregate and send only updates, not entire buffer

    // Touch (IME) keyboard input variables. One flag for the whole composition
    // lifetime: a second "IME" flag set and cleared inside beforeinput never
    // affected the keydown guard it was meant for.
    const isComposingRef = useRef(false); // compositionStart -> compositionEnd

    // Set when the user typed something the HID text path cannot send (CJK,
    // accents, emoji). The view names the limitation instead of dropping the
    // characters silently.
    const [nonAsciiDropped, setNonAsciiDropped] = useState(false);
  

    // None of the send paths may advance the buffer while the link is down or
    // while a write fails; the payload is replayed once the link is ready.
    const needsReplay = useRef(false);
    // Sends run one after another so an older diff cannot finish last and
    // rewind lastSentBuffer past a newer one.
    const sendChain = useRef<Promise<void>>(Promise.resolve());

    // Construct and send a packet using the difference between prev and current buffer (implementation allows tracking all historical data if needed later)
    const sendDiff = useCallback(async () => {
        var keycode = new Uint8Array(8); // Payload for special characters
        keycode[0] = 1; // DATA_TYPE is TEXT

        const current = bufferRef.current; // Current text data (new data + last sent data)
        const previous = lastSentBuffer.current; // Last sent text data

        let payload = "";

        // If data was added, add a slice of the new buffer that is the size of the difference to the payload
        if (current.length > previous.length) {
            payload += current.slice(previous.length);

        } 
        
        // If data was removed, add n backspaces to the payload where n is the difference in length
        else if (current.length < previous.length) {
            const numDeleted = previous.length - current.length;
            payload += "\b".repeat(numDeleted);
        }

        // Append special events payloads (TODO: redundant, need to refactor and remove)
        let specialKeyPacket: Uint8Array | null = null;
        const consumedSpecials = specialEvents.current.length;
        if (consumedSpecials > 0) {
            for (const ev of specialEvents.current) {
                switch (ev) {
                    case "Backspace":
                        payload += "\b";
                        break;
                    case "Enter":
                        payload += "\n";
                        break;
                    case "Tab":
                        payload += "\t";
                        break;
                    case "ArrowUp":
                        keycode[1] = 0xda;
                        break;
                    case "ArrowDown":
                        keycode[1] = 0xd9;
                        break;
                    case "ArrowLeft":
                        keycode[1] = 0xd8;
                        break;
                    case "ArrowRight":
                        keycode[1] = 0xd7;
                        break;
                    // add other special keys as needed
                }
            }
            // If there are any special events that dont modify the buffer, send them as keycodes
            if (keycode[1] !== 0) {
                specialKeyPacket = keycode;
            }
        }

        // A link that is not ready would drop the payload inside sendEncrypted.
        // Keep lastSentBuffer where it is so the diff is recomputed (and sent)
        // once the link comes back instead of silently losing characters.
        if (status !== ConnectionStatus.ready) {
            needsReplay.current = true;
            return;
        }

        if (specialKeyPacket) {
            const keySent = await sendEncrypted(specialKeyPacket);
            if (!keySent) {
                needsReplay.current = true;
                return;
            }
        }

        // Nothing to type: the buffer did not change, e.g. a paste or IME
        // commit that the ASCII filter dropped entirely. An empty
        // KeyboardPacket types nothing, and the old placeholder — a bare
        // Uint8Array, not an EncryptedData — made the protobuf encoder throw
        // ForeignFieldError and raised the red send-failed toast (once per
        // connection, plus a console error each time) for input that was never
        // meant to go out. The bookkeeping below still runs: an empty diff
        // counts as sent.
        if (payload.length > 0) {
            const packetStream = createKeyboardStream(payload);
            const sent = await sendEncrypted(packetStream);
            if (!sent) {
                // Keep the buffer unsent and replay on the next ready transition
                needsReplay.current = true;
                return;
            }
        }

        // Only advance the sent pointer once the packets actually went out
        needsReplay.current = false;
        lastSentBuffer.current = current;
        // Drop only the specials this pass consumed; handlers can enqueue more
        // while the await above is in flight.
        specialEvents.current = specialEvents.current.slice(consumedSpecials);

    }, [sendEncrypted, status]);

    // Schedule the sendDiff function to be called after a delay of DEBOUNCE_INTERVAL_MS, calling scheduleSend() again within the delay resets the timer
    const scheduleSend = useCallback(() => {
        // If schedulesSend is called while another timeout is running, reset it
        if (debounceTimeout.current) {
            clearTimeout(debounceTimeout.current);
        }

        // Schedule the sendDiff function after DEBOUNCE_INTERVAL_MS. Chained
        // rather than fired in parallel: the diff is read from the live
        // buffer, so a later run must not overtake an in-flight write.
        debounceTimeout.current = setTimeout(() => {
            sendChain.current = sendChain.current
                .then(() => sendDiff())
                .catch((error) => console.error("Failed to send input", error));
        }, DEBOUNCE_INTERVAL_MS);
    }, [sendDiff]);

    // Update the current debounce session's buffer and reset debounce timer.
    // The buffer only ever holds text the device can type, otherwise a dropped
    // character would still occupy a slot and the next Backspace would delete
    // the wrong thing on the target host.
    function updateBufferAndSend(newBuffer: string) {
        const hid = toHidAscii(newBuffer);
        if (hid.dropped > 0) setNonAsciiDropped(true);
        bufferRef.current = hid.text;
        scheduleSend();
    }

    // Text from the on-screen keyboard joins the same buffer as physical typing
    // so diffs and Backspaces keep referring to the same string.
    function appendText(text: string) {
        updateBufferAndSend(bufferRef.current + text);
    }

    // Delete one character, or fall back to an explicit Backspace once the
    // buffer is empty (it then only knows about what it sent).
    function deleteBackward() {
        if (bufferRef.current.length === 0) {
            specialEvents.current.push("Backspace");
            scheduleSend();
            return;
        }
        updateBufferAndSend(bufferRef.current.slice(0, -1));
    }

    // Replay the buffered payload once the link is ready again. Characters
    // typed while the connection was down used to be marked as sent and never
    // reached the device.
    useEffect(() => {
        if (status !== ConnectionStatus.ready || !needsReplay.current) return;
        scheduleSend();
    }, [status, scheduleSend]);

    // Intercept keydown events
    function handleKeyDown(e: KeyboardEvent<HTMLInputElement>) {
        // During an IME composition the browser/IME owns the keystrokes; the
        // final text arrives on compositionend. Sending anything here would
        // put preedit keys (or a Backspace that only edits the preedit) on
        // the target.
        if (isComposingRef.current || e.nativeEvent.isComposing) return;

        // Handle inputs with modifiers (Ctrl + c, Alt + x, etc.). Don't prevent default behaviour until this point to allow selecting input modes
        if(handleCombo(e)) return;

        // TODO: Depending on the current input mode, we let host handle special keys or we send special keys as keycodes 
        if (handleSpecialKey(e, bufferRef.current)) { // If the key itself is a special key (e.key === "Backspace" / "Tab" / "Ctrl" / "Arrow_" etc.)
            e.preventDefault();
            return;
        }

        // If the key is a printing character ('a', 'b', '.' etc. === length 1), update the buffer and send
        if (e.key.length === 1) {
            // Append the new key to the buffer. Own the insertion so
            // beforeinput does not deliver the same character a second time.
            e.preventDefault();
            updateBufferAndSend(bufferRef.current + physicalKeyForHid(e));
            return true;
        }

        // Unidentified virtual-keyboard keys fall through without
        // preventDefault: the browser still fires beforeinput, which is the
        // mobile text path.
        return false;
    }

    // Handle inputs with modifiers (Ctrl + c, Alt + x, etc.). Don't prevent default behaviour until this point to allow selecting input modes
    function handleCombo(e: KeyboardEvent<HTMLInputElement>) {
        const modifiers: string[] = [];
        
        // Check all modifiers
        if (e.ctrlKey) modifiers.push("Control");
        if (e.altKey) modifiers.push("Alt");
        if (e.shiftKey) modifiers.push("Shift");
        if (e.metaKey) modifiers.push("Meta");
        
        // If there are modifiers and the key is not just a modifier.
        // CapsLock stays out of the combo path so Shift+CapsLock still forwards
        // the lock toggle instead of only changing the source OS state.
        if (modifiers.length > 0 && e.key !== "Control" && e.key !== "Alt" && e.key !== "Shift" && e.key !== "Meta" && e.key !== "CapsLock") {
            // For Shift+letter combinations, always send as keycode to preserve capitalization
            if (modifiers.length === 1 && modifiers[0] === "Shift" && e.key.length === 1) {
                e.preventDefault();
                keyboardHandler.sendKeyCode(physicalKeyForHid(e), modifiers, sendEncrypted);
                return true;
            }
            
            if (commandPassthrough) {
                e.preventDefault();
                keyboardHandler.sendKeyCode(physicalKeyForHid(e), modifiers, sendEncrypted);
                return true;
            } else {
                return true; // Default behaviour: paste data from host clipboard
            }
        }
        
        return false;
    }

    // Helper: handle special key events (Backspace, Enter, Tab, etc.)
    function handleSpecialKey(e: KeyboardEvent<HTMLInputElement>, buffer: string): boolean {
        switch (e.key) {
            case "Backspace":
                // If the buffer is empty, backspace must be sent by itself
                deleteBackward();
                return true;
                
            case "Enter":
                updateBufferAndSend(buffer + "\n");
                return true;

            case "Tab":                
                // No need to check buffer since tab is not a printing character
                updateBufferAndSend(buffer + "\t");
                return true;
            
            case "Control":
                ctrlPressed.current = true;
                return true;

            default:
                // Printable characters belong to the text buffer, not the
                // keycode path (sendKeyCode accepts one-char strings too)
                if (e.key.length === 1) return false;
                return (keyboardHandler.sendKeyCode(e.key, [], sendEncrypted));
        }
    }


    // When a key is released
    const handleKeyUp = (e: KeyboardEvent<HTMLInputElement>) => {
        if (e.key === "Control") {
            ctrlPressed.current = false;
        }
    };


    // Handle paste events (append pasted text to buffer). Routed through
    // updateBufferAndSend like every other text path: writing bufferRef
    // directly let non-ASCII text into the buffer, so the next keystroke was
    // computed as a shrink and sent a Backspace that deleted host text the user
    // never typed here.
    function handlePaste(e: ClipboardEvent<HTMLInputElement>) {
        e.preventDefault();
        updateBufferAndSend(bufferRef.current + e.clipboardData.getData("text"));
    }

    // When the input is a result of an IME non-composition event, it contains NEW data
    // React's own InputEvent<T> type doesn't expose `.data` directly, but it carries the
    // real native InputEvent (with `.data`) via `.nativeEvent`.
    const handleOnBeforeInput = (event: ReactInputEvent<HTMLInputElement>) => {
        const native = event.nativeEvent;

        // During a composition the browser owns the preedit text; compositionend
        // delivers the final string. Sending here as well would duplicate it
        // (some engines fire a commit beforeinput after compositionend, hence
        // the inputType check in addition to the composition flags).
        if (
            isComposingRef.current
            || native.isComposing
            || native.inputType === "insertCompositionText"
            || native.inputType === "insertFromComposition"
            || native.inputType === "deleteCompositionText"
            || native.inputType === "deleteByComposition"
        ) {
            return;
        }

        // Soft keyboards that do not emit a Backspace keydown still produce a
        // delete beforeinput; route it through the same buffer/backspace path
        // instead of letting it edit the hidden control.
        if (native.inputType === "deleteContentBackward") {
            event.preventDefault();
            // Empty buffer + explicit Backspace also covers the on-screen path,
            // which shares this buffer through deleteBackward().
            deleteBackward();
            return;
        }

        // Some engines leave `data` empty for paste and put the text in
        // dataTransfer instead (the desktop input has an onPaste handler, the
        // mobile one does not).
        const data = native.data ?? native.dataTransfer?.getData("text") ?? '';
        if (data.length === 0) return;

        // Keep the hidden control empty so its value can never be taken as a
        // second send source (onChange used to send the whole value again).
        event.preventDefault();
        updateBufferAndSend(bufferRef.current + data);
    };

    // Composition event handlers
    function handleCompositionStart() {
        isComposingRef.current = true;
    };

    // When composition ends the browser has produced the final word
    function handleCompositionEnd(event: CompositionEvent<HTMLInputElement>) {
        isComposingRef.current = false;
        const data = event.data ?? "";
        if (data.length > 0) {
            updateBufferAndSend(bufferRef.current + data);
        }
    };

    // onChange is not a send path: beforeinput/compositionend already delivered
    // the text, and the control's value accumulates (desktop) or is cleared by
    // the caller (mobile). Re-sending it was the second half of the duplicate
    // IME output. Only clear the control, and never mid-composition.
    function handleOnChange(event: ChangeEvent<HTMLInputElement>) {
        if (isComposingRef.current) return;
        event.target.value = "";
    }
    
    return {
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
    };
}
