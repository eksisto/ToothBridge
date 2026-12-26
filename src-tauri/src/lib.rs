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
// here; anything that is not a well-formed http(s) URL is rejected so page
// content cannot ask the OS to launch arbitrary schemes.
fn validate_external_url(raw: &str) -> Result<url::Url, String> {
    if raw.chars().any(|c| c.is_control() || c.is_whitespace()) {
        return Err("link contains whitespace or control characters".into());
    }
    let parsed = url::Url::parse(raw).map_err(|_| "link is not a valid URL".to_string())?;
    if parsed.scheme() != "https" && parsed.scheme() != "http" {
        return Err("only http(s) links can be opened".into());
    }
    if parsed.host_str().is_none() {
        return Err("link has no host".into());
    }
    Ok(parsed)
}

#[tauri::command]
fn open_external(url: String) -> Result<(), String> {
    let parsed = validate_external_url(&url)?;
    open::that_detached(parsed.as_str()).map_err(|e| format!("failed to open browser: {e}"))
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

#[cfg(test)]
mod tests {
    use super::validate_external_url;

    #[test]
    fn accepts_http_and_https_links_with_a_host() {
        assert_eq!(
            validate_external_url("https://example.com/docs?x=1")
                .unwrap()
                .as_str(),
            "https://example.com/docs?x=1"
        );
        assert!(validate_external_url("http://example.com/").is_ok());
    }

    #[test]
    fn rejects_other_schemes_and_missing_hosts() {
        for raw in [
            "javascript:alert(1)",
            "file:///etc/passwd",
            "https://",
            "http://",
        ] {
            assert!(validate_external_url(raw).is_err(), "accepted {raw}");
        }
    }

    #[test]
    fn rejects_whitespace_and_control_characters() {
        for raw in [
            "https://example.com/a b",
            "https://example.com/\nnext",
            " https://example.com/",
            "https://example.com/\u{1b}[2J",
        ] {
            assert!(validate_external_url(raw).is_err(), "accepted {raw:?}");
        }
    }
}
