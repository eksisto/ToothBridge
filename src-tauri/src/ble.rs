// BLE backend: thin byte-moving layer over btleplug. All protocol logic
// (packets, ECDH, VERIFY/PONG) stays in the TypeScript frontend; this module
// only scans, connects, forwards notifications as Tauri events and writes
// bytes without response.

use std::collections::{HashMap, HashSet};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::OnceLock;

use btleplug::api::{
    Central, Characteristic, Manager as _, Peripheral as _, ScanFilter, WriteType,
};
use btleplug::platform::{Adapter, Manager, Peripheral};
use futures::stream::StreamExt;
use serde::Serialize;
use tauri::async_runtime::JoinHandle;
use tauri::{AppHandle, Emitter};
use tokio::sync::Mutex;
use uuid::{uuid, Uuid};

use crate::logging;

// GATT identifiers shared with the frontend (docs/PROTOCOL.md)
const SERVICE_UUID: Uuid = uuid!("19b10000-e8f2-537e-4f6c-d104768a1214");
const MAC_CHARACTERISTIC_UUID: Uuid = uuid!("19b10002-e8f2-537e-4f6c-d104768a1214");

// ATT MTU we want the controller to negotiate. btleplug requests the
// platform's maximum automatically; this constant only documents the intent
// and is reported to the log for phase-2 throughput work.
const TARGET_MTU: u16 = 517;

#[derive(Debug, Serialize)]
pub struct DiscoveredDevice {
    pub id: String,
    pub name: Option<String>,
}

#[derive(Debug, Serialize)]
pub struct ConnectedDevice {
    pub id: String,
    pub name: Option<String>,
    #[serde(rename = "macAddress")]
    pub mac_address: String,
    pub mtu: Option<u16>,
    // Assigned here, once per connect. The frontend, every log line and every
    // event of this link use this one number, so a `s<n>` grep joins the
    // WebView, Rust and (via merge_logs.py) the board's UART output.
    #[serde(rename = "sessionId")]
    pub session_id: u64,
}

#[derive(Debug, Serialize, Clone)]
struct NotificationPayload {
    characteristic: String,
    data: Vec<u8>,
    #[serde(rename = "sessionId")]
    session_id: u64,
}

#[derive(Debug, Serialize, Clone)]
struct DisconnectedPayload {
    #[serde(rename = "sessionId")]
    session_id: u64,
}

struct BleState {
    #[allow(dead_code)] // kept for a future reconnect-without-rescan path
    adapter: Adapter,
    session: u64,
    peripheral: Option<Peripheral>,
    characteristics: HashMap<Uuid, Characteristic>,
    // Characteristics with an active StartNotify on this link. btleplug's
    // BlueZ session keeps notify handles keyed by characteristic: calling
    // start_notify again after a reconnect registers a second handler, so
    // every value is delivered twice and the receiver mistakes the duplicate
    // last fragment for an out-of-order one. Keep the set so subscribe() is
    // idempotent and teardown() can stop them explicitly.
    subscribed: HashSet<Uuid>,
    // Notification forwarder and link watcher for this session. They are
    // aborted before a new connect() and on disconnect(); without this every
    // reconnect left one more forwarder emitting the same notification.
    tasks: Vec<JoinHandle<()>>,
}

static STATE: OnceLock<Mutex<Option<BleState>>> = OnceLock::new();

// Monotonic id handed to the frontend at ble_connect(). Every attempt takes the
// next value, so ids never repeat within a process run; a failed attempt still
// consumes one and shows up as a gap in the log.
static SESSION_ID: AtomicU64 = AtomicU64::new(0);
// Bumped whenever the current session is torn down. A forwarder or watcher
// only reports events while the generation it was spawned for is still current.
static SESSION: AtomicU64 = AtomicU64::new(0);

fn state() -> &'static Mutex<Option<BleState>> {
    STATE.get_or_init(|| Mutex::new(None))
}

/// `[ble s3]` while a link owns an id, `[ble]` for process-level events.
fn log(session: Option<u64>, level: &str, message: &str) {
    let scope = match session {
        Some(id) => format!("ble s{id}"),
        None => "ble".to_string(),
    };
    logging::emit(&scope, level, message);
}

// Drop the current session: stop its tasks and disconnect the peripheral.
// Called before a new connect, whose contract is "start from a clean slate"
// rather than "close this one link": a stale session would keep the board's
// single connection slot and duplicate every notification.
async fn close_current_session() {
    SESSION.fetch_add(1, Ordering::SeqCst);
    let old = state().lock().await.take();
    if let Some(old) = old {
        teardown(old).await;
    }
}

// Close the link only when it is the one the caller names. A transport that was
// superseded while its request was in flight names the old id and must not tear
// down the newer link.
async fn close_session(expected: u64) {
    let (closed, current) = {
        let mut guard = state().lock().await;
        let current = guard.as_ref().map(|s| s.session);
        // Compare and take under one lock: a connect that slipped in between
        // would otherwise be closed by a request aimed at the old link.
        let closed = if requests_current_session(current, expected) {
            guard.take()
        } else {
            None
        };
        (closed, current)
    };
    let Some(old) = closed else {
        // Log outside the state lock: the sink writes to stdout and a file.
        log(
            None,
            "info",
            &format!(
                "ignoring disconnect for session {expected} (current {})",
                current
                    .map(|id| id.to_string())
                    .unwrap_or_else(|| "none".into())
            ),
        );
        return;
    };
    SESSION.fetch_add(1, Ordering::SeqCst);
    teardown(old).await;
}

/// Stop the tasks of a session already removed from the state and drop its
/// peripheral link, so the board can advertise again.
async fn teardown(mut old: BleState) {
    log(Some(old.session), "info", "session closed");
    for task in old.tasks.drain(..) {
        task.abort();
    }
    if let Some(peripheral) = old.peripheral.as_ref() {
        for uuid in old.subscribed.iter() {
            if let Some(ch) = old.characteristics.get(uuid) {
                let _ = peripheral.unsubscribe(ch).await;
            }
        }
        let _ = peripheral.disconnect().await;
    }
}

/// A disconnect may only close the link it names. `None` is a state without a
/// link, which no request matches.
fn requests_current_session(current: Option<u64>, expected: u64) -> bool {
    current == Some(expected)
}

/// Drop links that a previous process left behind.
///
/// BlueZ keeps a connection alive as long as the process that opened it is
/// alive; when the desktop app is killed (crash, SIGKILL, debugger stop) the
/// board still believes it has a central and stops advertising, so the next
/// start sees no device and `ble_connect` times out. Only peripherals that
/// advertise this app's service are touched: disconnecting a user's headset
/// over a stale-handle guess would be worse than the bug.
pub async fn cleanup_stale_sessions() {
    let Ok(adapter) = adapter().await else { return };
    let Ok(peripherals) = adapter.peripherals().await else { return };

    // "Still cannot connect" reports are only actionable if the sweep says
    // whether it saw the device at all. BlueZ keeps ServiceUUIDs for known
    // devices, but a wiped cache or a rotated address is a miss by design.
    let mut known = 0usize;
    let mut ours = 0usize;
    let mut closed = 0usize;
    for p in peripherals {
        known += 1;
        let is_ours = match p.properties().await {
            Ok(Some(props)) => props.services.contains(&SERVICE_UUID),
            _ => false,
        };
        if !is_ours {
            continue;
        }
        ours += 1;
        match p.is_connected().await {
            Ok(true) => {
                let id = peripheral_id_string(&p);
                match p.disconnect().await {
                    Ok(()) => {
                        closed += 1;
                        logging::info("ble", &format!("disconnected stale link to {id}"));
                    }
                    Err(error) => logging::warn(
                        "ble",
                        &format!("stale link to {id} could not be closed: {error}"),
                    ),
                }
            }
            Ok(false) => {}
            Err(error) => logging::warn(
                "ble",
                &format!(
                    "link state of {} unavailable: {error}",
                    peripheral_id_string(&p)
                ),
            ),
        }
    }
    logging::info(
        "ble",
        &format!(
            "stale-link sweep: {known} known peripherals, {ours} advertise this service, {closed} disconnected"
        ),
    );
}

fn peripheral_id_string(p: &Peripheral) -> String {
    // PeripheralId is opaque, not a MAC: on Linux btleplug serializes the BlueZ
    // object path (`{"object_path":"/org/bluez/hci0/dev_..."}`), on Windows a
    // u64. The frontend only passes it back to name a device, and both sides
    // must print the same value so a failed connect can be matched in the log.
    // The GATT MAC is logged separately as `mac=` after connecting.
    serde_json::to_string(&p.id())
        .map(|s| s.trim_matches('"').to_string())
        .unwrap_or_else(|_| format!("{:?}", p.id()))
}

async fn adapter() -> Result<Adapter, String> {
    let manager = Manager::new().await.map_err(|e| format!("BLE manager init failed: {e}"))?;
    let adapters = manager
        .adapters()
        .await
        .map_err(|e| format!("enumerating adapters failed: {e}"))?;
    adapters
        .into_iter()
        .next()
        .ok_or_else(|| "no Bluetooth adapter found".to_string())
}

#[tauri::command]
pub async fn ble_scan(service_uuid: String, timeout_ms: Option<u64>) -> Result<Vec<DiscoveredDevice>, String> {
    let service = service_uuid
        .parse::<Uuid>()
        .map_err(|_| format!("invalid service UUID: {service_uuid}"))?;
    let adapter = adapter().await?;

    adapter
        .start_scan(ScanFilter { services: vec![service] })
        .await
        .map_err(|e| format!("starting scan failed: {e}"))?;

    // Advertisements arrive asynchronously; collect everything seen in the
    // window so the user can choose when several boards are around
    tokio::time::sleep(std::time::Duration::from_millis(timeout_ms.unwrap_or(5000))).await;

    let peripherals = adapter
        .peripherals()
        .await
        .map_err(|e| format!("listing peripherals failed: {e}"))?;
    let _ = adapter.stop_scan().await;

    let mut devices = Vec::new();
    for p in peripherals {
        let Some(props) = p.properties().await.ok().flatten() else {
            continue;
        };
        if !props.services.contains(&service) {
            continue;
        }
        devices.push(DiscoveredDevice {
            id: peripheral_id_string(&p),
            name: props.local_name,
        });
    }
    logging::info("ble", &format!("scan found {} device(s)", devices.len()));
    Ok(devices)
}

#[tauri::command]
pub async fn ble_connect(app: AppHandle, device_id: String) -> Result<ConnectedDevice, String> {
    // A connect while a session is already open used to spawn a second
    // notification forwarder + watcher and overwrite the state, so every
    // notification was delivered N times and a stale watcher could tear down
    // the new session. Tear the old one down first, whatever its id: this call
    // is the cleanup, not a request aimed at one link.
    close_current_session().await;
    let session = SESSION_ID.fetch_add(1, Ordering::SeqCst) + 1;
    // Captured after close_current_session(), so tasks spawned below stop as
    // soon as a later close bumps the generation.
    let generation = SESSION.load(Ordering::SeqCst);
    log(Some(session), "info", &format!("connect device={device_id}"));

    let adapter = adapter().await?;

    let peripheral = adapter
        .peripherals()
        .await
        .map_err(|e| format!("listing peripherals failed: {e}"))?
        .into_iter()
        .find(|p| peripheral_id_string(p) == device_id)
        .ok_or_else(|| format!("device {device_id} not found; scan again"))?;

    if peripheral.is_connected().await.unwrap_or(false) {
        // A link left over from a killed process is still owned by BlueZ but
        // useless to us; connect() on it would be a no-op and the board would
        // keep refusing to advertise.
        log(
            Some(session),
            "info",
            &format!("closing an existing link to {device_id} before connecting"),
        );
        let _ = peripheral.disconnect().await;
    }
    peripheral
        .connect()
        .await
        .map_err(|e| format!("connect failed: {e}"))?;
    peripheral
        .discover_services()
        .await
        .map_err(|e| format!("service discovery failed: {e}"))?;

    let mut characteristics = HashMap::new();
    for ch in peripheral.characteristics() {
        characteristics.insert(ch.uuid, ch);
    }
    if !characteristics.contains_key(&MAC_CHARACTERISTIC_UUID) {
        // Not a ToothBridge device after all
        let _ = peripheral.disconnect().await;
        log(Some(session), "error", "ToothBridge characteristics not found");
        return Err("ToothBridge service/characteristics not found on device".into());
    }

    // btleplug (0.11) does not expose MTU negotiation: BlueZ requests the
    // controller's maximum automatically on connect. The effective MTU will
    // be surfaced for the phase-4 throughput measurements once a newer
    // btleplug with mtu() support is available.
    let mac = match peripheral.read(&characteristics[&MAC_CHARACTERISTIC_UUID]).await {
        Ok(bytes) => bytes
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect::<String>(),
        Err(e) => {
            let _ = peripheral.disconnect().await;
            log(Some(session), "error", &format!("reading MAC characteristic failed: {e}"));
            return Err(format!("reading MAC characteristic failed: {e}"));
        }
    };

    // `device` is opaque (BlueZ object path on Linux); `mac` is the address the
    // board reports over GATT. Printing both keeps `grep device=...` and the
    // MAC a reader expects from the board's own logs in one place.
    log(
        Some(session),
        "info",
        &format!(
            "connected to {device_id} mac={mac} (target ATT MTU {TARGET_MTU}, effective MTU not exposed by btleplug 0.11)"
        ),
    );

    let name = peripheral
        .properties()
        .await
        .ok()
        .flatten()
        .and_then(|p| p.local_name);

    // Forward all value notifications to the frontend as one event; the
    // TauriTransport dispatches on the characteristic UUID
    let mut tasks = Vec::new();
    if let Ok(notifications) = peripheral.notifications().await {
        let notify_app = app.clone();
        tasks.push(tauri::async_runtime::spawn(async move {
            let mut notifications = notifications;
            while let Some(n) = notifications.next().await {
                if SESSION.load(Ordering::SeqCst) != generation {
                    break;
                }
                // Length, not payload: the bytes are user content, so logging
                // them would leak plaintext into the sink. Off by default:
                // a file transfer notifies dozens of times per second and this
                // is the only line whose volume grows with protocol traffic.
                if logging::notify_logging_enabled() {
                    log(
                        Some(session),
                        "info",
                        &format!("notify uuid={} len={}", n.uuid, n.value.len()),
                    );
                }
                let payload = NotificationPayload {
                    characteristic: n.uuid.to_string(),
                    data: n.value,
                    session_id: session,
                };
                let _ = notify_app.emit("ble-notification", payload);
            }
        }));
    }

    // Watch for link loss and tell the frontend exactly once. The session check
    // keeps a watcher from a previous connection from reporting the loss of
    // its own link against the new session.
    let watcher_peripheral = peripheral.clone();
    let watcher_app = app.clone();
    tasks.push(tauri::async_runtime::spawn(async move {
        loop {
            tokio::time::sleep(std::time::Duration::from_millis(500)).await;
            if SESSION.load(Ordering::SeqCst) != generation {
                break;
            }
            match watcher_peripheral.is_connected().await {
                Ok(true) => {}
                _ => {
                    if SESSION.load(Ordering::SeqCst) == generation {
                        log(Some(session), "warn", "link lost; notifying the frontend");
                        let _ = watcher_app
                            .emit("ble-disconnected", DisconnectedPayload { session_id: session });
                    }
                    break;
                }
            }
        }
    }));

    *state().lock().await = Some(BleState {
        adapter,
        session,
        peripheral: Some(peripheral),
        characteristics,
        subscribed: HashSet::new(),
        tasks,
    });

    Ok(ConnectedDevice {
        id: device_id,
        name,
        mac_address: mac,
        mtu: None,
        session_id: session,
    })
}

async fn characteristic(uuid_str: String) -> Result<Characteristic, String> {
    let uuid = uuid_str
        .parse::<Uuid>()
        .map_err(|_| format!("invalid characteristic UUID: {uuid_str}"))?;
    let guard = state().lock().await;
    let state = guard.as_ref().ok_or("not connected")?;
    state
        .characteristics
        .get(&uuid)
        .cloned()
        .ok_or_else(|| format!("characteristic not found: {uuid}"))
}

#[tauri::command]
pub async fn ble_subscribe(characteristic_uuid: String) -> Result<(), String> {
    let ch = characteristic(characteristic_uuid.clone()).await?;
    let uuid = ch.uuid;
    let mut guard = state().lock().await;
    let state = guard.as_mut().ok_or("not connected")?;
    if state.subscribed.contains(&uuid) {
        return Ok(());
    }
    let peripheral = state.peripheral.as_ref().ok_or("not connected")?;
    peripheral
        .subscribe(&ch)
        .await
        .map_err(|e| format!("subscribing to {characteristic_uuid} failed: {e}"))?;
    state.subscribed.insert(uuid);
    Ok(())
}

#[tauri::command]
pub async fn ble_unsubscribe(characteristic_uuid: String) -> Result<(), String> {
    let ch = characteristic(characteristic_uuid.clone()).await?;
    let uuid = ch.uuid;
    let mut guard = state().lock().await;
    let Some(state) = guard.as_mut() else {
        return Ok(());
    };
    state.subscribed.remove(&uuid);
    let Some(peripheral) = state.peripheral.as_ref() else {
        return Ok(());
    };
    peripheral
        .unsubscribe(&ch)
        .await
        .map_err(|e| format!("unsubscribing from {characteristic_uuid} failed: {e}"))
}

#[tauri::command]
pub async fn ble_read(characteristic_uuid: String) -> Result<Vec<u8>, String> {
    let ch = characteristic(characteristic_uuid.clone()).await?;
    let guard = state().lock().await;
    let peripheral = guard
        .as_ref()
        .and_then(|s| s.peripheral.as_ref())
        .ok_or("not connected")?;
    peripheral
        .read(&ch)
        .await
        .map_err(|e| format!("reading {characteristic_uuid} failed: {e}"))
}

#[tauri::command]
pub async fn ble_write(
    characteristic_uuid: String,
    data: Vec<u8>,
    with_response: Option<bool>,
) -> Result<(), String> {
    let ch = characteristic(characteristic_uuid.clone()).await?;
    let guard = state().lock().await;
    let peripheral = guard
        .as_ref()
        .and_then(|s| s.peripheral.as_ref())
        .ok_or("not connected")?;
    // Data and file-transfer traffic uses write-without-response: the firmware's
    // packet characteristic is declared that way, and one round trip per packet
    // would cap file transfer at the connection interval.
    //
    // Handshake fragments ask for `with_response` instead. btleplug 0.11 does not
    // expose the ATT MTU, so the frontend has to fragment suite-2 messages into
    // 104 B pieces (19 per identity, 32 for the signature) and a burst of
    // without-response writes drops tail fragments on a busy link. A gap in that
    // message makes the firmware discard the whole reassembly, which showed up as
    // flaky pairing that could never complete.
    //
    // Do not print the payload here: file transfer writes hundreds of packets
    // per second and hex-dumping each one is a measurable throughput cost.
    let write_type = if with_response.unwrap_or(false) {
        WriteType::WithResponse
    } else {
        WriteType::WithoutResponse
    };
    peripheral
        .write(&ch, &data, write_type)
        .await
        .map_err(|e| format!("write to {characteristic_uuid} failed: {e}"))
}

#[tauri::command]
pub async fn ble_disconnect(expected_session_id: u64) -> Result<(), String> {
    close_session(expected_session_id).await;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::requests_current_session;

    #[test]
    fn a_close_only_matches_the_link_it_names() {
        assert!(requests_current_session(Some(3), 3));
        assert!(!requests_current_session(Some(4), 3));
        // Nothing open is not the link the request names.
        assert!(!requests_current_session(None, 3));
    }

    #[test]
    fn a_request_for_a_superseded_link_leaves_the_newer_one_open() {
        // The state moved on to session 4 while session 3's disconnect was in
        // flight; the guard is what keeps 4 alive.
        assert!(!requests_current_session(Some(4), 3));
    }
}
