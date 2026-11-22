mod ble;
mod input;
mod secrets;

// Forward WebView console output to the process stdout so desktop issues are
// diagnosable from a terminal
#[tauri::command]
fn debug_log(message: String) {
    println!("[web] {message}");
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .invoke_handler(tauri::generate_handler![
            debug_log,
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
