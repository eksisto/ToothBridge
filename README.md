<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/toothbridge-dark.svg">
    <img alt="ToothBridge" src="docs/brand/toothbridge-light.svg" width="88" height="88">
  </picture>
  <h1>ToothBridge</h1>
  <p><strong>Hardware-backed BLE clipboard, keyboard, and file bridge.</strong></p>
  <p>
    <img alt="C++" src="https://img.shields.io/badge/c%2B%2B-00599C?style=for-the-badge&logo=c%2B%2B&logoColor=white"/>
    <img alt="ESP32-S3" src="https://img.shields.io/badge/ESP32--S3-E7352C?style=for-the-badge&logo=espressif&logoColor=white"/>
    <img alt="Rust" src="https://img.shields.io/badge/Rust-000000?style=for-the-badge&logo=rust&logoColor=white"/>
    <img alt="React" src="https://img.shields.io/badge/React-20232A?style=for-the-badge&logo=react&logoColor=61DAFB"/>
    <img alt="AGPL-3.0" src="https://img.shields.io/badge/license-AGPL--3.0-blue?style=for-the-badge"/>
  </p>
  <p><a href="README_zh.md">中文版</a> | English</p>
</div>

> [!IMPORTANT]
> **ToothBridge is derived from [ToothPaste](https://github.com/Brisk4t/ToothPaste).**
> ToothPaste was created by [Brisk4t](https://github.com/Brisk4t). Its ESP32-S3 firmware, BLE protocol, and original web app are the foundation of this project. ToothBridge is a separate, heavily modified fork — it is **not** the upstream project.

<div align="center">
  <img alt="ToothBridge hardware — AI-generated product render" src="docs/brand/toothbridge-render-ai.jpg" width="720">
  <br>
  <sub>AI-generated product render. Concept artwork, not a photo of the physical device.</sub>
</div>

## What is ToothBridge?

ToothBridge lets a trusted device act as a wireless keyboard, mouse, and file source for a host that accepts USB input. A small ESP32-S3 sits in between: it receives AES-256-GCM encrypted Protobuf packets over BLE, decrypts them, and emits ordinary USB HID reports. The target sees a plain keyboard and mouse — and, on storage builds, a read-only flash drive. Nothing is installed on the target.

Typical use cases are BIOS/UEFI setup, air-gapped machines, recovery consoles, borrowed computers, and kiosks: anywhere a keyboard is the only supported input, or where installing software is not an option.

## Features

- **Encrypted link** — AES-256-GCM with HKDF-SHA256 session keys and a fresh salt on every connection. Pairing is out-of-band: the device types its identity material over USB HID.
- **Post-quantum path** — the suite-2 handshake uses ML-KEM-1024 key establishment and an ML-DSA-65 identity (firmware ≥ 0.15.0); new pairings use suite 2 only. Hybrid ML-KEM-768 + P-256 and legacy P-256 suites remain available for devices paired before the migration.
- **Hardware key storage** — ATECC608B builds wrap the suite-2 ML-DSA-65 identity with AES-256-GCM under a per-chip KEK in a protected data slot (the chip must be provisioned as described in [docs/ATECC_TEST.md](docs/ATECC_TEST.md)), keep legacy ECDH private keys inside the secure element, and draw all firmware random values from the chip RNG. An unlocked configuration zone stops the ATECC firmware at the RNG self-test. If the configuration zone is locked but the KEK or data zone is unavailable, the firmware logs a warning and keeps the v1 plaintext identity. Software builds use mbedTLS PSA and NVS.
- **USB HID output** — boot keyboard, mouse, and consumer control. Optional read-only MSC volume.
- **File transfer** — send files from ToothBrush over the encrypted BLE link; they land in `UPLOADS/` on the device's read-only FAT volume, visible to the target as a normal USB drive.
- **ToothBrush desktop client** — Tauri 2 shell in Rust (BLE via btleplug), OS keyring storage, optional global input capture (X11 on Linux, Win32 low-level hooks on Windows), in-app firmware update, English and 中文 UI.
- **Browser UI** — the same React UI runs in Chromium browsers through Web Bluetooth and installs as a PWA.
- **Local-first** — no server, account, or cloud. The local DuckyScript library can be encrypted at rest with a password-derived Argon2id key.

## Repository layout

| Path | Contents | Docs |
|---|---|---|
| `firmware/` | ESP32-S3 firmware (ESP-IDF 5.5.x, NimBLE, TinyUSB, nanopb) | [docs/FIRMWARE.md](docs/FIRMWARE.md) |
| `web/` | React + Vite UI shared by ToothBrush and the browser build | [docs/WEBAPP.md](docs/WEBAPP.md) |
| `src-tauri/` | ToothBrush desktop shell (Tauri 2 + Rust) | [docs/WEBAPP.md](docs/WEBAPP.md) |
| `shared/` | Protobuf wire definitions | [docs/PROTOCOL.md](docs/PROTOCOL.md) |
| `tools/` | BLE probe, host tests, flashing and MSC helpers | [docs/PROTOCOL.md](docs/PROTOCOL.md) |
| `hardware/` | Schematic, Gerbers, renders, the board 3D model, and enclosure STLs | [Enclosure STLs](hardware/ToothBridge/enclosure/README.md) |
| `docs/` | Architecture, protocol, firmware, security, and build notes | [PROJECT_SUMMARY.md](PROJECT_SUMMARY.md) |

## How it works

```
ToothBrush desktop client / browser UI
   │  AES-256-GCM encrypted Protobuf, BLE write-without-response
   ▼
ESP32-S3 running ToothBridge firmware
   │  USB HID keyboard + mouse + consumer control; read-only MSC volume
   ▼
Target host (BIOS, PC, iPad, Linux, …)
```

The first connection requires pairing. The device enters pairing mode after a 10-second BOOT-button hold, types its public key or identity commitment through USB HID, and the client pastes it back. Every later connection derives a new session key from a device-generated salt and is validated with an encrypted VERIFY/PONG exchange before the link becomes usable. See [docs/PROTOCOL.md](docs/PROTOCOL.md) for the GATT layout, packet formats, and handshake suites.

The client requires firmware **0.18.0 or newer**. Firmware 0.18.0 negotiates the handshake fragment size (`ResponsePacket.maxHandshakeFragmentBytes`) and builds on the 0.17.0 file-transfer path, which introduced the resume offset, the END-carried digest and the staging-area caps request; older firmware is refused at the handshake and the Files view names the upgrade instead of failing mid-transfer. Upgrading from firmware older than 0.17.0 also changes the SD card's volume-header layout, so an existing card must be formatted once after the upgrade. See [docs/WEBAPP.md](docs/WEBAPP.md) ("固件版本兼容").

## Quick start

### ToothBrush desktop client (recommended)

Requirements: Node 22.18+, a Rust toolchain, Bluetooth, and the Tauri 2 system dependencies for your platform (WebKitGTK on Linux, MSVC build tools on Windows).

```bash
npm install
npm --prefix web ci
npm run dev          # development window
npm run build        # Linux deb/rpm packages or Windows NSIS installer
```

The `npm run build` installers do not include global input capture. Build with `npm run build:full` to enable it.

The build fetches the `ToothBridgeFirmware_*.bin` assets of the newest firmware release (tags `fw-v*`) so the in-app updater can flash firmware over Web Serial. Release images must pass signature verification: the manifest has to be signed by the key pinned in `web/src/services/firmware/firmwarePublicKey.json`, and the updater lists release images only. Firmware you build yourself has a second entry in the same dialog: pick the merged `.bin` under "Local firmware file". A local file has no signature, so this entry only checks the image header, the partition table, the flash size the image declares, and the file size. Anything that does not match is rejected. You can also flash with `idf.py flash` or esptool; the device does not verify signatures. See [docs/WEBAPP.md](docs/WEBAPP.md).

### Browser UI

```bash
cd web
npm ci
npm run dev
```

Web Bluetooth is Chromium-only (Brave may need the flag enabled). The desktop client talks BLE through Rust and has no browser requirement.

### Firmware

Requirements: ESP-IDF 5.5.x. Default build for the [ToothBridge custom board](hardware/ToothBridge/) (16 MB flash, ATECC608B, microSD):

```bash
cd firmware
idf.py -B build_16mb_atecc_sd \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.16mb_mbedtls_sd;sdkconfig.defaults.16mb_atecc_sd" \
  build
idf.py -B build_16mb_atecc_sd flash
```

The 8 MB ToothBridge custom board uses the same command with `8mb` in place of `16mb` (`8mb_mbedtls_sd` + `8mb_atecc_sd`). Provision the ATECC608B once before deployment with `tools/atecc_provision` (see [docs/ATECC_TEST.md](docs/ATECC_TEST.md)). An ATECC image refuses to boot on a chip whose configuration zone is unlocked. Release variants cover the 8 MB / 16 MB ToothBridge custom boards and the 4 MB SuperMini (with or without MSC). The repository also carries eFuse-HMAC master key and flash-encryption deployment variants; those are not release assets. Build variants, Kconfig options, and flashing details are in [docs/FIRMWARE.md](docs/FIRMWARE.md) and [docs/FIRMWARE_BUILD.md](docs/FIRMWARE_BUILD.md).

## Security notes

- Session keys are derived per connection and never reused. AES-256-GCM provides confidentiality and integrity for every packet.
- Pairing is out-of-band, so a passive BLE sniffer never sees the long-term identity material. Suite 2 removes static ECDH from new pairings entirely.
- On ATECC608B hardware, legacy ECDH private keys are generated and kept inside the secure element. ATECC608B builds wrap the suite-2 ML-DSA-65 identity with AES-256-GCM under a per-chip KEK stored in a locked ATECC data slot; this protects the NVS blob against a flash dump, but does not protect against attacks that can run code on the board or drive its I2C bus. ATECC builds refuse to boot when the configuration zone is unlocked; a locked configuration zone with an unavailable KEK keeps the v1 plaintext identity and logs a warning. All firmware random values on ATECC builds come from the chip RNG. On software-crypto builds, physical access to the board can expose NVS-stored keys.
- Storage volumes are encrypted per 512-byte sector with AES-256-XTS. A stolen card holds ciphertext only, and the volume key is wrapped by the device master key. The development default keeps that master key in plaintext NVS. The `8mb_mbedtls_sd_efuse` / `16mb_mbedtls_sd_efuse` builds derive it from an eFuse HMAC key the CPU cannot read. An optional flash-encryption build is documented in [docs/STORAGE_PROVISIONING.md](docs/STORAGE_PROVISIONING.md).
- ToothBrush keeps secrets in the OS keyring. The local script library is optionally encrypted with Argon2id; passwordless mode deliberately does not encrypt local data.
- Release manifests are signed with ML-DSA-65, and both the web app and the CLI tools verify them against a built-in public key. A manifest or binary that fails verification is never flashed through the in-app updater. This covers the download path only: the ESP32-S3 ROM verifies RSA-3072. Release builds leave secure boot and flash encryption disabled. The repository also carries a flash-encryption hardening variant that is not published. Firmware you build yourself is flashed with `idf.py flash` or esptool and never passes through this check.
- The device accepts one BLE client at a time. USB MSC is read-only; files can only be written through the encrypted BLE path.

The full threat model and the post-quantum migration plan are in [docs/PQC_PLAN.md](docs/PQC_PLAN.md) and [PROJECT_SUMMARY.md](PROJECT_SUMMARY.md).

## Documentation

| Document | Topic |
|---|---|
| [PROJECT_SUMMARY.md](PROJECT_SUMMARY.md) | Project overview, repository map, commands, constraints |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | System architecture, data flow, firmware components |
| [docs/PROTOCOL.md](docs/PROTOCOL.md) | GATT layout, packet formats, pairing, handshake suites |
| [docs/FIRMWARE.md](docs/FIRMWARE.md) | Build variants, Kconfig, logging, LED states |
| [docs/FIRMWARE_BUILD.md](docs/FIRMWARE_BUILD.md) | Step-by-step firmware build and flashing |
| [docs/WEBAPP.md](docs/WEBAPP.md) | ToothBrush UI, transport abstraction, local storage |
| [docs/FILE_TRANSFER.md](docs/FILE_TRANSFER.md) | Encrypted file transfer and MSC volume |
| [docs/STORAGE_PROVISIONING.md](docs/STORAGE_PROVISIONING.md) | eFuse master key, flash encryption, recovery |
| [docs/HARDWARE_SD.md](docs/HARDWARE_SD.md) | microSD board wiring and review |
| [docs/SERIAL_DEBUG.md](docs/SERIAL_DEBUG.md) | UART logging and USB identity |
| [docs/ATECC_TEST.md](docs/ATECC_TEST.md) | ATECC608B incoming checks and troubleshooting (Chinese) |
| [docs/PQC_PLAN.md](docs/PQC_PLAN.md) | Post-quantum migration plan and threat model |

## License

ToothBridge is licensed under the **GNU Affero General Public License v3.0 only** (AGPL-3.0-only). See [LICENSE](LICENSE). Copyright notices and license terms from ToothPaste are retained. If you run a modified version as a network service, AGPL-3.0 requires you to offer the corresponding source to its users.

## Acknowledgements

ToothBridge would not exist without [ToothPaste](https://github.com/Brisk4t/ToothPaste), created by [Brisk4t](https://github.com/Brisk4t): the ToothPaste V1 hardware design, original firmware, BLE protocol, and web app all originate there. Thanks also to the ESP-IDF, NimBLE, TinyUSB, nanopb, Tauri, btleplug, and React projects that this fork builds on.
