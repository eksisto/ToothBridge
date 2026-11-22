// OS keychain access for device keys.
//
// Stores the per-device ECDH material (self/peer public keys, shared secret)
// in the OS keychain: Windows Credential Manager, macOS Keychain, Linux
// secret-service (GNOME Keyring/KWallet). Values arrive base64-encoded from
// the frontend and are stored as-is.
//
// If no secret-service is available (headless Linux), every call reports
// unavailable=true via secret_available and the frontend falls back to its
// IndexedDB + Argon2id scheme, marking the security downgrade in the UI.

use keyring::Entry;

const SERVICE: &str = "ToothBrush";

#[tauri::command]
pub async fn secret_available() -> bool {
    // Probe with a throwaway entry; failure means no usable backend
    match Entry::new(SERVICE, "__probe__") {
        Ok(entry) => entry
            .set_password("probe")
            .and_then(|_| entry.delete_credential())
            .is_ok(),
        Err(_) => false,
    }
}

#[tauri::command]
pub async fn secret_set(key: String, value: String) -> Result<(), String> {
    let entry = Entry::new(SERVICE, &key).map_err(|e| format!("keychain unavailable: {e}"))?;
    entry
        .set_password(&value)
        .map_err(|e| format!("keychain write failed: {e}"))
}

#[tauri::command]
pub async fn secret_get(key: String) -> Result<Option<String>, String> {
    let entry = Entry::new(SERVICE, &key).map_err(|e| format!("keychain unavailable: {e}"))?;
    match entry.get_password() {
        Ok(v) => Ok(Some(v)),
        Err(keyring::Error::NoEntry) => Ok(None),
        Err(e) => Err(format!("keychain read failed: {e}")),
    }
}

#[tauri::command]
pub async fn secret_delete(key: String) -> Result<bool, String> {
    let entry = Entry::new(SERVICE, &key).map_err(|e| format!("keychain unavailable: {e}"))?;
    match entry.delete_credential() {
        Ok(()) => Ok(true),
        Err(keyring::Error::NoEntry) => Ok(false),
        Err(e) => Err(format!("keychain delete failed: {e}")),
    }
}
