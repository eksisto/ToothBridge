//! Global keyboard/mouse capture.
//!
//! Backends, picked at start time:
//!
//! * Linux X11 (`XGrabKeyboard`/`XGrabPointer`): works for a plain user account
//!   without `/dev/input` access, which is what the evdev path required.
//! * rdev (`rdev::grab`): Linux evdev outside a usable X11 session (Wayland,
//!   headless) and the only backend on Windows, where it installs the Win32
//!   low-level hooks (WH_KEYBOARD_LL / WH_MOUSE_LL). A non-elevated process
//!   does not receive input aimed at elevated windows or the secure desktop.
//!
//! Without the `global-input` feature the commands report capture as
//! unavailable so the frontend stays on the window-focused DOM capture path.
//! The capture mode is then `uncompiled`, distinct from `none` (Linux without
//! a usable display), so the UI can say the build lacks the feature instead of
//! blaming the session.

// The event payload types live outside the feature gate (input_event.rs) so
// the contract test runs without pulling in rdev; the grab code imports them.

#[cfg(not(feature = "global-input"))]
mod stub {
    use tauri::AppHandle;

    fn unavailable() -> String {
        "global input capture not compiled in (rebuild with --features global-input)".into()
    }

    #[tauri::command]
    pub async fn input_capture_mode() -> String {
        "uncompiled".into()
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

    #[cfg(test)]
    mod tests {
        use super::*;

        #[test]
        fn without_the_feature_reports_uncompiled() {
            assert_eq!(tauri::async_runtime::block_on(input_capture_mode()), "uncompiled");
        }
    }
}

#[cfg(feature = "global-input")]
mod grab_impl {
    use std::sync::atomic::{AtomicBool, AtomicU64, AtomicU8, Ordering};
    use std::sync::mpsc::RecvTimeoutError;
    use std::thread;
    use std::time::{Duration, Instant};

    use rdev::{grab, Button, Event, EventType, Key};
    use tauri::{AppHandle, Emitter};

    use crate::input_event::{InputEvent, InputFrame};

    static GRAB_ACTIVE: AtomicBool = AtomicBool::new(false);
    static GRAB_RUNNING: AtomicBool = AtomicBool::new(false);
    // Bumped on every start/stop. The grab callback notices the change and
    // drops the pointer/frame state it accumulated in the previous session.
    // Modifier state is not cleared here: it mirrors the physical keys, and a
    // release that arrives while capture is off must still be observed.
    static GRAB_GENERATION: AtomicU64 = AtomicU64::new(0);

    const BACKEND_NONE: u8 = 0;
    const BACKEND_RDEV: u8 = 1;
    const BACKEND_X11: u8 = 2;
    static BACKEND: AtomicU8 = AtomicU8::new(BACKEND_NONE);

    const MOVE_BATCH_MS: u64 = 20;
    // One MousePacket carries at most 20 frames (shared/toothpacket.options);
    // older frames are dropped so a 8 kHz mouse cannot overflow the packet.
    const MAX_PENDING_FRAMES: usize = 20;
    const GRAB_START_TIMEOUT_MS: u64 = 200;
    // Ctrl+F12 stops the capture. It is consumed while capture is on; while
    // capture is off the combo reaches the focused application like any other
    // key (the backend state is what the UI polls, so "off" is never a stale
    // assumption — see `input_grab_active`).
    const STOP_HOTKEY_KEY: &str = "F12";

    #[tauri::command]
    pub async fn input_capture_mode() -> String {
        capture_mode().into()
    }

    /// "x11" (Linux X11 full grab) | "windows" (Win32 low-level hooks) |
    /// "wayland" (Linux, grab unavailable) | "none". The stub module above
    /// reports "uncompiled" when this module is not built.
    fn capture_mode() -> &'static str {
        #[cfg(target_os = "windows")]
        {
            "windows"
        }
        #[cfg(target_os = "linux")]
        {
            let wayland = std::env::var_os("WAYLAND_DISPLAY").is_some();
            let x11 = std::env::var_os("DISPLAY").is_some();
            if !wayland && x11 {
                "x11"
            } else if wayland {
                "wayland"
            } else {
                "none"
            }
        }
        #[cfg(not(any(target_os = "windows", target_os = "linux")))]
        {
            "none"
        }
    }

    #[tauri::command]
    pub async fn input_start_grab(app: AppHandle) -> Result<String, String> {
        if GRAB_ACTIVE.load(Ordering::SeqCst) {
            // Same capture session: force the callback to drop stale
            // pointer/frame state on its next event.
            GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
            return Ok("restarted".into());
        }

        #[cfg(target_os = "linux")]
        let x11_session = x11_capture::available();

        #[cfg(not(target_os = "linux"))]
        let x11_session = false;

        if GRAB_RUNNING.load(Ordering::SeqCst) && BACKEND.load(Ordering::SeqCst) == BACKEND_RDEV {
            // The rdev loop keeps running (and stays transparent) after a
            // stop; reactivating it does not need a new grab.
            GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
            GRAB_ACTIVE.store(true, Ordering::SeqCst);
            return Ok("restarted".into());
        }

        if x11_session {
            #[cfg(target_os = "linux")]
            {
                x11_capture::start(app)?;
                BACKEND.store(BACKEND_X11, Ordering::SeqCst);
                return Ok("started".into());
            }
        }

        start_rdev(app)
    }

    #[tauri::command]
    pub async fn input_stop_grab() -> Result<(), String> {
        GRAB_ACTIVE.store(false, Ordering::SeqCst);
        GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
        if BACKEND.load(Ordering::SeqCst) == BACKEND_X11 {
            #[cfg(target_os = "linux")]
            x11_capture::request_stop();
        }
        Ok(())
    }

    #[tauri::command]
    pub async fn input_grab_active() -> bool {
        GRAB_ACTIVE.load(Ordering::SeqCst)
    }

    // ---------------------------------------------------------------------
    // Shared event handling
    // ---------------------------------------------------------------------

    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    enum Modifier {
        Shift,
        Control,
        Alt,
        Meta,
    }

    impl Modifier {
        fn name(self) -> &'static str {
            match self {
                Modifier::Shift => "Shift",
                Modifier::Control => "Control",
                Modifier::Alt => "Alt",
                Modifier::Meta => "Meta",
            }
        }
    }

    /// One OS event, already normalised away from the backend's key type.
    enum Captured {
        Key {
            name: String,
            pressed: bool,
        },
        Modifier {
            modifier: Modifier,
            pressed: bool,
        },
        Move {
            x: f64,
            y: f64,
        },
        Button {
            button: u8,
            pressed: bool,
        },
        Wheel {
            delta_y: i64,
        },
    }

    struct CaptureState {
        // Only the rdev loop uses the generation: the X11 loop owns its
        // display for exactly one capture session.
        generation: u64,
        last_pos: Option<(f64, f64)>,
        pending: Vec<InputFrame>,
        last_flush: Instant,
        modifiers: Vec<Modifier>,
    }

    impl CaptureState {
        fn new() -> Self {
            Self {
                generation: 0,
                last_pos: None,
                pending: Vec::new(),
                last_flush: Instant::now(),
                modifiers: Vec::new(),
            }
        }

        fn modifier_names(&self) -> Vec<String> {
            self.modifiers.iter().map(|m| m.name().to_string()).collect()
        }

        /// Apply one event. Returns true when the stop hotkey fired; the caller
        /// owns the backend teardown (ungrab and/or flag reset).
        fn handle(&mut self, event: Captured, app: &AppHandle, active: bool) -> bool {
            match event {
                Captured::Modifier { modifier, pressed } => {
                    // Tracked even while capture is off: a release must not be
                    // missed, or the next session starts with a phantom Ctrl.
                    if pressed {
                        if !self.modifiers.contains(&modifier) {
                            self.modifiers.push(modifier);
                        }
                    } else {
                        self.modifiers.retain(|m| *m != modifier);
                    }
                    false
                }
                Captured::Key { name, pressed } => {
                    if !pressed || !active {
                        return false;
                    }
                    if name == STOP_HOTKEY_KEY
                        && self.modifiers.contains(&Modifier::Control)
                    {
                        return true;
                    }
                    emit_input(
                        app,
                        "key_down",
                        Some(name),
                        self.modifier_names(),
                        None,
                        None,
                        None,
                    );
                    false
                }
                Captured::Move { x, y } => {
                    if !active {
                        // Deltas accumulated while capture is off would drag
                        // the pointer on the first active move.
                        self.last_pos = None;
                        return false;
                    }
                    let (dx, dy) = match self.last_pos {
                        Some((lx, ly)) => (x - lx, y - ly),
                        None => (0.0, 0.0),
                    };
                    self.last_pos = Some((x, y));

                    if dx != 0.0 || dy != 0.0 {
                        self.pending.push(InputFrame {
                            x: dx as i32,
                            y: dy as i32,
                        });
                    }

                    if self.last_flush.elapsed() >= Duration::from_millis(MOVE_BATCH_MS) {
                        flush_frames(app, &mut self.pending);
                        self.last_flush = Instant::now();
                    }
                    false
                }
                Captured::Button { button, pressed } => {
                    if !active {
                        return false;
                    }
                    flush_frames(app, &mut self.pending);
                    let kind = if pressed { "mouse_down" } else { "mouse_up" };
                    emit_input(
                        app,
                        kind,
                        None,
                        self.modifier_names(),
                        Some(button),
                        None,
                        None,
                    );
                    false
                }
                Captured::Wheel { delta_y } => {
                    if !active {
                        return false;
                    }
                    flush_frames(app, &mut self.pending);
                    emit_input(
                        app,
                        "wheel",
                        None,
                        self.modifier_names(),
                        None,
                        None,
                        Some(delta_y),
                    );
                    false
                }
            }
        }
    }

    fn emit_input(
        app: &AppHandle,
        kind: &str,
        key: Option<String>,
        modifiers: Vec<String>,
        button: Option<u8>,
        frames: Option<Vec<InputFrame>>,
        delta_y: Option<i64>,
    ) {
        let _ = app.emit(
            "input-event",
            InputEvent {
                kind: kind.into(),
                key,
                modifiers,
                button,
                frames,
                delta_y,
            },
        );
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
        emit_input(app, "mouse_frames", None, Vec::new(), None, Some(frames), None);
    }

    // ---------------------------------------------------------------------
    // rdev backend (Linux evdev / Windows low-level hooks)
    // ---------------------------------------------------------------------

    fn start_rdev(app: AppHandle) -> Result<String, String> {
        let (result_tx, result_rx) = std::sync::mpsc::channel();
        GRAB_RUNNING.store(true, Ordering::SeqCst);
        GRAB_ACTIVE.store(true, Ordering::SeqCst);
        GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
        BACKEND.store(BACKEND_RDEV, Ordering::SeqCst);

        thread::spawn(move || {
            // rdev's grab takes an Fn callback, so the mutable state lives
            // behind a RefCell (the grab loop is single-threaded).
            let state = std::cell::RefCell::new(CaptureState::new());
            {
                let mut st = state.borrow_mut();
                st.generation = GRAB_GENERATION.load(Ordering::SeqCst);
            }

            let result = grab(move |event: Event| -> Option<Event> {
                let active = GRAB_ACTIVE.load(Ordering::SeqCst);
                let stop = {
                    let st = &mut *state.borrow_mut();
                    let generation = GRAB_GENERATION.load(Ordering::SeqCst);
                    if st.generation != generation {
                        st.generation = generation;
                        st.pending.clear();
                        st.last_pos = None;
                    }
                    match rdev_captured(&event) {
                        Some(captured) => st.handle(captured, &app, active),
                        None => false,
                    }
                };

                if stop {
                    GRAB_ACTIVE.store(false, Ordering::SeqCst);
                    let st = &mut *state.borrow_mut();
                    flush_frames(&app, &mut st.pending);
                    GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
                    st.generation = GRAB_GENERATION.load(Ordering::SeqCst);
                    st.pending.clear();
                    st.last_pos = None;
                    let _ = app.emit("input-capture-stopped", ());
                    return None;
                }

                if active {
                    None // swallow everything while capturing
                } else {
                    Some(event) // capture off: everything passes through
                }
            });

            // grab() only returns when the loop stops. Reaching this point
            // before the startup probe times out means it failed to start
            // (no permission, Wayland, no X11, hook installation refused on
            // Windows); report that instead of claiming the capture is active.
            GRAB_ACTIVE.store(false, Ordering::SeqCst);
            GRAB_RUNNING.store(false, Ordering::SeqCst);
            BACKEND.store(BACKEND_NONE, Ordering::SeqCst);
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

    fn reset_grab_flags() {
        GRAB_ACTIVE.store(false, Ordering::SeqCst);
        GRAB_RUNNING.store(false, Ordering::SeqCst);
        BACKEND.store(BACKEND_NONE, Ordering::SeqCst);
        GRAB_GENERATION.fetch_add(1, Ordering::SeqCst);
    }

    fn rdev_captured(event: &Event) -> Option<Captured> {
        match &event.event_type {
            EventType::KeyPress(k) => rdev_key(*k, true),
            EventType::KeyRelease(k) => rdev_key(*k, false),
            EventType::MouseMove { x, y } => Some(Captured::Move { x: *x, y: *y }),
            EventType::ButtonPress(b) | EventType::ButtonRelease(b) => {
                let button = match b {
                    Button::Left => 1,
                    Button::Right => 2,
                    Button::Middle => 3,
                    _ => return None, // extra buttons: no protocol support
                };
                Some(Captured::Button {
                    button,
                    pressed: matches!(&event.event_type, EventType::ButtonPress(_)),
                })
            }
            EventType::Wheel { delta_y, .. } => Some(Captured::Wheel {
                delta_y: *delta_y as i64,
            }),
        }
    }

    fn rdev_key(key: Key, pressed: bool) -> Option<Captured> {
        let modifier = match key {
            Key::ShiftLeft | Key::ShiftRight => Some(Modifier::Shift),
            Key::ControlLeft | Key::ControlRight => Some(Modifier::Control),
            Key::Alt | Key::AltGr => Some(Modifier::Alt),
            Key::MetaLeft | Key::MetaRight => Some(Modifier::Meta),
            _ => None,
        };
        if let Some(modifier) = modifier {
            return Some(Captured::Modifier { modifier, pressed });
        }
        key_name(key).map(|name| Captured::Key { name, pressed })
    }

    // ---------------------------------------------------------------------
    // X11 backend (XGrabKeyboard / XGrabPointer)
    // ---------------------------------------------------------------------

    #[cfg(target_os = "linux")]
    mod x11_capture {
        use std::os::raw::{c_long, c_uint};
        use std::ptr;
        use std::sync::atomic::{AtomicBool, Ordering};
        use std::sync::mpsc::{self, RecvTimeoutError};
        use std::sync::Mutex;
        use std::thread;
        use std::time::Duration;

        use tauri::{AppHandle, Emitter};
        use x11_dl::keysym;
        use x11_dl::xlib;

        use super::*;

        static STOP: AtomicBool = AtomicBool::new(false);
        static SESSION: Mutex<Option<thread::JoinHandle<()>>> = Mutex::new(None);

        /// X11 grabs only cover X11 clients. Under a Wayland session DISPLAY
        /// usually exists (XWayland), but the compositor does not let an X
        /// client take the whole seat, so that case stays on the evdev path.
        pub fn available() -> bool {
            std::env::var_os("DISPLAY").is_some()
                && std::env::var_os("WAYLAND_DISPLAY").is_none()
        }

        pub fn request_stop() {
            STOP.store(true, Ordering::SeqCst);
        }

        pub fn start(app: AppHandle) -> Result<(), String> {
            // The previous session must have released its grabs before this
            // one asks for them, or X answers AlreadyGrabbed.
            let previous = SESSION
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner())
                .take();
            if let Some(handle) = previous {
                STOP.store(true, Ordering::SeqCst);
                let _ = handle.join();
            }
            STOP.store(false, Ordering::SeqCst);

            let (ready_tx, ready_rx) = mpsc::channel();
            let handle = thread::spawn(move || run(&app, ready_tx));
            *SESSION
                .lock()
                .unwrap_or_else(|poisoned| poisoned.into_inner()) = Some(handle);

            match ready_rx.recv_timeout(Duration::from_millis(GRAB_START_TIMEOUT_MS)) {
                Ok(Ok(())) => Ok(()),
                Ok(Err(error)) => {
                    // The thread failed before it owned the session; clear any
                    // flags a previous backend left so the next start does not
                    // branch on stale state.
                    reset_grab_flags();
                    Err(error)
                }
                Err(RecvTimeoutError::Timeout) => Ok(()),
                Err(RecvTimeoutError::Disconnected) => {
                    reset_grab_flags();
                    Err("X11 capture thread exited before it started".into())
                }
            }
        }

        fn grab_error(what: &str, status: i32) -> String {
            let reason = match status {
                xlib::AlreadyGrabbed => "another client already holds the grab",
                xlib::GrabInvalidTime => "invalid grab time",
                xlib::GrabNotViewable => "the root window is not viewable",
                xlib::GrabFrozen => "the keyboard/pointer is frozen by another client",
                _ => "unknown grab failure",
            };
            format!("X11 {what} grab failed: {reason} (status {status})")
        }

        fn run(app: &AppHandle, ready: mpsc::Sender<Result<(), String>>) {
            let xlib = match xlib::Xlib::open() {
                Ok(xlib) => xlib,
                Err(error) => {
                    let _ = ready.send(Err(format!("X11 library unavailable: {error}")));
                    return;
                }
            };

            unsafe {
                let display = (xlib.XOpenDisplay)(ptr::null());
                if display.is_null() {
                    let _ = ready.send(Err(
                        "cannot open the X display (is DISPLAY set and reachable?)".into(),
                    ));
                    return;
                }

                let root = (xlib.XDefaultRootWindow)(display);
                let pointer_mask =
                    (xlib::ButtonPressMask | xlib::ButtonReleaseMask | xlib::PointerMotionMask)
                        as c_uint;
                let event_mask = xlib::KeyPressMask
                    | xlib::KeyReleaseMask
                    | xlib::ButtonPressMask
                    | xlib::ButtonReleaseMask
                    | xlib::PointerMotionMask;
                (xlib.XSelectInput)(display, root, event_mask as c_long);

                let keyboard = (xlib.XGrabKeyboard)(
                    display,
                    root,
                    0,
                    xlib::GrabModeAsync,
                    xlib::GrabModeAsync,
                    xlib::CurrentTime,
                );
                if keyboard != xlib::GrabSuccess {
                    (xlib.XCloseDisplay)(display);
                    let _ = ready.send(Err(grab_error("keyboard", keyboard)));
                    return;
                }

                let pointer = (xlib.XGrabPointer)(
                    display,
                    root,
                    0,
                    pointer_mask,
                    xlib::GrabModeAsync,
                    xlib::GrabModeAsync,
                    0,
                    0,
                    xlib::CurrentTime,
                );
                if pointer != xlib::GrabSuccess {
                    (xlib.XUngrabKeyboard)(display, xlib::CurrentTime);
                    (xlib.XCloseDisplay)(display);
                    let _ = ready.send(Err(grab_error("pointer", pointer)));
                    return;
                }
                (xlib.XSync)(display, 0);

                GRAB_ACTIVE.store(true, Ordering::SeqCst);
                GRAB_RUNNING.store(true, Ordering::SeqCst);
                let _ = ready.send(Ok(()));

                let mut state = CaptureState::new();
                while GRAB_ACTIVE.load(Ordering::SeqCst) && !STOP.load(Ordering::SeqCst) {
                    let mut stop_requested = false;
                    while (xlib.XPending)(display) > 0 {
                        let mut event: xlib::XEvent = std::mem::zeroed();
                        (xlib.XNextEvent)(display, &mut event);
                        let captured = match event.get_type() {
                            xlib::KeyPress | xlib::KeyRelease => {
                                let mut key = event.key;
                                let keysym = (xlib.XLookupKeysym)(&mut key, 0);
                                keysym_captured(keysym, event.get_type() == xlib::KeyPress)
                            }
                            xlib::ButtonPress | xlib::ButtonRelease => button_captured(
                                event.button.button,
                                event.get_type() == xlib::ButtonPress,
                            ),
                            xlib::MotionNotify => {
                                let motion = event.motion;
                                Some(Captured::Move {
                                    x: motion.x_root as f64,
                                    y: motion.y_root as f64,
                                })
                            }
                            _ => None,
                        };

                        if let Some(captured) = captured {
                            if state.handle(captured, app, true) {
                                // Stop hotkey: release the grab so the local
                                // session gets its input back immediately.
                                flush_frames(app, &mut state.pending);
                                state.pending.clear();
                                state.last_pos = None;
                                GRAB_ACTIVE.store(false, Ordering::SeqCst);
                                let _ = app.emit("input-capture-stopped", ());
                                stop_requested = true;
                                break;
                            }
                        }
                    }
                    if stop_requested || !GRAB_ACTIVE.load(Ordering::SeqCst) {
                        break;
                    }

                    // Nothing queued: sleep on the display socket instead of
                    // spinning. 50 ms also bounds the stop latency.
                    let fd = (xlib.XConnectionNumber)(display);
                    let mut pollfd = libc::pollfd {
                        fd,
                        events: libc::POLLIN,
                        revents: 0,
                    };
                    libc::poll(&mut pollfd, 1, 50);
                }

                (xlib.XUngrabPointer)(display, xlib::CurrentTime);
                (xlib.XUngrabKeyboard)(display, xlib::CurrentTime);
                (xlib.XSync)(display, 0);
                (xlib.XCloseDisplay)(display);
            }

            GRAB_ACTIVE.store(false, Ordering::SeqCst);
            GRAB_RUNNING.store(false, Ordering::SeqCst);
            BACKEND.store(BACKEND_NONE, Ordering::SeqCst);
        }

        /// X keysyms use the unshifted mapping for index 0, so the frontend
        /// still applies Shift/CapsLock itself (same contract as the rdev
        /// backend's `key_name`).
        pub(super) fn keysym_captured(
            keysym: std::os::raw::c_ulong,
            pressed: bool,
        ) -> Option<Captured> {
            let keysym = keysym as u32;
            let modifier = match keysym {
                keysym::XK_Shift_L | keysym::XK_Shift_R => Some(Modifier::Shift),
                keysym::XK_Control_L | keysym::XK_Control_R => Some(Modifier::Control),
                keysym::XK_Alt_L
                | keysym::XK_Alt_R
                | keysym::XK_ISO_Level3_Shift => Some(Modifier::Alt),
                keysym::XK_Meta_L
                | keysym::XK_Meta_R
                | keysym::XK_Super_L
                | keysym::XK_Super_R => Some(Modifier::Meta),
                _ => None,
            };
            if let Some(modifier) = modifier {
                return Some(Captured::Modifier { modifier, pressed });
            }

            if (0x21..=0x7e).contains(&keysym) {
                let ch = char::from_u32(keysym)?;
                return Some(Captured::Key {
                    name: ch.to_string(),
                    pressed,
                });
            }

            let name = match keysym {
                keysym::XK_space => " ",
                keysym::XK_Return => "Enter",
                keysym::XK_BackSpace => "Backspace",
                keysym::XK_Tab => "Tab",
                keysym::XK_Escape => "Escape",
                keysym::XK_Up => "ArrowUp",
                keysym::XK_Down => "ArrowDown",
                keysym::XK_Left => "ArrowLeft",
                keysym::XK_Right => "ArrowRight",
                keysym::XK_Delete => "Delete",
                keysym::XK_Insert => "Insert",
                keysym::XK_Home => "Home",
                keysym::XK_End => "End",
                keysym::XK_Page_Up => "PageUp",
                keysym::XK_Page_Down => "PageDown",
                keysym::XK_Caps_Lock => "CapsLock",
                keysym::XK_F1 => "F1",
                keysym::XK_F2 => "F2",
                keysym::XK_F3 => "F3",
                keysym::XK_F4 => "F4",
                keysym::XK_F5 => "F5",
                keysym::XK_F6 => "F6",
                keysym::XK_F7 => "F7",
                keysym::XK_F8 => "F8",
                keysym::XK_F9 => "F9",
                keysym::XK_F10 => "F10",
                keysym::XK_F11 => "F11",
                keysym::XK_F12 => "F12",
                _ => return None,
            };
            Some(Captured::Key {
                name: name.to_string(),
                pressed,
            })
        }

        /// Map an X button number onto the protocol's button id.
        ///
        /// X numbers the buttons 1 = left, 2 = middle, 3 = right; the wire
        /// contract (src/input_event.rs `InputEvent.button`) is 1 = left,
        /// 2 = right, 3 = middle, which is also what the rdev path produces.
        /// Passing the X number through swapped middle and right.
        fn protocol_button(x_button: u32) -> Option<u8> {
            match x_button {
                1 => Some(1),
                2 => Some(3),
                3 => Some(2),
                _ => None,
            }
        }

        pub(super) fn button_captured(button: u32, pressed: bool) -> Option<Captured> {
            if let Some(protocol) = protocol_button(button) {
                return Some(Captured::Button {
                    button: protocol,
                    pressed,
                });
            }
            // X reports wheel clicks as buttons 4 (up) and 5 (down); the
            // release half carries no information.
            match button {
                4 if pressed => Some(Captured::Wheel { delta_y: 1 }),
                5 if pressed => Some(Captured::Wheel { delta_y: -1 }),
                _ => None,
            }
        }
    }

    #[cfg(test)]
    mod rdev_tests {
        use super::*;
        use std::time::SystemTime;

        fn protocol_button(button: Button) -> u8 {
            let event = Event {
                time: SystemTime::UNIX_EPOCH,
                name: None,
                event_type: EventType::ButtonPress(button),
            };
            match rdev_captured(&event) {
                Some(Captured::Button { button, pressed }) => {
                    assert!(pressed);
                    button
                }
                _ => panic!("button press must decode"),
            }
        }

        #[test]
        fn rdev_buttons_map_to_protocol_ids() {
            // Same contract the X11 backend has to produce: 1 = left,
            // 2 = right, 3 = middle (src/input_event.rs).
            assert_eq!(protocol_button(Button::Left), 1);
            assert_eq!(protocol_button(Button::Right), 2);
            assert_eq!(protocol_button(Button::Middle), 3);
        }

        #[test]
        fn rdev_forwards_caps_lock() {
            assert_eq!(key_name(Key::CapsLock), Some("CapsLock".into()));
        }

        #[cfg(target_os = "windows")]
        #[test]
        fn windows_reports_the_low_level_hook_capture_mode() {
            assert_eq!(capture_mode(), "windows");
        }
    }

    #[cfg(all(test, target_os = "linux"))]
    mod x11_tests {
        use super::*;

        fn name_of(keysym: u32) -> Option<String> {
            match x11_capture::keysym_captured(keysym as _, true)? {
                Captured::Key { name, pressed } => {
                    assert!(pressed);
                    Some(name)
                }
                _ => None,
            }
        }

        #[test]
        fn maps_printable_keysyms_to_unshifted_characters() {
            assert_eq!(name_of(0x61), Some("a".into())); // XK_a
            assert_eq!(name_of(0x2d), Some("-".into())); // XK_minus
            assert_eq!(name_of(0x20), Some(" ".into())); // XK_space
        }

        #[test]
        fn maps_named_keys_and_ignores_unknown_keysyms() {
            assert_eq!(name_of(x11_dl::keysym::XK_Return), Some("Enter".into()));
            assert_eq!(name_of(x11_dl::keysym::XK_BackSpace), Some("Backspace".into()));
            assert_eq!(name_of(x11_dl::keysym::XK_Page_Up), Some("PageUp".into()));
            assert_eq!(name_of(x11_dl::keysym::XK_Caps_Lock), Some("CapsLock".into()));
            assert_eq!(name_of(x11_dl::keysym::XK_F12), Some("F12".into()));
            assert_eq!(name_of(0xff00_0000), None);
        }

        #[test]
        fn modifiers_are_tracked_separately_from_keys() {
            match x11_capture::keysym_captured(x11_dl::keysym::XK_Control_L as _, true) {
                Some(Captured::Modifier { modifier, pressed }) => {
                    assert_eq!(modifier, Modifier::Control);
                    assert!(pressed);
                }
                _ => panic!("Control_L must decode as a modifier"),
            }
            match x11_capture::keysym_captured(x11_dl::keysym::XK_Super_L as _, false) {
                Some(Captured::Modifier { modifier, pressed }) => {
                    assert_eq!(modifier, Modifier::Meta);
                    assert!(!pressed);
                }
                _ => panic!("Super_L must decode as a modifier"),
            }
        }

        #[test]
        fn wheel_clicks_become_single_steps() {
            match x11_capture::button_captured(4, true) {
                Some(Captured::Wheel { delta_y }) => assert_eq!(delta_y, 1),
                _ => panic!("button 4 must scroll up"),
            }
            match x11_capture::button_captured(5, true) {
                Some(Captured::Wheel { delta_y }) => assert_eq!(delta_y, -1),
                _ => panic!("button 5 must scroll down"),
            }
            assert!(x11_capture::button_captured(4, false).is_none());
        }

        #[test]
        fn buttons_map_to_protocol_ids() {
            // Protocol ids: 1 = left, 2 = right, 3 = middle. X says 2 =
            // middle and 3 = right, so middle and right must swap.
            let id = |x_button: u32| match x11_capture::button_captured(x_button, true) {
                Some(Captured::Button { button, pressed }) => {
                    assert!(pressed);
                    button
                }
                _ => panic!("X button {x_button} must decode"),
            };
            assert_eq!(id(1), 1);
            assert_eq!(id(2), 3);
            assert_eq!(id(3), 2);
        }
    }

    // ---------------------------------------------------------------------
    // Protocol key names, shared with HIDMap on the frontend
    // ---------------------------------------------------------------------

    // Translate rdev keys to the JS `e.key`-style names used by HIDMap and the
    // DOM capture path; printable keys become their unshifted character so the
    // frontend can route them through the text stream. The X11 backend maps
    // keysyms onto the same names (`keysym_captured`).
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
            Key::CapsLock => "CapsLock".into(),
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
