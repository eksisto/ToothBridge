// One log line shape for the WebView, the Rust shell and (later) the UART
// capture:
//
//   2026-12-11T10:15:02.134Z [ble s3] [info] connect device=<id>
//
// The timestamp is the host clock, so lines from a board that rebooted (and
// whose RTOS clock restarted at zero) still sort next to the client's. In a
// debug build every line is also appended to `<repo>/.debug/latest.log`,
// rotated to `.debug/prev.log` at 5 MiB, so an assistant can read the whole
// session without scraping the terminal. Set `TOOTHBRUSH_LOG_FILE=1` to enable
// the file in a release build, `TOOTHBRUSH_DEBUG_DIR` to place it elsewhere,
// `TOOTHBRUSH_LOG_NOTIFY=1` to add the per-notification lines (see
// `notify_logging_enabled`).
//
// Lines must stay single-line: control characters are escaped before the line
// reaches stdout or the file, so a value from the page cannot forge a record.
//
// The file is written unbuffered on purpose: `tail -f .debug/latest.log` has to
// show a line as it happens, and a buffer would hold it back until it filled.

use std::fs::{self, File, OpenOptions};
use std::io::Write;
use std::path::PathBuf;
use std::sync::{Mutex, OnceLock};
use std::time::{SystemTime, UNIX_EPOCH};

const MAX_FILE_BYTES: u64 = 5 * 1024 * 1024;
const MAX_LINE_CHARS: usize = 4096;

struct Sink {
    file: File,
    path: PathBuf,
    bytes: u64,
}

static SINK: OnceLock<Mutex<Option<Sink>>> = OnceLock::new();

/// Create the log file before the first event, so even an empty session leaves
/// the path where a reader expects it.
pub fn init() {
    let _ = sink();
}

pub fn info(scope: &str, message: &str) {
    emit(scope, "info", message);
}

pub fn warn(scope: &str, message: &str) {
    emit(scope, "warn", message);
}

pub fn emit(scope: &str, level: &str, message: &str) {
    write_line(&format!("{} [{}] [{}] {}", timestamp(), scope, level, message));
}

/// A line already formatted by `web/src/lib/diagnostics.ts`, timestamp
/// included. The host clock is applied here instead of copied from the line:
/// the page may write any text it likes, so it must not be able to choose where
/// its line sorts in time. A line that does not look like one of ours is marked
/// `[web]` so a reader can tell it did not come from a known call site.
pub fn emit_web_line(line: &str) {
    write_line(&format_web_line(line));
}

fn format_web_line(line: &str) -> String {
    match strip_timestamp_prefix(line) {
        Some(body) => format!("{} {}", timestamp(), body),
        None => format!("{} [web] {}", timestamp(), line),
    }
}

/// `2026-12-11T10:15:02.134Z [web ...]` -> `[web ...]`
fn strip_timestamp_prefix(line: &str) -> Option<&str> {
    if !has_timestamp_prefix(line) {
        return None;
    }
    line.get(24..)?.strip_prefix(' ')
}

fn write_line(line: &str) {
    let line = clamp(&escape(line));
    println!("{line}");
    append(&line);
}

/// ISO-8601 UTC with millisecond precision, e.g. `2026-12-11T10:15:02.134Z`.
pub fn timestamp() -> String {
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default();
    let secs = now.as_secs() as i64;
    let (year, month, day) = civil_from_days(secs.div_euclid(86_400));
    let second_of_day = secs.rem_euclid(86_400);
    format!(
        "{year:04}-{month:02}-{day:02}T{:02}:{:02}:{:02}.{:03}Z",
        second_of_day / 3600,
        (second_of_day % 3600) / 60,
        second_of_day % 60,
        now.subsec_millis(),
    )
}

/// Days since 1970-01-01 -> (year, month, day). Howard Hinnant's civil
/// algorithm; avoids a chrono dependency for one format string.
fn civil_from_days(days: i64) -> (i64, u32, u32) {
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let day_of_era = z - era * 146_097; // [0, 146096]
    let year_of_era =
        (day_of_era - day_of_era / 1460 + day_of_era / 36_524 - day_of_era / 146_096) / 365;
    let year = year_of_era + era * 400;
    let day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    let month_prime = (5 * day_of_year + 2) / 153;
    let day = (day_of_year - (153 * month_prime + 2) / 5 + 1) as u32;
    let month = if month_prime < 10 {
        (month_prime + 3) as u32
    } else {
        (month_prime - 9) as u32
    };
    let year = if month <= 2 { year + 1 } else { year };
    (year, month, day)
}

/// Escape control characters so one event stays one line. Idempotent: the
/// backslash it inserts is not itself escaped.
pub fn escape(message: &str) -> String {
    let mut out = String::with_capacity(message.len());
    for ch in message.chars() {
        match ch {
            '\x1b' => out.push_str("\\x1b"),
            '\r' => out.push_str("\\r"),
            '\0' => out.push_str("\\0"),
            '\n' => out.push_str("\\n"),
            // The four above are the common ones. Anything else in the C0 and
            // C1 ranges still moves the cursor, erases a character or rings the
            // bell, so it is escaped too: text from the page must not be able
            // to touch the terminal.
            ch if ch.is_control() => out.push_str(&format!("\\u{{{:x}}}", u32::from(ch))),
            other => out.push(other),
        }
    }
    out
}

fn clamp(line: &str) -> String {
    if line.chars().count() <= MAX_LINE_CHARS {
        return line.to_string();
    }
    let mut out: String = line.chars().take(MAX_LINE_CHARS).collect();
    out.push_str("...[truncated]");
    out
}

fn has_timestamp_prefix(line: &str) -> bool {
    let bytes = line.as_bytes();
    bytes.len() >= 24
        && bytes[..4].iter().all(u8::is_ascii_digit)
        && bytes[4] == b'-'
        && bytes[7] == b'-'
        && bytes[10] == b'T'
        && bytes[13] == b':'
        && bytes[16] == b':'
        && bytes[19] == b'.'
        && bytes[23] == b'Z'
}

/// Per-notification lines. A file transfer delivers dozens of notifications
/// per second, which is noise in every other session and the only log volume
/// that grows with protocol traffic, so it stays off unless asked for:
/// `TOOTHBRUSH_LOG_NOTIFY=1` before starting the app.
pub fn notify_logging_enabled() -> bool {
    static ENABLED: OnceLock<bool> = OnceLock::new();
    *ENABLED.get_or_init(|| matches!(std::env::var("TOOTHBRUSH_LOG_NOTIFY").as_deref(), Ok("1")))
}

fn sink() -> &'static Mutex<Option<Sink>> {
    SINK.get_or_init(|| Mutex::new(open_sink()))
}

fn open_sink() -> Option<Sink> {
    let dir = debug_dir()?;
    fs::create_dir_all(&dir).ok()?;
    let path = dir.join("latest.log");
    let file = OpenOptions::new().create(true).append(true).open(&path).ok()?;
    let bytes = file.metadata().map(|meta| meta.len()).unwrap_or(0);
    Some(Sink { file, path, bytes })
}

fn append(line: &str) {
    let mut guard = match sink().lock() {
        Ok(guard) => guard,
        Err(poisoned) => poisoned.into_inner(),
    };
    let Some(sink) = guard.as_mut() else {
        return;
    };
    let added = line.len() as u64 + 1;
    if sink.bytes > 0 && sink.bytes + added > MAX_FILE_BYTES {
        rotate(sink);
    }
    if writeln!(sink.file, "{line}").is_ok() {
        sink.bytes += added;
    }
}

fn rotate(sink: &mut Sink) {
    let _ = sink.file.flush();
    let previous = sink.path.with_file_name("prev.log");
    let _ = fs::remove_file(&previous);
    if fs::rename(&sink.path, &previous).is_err() {
        return;
    }
    match OpenOptions::new().create(true).append(true).open(&sink.path) {
        Ok(file) => {
            sink.file = file;
            sink.bytes = 0;
        }
        // Keep the old handle instead of dropping every later line; the file
        // still exists under `prev.log`.
        Err(_) => sink.bytes = 0,
    }
}

/// File logging is a development aid, not a background writer for installed
/// apps: debug builds write by default, release builds only on request.
fn file_logging_enabled() -> bool {
    if cfg!(test) {
        return false;
    }
    cfg!(debug_assertions)
        || matches!(std::env::var("TOOTHBRUSH_LOG_FILE").as_deref(), Ok("1"))
}

fn debug_dir() -> Option<PathBuf> {
    if !file_logging_enabled() {
        return None;
    }
    if let Some(dir) = std::env::var_os("TOOTHBRUSH_DEBUG_DIR") {
        return Some(PathBuf::from(dir));
    }
    Some(project_root().join(".debug"))
}

/// The Tauri dev binary runs with `src-tauri` as its working directory; a test
/// or a manual run may start elsewhere. Walk up until the repo root is found.
fn project_root() -> PathBuf {
    let Ok(start) = std::env::current_dir() else {
        return PathBuf::from(".");
    };
    let mut dir = start.clone();
    for _ in 0..4 {
        if dir.join("src-tauri").is_dir() && dir.join("web").is_dir() {
            return dir;
        }
        if !dir.pop() {
            break;
        }
    }
    start
}

#[cfg(test)]
mod tests {
    use super::{civil_from_days, escape, format_web_line, has_timestamp_prefix, strip_timestamp_prefix, timestamp};

    #[test]
    fn timestamp_is_iso_utc_with_millis() {
        let value = timestamp();
        assert_eq!(value.len(), 24, "{value}");
        assert!(value.ends_with('Z'));
        assert_eq!(&value[4..5], "-");
        assert_eq!(&value[10..11], "T");
        assert_eq!(&value[19..20], ".");
        assert!(has_timestamp_prefix(&value));
    }

    #[test]
    fn civil_date_matches_known_days() {
        assert_eq!(civil_from_days(0), (1970, 1, 1));
        assert_eq!(civil_from_days(11_017), (2000, 3, 1));
        assert_eq!(civil_from_days(-1), (1969, 12, 31));
    }

    #[test]
    fn escapes_terminal_control_characters() {
        assert_eq!(escape("a\x1b[2Jb"), "a\\x1b[2Jb");
        assert_eq!(escape("x\r\ny\0"), "x\\r\\ny\\0");
        // Not one of the four named escapes, still not printable.
        assert_eq!(escape("be\x08ll\x07"), "be\\u{8}ll\\u{7}");
        assert_eq!(escape("del\x7f csi\u{9b}"), "del\\u{7f} csi\\u{9b}");
    }

    #[test]
    fn a_line_without_a_timestamp_is_not_mistaken_for_one() {
        assert!(!has_timestamp_prefix("[web] [error] something"));
        assert!(!has_timestamp_prefix("2026-12-11 10:15:02 [web]"));
    }

    #[test]
    fn a_page_timestamp_is_replaced_with_the_host_clock() {
        let page = "1999-01-01T00:00:00.000Z [web s3 t2] [warn] transport: LINK_LOST";

        assert_eq!(strip_timestamp_prefix(page), Some("[web s3 t2] [warn] transport: LINK_LOST"));
        assert_eq!(strip_timestamp_prefix("[web] no timestamp"), None);

        let line = format_web_line(page);
        assert!(has_timestamp_prefix(&line), "{line}");
        assert!(!line.contains("1999"), "{line}");
        assert!(line.ends_with("[web s3 t2] [warn] transport: LINK_LOST"), "{line}");
        // A bare string from the page keeps its provenance marker.
        assert!(format_web_line("hello").ends_with(" [web] hello"));
    }
}
