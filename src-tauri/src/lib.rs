mod ble;
mod input;
mod input_event;
mod secrets;

// Forward WebView console output to the process stdout so desktop issues are
// diagnosable from a terminal. Control characters are escaped: a compromised
// or buggy page must not be able to inject terminal escape sequences or
// fabricate log lines.
#[tauri::command]
fn debug_log(message: String) {
    println!("[web] {}", escape_log(&message));
}

fn escape_log(message: &str) -> String {
    let mut out = String::with_capacity(message.len());
    for ch in message.chars() {
        match ch {
            '\x1b' => out.push_str("\\x1b"),
            '\r' => out.push_str("\\r"),
            '\0' => out.push_str("\\0"),
            '\n' => out.push_str("\\n"),
            other => out.push(other),
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::escape_log;

    #[test]
    fn escapes_terminal_control_characters() {
        assert_eq!(escape_log("a\x1b[2Jb"), "a\\x1b[2Jb");
        assert_eq!(escape_log("x\r\ny\0"), "x\\r\\ny\\0");
    }
}

// Open an http(s) link in the system browser. Tauri's WebView cannot hand a
// target="_blank" link to the OS by itself (the click is swallowed), and a
// plain navigation would replace the app. The frontend routes external anchors
// here; anything that is not http(s) is rejected so page content cannot ask the
// OS to launch arbitrary schemes.
#[tauri::command]
fn open_external(url: String) -> Result<(), String> {
    let lower = url.to_ascii_lowercase();
    if !(lower.starts_with("https://") || lower.starts_with("http://")) {
        return Err("only http(s) links can be opened".into());
    }
    open::that_detached(&url).map_err(|e| format!("failed to open browser: {e}"))
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .setup(|_app| {
            // A killed process leaves the BLE link open at the BlueZ level and
            // the board stops advertising. Sweep those links once per start,
            // in the background so the window is not blocked.
            tauri::async_runtime::spawn(async {
                ble::cleanup_stale_sessions().await;
            });
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![
            debug_log,
            open_external,
            ble::ble_scan,
            ble::ble_connect,
            ble::ble_subscribe,
            ble::ble_unsubscribe,
            ble::ble_read,
            ble::ble_write,
            ble::ble_disconnect,
            input::input_capture_mode,
            input::input_start_grab,
            input::input_stop_grab,
            input::input_grab_active,
            secrets::secret_available,
            secrets::secret_set,
            secrets::secret_get,
            secrets::secret_delete,
        ])
        .run(tauri::generate_context!())
        .expect("error while running ToothBrush");
}
