mod ble;
mod input;
mod secrets;

// Forward WebView console output to the process stdout so desktop issues are
// diagnosable from a terminal
#[tauri::command]
fn debug_log(message: String) {
    println!("[web] {message}");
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
        .invoke_handler(tauri::generate_handler![
            debug_log,
            open_external,
            ble::ble_scan,
            ble::ble_connect,
            ble::ble_subscribe,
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
