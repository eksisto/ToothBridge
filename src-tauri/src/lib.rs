mod ble;
mod input;
mod input_event;
mod logging;
mod secrets;

// One entry point for every line the frontend wants in the host log. The line
// is formatted by web/src/lib/diagnostics.ts (host timestamp, `[web s<n> t<m>]`
// prefix, whitelisted fields); Rust only guards the one-record-per-line rule
// and appends it to `.debug/latest.log` next to the `[ble ...]` lines.
#[tauri::command]
fn diag_log(line: String) {
    logging::emit_web_line(&line);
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
            logging::init();
            logging::info(
                "app",
                &format!("ToothBrush {} started", env!("CARGO_PKG_VERSION")),
            );
            // A killed process leaves the BLE link open at the BlueZ level and
            // the board stops advertising. Sweep those links once per start,
            // in the background so the window is not blocked.
            tauri::async_runtime::spawn(async {
                ble::cleanup_stale_sessions().await;
            });
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![
            diag_log,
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
