import { beforeEach, describe, expect, it, vi } from "vitest";

const h = vi.hoisted(() => {
    const argon2Hash = (pass: string, salt: string | Uint8Array): Uint8Array => {
        const out = new Uint8Array(32);
        const saltBytes = typeof salt === "string" ? new TextEncoder().encode(salt) : salt;
        for (let i = 0; i < out.length; i++) {
            out[i] = (pass.charCodeAt(i % Math.max(1, pass.length)) ^ saltBytes[i % saltBytes.length] ^ i) & 0xff;
        }
        return out;
    };
    return {
        keychain: new Map<string, string>(),
        idb: new Map<string, string>(),
        // Commands that should fail, e.g. a locked or crashed keyring daemon.
        failing: new Set<string>(),
        argon2Hash,
    };
});

vi.mock("argon2-wasm-esm", () => ({
    default: {
        ArgonType: { Argon2id: 2 },
        hash: async (opts: { pass: string; salt: string | Uint8Array }) => ({
            hash: h.argon2Hash(opts.pass, opts.salt),
        }),
    },
}));

vi.mock("../transport", () => ({
    isTauriHost: () => true,
}));

vi.mock("@tauri-apps/api/core", () => ({
    invoke: vi.fn(async (command: string, args?: Record<string, unknown>) => {
        const key = args?.key as string | undefined;
        switch (command) {
            case "secret_available":
                return true;
            case "secret_set":
                if (h.failing.has("secret_set")) {
                    throw "keychain write failed: DBus error: Message recipient disconnected";
                }
                h.keychain.set(key!, args!.value as string);
                return undefined;
            case "secret_get":
                if (h.failing.has("secret_get")) {
                    throw "keychain read failed: Secrets.Unavailable";
                }
                return h.keychain.get(key!) ?? null;
            case "secret_delete":
                if (h.failing.has("secret_delete")) {
                    throw "keychain delete failed: keyring locked";
                }
                return h.keychain.delete(key!);
            default:
                throw new Error(`unexpected invoke: ${command}`);
        }
    }),
}));

vi.mock("../Storage", () => ({
    STORE_NAME: "kv",
    saveBase64: async (clientID: string, key: string, value: string) => {
        h.idb.set(`${clientID}/${key}`, value);
        return true;
    },
    loadBase64: async (clientID: string, key: string) =>
        h.idb.get(`${clientID}/${key}`) ?? null,
    deleteBase64: async (clientID: string, key: string) =>
        h.idb.delete(`${clientID}/${key}`),
    keyExists: async (clientID: string) =>
        [...h.idb.keys()].some((entry) => entry.startsWith(`${clientID}/`)),
    base64ToArrayBuffer: (base64: string) =>
        Uint8Array.from(Buffer.from(base64, "base64")).buffer,
    arrayBufferToBase64: (buffer: ArrayBuffer) =>
        Buffer.from(new Uint8Array(buffer)).toString("base64"),
    base64urlToArrayBuffer: (base64url: string) =>
        Uint8Array.from(Buffer.from(base64url, "base64url")).buffer,
    openDB: async () => {
        throw new Error("IndexedDB is not used by these tests");
    },
    deleteDatabase: async () => {},
}));

async function freshModule() {
    vi.resetModules();
    return await import("./EncryptedStorage");
}

async function freshStorage() {
    const storage = await freshModule();
    await storage.unlockPasswordless();
    return storage;
}

beforeEach(() => {
    const local = new Map<string, string>();
    vi.stubGlobal("localStorage", {
        getItem: (key: string) => local.get(key) ?? null,
        setItem: (key: string, value: string) => { local.set(key, String(value)); },
        removeItem: (key: string) => { local.delete(key); },
        clear: () => local.clear(),
    });
    h.keychain.clear();
    h.idb.clear();
    h.failing.clear();
});

describe("keychain-backed storage", () => {
    it("keeps key material in the keychain and round-trips it as JSON", async () => {
        const storage = await freshStorage();

        await storage.saveBase64("aa:bb", "SelfPublicKey", "BAAA...");
        expect(h.keychain.get("aa:bb/SelfPublicKey")).toBe('"BAAA..."');
        expect(h.idb.size).toBe(0);

        await expect(storage.loadBase64("aa:bb", "SelfPublicKey")).resolves.toBe("BAAA...");
    });

    it("reads pre-JSON keychain values unchanged", async () => {
        const storage = await freshStorage();
        h.keychain.set("aa:bb/sharedSecret", "legacy+base64+value==");

        await expect(storage.loadBase64("aa:bb", "sharedSecret")).resolves.toBe("legacy+base64+value==");
    });

    it("routes non-key values to encrypted storage even in keychain mode", async () => {
        const storage = await freshStorage();
        const index = [{ id: "one" }, { id: "two" }];

        // Duckyscript data used to go to the keychain, where String(value)
        // stored "[object Object]" and destroyed the content.
        await storage.saveBase64("duckyscript-scripts", "scripts-index", index);

        expect(h.keychain.size).toBe(0);
        expect(h.idb.size).toBe(1);
        await expect(storage.loadBase64("duckyscript-scripts", "scripts-index")).resolves.toEqual(index);
    });

    it("round-trips Duckyscript saves through the storage split", async () => {
        await freshStorage();
        const ducky = await import("../duckyscript/DuckyscriptService");

        const first = await ducky.saveScript("one", "STRING alpha");
        const second = await ducky.saveScript("two", "STRING beta");

        const listed = await ducky.listScripts();
        expect(listed.map((script) => script.id)).toEqual([first.id, second.id]);

        // Second save of the same script used to throw in updateScriptsIndex
        // because listScripts returned the "[object Object]" string.
        await expect(ducky.saveScript("one", "STRING gamma", first.id)).resolves.toBeTruthy();
        const reloaded = await ducky.loadScript(first.id);
        expect(reloaded?.content).toBe("STRING gamma");

        // The index survives a second read -> filter -> write cycle.
        await ducky.deleteScript(second.id);
        await expect(ducky.listScripts()).resolves.toHaveLength(1);
    });
});

describe("keychain failure fallback", () => {
    it("degrades a failed keychain write to encrypted storage", async () => {
        const storage = await freshStorage();
        h.failing.add("secret_set");

        await expect(storage.saveBase64("aa:bb", "SelfPublicKey", "BAAA...")).resolves.toBe(true);
        expect(h.keychain.size).toBe(0);
        expect(h.idb.get("aa:bb/SelfPublicKey")).toBeTruthy();

        // Even after the keychain recovers, the value written during the
        // outage must still be readable (keychain miss -> encrypted copy).
        h.failing.delete("secret_set");
        await expect(storage.loadBase64("aa:bb", "SelfPublicKey")).resolves.toBe("BAAA...");
    });

    it("falls back to the encrypted copy when the keychain read fails", async () => {
        const storage = await freshStorage();
        h.failing.add("secret_set");
        await storage.saveBase64("aa:bb", "sharedSecret", "secret-value");
        h.failing.clear();
        h.failing.add("secret_get");

        // The pairing must not be judged "unpaired" just because the keyring
        // is locked at startup.
        await expect(storage.loadBase64("aa:bb", "sharedSecret")).resolves.toBe("secret-value");
    });

    it("removes the stale encrypted fallback after a keychain write succeeds", async () => {
        const storage = await freshStorage();
        h.idb.set("aa:bb/SelfPublicKey", "stale-encrypted-copy");

        await expect(storage.saveBase64("aa:bb", "SelfPublicKey", "fresh")).resolves.toBe(true);

        expect(h.keychain.get("aa:bb/SelfPublicKey")).toBe('"fresh"');
        expect(h.idb.has("aa:bb/SelfPublicKey")).toBe(false);
    });

    it("deletes the keychain entry and any encrypted fallback copy", async () => {
        const storage = await freshStorage();
        await storage.saveBase64("aa:bb", "sharedSecret", "secret-value");
        h.idb.set("aa:bb/sharedSecret", "stale-encrypted-copy");

        await expect(storage.deleteBase64("aa:bb", "sharedSecret")).resolves.toBe(true);

        expect(h.keychain.has("aa:bb/sharedSecret")).toBe(false);
        expect(h.idb.has("aa:bb/sharedSecret")).toBe(false);
    });

    it("reports failure when the keychain delete fails", async () => {
        const storage = await freshStorage();
        h.keychain.set("aa:bb/SelfPublicKey", '"value"');
        h.failing.add("secret_delete");

        await expect(storage.deleteBase64("aa:bb", "SelfPublicKey")).resolves.toBe(false);
        expect(h.keychain.has("aa:bb/SelfPublicKey")).toBe(true);
    });
});

describe("password policy", () => {
    it("rejects a first-time password shorter than the minimum", async () => {
        const storage = await freshModule();

        await expect(storage.unlockWithPassword("short")).rejects.toBeInstanceOf(storage.PasswordTooShortError);
        expect(localStorage.getItem("__EncryptedStorage_ValidationToken__")).toBeNull();
        expect(storage.isUnlocked()).toBe(false);
    });

    it("accepts a first-time password of the minimum length", async () => {
        const storage = await freshModule();

        await expect(storage.unlockWithPassword("12345678")).resolves.toEqual({ success: true });
        expect(storage.isUnlocked()).toBe(true);
    });

    it("waits longer after repeated wrong-password attempts", async () => {
        const storage = await freshModule();
        await storage.unlockWithPassword("correct horse battery");
        storage.lock();

        const firstStart = Date.now();
        await expect(storage.unlockWithPassword("wrong password")).rejects.toBeInstanceOf(
            storage.IncorrectPasswordError
        );
        expect(Date.now() - firstStart).toBeGreaterThanOrEqual(200);

        const secondStart = Date.now();
        await expect(storage.unlockWithPassword("wrong password")).rejects.toBeInstanceOf(
            storage.IncorrectPasswordError
        );
        expect(Date.now() - secondStart).toBeGreaterThanOrEqual(450);

        await expect(storage.unlockWithPassword("correct horse battery")).resolves.toEqual({ success: true });
    });
});

describe("keychain key list", () => {
    it("covers the device key material and nothing else", async () => {
        const storage = await freshStorage();
        for (const key of [
            "SelfPublicKey",
            "sharedSecret",
            "PeerPublicKey",
            "PqcIdentitySeed",
            "PqcIdentitySeedPending",
            "BoardIdentity",
            "BoardIdentityPending",
            "IdentityScheme",
            "LabelScheme",
        ]) {
            expect(storage.isKeychainBackedKey(key)).toBe(true);
        }
        for (const key of ["scripts-index", "script-123", "settings", "content"]) {
            expect(storage.isKeychainBackedKey(key)).toBe(false);
        }
    });
});

async function derivePasswordKey(password: string, salt: Uint8Array): Promise<CryptoKey> {
    const raw = h.argon2Hash(password, salt);
    return crypto.subtle.importKey("raw", new Uint8Array(raw), { name: "AES-GCM" }, false, ["encrypt", "decrypt"]);
}

async function derivePasswordlessKeyLegacy(): Promise<CryptoKey> {
    const keyMaterial = await crypto.subtle.importKey(
        "raw",
        new TextEncoder().encode("insecure-key"),
        "HKDF",
        false,
        ["deriveKey"]
    );
    return crypto.subtle.deriveKey(
        {
            name: "HKDF",
            hash: "SHA-256",
            salt: new TextEncoder().encode("toothpaste-salt"),
            info: new TextEncoder().encode("toothpaste-encryption-v1"),
        },
        keyMaterial,
        { name: "AES-GCM", length: 256 },
        false,
        ["encrypt", "decrypt"]
    );
}

async function encryptLegacyRecord(key: CryptoKey, value: unknown): Promise<string> {
    const iv = crypto.getRandomValues(new Uint8Array(12));
    const data = new TextEncoder().encode(JSON.stringify(value));
    const encrypted = await crypto.subtle.encrypt({ name: "AES-GCM", iv }, key, data);
    const result = new Uint8Array(iv.length + encrypted.byteLength);
    result.set(iv);
    result.set(new Uint8Array(encrypted), iv.length);
    return Buffer.from(result).toString("base64");
}

describe("legacy record migration and AAD binding", () => {
    it("migrates legacy no-AAD records to the versioned AAD format", async () => {
        const storage = await freshStorage();
        const legacyValue = [{ id: "one" }];
        const legacyCipher = await encryptLegacyRecord(await derivePasswordlessKeyLegacy(), legacyValue);
        h.idb.set("duckyscript-scripts/scripts-index", legacyCipher);

        await expect(storage.loadBase64("duckyscript-scripts", "scripts-index")).resolves.toEqual(legacyValue);

        const migrated = h.idb.get("duckyscript-scripts/scripts-index");
        expect(migrated).toBeDefined();
        expect(migrated).not.toBe(legacyCipher);
        expect(migrated).toMatch(/^v1:/);
        // The migrated record still decrypts on a subsequent load.
        await expect(storage.loadBase64("duckyscript-scripts", "scripts-index")).resolves.toEqual(legacyValue);
    });

    it("binds records to clientID and key through AAD", async () => {
        const storage = await freshStorage();
        await storage.saveBase64("client-a", "scripts-index", ["secret"]);

        const stored = h.idb.get("client-a/scripts-index");
        expect(stored).toMatch(/^v1:/);
        h.idb.set("client-b/scripts-index", stored!);
        h.idb.set("client-a/other-key", stored!);

        await expect(storage.loadBase64("client-b", "scripts-index")).resolves.toBeNull();
        await expect(storage.loadBase64("client-a", "other-key")).resolves.toBeNull();
    });

    it("migrates a legacy validation token and rejects records encrypted with the old hardcoded key", async () => {
        vi.resetModules();
        const storage = await import("./EncryptedStorage");

        const masterSalt = new Uint8Array(16).fill(7);
        localStorage.setItem("__EncryptedStorage_MasterSalt__", Buffer.from(masterSalt).toString("base64"));
        const passwordKey = await derivePasswordKey("correct horse battery", masterSalt);

        const legacyToken = await encryptLegacyRecord(passwordKey, {
            timestamp: Date.now(),
            challenge: "password_validated",
        });
        localStorage.setItem("__EncryptedStorage_ValidationToken__", legacyToken);

        const legacyPasswordRecord = await encryptLegacyRecord(passwordKey, ["old script"]);
        h.idb.set("duckyscript-scripts/scripts-index", legacyPasswordRecord);
        const legacyInsecureRecord = await encryptLegacyRecord(
            await derivePasswordlessKeyLegacy(),
            { leaked: true }
        );
        h.idb.set("duckyscript-scripts/insecure", legacyInsecureRecord);

        await expect(storage.unlockWithPassword("correct horse battery")).resolves.toEqual({ success: true });

        const migratedToken = localStorage.getItem("__EncryptedStorage_ValidationToken__");
        expect(migratedToken).toMatch(/^v1:/);
        expect(migratedToken).not.toBe(legacyToken);

        await expect(storage.loadBase64("duckyscript-scripts", "scripts-index")).resolves.toEqual(["old script"]);
        expect(h.idb.get("duckyscript-scripts/scripts-index")).toMatch(/^v1:/);

        // The removed passwordless fallback must not decrypt hardcoded-key records.
        await expect(storage.loadBase64("duckyscript-scripts", "insecure")).resolves.toBeNull();

        // The rewritten validation token verifies on a later unlock with the same password.
        storage.lock();
        await expect(storage.unlockWithPassword("correct horse battery")).resolves.toEqual({ success: true });
    });
});
