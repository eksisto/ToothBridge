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

const ALLOWED_KEY_SUFFIXES: &[&str] = &[
    "SelfPublicKey",
    "sharedSecret",
    "PeerPublicKey",
    "PqcIdentitySeed",
    "PqcIdentitySeedPending",
    "BoardIdentity",
    "BoardIdentityPending",
    "IdentityScheme",
    "LabelScheme",
];

fn validate_secret_key(key: &str) -> Result<(), String> {
    if key.len() > 256 {
        return Err("invalid secret key length".to_string());
    }
    let Some((client_id, suffix)) = key.split_once('/') else {
        return Err("invalid secret key format".to_string());
    };
    if client_id.is_empty()
        || client_id.len() > 128
        || !client_id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b':' | b'.'))
    {
        return Err("invalid client id in secret key".to_string());
    }
    if !ALLOWED_KEY_SUFFIXES.contains(&suffix) {
        return Err("disallowed secret key suffix".to_string());
    }
    Ok(())
}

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
    validate_secret_key(&key)?;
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
    validate_secret_key(&key)?;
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
    validate_secret_key(&key)?;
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

#[cfg(test)]
mod tests {
    use super::validate_secret_key;

    #[test]
    fn accepts_device_keys_with_mac_client_ids() {
        for key in [
            "AA:BB:CC:DD:EE:FF/SelfPublicKey",
            "aa:bb:cc:dd:ee:ff/sharedSecret",
            "device_1/PqcIdentitySeedPending",
            "device-1/BoardIdentity",
            "device.1/IdentityScheme",
        ] {
            assert!(validate_secret_key(key).is_ok(), "should accept {key}");
        }
    }

    #[test]
    fn rejects_unknown_suffixes_and_bad_client_ids() {
        for key in [
            "AA:BB:CC:DD:EE:FF/scripts-index",
            "AA:BB:CC:DD:EE:FF/../scripts-index",
            "AA:BB:CC:DD:EE:FF/SelfPublicKey/extra",
            "/SelfPublicKey",
            "AA:BB:CC:DD:EE:FF/",
            "AA BB/SelfPublicKey",
            "AA:BB:CC:DD:EE:FF",
            "duckyscript-scripts/scripts-index",
        ] {
            assert!(validate_secret_key(key).is_err(), "should reject {key}");
        }
    }

    #[test]
    fn rejects_oversized_parts() {
        let long_client = format!("{}/SelfPublicKey", "a".repeat(129));
        assert!(validate_secret_key(&long_client).is_err());
        let long_key = format!("{}/SelfPublicKey", "a".repeat(256));
        assert!(validate_secret_key(&long_key).is_err());
    }
}
