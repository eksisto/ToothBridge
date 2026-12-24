/**
 * EncryptedStorage.ts
 *
 * Provides AES-GCM encryption for IndexedDB storage using HKDF key derivation.
 * Supports two modes:
 * 1. Password-based: Derives key from user password using Argon2
 * 2. Passwordless: Uses a hardcoded insecure key (development only)
 */

import * as Storage from '../Storage';
import argon2 from 'argon2-wasm-esm';
import { getErrorMessage } from '../../lib/utils';
import { isTauriHost } from '../transport';

// Device-key storage backend. On the desktop host
// the per-device key material goes to the OS keychain via the Rust secrets
// commands; when no secret-service is available it falls back to the original
// IndexedDB + Argon2id scheme. Callers can query the active backend with
// getKeyStoreMode().
type KeyStoreMode = "keychain" | "encrypted-storage";

// The OS keychain is not a general-purpose KV store: writes may prompt for
// unlock and are slow. Only key material goes there; everything else (Ducky
// scripts, their index) stays in the encrypted IndexedDB. The list is also
// what keeps a buggy caller from silently storing an object through the
// keychain path, which used to stringify it to "[object Object]".
const KEYCHAIN_KEYS = new Set([
    "SelfPublicKey",
    "sharedSecret",
    "PeerPublicKey",
    "PqcIdentitySeed",
    "PqcIdentitySeedPending",
    "BoardIdentity",
    "BoardIdentityPending",
    "IdentityScheme",
    "LabelScheme",
]);

function isKeychainKey(key: string): boolean {
    return KEYCHAIN_KEYS.has(key);
}

/**
 * The password does not decrypt the stored validation token.
 *
 * A dedicated type so the unlock dialog can show its translated message: the
 * raw English text used to reach the zh-CN UI as-is.
 */
export class IncorrectPasswordError extends Error {
    constructor() {
        super("Incorrect password");
        this.name = "IncorrectPasswordError";
    }
}

export const MIN_PASSWORD_LENGTH = 8;

export class PasswordTooShortError extends Error {
    constructor() {
        super(`Password must be at least ${MIN_PASSWORD_LENGTH} characters long.`);
        this.name = "PasswordTooShortError";
    }
}

// Values written through the keychain are JSON so objects and arrays survive
// the round trip. Strings written by older builds are read back as-is.
function decodeKeychainValue(raw: string | null): unknown | null {
    if (raw === null) return null;
    const first = raw.trimStart()[0];
    if (first === "{" || first === "[" || first === '"') {
        try {
            return JSON.parse(raw);
        } catch {
            return raw;
        }
    }
    return raw;
}

let keyStoreMode: KeyStoreMode | null = null;
let keyStoreModeResolved = false;

async function resolveKeyStoreMode(): Promise<KeyStoreMode> {
    if (keyStoreModeResolved) return keyStoreMode!;
    keyStoreModeResolved = true;
    keyStoreMode = "encrypted-storage";
    if (isTauriHost()) {
        try {
            const { invoke } = await import("@tauri-apps/api/core");
            if (await invoke<boolean>("secret_available")) {
                keyStoreMode = "keychain";
            } else {
                console.warn("[EncryptedStorage] OS keychain unavailable, falling back to encrypted IndexedDB");
            }
        } catch {
            console.warn("[EncryptedStorage] keychain probe failed, falling back to encrypted IndexedDB");
        }
    }
    return keyStoreMode;
}

/**
 * Which backend device keys are stored in (null until first resolved).
 */
export async function getKeyStoreMode(): Promise<KeyStoreMode> {
    return resolveKeyStoreMode();
}

// Session-based encryption key and salt (salt is used for key re-derivation, not secret)
let sessionEncryptionKey: CryptoKey | null = null;
let sessionSalt: Uint8Array | null = null;
let isUnlockedFlag = false;
let failedUnlockAttempts = 0;

const RECORD_ENVELOPE_PREFIX = "v1:";

const VALIDATION_TOKEN_AAD = new TextEncoder().encode("v1|__validation_token__");

function makeRecordAad(clientID: string, key: string): Uint8Array<ArrayBuffer> {
    return new TextEncoder().encode(`v1|${clientID}|${key}`);
}

function encodeEnvelope(iv: Uint8Array, encrypted: ArrayBuffer): string {
    const result = new Uint8Array(iv.length + encrypted.byteLength);
    result.set(iv);
    result.set(new Uint8Array(encrypted), iv.length);
    return RECORD_ENVELOPE_PREFIX + Storage.arrayBufferToBase64(result.buffer);
}

function splitEnvelope(payload: string): { body: string; versioned: boolean } {
    if (payload.startsWith(RECORD_ENVELOPE_PREFIX)) {
        return { body: payload.slice(RECORD_ENVELOPE_PREFIX.length), versioned: true };
    }
    return { body: payload, versioned: false };
}

/**
 * Hash password with Argon2id and import as AES-GCM key
 */
async function argon2ToAesKey(password: string, salt: string | Uint8Array): Promise<CryptoKey> {
    const result = await argon2.hash({
        pass: password,
        salt: salt,
        time: 3,
        mem: 64 * 1024,
        hashLen: 32,
        parallelism: 1,
        type: argon2.ArgonType.Argon2id,
    });

    return await crypto.subtle.importKey(
        "raw",
        result.hash,
        { name: "AES-GCM" },
        false,
        ["encrypt", "decrypt"]
    );
}

/**
 * Load or generate the master salt from localStorage
 */
function loadOrGenerateMasterSalt(): Uint8Array {
    const storedSaltBase64 = localStorage.getItem("__EncryptedStorage_MasterSalt__");
    if (storedSaltBase64) {
        return new Uint8Array(Storage.base64ToArrayBuffer(storedSaltBase64));
    }

    const salt = crypto.getRandomValues(new Uint8Array(16));
    const saltBase64 = Storage.arrayBufferToBase64(salt.buffer);
    localStorage.setItem("__EncryptedStorage_MasterSalt__", saltBase64);
    return salt;
}

/**
 * Create a validation token to verify password correctness on future unlocks.
 * This is a special encrypted value that is stored immediately after successful unlock.
 */
async function createValidationToken(key: CryptoKey): Promise<string> {
    const token = { timestamp: Date.now(), challenge: "password_validated" };
    const iv = crypto.getRandomValues(new Uint8Array(12));
    const encoder = new TextEncoder();
    const data = encoder.encode(JSON.stringify(token));

    const encrypted = await crypto.subtle.encrypt(
        { name: "AES-GCM", iv, additionalData: VALIDATION_TOKEN_AAD },
        key,
        data
    );

    return encodeEnvelope(iv, encrypted);
}

/**
 * Verify the stored validation token with the current key.
 * Returns true if token exists and decryption succeeds, false otherwise.
 * Tokens written before AAD binding are verified once and rewritten in the
 * current format.
 */
async function verifyValidationToken(key: CryptoKey): Promise<boolean | null> {
    const tokenValue = localStorage.getItem("__EncryptedStorage_ValidationToken__");
    if (!tokenValue) {
        return null; // No token yet, so can't verify
    }

    const { body, versioned } = splitEnvelope(tokenValue);
    try {
        const encryptedArray = new Uint8Array(Storage.base64ToArrayBuffer(body));
        if (encryptedArray.length < 13) {
            return false;
        }
        const iv = encryptedArray.slice(0, 12);
        const ciphertext = encryptedArray.slice(12);

        const decrypted = versioned
            ? await crypto.subtle.decrypt(
                { name: "AES-GCM", iv, additionalData: VALIDATION_TOKEN_AAD },
                key,
                ciphertext
            )
            : await crypto.subtle.decrypt({ name: "AES-GCM", iv }, key, ciphertext);

        const decoder = new TextDecoder();
        const token = JSON.parse(decoder.decode(decrypted));
        if (token.challenge !== "password_validated") {
            return false;
        }
        if (!versioned) {
            // One-time migration: do not leave a legacy no-AAD token behind.
            localStorage.setItem("__EncryptedStorage_ValidationToken__", await createValidationToken(key));
        }
        return true;
    } catch {
        return false; // If decryption fails, password is wrong
    }
}

/**
 * Derive AES-GCM key from password using Argon2id and a specific salt.
 */
async function deriveAesKey(password: string, salt: Uint8Array | null = null): Promise<CryptoKey> {
    try {
        if (!salt) {
            salt = loadOrGenerateMasterSalt();
        }
        return await argon2ToAesKey(password, salt);
    } catch (error) {
        console.error("[EncryptedStorage] Failed to derive key:", error);
        throw new Error("Failed to derive key from password: " + getErrorMessage(error));
    }
}

/**
 * Derive AES-GCM key and return with salt.
 * Used during unlock to get both the key and the salt for the session.
 */
async function deriveAesKeyWithSalt(password: string): Promise<{ aesKey: CryptoKey; salt: Uint8Array }> {
    const salt = loadOrGenerateMasterSalt();
    const aesKey = await deriveAesKey(password, salt);
    return { aesKey, salt };
}

/**
 * Derive encryption key from insecure-key (passwordless mode).
 * This will be replaced with high-entropy IKM in production.
 */
async function deriveInsecureKey(): Promise<CryptoKey> {
    const ikm = "insecure-key";

    const keyMaterial = await crypto.subtle.importKey(
        "raw",
        new TextEncoder().encode(ikm),
        "HKDF",
        false,
        ["deriveKey"]
    );

    return await crypto.subtle.deriveKey(
        {
            name: "HKDF",
            hash: "SHA-256",
            salt: new TextEncoder().encode("toothpaste-salt"),
            info: new TextEncoder().encode("toothpaste-encryption-v1"),
        },
        keyMaterial,
        {
            name: "AES-GCM",
            length: 256,
        },
        false,
        ["encrypt", "decrypt"]
    );
}

/**
 * Unlock the storage with a password using Argon2id.
 * Validates the password by checking the stored validation token.
 * Fails immediately if password is incorrect.
 * @throws {Error} If password is incorrect
 */
export async function unlockWithPassword(password: string): Promise<{ success: true }> {
    try {
        const { aesKey, salt } = await deriveAesKeyWithSalt(password);

        // Verify password by checking validation token
        const validationResult = await verifyValidationToken(aesKey);

        // If token exists and verification failed, apply backoff and reject
        if (validationResult === false) {
            failedUnlockAttempts += 1;
            const delayMs = Math.min(30000, 250 * (2 ** Math.min(failedUnlockAttempts - 1, 7)));
            await new Promise((resolve) => setTimeout(resolve, delayMs));
            throw new IncorrectPasswordError();
        }

        // If no token exists yet, enforce minimum password length before creating token
        if (validationResult === null) {
            if (password.length < MIN_PASSWORD_LENGTH) {
                throw new PasswordTooShortError();
            }
            const tokenBase64 = await createValidationToken(aesKey);
            localStorage.setItem("__EncryptedStorage_ValidationToken__", tokenBase64);
        }

        failedUnlockAttempts = 0;
        sessionEncryptionKey = aesKey;
        sessionSalt = salt;
        isUnlockedFlag = true;
        localStorage.setItem("__EncryptedStorage_AuthScheme__", AuthScheme.PASSWORD);
        return { success: true };
    } catch (error) {
        console.error("[EncryptedStorage] Password unlock failed:", getErrorMessage(error));
        throw error;
    }
}

/**
 * Unlock the storage in passwordless mode (uses insecure-key).
 * Stub function for development/testing only.
 */
export async function unlockPasswordless(): Promise<boolean> {
    try {
        sessionEncryptionKey = await deriveInsecureKey();
        isUnlockedFlag = true;
        localStorage.setItem("__EncryptedStorage_AuthScheme__", AuthScheme.PASSWORDLESS);
        return true;
    } catch (error) {
        console.error("[EncryptedStorage] Passwordless unlock failed:", error);
        throw error;
    }
}

/**
 * Legacy unlock function (for backward compatibility).
 * Now calls unlockPasswordless.
 */
export async function unlock(): Promise<boolean> {
    return unlockPasswordless();
}

/**
 * Lock the storage by clearing the cached encryption key and salt.
 */
export function lock(): void {
    isUnlockedFlag = false;
    sessionEncryptionKey = null;
    sessionSalt = null;
}

/**
 * Storage consistency states
 */
export const StorageConsistency = {
    VALID: 'valid',              // Both localStorage and IndexedDB consistent
    CORRUPTED: 'corrupted',      // Partial data exists (mismatch)
    EMPTY: 'empty',              // No storage data (virgin state)
} as const;
export type StorageConsistency = typeof StorageConsistency[keyof typeof StorageConsistency];

/**
 * Stored authentication schemes (persisted in localStorage)
 */
export const AuthScheme = {
    PASSWORD: 'password',          // Password-protected
    PASSWORDLESS: 'passwordless',  // Passwordless mode
} as const;
export type AuthScheme = typeof AuthScheme[keyof typeof AuthScheme];

/**
 * Verify localStorage and IndexedDB consistency
 */
export async function verifyStorageConsistency(): Promise<StorageConsistency> {
    try {
        const authScheme = localStorage.getItem("__EncryptedStorage_AuthScheme__");
        const masterSalt = localStorage.getItem("__EncryptedStorage_MasterSalt__");

        // Check if IndexedDB has any data
        const db = await Storage.openDB();
        const tx = db.transaction(Storage.STORE_NAME, "readonly");
        const store = tx.objectStore(Storage.STORE_NAME);
        const countRequest = store.count();

        const hasIndexedDBData = await new Promise<boolean>((resolve) => {
            countRequest.onsuccess = () => resolve(countRequest.result > 0);
            countRequest.onerror = () => resolve(false);
        });

        db.close();

        // Both empty - virgin state
        if (!authScheme && !masterSalt && !hasIndexedDBData) {
            return StorageConsistency.EMPTY;
        }

        // Consistent state - authScheme is set (passwordless doesn't need masterSalt)
        // Password mode will have both authScheme and masterSalt
        // Passwordless mode will have only authScheme
        if (authScheme) {
            return StorageConsistency.VALID;
        }

        // Mangled state - partial data exists (has masterSalt or IndexedDB but no authScheme)
        return StorageConsistency.CORRUPTED;
    } catch (error) {
        console.error("[EncryptedStorage] Error verifying consistency:", error);
        return StorageConsistency.CORRUPTED;
    }
}

/**
 * Completely reset storage to virgin state
 * Use this when storage is corrupted
 */
export async function resetStorageCompletely(): Promise<void> {
    try {
        // Close any open database connections
        lock();

        // Delete the entire database
        await Storage.deleteDatabase();

        // Clear all localStorage auth data
        localStorage.removeItem("__EncryptedStorage_MasterSalt__");
        localStorage.removeItem("__EncryptedStorage_ValidationToken__");
        localStorage.removeItem("__EncryptedStorage_AuthScheme__");

        console.log("[EncryptedStorage] Storage completely reset");
    } catch (error) {
        console.error("[EncryptedStorage] Error resetting storage:", error);
        throw error;
    }
}

/**
 * Clear the master salt and validation token (for intentional password reset/change).
 * Warning: This will clear all stored data and require re-entering password on next unlock.
 */
export async function clearMasterSalt(): Promise<void> {
    return resetStorageCompletely();
}

/**
 * Encrypt a value using AES-GCM with the derived encryption key.
 * Records always carry an envelope version marker and are bound to
 * clientID and key through the AAD.
 */
async function encryptValue(value: unknown, aad: Uint8Array<ArrayBuffer>): Promise<string> {
    if (!sessionEncryptionKey) {
        throw new Error("Storage not unlocked. Call unlockWithPassword() first.");
    }

    const iv = crypto.getRandomValues(new Uint8Array(12));
    const encoder = new TextEncoder();
    const data = encoder.encode(JSON.stringify(value));

    const encrypted = await crypto.subtle.encrypt(
        { name: "AES-GCM", iv, additionalData: aad },
        sessionEncryptionKey,
        data
    );

    // Combine IV + encrypted data, then base64 encode.
    // Salt is stored separately in IndexedDB, not with the encrypted data.
    return encodeEnvelope(iv, encrypted);
}

/**
 * Decrypt a value using AES-GCM with the session key.
 * Versioned records require AAD. Legacy records (no envelope marker) were
 * encrypted without AAD and are only accepted for migration.
 */
async function decryptValue(
    encryptedValue: string,
    aad: Uint8Array<ArrayBuffer> | null
): Promise<unknown> {
    try {
        const { body, versioned } = splitEnvelope(encryptedValue);
        const encryptedArray = new Uint8Array(Storage.base64ToArrayBuffer(body));

        if (encryptedArray.length < 13) {
            throw new Error(`Encrypted data too short: need at least 13 bytes (12 IV + 1 ciphertext), got ${encryptedArray.length}`);
        }

        const iv = encryptedArray.slice(0, 12);
        const ciphertext = encryptedArray.slice(12);

        if (!sessionEncryptionKey) {
            throw new Error("Storage not unlocked. Call unlockWithPassword() first.");
        }
        const decryptionKey = sessionEncryptionKey;

        let decrypted: ArrayBuffer;
        if (versioned) {
            if (!aad) {
                throw new Error("Versioned record is missing its AAD");
            }
            decrypted = await crypto.subtle.decrypt(
                { name: "AES-GCM", iv, additionalData: aad },
                decryptionKey,
                ciphertext
            );
        } else {
            // Legacy record written before AAD binding; migrate on load.
            decrypted = await crypto.subtle.decrypt(
                { name: "AES-GCM", iv },
                decryptionKey,
                ciphertext
            );
        }

        const decoder = new TextDecoder();
        return JSON.parse(decoder.decode(decrypted));
    } catch (error) {
        console.error("[EncryptedStorage] Decryption failed:", error);
        throw error;
    }
}

/**
 * Check if storage is currently unlocked
 */
export function isUnlocked(): boolean {
    return isUnlockedFlag;
}

/**
 * Required authentication modes
 */
export const RequiredAuthMode = {
    UNLOCKED: 'unlocked',              // Already unlocked in session
    PASSWORD: 'password',               // Requires password entry
    PASSWORDLESS: 'passwordless',      // Requires passwordless unlock
    CHOOSE: 'choose',                  // User must choose (first time)
} as const;
export type RequiredAuthMode = typeof RequiredAuthMode[keyof typeof RequiredAuthMode];

/**
 * Auto-unlock based on stored auth scheme.
 * Returns:
 *   RequiredAuthMode.UNLOCKED - if already unlocked
 *   RequiredAuthMode.PASSWORDLESS - if passwordless mode is set and successfully unlocked
 *   RequiredAuthMode.PASSWORD - if password mode is set (requires manual password entry)
 *   RequiredAuthMode.CHOOSE - if no auth scheme is set (show both options)
 */
export async function getRequiredAuthMode(): Promise<RequiredAuthMode> {
    // Already unlocked
    if (isUnlockedFlag) {
        return RequiredAuthMode.UNLOCKED;
    }

    const authScheme = getAuthScheme();

    // Auto-unlock passwordless
    if (authScheme === AuthScheme.PASSWORDLESS) {
        try {
            await unlockPasswordless();
            return RequiredAuthMode.UNLOCKED;
        } catch (error) {
            console.error("[EncryptedStorage] Passwordless auto-unlock failed:", error);
            return RequiredAuthMode.PASSWORDLESS;
        }
    }

    // Password mode requires manual input
    if (authScheme === AuthScheme.PASSWORD) {
        return RequiredAuthMode.PASSWORD;
    }

    // No scheme set - show choose screen
    return RequiredAuthMode.CHOOSE;
}

/**
 * Get the stored authentication scheme ("password", "passwordless", or null if not set).
 */
export function getAuthScheme(): string | null {
    return localStorage.getItem("__EncryptedStorage_AuthScheme__");
}

/**
 * Check if passwordless mode is available (i.e., has been used before).
 */
export function hasPasswordlessMode(): boolean {
    return getAuthScheme() === "passwordless";
}

/**
 * Check if password mode is available (i.e., has been used before).
 */
export function hasPasswordMode(): boolean {
    return getAuthScheme() === "password";
}

/**
 * Get the current session salt (needed for storing with encrypted data)
 */
export function getSessionSalt(): Uint8Array | null {
    return sessionSalt;
}

/**
 * A failing OS keychain must not abort pairing or lose the value. The desktop
 * keychain can be locked, mid-unlock, or (gnome-keyring) crash while the
 * prompt is open; every operation degrades to the encrypted IndexedDB store.
 */
function warnKeychainFallback(operation: string, error: unknown): void {
    console.warn(
        `[EncryptedStorage] OS keychain ${operation} failed; using encrypted storage instead: `
        + getErrorMessage(error)
    );
}

/**
 * Save encrypted base64 data to IndexedDB (or the OS keychain on desktop)
 */
export async function saveBase64(clientID: string, key: string, value: unknown): Promise<boolean> {
    if ((await resolveKeyStoreMode()) === "keychain" && isKeychainKey(key)) {
        try {
            const { invoke } = await import("@tauri-apps/api/core");
            // JSON, not String(): an object used to be stored as
            // "[object Object]" and the original value was unrecoverable.
            const encoded = JSON.stringify(value) ?? "null";
            await invoke("secret_set", { key: `${clientID}/${key}`, value: encoded });
            // Clean up any stale fallback copy in IndexedDB after keychain write succeeds.
            try {
                await Storage.deleteBase64(clientID, key);
            } catch {
                // Best-effort cleanup
            }
            return true;
        } catch (error) {
            warnKeychainFallback("write", error);
        }
    }
    const encryptedValue = await encryptValue(value, makeRecordAad(clientID, key));
    return Storage.saveBase64(clientID, key, encryptedValue);
}

/**
 * Load and decrypt base64 data from IndexedDB (or the OS keychain on desktop)
 * Uses the session key (derived at unlock time).
 */
export async function loadBase64(clientID: string, key: string): Promise<unknown | null> {
    if ((await resolveKeyStoreMode()) === "keychain" && isKeychainKey(key)) {
        try {
            const { invoke } = await import("@tauri-apps/api/core");
            const value = decodeKeychainValue(
                await invoke<string | null>("secret_get", { key: `${clientID}/${key}` })
            );
            // A miss is not final: the value may have been written while the
            // keychain was locked and therefore landed in encrypted storage.
            if (value !== null) return value;
        } catch (error) {
            // A read that fails while the keychain is locked looks exactly
            // like "never paired"; try the encrypted copy before saying that.
            warnKeychainFallback("read", error);
        }
    }
    try {
        const storedValue = await Storage.loadBase64(clientID, key);

        if (storedValue === null) {
            return null;
        }

        if (!sessionEncryptionKey) {
            throw new Error("Storage not unlocked. Call unlockWithPassword() first.");
        }

        const aad = makeRecordAad(clientID, key);
        const { versioned } = splitEnvelope(storedValue);
        const value = await decryptValue(storedValue, aad);
        if (!versioned) {
            try {
                const migrated = await encryptValue(value, aad);
                await Storage.saveBase64(clientID, key, migrated);
            } catch (error) {
                console.warn("[EncryptedStorage] Failed to migrate legacy record:", getErrorMessage(error));
            }
        }
        return value;
    } catch (error) {
        console.error("[EncryptedStorage] Failed to decrypt key " + key + ":", getErrorMessage(error));
        return null;
    }
}

/**
 * Delete a specific key from a client's encrypted data in IndexedDB (or the OS keychain on desktop)
 */
export async function deleteBase64(clientID: string, key: string): Promise<boolean> {
    let deletedKeychain = false;
    let keychainFailed = false;
    if ((await resolveKeyStoreMode()) === "keychain" && isKeychainKey(key)) {
        try {
            const { invoke } = await import("@tauri-apps/api/core");
            deletedKeychain = await invoke<boolean>("secret_delete", { key: `${clientID}/${key}` });
        } catch (error) {
            keychainFailed = true;
            warnKeychainFallback("delete", error);
        }
    }
    // Always clean up any fallback copy in IndexedDB as well.
    let deletedIndexedDb = false;
    try {
        deletedIndexedDb = await Storage.deleteBase64(clientID, key);
    } catch (error) {
        console.warn("[EncryptedStorage] Failed to delete encrypted copy:", getErrorMessage(error));
    }
    // A keychain delete that failed leaves the secret in place even though the
    // fallback copy is gone, so do not report success.
    if (keychainFailed) return false;
    return deletedKeychain || deletedIndexedDb;
}

/**
 * Check if device keys exist
 */
export async function keyExists(clientID: string): Promise<boolean> {
    if ((await resolveKeyStoreMode()) === "keychain") {
        // Any stored key material for this device counts as "paired"
        const selfKey = await loadBase64(clientID, "SelfPublicKey");
        return selfKey !== null;
    }
    return Storage.keyExists(clientID);
}

/**
 * Key material this build treats as keychain-resident.
 */
export function isKeychainBackedKey(key: string): boolean {
    return isKeychainKey(key);
}

/**
 * Export utilities from Storage
 */
export const arrayBufferToBase64 = Storage.arrayBufferToBase64;
export const base64ToArrayBuffer = Storage.base64ToArrayBuffer;
export const base64urlToArrayBuffer = Storage.base64urlToArrayBuffer;
export const openDB = Storage.openDB;
