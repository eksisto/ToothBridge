import { beforeEach, describe, expect, it, vi } from "vitest";

const h = vi.hoisted(() => ({
    keychain: new Map<string, string>(),
    idb: new Map<string, string>(),
    // Commands that should fail, e.g. a locked or crashed keyring daemon.
    failing: new Set<string>(),
}));

vi.mock("argon2-wasm-esm", () => ({
    default: { ArgonType: { Argon2id: 2 }, hash: vi.fn() },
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

async function freshStorage() {
    vi.resetModules();
    const storage = await import("./EncryptedStorage");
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
