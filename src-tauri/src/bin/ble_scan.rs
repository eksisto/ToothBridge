// Standalone scan probe: verifies the btleplug/BlueZ link without launching
// the full app. Same discovery logic as src/ble.rs ble_scan.
//
//   cargo run --bin ble_scan [-- <timeout_ms>]

use std::time::Duration;

use btleplug::api::{Central, Manager as _, Peripheral as _, ScanFilter};
use btleplug::platform::Manager;
use uuid::uuid;

const SERVICE_UUID: uuid::Uuid = uuid!("19b10000-e8f2-537e-4f6c-d104768a1214");

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let timeout = std::env::args()
        .nth(1)
        .and_then(|s| s.parse::<u64>().ok())
        .unwrap_or(8000);

    let manager = Manager::new().await?;
    let adapters = manager.adapters().await?;
    let adapter = adapters
        .into_iter()
        .next()
        .ok_or("no Bluetooth adapter found")?;
    println!("adapter: {}", adapter.adapter_info().await?);

    adapter.start_scan(ScanFilter { services: vec![SERVICE_UUID] }).await?;
    tokio::time::sleep(Duration::from_millis(timeout)).await;
    let _ = adapter.stop_scan().await;

    let mut found = 0;
    for p in adapter.peripherals().await? {
        let props = match p.properties().await.ok().flatten() {
            Some(p) => p,
            None => continue,
        };
        if !props.services.contains(&SERVICE_UUID) {
            continue;
        }
        found += 1;
        println!(
            "found: {} name={:?} rssi={:?}",
            serde_json::to_string(&p.id())?,
            props.local_name,
            props.rssi
        );
    }
    if found == 0 {
        println!("no ToothBridge devices found (device powered on and advertising?)");
    }
    Ok(())
}
