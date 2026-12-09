//! Global keyboard/mouse capture.
//!
//! Real implementation requires the `global-input` cargo feature (rdev grab,
//! libevdev-dev on Linux). Without the feature the commands report the
//! capture as unavailable so the frontend stays on the window-focused DOM
//! capture path.

// The event payload types live outside the feature gate (input_event.rs) so
// the contract test runs without pulling in rdev; grab_impl imports them.

#[cfg(not(feature = "global-input"))]
mod stub {
    use tauri::AppHandle;

    fn unavailable() -> String {
        "global input capture not compiled in (rebuild with --features global-input)".into()
    }

    #[tauri::command]
    pub async fn input_capture_mode() -> String {
        "none".into()
    }

    #[tauri::command]
    pub async fn input_start_grab(_app: AppHandle) -> Result<String, String> {
        Err(unavailable())
    }

    #[tauri::command]
    pub async fn input_stop_grab() -> Result<(), String> {
        Err(unavailable())
    }

    #[tauri::command]
    pub async fn input_grab_active() -> bool {
        false
    }
}

#[cfg(feature = "global-input")]
mod grab_impl {
    use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
    use std::sync::mpsc::RecvTimeoutError;
    use std::thread;
    use std::time::{Duration, Instant};

    use rdev::{grab, Button, Event, EventType, Key};
    use tauri::{AppHandle, Emitter};

    use crate::input_event::{InputEvent, InputFrame};

    static GRAB_ACTIVE: AtomicBool = AtomicBool::new(false);
    static GRAB_RUNNING: AtomicBool = AtomicBool::new(false);
    // Bumped on every start/stop. The grab callback notices the change and
    // drops the modifier state it accumulated in the previous session; a
    // Ctrl+F12 exit used to leave ControlLatched until a real release arrived.
    static GRAB_GENERATION: AtomicU64 = AtomicU64::new(0);

    const MOVE_BATCH_MS: u64 = 20;
    // One MousePacket carries at most 20 frames (shared/toothpacket.options);
    // older frames are dropped so a 8 kHz mouse cannot overflow the packet.
    const MAX_PENDING_FRAMES: usize = 20;
    const GRAB_START_TIMEOUT_MS: u64 = 200;
    const ESCAPE_KEY: Key = Key::F12;

    #[tauri::command]
    pub async fn input_capture_mode() -> String {
        // "x11" (full grab) | "wayland" (grab unavailable) | "none".into()
        let wayland = std::env::var("WAYLAND_DISPLAY").is_ok();
        let x11 = std::env::var("DISPLAY").is_ok();
        if !wayland && x11 {
            "x11".into()
        } else if wayland {
            "wayland".into()
        } else {
            "none".into()
        }
    }

    #[tauri::command]
    pub async fn input_start_grab(app: AppHandle) -> Result<String, String> {
        if GRAB_RUNNING.load(Ordering::SeqCst) {
            // Same grab thread, new capture session: force the callback to
            // drop stale modifier/frame state on its next event.
            GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
            GRAB_ACTIVE.store(true, Ordering::SeqCst);
            return Ok("restarted".into());
        }

        let (result_tx, result_rx) = std::sync::mpsc::channel();
        GRAB_RUNNING.store(true, Ordering::SeqCst);
        GRAB_ACTIVE.store(true, Ordering::SeqCst);
        GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);

        thread::spawn(move || {
            // Grab-callback state. rdev's grab takes an Fn callback, so the
            // mutable state lives behind a RefCell (the grab loop is
            // single-threaded).
            struct GrabState {
                last_pos: Option<(f64, f64)>,
                pending: Vec<InputFrame>,
                last_flush: Instant,
                modifiers: Vec<Key>,
                generation: u64,
            }
            let state = std::cell::RefCell::new(GrabState {
                last_pos: None,
                pending: Vec::new(),
                last_flush: Instant::now(),
                modifiers: Vec::new(),
                generation: GRAB_GENERATION.load(Ordering::SeqCst),
            });

            let result = grab(move |event: Event| -> Option<Event> {
                let st = &mut *state.borrow_mut();
                let generation = GRAB_GENERATION.load(Ordering::SeqCst);
                if st.generation != generation {
                    // New capture session (or a stop): nothing from the old
                    // session may leak into it. Handlers and the host both
                    // treat a fresh session as "no buttons held".
                    st.generation = generation;
                    st.modifiers.clear();
                    st.last_pos = None;
                    st.pending.clear();
                }

                if !GRAB_ACTIVE.load(Ordering::SeqCst) {
                    return Some(event); // capture off: everything passes through
                }

                match &event.event_type {
                    EventType::KeyPress(k) | EventType::KeyRelease(k) => {
                        let pressed = matches!(event.event_type, EventType::KeyPress(_));

                        // Escape hotkey: Ctrl (any) + F12 stops the capture. It is
                        // consumed here so no application — including ours —
                        // reacts to it.
                        if *k == ESCAPE_KEY && pressed && st.modifiers.iter().any(|m| m == &Key::ControlLeft || m == &Key::ControlRight) {
                            GRAB_ACTIVE.store(false, Ordering::SeqCst);
                            flush_frames(&app, &mut st.pending);
                            // Ctrl's release arrives while the grab is off and
                            // used to be dropped, so the next session saw a
                            // held Control. Clear it locally and bump the
                            // generation for the events already in flight.
                            st.modifiers.clear();
                            st.last_pos = None;
                            GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
                            st.generation = GRAB_GENERATION.load(Ordering::SeqCst);
                            let _ = app.emit("input-capture-stopped", ());
                            return None;
                        }

                        let is_modifier = matches!(k, Key::ShiftLeft | Key::ShiftRight | Key::ControlLeft | Key::ControlRight | Key::Alt | Key::AltGr | Key::MetaLeft | Key::MetaRight);
                        if is_modifier {
                            if pressed {
                                if !st.modifiers.contains(k) { st.modifiers.push(*k); }
                            } else {
                                st.modifiers.retain(|m| m != k);
                            }
                            return None;
                        }

                        if pressed {
                            if let Some(name) = key_name(*k) {
                                let _ = app.emit("input-event", InputEvent {
                                    kind: "key_down".into(),
                                    key: Some(name),
                                    modifiers: modifier_names(&st.modifiers),
                                    button: None,
                                    frames: None,
                                    delta_y: None,
                                });
                            }
                            // Unmapped keys are silently dropped
                        }
                        // Key releases are not forwarded: the firmware
                        // auto-releases after each keycode report, and the text
                        // path needs no release signal
                    }

                    EventType::MouseMove { x, y } => {
                        let (dx, dy) = match st.last_pos {
                            Some((lx, ly)) => (*x - lx, *y - ly),
                            None => (0.0, 0.0),
                        };
                        st.last_pos = Some((*x, *y));

                        // First move seeds the reference point without a report
                        if dx != 0.0 || dy != 0.0 {
                            st.pending.push(InputFrame { x: dx as i32, y: dy as i32 });
                        }

                        if st.last_flush.elapsed() >= Duration::from_millis(MOVE_BATCH_MS) {
                            flush_frames(&app, &mut st.pending);
                            st.last_flush = Instant::now();
                        }
                    }

                    EventType::ButtonPress(b) | EventType::ButtonRelease(b) => {
                        flush_frames(&app, &mut st.pending);
                        let (kind, button) = match b {
                            Button::Left => ("mouse", 1u8),
                            Button::Right => ("mouse", 2u8),
                            Button::Middle => ("mouse", 3u8),
                            _ => return None, // extra buttons: no protocol support
                        };
                        let _ = app.emit("input-event", InputEvent {
                            kind: if matches!(event.event_type, EventType::ButtonPress(_)) {
                                format!("{kind}_down")
                            } else {
                                format!("{kind}_up")
                            },
                            key: None,
                            modifiers: modifier_names(&st.modifiers),
                            button: Some(button),
                            frames: None,
                            delta_y: None,
                        });
                    }

                    EventType::Wheel { delta_y, .. } => {
                        flush_frames(&app, &mut st.pending);
                        let _ = app.emit("input-event", InputEvent {
                            kind: "wheel".into(),
                            key: None,
                            modifiers: modifier_names(&st.modifiers),
                            button: None,
                            frames: None,
                            delta_y: Some(*delta_y as i64),
                        });
                    }
                }

                None // swallow everything while capturing
            });

            // grab() only returns when the loop stops. Reaching this point
            // before the startup probe times out means it failed to start
            // (no permission, Wayland, no X11); report that instead of
            // claiming the capture is active.
            GRAB_ACTIVE.store(false, Ordering::SeqCst);
            GRAB_RUNNING.store(false, Ordering::SeqCst);
            let _ = result_tx.send(result.map_err(|error| format!("grab failed: {error:?}")));
        });

        match result_rx.recv_timeout(Duration::from_millis(GRAB_START_TIMEOUT_MS)) {
            Ok(Ok(())) => {
                reset_grab_flags();
                Err("global input capture stopped immediately".into())
            }
            Ok(Err(error)) => {
                reset_grab_flags();
                Err(error)
            }
            Err(RecvTimeoutError::Timeout) => Ok("started".into()),
            Err(RecvTimeoutError::Disconnected) => {
                reset_grab_flags();
                Err("global input capture thread exited before it started".into())
            }
        }
    }

    #[tauri::command]
    pub async fn input_stop_grab() -> Result<(), String> {
        GRAB_ACTIVE.store(false, Ordering::SeqCst);
        // The next callback clears the modifier/frame state without waiting
        // for a real key release (Ctrl+F12 has the same problem).
        GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }

    #[tauri::command]
    pub async fn input_grab_active() -> bool {
        GRAB_ACTIVE.load(Ordering::SeqCst)
    }

    fn reset_grab_flags() {
        GRAB_ACTIVE.store(false, Ordering::SeqCst);
        GRAB_RUNNING.store(false, Ordering::SeqCst);
        GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
    }

    fn flush_frames(app: &AppHandle, pending: &mut Vec<InputFrame>) {
        if pending.is_empty() {
            return;
        }
        // Drop the oldest frames rather than letting the packet overflow the
        // firmware's 20-frame array (the whole packet would be discarded).
        // Click events are emitted separately, so their order is preserved.
        if pending.len() > MAX_PENDING_FRAMES {
            let excess = pending.len() - MAX_PENDING_FRAMES;
            pending.drain(..excess);
        }
        let frames = std::mem::take(pending);
        let _ = app.emit("input-event", InputEvent {
            kind: "mouse_frames".into(),
            key: None,
            modifiers: Vec::new(),
            button: None,
            frames: Some(frames),
            delta_y: None,
        });
    }

    fn modifier_names(keys: &[Key]) -> Vec<String> {
        keys.iter()
            .filter_map(|k| match k {
                Key::ShiftLeft | Key::ShiftRight => Some("Shift"),
                Key::ControlLeft | Key::ControlRight => Some("Control"),
                Key::Alt | Key::AltGr => Some("Alt"),
                Key::MetaLeft | Key::MetaRight => Some("Meta"),
                _ => None,
            })
            .map(String::from)
            .collect()
    }

    // Translate rdev keys to the JS `e.key`-style names used by HIDMap and the
    // DOM capture path; printable keys become their unshifted character so the
    // frontend can route them through the text stream.
    fn key_name(k: Key) -> Option<String> {
        Some(match k {
            Key::Return => "Enter".into(),
            Key::Backspace => "Backspace".into(),
            Key::Tab => "Tab".into(),
            Key::Escape => "Escape".into(),
            Key::Space => " ".into(),
            Key::UpArrow => "ArrowUp".into(),
            Key::DownArrow => "ArrowDown".into(),
            Key::LeftArrow => "ArrowLeft".into(),
            Key::RightArrow => "ArrowRight".into(),
            Key::Delete => "Delete".into(),
            Key::Insert => "Insert".into(),
            Key::Home => "Home".into(),
            Key::End => "End".into(),
            Key::PageUp => "PageUp".into(),
            Key::PageDown => "PageDown".into(),
            Key::F1 => "F1".into(),
            Key::F2 => "F2".into(),
            Key::F3 => "F3".into(),
            Key::F4 => "F4".into(),
            Key::F5 => "F5".into(),
            Key::F6 => "F6".into(),
            Key::F7 => "F7".into(),
            Key::F8 => "F8".into(),
            Key::F9 => "F9".into(),
            Key::F10 => "F10".into(),
            Key::F11 => "F11".into(),
            Key::F12 => "F12".into(),
            Key::Alt => "Alt".into(),
            Key::AltGr => "Alt".into(),

            // Printable ASCII in rdev's unshifted layout; the frontend applies
            // shift/caps state on its side
            Key::KeyA => "a".into(),
            Key::KeyB => "b".into(),
            Key::KeyC => "c".into(),
            Key::KeyD => "d".into(),
            Key::KeyE => "e".into(),
            Key::KeyF => "f".into(),
            Key::KeyG => "g".into(),
            Key::KeyH => "h".into(),
            Key::KeyI => "i".into(),
            Key::KeyJ => "j".into(),
            Key::KeyK => "k".into(),
            Key::KeyL => "l".into(),
            Key::KeyM => "m".into(),
            Key::KeyN => "n".into(),
            Key::KeyO => "o".into(),
            Key::KeyP => "p".into(),
            Key::KeyQ => "q".into(),
            Key::KeyR => "r".into(),
            Key::KeyS => "s".into(),
            Key::KeyT => "t".into(),
            Key::KeyU => "u".into(),
            Key::KeyV => "v".into(),
            Key::KeyW => "w".into(),
            Key::KeyX => "x".into(),
            Key::KeyY => "y".into(),
            Key::KeyZ => "z".into(),
            Key::Num1 => "1".into(),
            Key::Num2 => "2".into(),
            Key::Num3 => "3".into(),
            Key::Num4 => "4".into(),
            Key::Num5 => "5".into(),
            Key::Num6 => "6".into(),
            Key::Num7 => "7".into(),
            Key::Num8 => "8".into(),
            Key::Num9 => "9".into(),
            Key::Num0 => "0".into(),
            Key::Minus => "-".into(),
            Key::Equal => "=".into(),
            Key::Comma => ",".into(),
            Key::Dot => ".".into(),
            Key::Slash => "/".into(),
            Key::SemiColon => ";".into(),
            Key::Quote => "'".into(),
            Key::LeftBracket => "[".into(),
            Key::RightBracket => "]".into(),
            Key::BackSlash => "\\".into(),
            Key::BackQuote => "`".into(),

            _ => return None,
        })
    }
}

#[cfg(not(feature = "global-input"))]
pub use stub::*;

#[cfg(feature = "global-input")]
pub use grab_impl::*;
