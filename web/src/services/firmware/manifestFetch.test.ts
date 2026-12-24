import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { ml_dsa65 } from "@noble/post-quantum/ml-dsa.js";

import {
  canonicalManifestBytes,
  sha256Hex,
  type FirmwareManifest,
} from "./manifest";
import { loadServedManifest, recordInstalledFirmwareTag } from "./manifestFetch";

// A throwaway signing key: the pinned release key's secret is not in the repo.
const seed = Uint8Array.from({ length: 32 }, (_, i) => (i * 13 + 5) & 0xff);
const keys = ml_dsa65.keygen(seed);
const b64 = (bytes: Uint8Array) => btoa(String.fromCharCode(...bytes));

const manifest: FirmwareManifest = {
  version: 1,
  tag: "fw-v1.2.3",
  boards: [
    {
      board: "4MB_MBEDTLS_LED48",
      file: "ToothBridgeFirmware_4MB_MBEDTLS_LED48.bin",
      label: "4MB MBEDTLS LED48",
      flashSize: "4MB",
      size: 4096,
      sha256: "0".repeat(64),
    },
  ],
};

const goodSignature = b64(ml_dsa65.sign(canonicalManifestBytes(manifest), keys.secretKey));

async function testKey() {
  return {
    algorithm: "ML-DSA-65",
    publicKey: b64(keys.publicKey),
    sha256: await sha256Hex(keys.publicKey),
  };
}

/** A fetch that resolves to `payload` with the given transport outcome. */
function stubFetch(payload: unknown, init: { ok?: boolean; status?: number } = {}) {
  return (async () => ({
    ok: init.ok ?? true,
    status: init.status ?? 200,
    json: async () => payload,
  })) as unknown as typeof fetch;
}

const load = async (payload: unknown, init?: { ok?: boolean; status?: number }) =>
  loadServedManifest(stubFetch(payload, init), undefined, await testKey());

const signManifest = (doc: FirmwareManifest) =>
  b64(ml_dsa65.sign(canonicalManifestBytes(doc), keys.secretKey));

async function loadSigned(doc: FirmwareManifest, options?: { allowDowngrade?: boolean }) {
  return loadServedManifest(
    stubFetch({ ...doc, signature: signManifest(doc) }),
    undefined,
    await testKey(),
    options,
  );
}

function memoryStorage() {
  const store = new Map<string, string>();
  return {
    getItem: (key: string) => store.get(key) ?? null,
    setItem: (key: string, value: string) => { store.set(key, String(value)); },
    removeItem: (key: string) => { store.delete(key); },
    clear: () => store.clear(),
  };
}

describe("loadServedManifest", () => {
  beforeEach(() => {
    vi.stubGlobal("localStorage", memoryStorage());
  });

  afterEach(() => {
    vi.unstubAllGlobals();
  });

  it("accepts a correctly signed manifest", async () => {
    const result = await load({ ...manifest, signature: goodSignature });
    expect(result.trust).toBe("ok");
    if (result.trust === "ok") expect(result.manifest.tag).toBe("fw-v1.2.3");
  });

  it("reports a network failure as unavailable, not as a rejected signature", async () => {
    // The B11-O6 defect: an offline laptop showed the red "Signature rejected"
    // badge, which reads as "the firmware source may be tampered with".
    const fetchImpl = (async () => {
      throw new TypeError("Failed to fetch");
    }) as unknown as typeof fetch;
    const result = await loadServedManifest(fetchImpl);
    expect(result.trust).toBe("unavailable");
  });

  it("reports a non-200 response as unavailable", async () => {
    const result = await load({}, { ok: false, status: 503 });
    expect(result.trust).toBe("unavailable");
    expect(result).toMatchObject({ error: expect.stringContaining("503") });
  });

  it("reports unparseable JSON as unavailable", async () => {
    const fetchImpl = (async () => ({
      ok: true,
      status: 200,
      json: async () => {
        // e.g. a proxy returning an HTML error page with status 200.
        throw new SyntaxError("Unexpected token < in JSON");
      },
    })) as unknown as typeof fetch;
    const result = await loadServedManifest(fetchImpl);
    expect(result.trust).toBe("unavailable");
  });

  it("reports a missing signature as rejected", async () => {
    const result = await load({ ...manifest });
    expect(result.trust).toBe("rejected");
    expect(result).toMatchObject({ error: expect.stringContaining("no signature") });
  });

  it("reports a schema violation as rejected", async () => {
    const result = await load({ ...manifest, signature: goodSignature, tag: "fw-v1/hotfix" });
    expect(result.trust).toBe("rejected");
    expect(result).toMatchObject({ error: expect.stringContaining("invalid tag") });
  });

  it("reports a bad signature as rejected", async () => {
    const result = await load({ ...manifest, signature: b64(new Uint8Array(3309).fill(7)) });
    expect(result.trust).toBe("rejected");
    expect(result).toMatchObject({ error: expect.stringContaining("does not verify") });
  });

  it("reports a truncated signature as rejected", async () => {
    const result = await load({ ...manifest, signature: goodSignature.slice(0, 40) });
    expect(result.trust).toBe("rejected");
  });

  it("reports a signed but edited manifest as rejected", async () => {
    const edited = { ...manifest, boards: [{ ...manifest.boards[0], size: 4097 }] };
    const result = await load({ ...edited, signature: goodSignature });
    expect(result.trust).toBe("rejected");
  });

  it("does not raise the installed floor just by loading a manifest", async () => {
    const result = await loadSigned(manifest);
    expect(result.trust).toBe("ok");
    expect(localStorage.getItem("__ToothBridge_InstalledFirmwareTag__")).toBeNull();

    recordInstalledFirmwareTag("not-a-firmware-tag");
    expect(localStorage.getItem("__ToothBridge_InstalledFirmwareTag__")).toBeNull();
  });

  it("rejects a signed manifest older than the installed firmware", async () => {
    recordInstalledFirmwareTag("fw-v1.3.0");
    const result = await loadSigned(manifest);
    expect(result).toMatchObject({ trust: "rejected", rollback: true });
    expect(result).toMatchObject({ error: expect.stringContaining("rollback rejected") });
  });

  it("allows an explicit downgrade override without changing the floor", async () => {
    recordInstalledFirmwareTag("fw-v1.3.0");
    const result = await loadSigned(manifest, { allowDowngrade: true });
    expect(result.trust).toBe("ok");
    expect(localStorage.getItem("__ToothBridge_InstalledFirmwareTag__")).toBe("fw-v1.3.0");
  });

  it("accepts a manifest equal to or newer than the installed firmware", async () => {
    recordInstalledFirmwareTag("fw-v1.2.3");
    expect((await loadSigned(manifest)).trust).toBe("ok");
    expect((await loadSigned({ ...manifest, tag: "fw-v1.2.4" })).trust).toBe("ok");
  });

  it("orders prerelease tags by semver and ignores build metadata", async () => {
    recordInstalledFirmwareTag("fw-v1.2.3");
    expect(await loadSigned({ ...manifest, tag: "fw-v1.2.3-rc1" })).toMatchObject({
      trust: "rejected",
      rollback: true,
    });

    recordInstalledFirmwareTag("fw-v1.2.3-rc.10");
    expect(await loadSigned({ ...manifest, tag: "fw-v1.2.3-rc.2" })).toMatchObject({
      trust: "rejected",
      rollback: true,
    });
    expect((await loadSigned({ ...manifest, tag: "fw-v1.2.3-rc.10" })).trust).toBe("ok");

    recordInstalledFirmwareTag("fw-v1.2.3");
    expect((await loadSigned({ ...manifest, tag: "fw-v1.2.3+build.9" })).trust).toBe("ok");
  });

  it("lowers the floor when an approved older image is recorded as installed", async () => {
    recordInstalledFirmwareTag("fw-v1.3.0");
    recordInstalledFirmwareTag("fw-v1.2.3");
    expect(localStorage.getItem("__ToothBridge_InstalledFirmwareTag__")).toBe("fw-v1.2.3");
    expect((await loadSigned(manifest)).trust).toBe("ok");
  });
});
