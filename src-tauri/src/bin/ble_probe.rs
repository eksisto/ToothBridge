// Standalone link probe: scan → connect → discover → read MAC → subscribe →
// write a probe packet, printing everything the firmware notifies back.
// Validates the full btleplug path that src/ble.rs uses, without the app UI.
//
//   cargo run --bin ble_probe [-- <timeout_ms>]

use std::time::Duration;

use btleplug::api::{Central, CharPropFlags, Manager as _, Peripheral as _, ScanFilter, WriteType};
use btleplug::platform::Manager;
use futures::stream::StreamExt;
use uuid::uuid;

const SERVICE_UUID: uuid::Uuid = uuid!("19b10000-e8f2-537e-4f6c-d104768a1214");
const PACKET_UUID: uuid::Uuid = uuid!("6856e119-2c7b-455a-bf42-cf7ddd2c5907");
const SEMAPHORE_UUID: uuid::Uuid = uuid!("6856e119-2c7b-455a-bf42-cf7ddd2c5908");
const MAC_UUID: uuid::Uuid = uuid!("19b10002-e8f2-537e-4f6c-d104768a1214");

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let timeout = std::env::args()
        .nth(1)
        .and_then(|s| s.parse::<u64>().ok())
        .unwrap_or(8000);

    let manager = Manager::new().await?;
    let adapter = manager
        .adapters()
        .await?
        .into_iter()
        .next()
        .ok_or("no Bluetooth adapter found")?;

    adapter.start_scan(ScanFilter { services: vec![SERVICE_UUID] }).await?;
    tokio::time::sleep(Duration::from_millis(timeout)).await;
    let _ = adapter.stop_scan().await;

    let mut peripheral = None;
    for p in adapter.peripherals().await? {
        if let Some(props) = p.properties().await.ok().flatten() {
            if props.services.contains(&SERVICE_UUID) {
                peripheral = Some(p);
                break;
            }
        }
    }
    let peripheral = peripheral.ok_or("no ToothBridge device found")?;
    println!("device: {:?}", peripheral.properties().await.ok().flatten().and_then(|p| p.local_name));

    peripheral.connect().await?;
    println!("connected: {}", peripheral.is_connected().await?);
    peripheral.discover_services().await?;

    let mut pkt_char = None;
    let mut sem_char = None;
    let mut mac_char = None;
    for ch in peripheral.characteristics() {
        println!(
            "characteristic: {} props={:?}",
            ch.uuid,
            ch.properties & (CharPropFlags::WRITE | CharPropFlags::WRITE_WITHOUT_RESPONSE | CharPropFlags::NOTIFY | CharPropFlags::READ)
        );
        if ch.uuid == PACKET_UUID { pkt_char = Some(ch); }
        else if ch.uuid == SEMAPHORE_UUID { sem_char = Some(ch); }
        else if ch.uuid == MAC_UUID { mac_char = Some(ch); }
    }

    if let Some(mac) = mac_char {
        let bytes = peripheral.read(&mac).await?;
        println!("MAC characteristic: {}", bytes.iter().map(|b| format!("{b:02x}")).collect::<String>());
    }

    if let Some(sem) = &sem_char {
        peripheral.subscribe(sem).await?;
        let mut notifications = peripheral.notifications().await?;
        println!("subscribed; writing probe bytes to packet characteristic...");

        if let Some(pkt) = &pkt_char {
            // Hand-encoded protobuf DataPacket matching the web's
            // createUnencryptedPacket: packetID=AUTH, iv=12 zeros,
            // encryptedData=8 test bytes, tag=16 zeros. Firmware should
            // answer PEER_UNKNOWN on the semaphore characteristic.
            let payload: &[u8] = b"ABCDEFGH";
            let mut p = vec![0x08, 0x01]; // packetID = AUTH_PACKET
            p.extend_from_slice(&[0x10, 0x01]); // packetNumber = 1
            p.extend_from_slice(&[0x20, 0x01]); // slowMode = true
            p.extend_from_slice(&[0x2A, 0x0C]); p.extend_from_slice(&[0u8; 12]); // iv
            p.push(0x30); p.push(payload.len() as u8); // dataLen
            p.push(0x3A); p.push(payload.len() as u8); p.extend_from_slice(payload); // encryptedData
            p.extend_from_slice(&[0x42, 0x10]); p.extend_from_slice(&[0u8; 16]); // tag
            peripheral.write(pkt, &p, WriteType::WithoutResponse).await?;
        }

        // Print every notification for 5 seconds
        let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
        while let Some(n) = tokio::time::timeout_at(deadline, notifications.next()).await? {
            println!("notification on {}: {:02x?}", n.uuid, n.value);
        }
    }

    peripheral.disconnect().await?;
    println!("done");
    Ok(())
}
