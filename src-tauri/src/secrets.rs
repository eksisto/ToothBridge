// OS keychain access for device keys.
//
// Stores the per-device key material (public keys, shared secret, ML-DSA
// identity seed, scheme markers) in the OS keychain: Windows Credential
// Manager, macOS Keychain, Linux secret-service (GNOME Keyring/KWallet). The
// frontend sends JSON-encoded values and keeps application data (Ducky
// scripts and their index) in its encrypted IndexedDB instead — the keychain
// is not a general-purpose KV store.
//
// If no secret-service is available (headless Linux), every call reports
// unavailable=true via secret_available and the frontend falls back to its
// IndexedDB + Argon2id scheme. Callers can query the active backend with
// getKeyStoreMode() and decide what, if anything, to show for it.
//
// keyring's secret-service backend is synchronous DBus and can block for
// seconds while a keyring is locked. Every command therefore runs on the
// blocking pool instead of a tokio worker.

use keyring::Entry;

const SERVICE: &str = "ToothBrush";

#[tauri::command]
pub async fn secret_available() -> bool {
    tauri::async_runtime::spawn_blocking(|| {
        // Probe with a throwaway entry; failure means no usable backend
        match Entry::new(SERVICE, "__probe__") {
            Ok(entry) => entry
                .set_password("probe")
                .and_then(|_| entry.delete_credential())
                .is_ok(),
            Err(_) => false,
        }
    })
    .await
    .unwrap_or(false)
}

#[tauri::command]
pub async fn secret_set(key: String, value: String) -> Result<(), String> {
    tauri::async_runtime::spawn_blocking(move || {
        let entry =
            Entry::new(SERVICE, &key).map_err(|e| format!("keychain unavailable: {e}"))?;
        entry
            .set_password(&value)
            .map_err(|e| format!("keychain write failed: {e}"))
    })
    .await
    .map_err(|e| format!("keychain task failed: {e}"))?
}

#[tauri::command]
pub async fn secret_get(key: String) -> Result<Option<String>, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let entry =
            Entry::new(SERVICE, &key).map_err(|e| format!("keychain unavailable: {e}"))?;
        match entry.get_password() {
            Ok(v) => Ok(Some(v)),
            Err(keyring::Error::NoEntry) => Ok(None),
            Err(e) => Err(format!("keychain read failed: {e}")),
        }
    })
    .await
    .map_err(|e| format!("keychain task failed: {e}"))?
}

#[tauri::command]
pub async fn secret_delete(key: String) -> Result<bool, String> {
    tauri::async_runtime::spawn_blocking(move || {
        let entry =
            Entry::new(SERVICE, &key).map_err(|e| format!("keychain unavailable: {e}"))?;
        match entry.delete_credential() {
            Ok(()) => Ok(true),
            Err(keyring::Error::NoEntry) => Ok(false),
            Err(e) => Err(format!("keychain delete failed: {e}")),
        }
    })
    .await
    .map_err(|e| format!("keychain task failed: {e}"))?
}
