// Loading the served firmware manifest, with the failure modes kept apart
// (FIX PLAN PH-13 / B11-O6).
//
// The update panel used to label every load failure "Signature rejected". That
// turns an offline laptop, a 404 or a proxy that strips `/firmware/**` into a
// security event: a red badge, the raw English error, and a disabled board
// picker with no way to retry short of closing the dialog.
//
// The distinction that matters:
//
//   unavailable — we could not obtain a candidate document at all (network
//                 error, non-200, not JSON). Nothing was judged. Offer a retry.
//   rejected    — we obtained a document and it failed the checks: wrong shape,
//                 bad signature, missing signature. This is the only case where
//                 "the firmware source is not what it claims" is a fair reading.
//
// The same split exists at build time in web/scripts/fetch-firmware.mjs, which
// keeps the previous files for a transport failure and only exits 1 for a
// VerificationError.

import {
  MANIFEST_FILE,
  PINNED_FIRMWARE_KEY,
  validateManifest,
  verifyManifestSignature,
  type FirmwareManifest,
  type FirmwarePublicKey,
} from "./manifest";

/** Written by fetch-firmware.mjs next to the signed fields. */
export interface ServedManifest extends FirmwareManifest {
  signature: string;
}

export type ManifestLoadResult =
  | { trust: "ok"; manifest: FirmwareManifest }
  | { trust: "unavailable"; error: string }
  | { trust: "rejected"; error: string; rollback?: true };

export type ManifestTrust = ManifestLoadResult["trust"];

function describe(error: unknown): string {
  return error instanceof Error ? error.message : String(error);
}

const INSTALLED_FIRMWARE_TAG_STORAGE_KEY = "__ToothBridge_InstalledFirmwareTag__";

interface ParsedFirmwareTag {
  core: [number, number, number];
  prerelease: string[] | null;
}

function parseFirmwareTag(tag: string): ParsedFirmwareTag | null {
  const m =
    /^fw-v(\d+)\.(\d+)\.(\d+)(?:[-.]([0-9A-Za-z.-]+))?(?:\+[0-9A-Za-z.-]+)?$/.exec(tag);
  if (!m) return null;
  return {
    core: [Number(m[1]), Number(m[2]), Number(m[3])],
    prerelease: m[4] ? m[4].split(".") : null,
  };
}

function comparePrereleaseIdentifiers(a: string, b: string): number {
  const aNumeric = /^\d+$/.test(a);
  const bNumeric = /^\d+$/.test(b);
  if (aNumeric && bNumeric) {
    const an = a.replace(/^0+(?=\d)/, "");
    const bn = b.replace(/^0+(?=\d)/, "");
    if (an.length !== bn.length) return an.length - bn.length;
    return an < bn ? -1 : an > bn ? 1 : 0;
  }
  if (aNumeric) return -1;
  if (bNumeric) return 1;
  return a < b ? -1 : a > b ? 1 : 0;
}

function compareFirmwareTags(a: string, b: string): number | null {
  const va = parseFirmwareTag(a);
  const vb = parseFirmwareTag(b);
  if (!va || !vb) return null;
  for (let i = 0; i < 3; i++) {
    if (va.core[i] !== vb.core[i]) return va.core[i] - vb.core[i];
  }
  if (!va.prerelease && !vb.prerelease) return 0;
  if (!va.prerelease) return 1;
  if (!vb.prerelease) return -1;
  const len = Math.min(va.prerelease.length, vb.prerelease.length);
  for (let i = 0; i < len; i++) {
    const cmp = comparePrereleaseIdentifiers(va.prerelease[i], vb.prerelease[i]);
    if (cmp !== 0) return cmp;
  }
  return va.prerelease.length - vb.prerelease.length;
}

function readInstalledFirmwareTag(): string | null {
  try {
    return typeof localStorage !== "undefined"
      ? localStorage.getItem(INSTALLED_FIRMWARE_TAG_STORAGE_KEY)
      : null;
  } catch {
    return null;
  }
}

/**
 * Record the tag of a signed firmware image that was just flashed
 * successfully. Loading or merely viewing a manifest must not raise the floor:
 * a later signed rollback would otherwise be rejected forever.
 */
export function recordInstalledFirmwareTag(tag: string): void {
  if (!parseFirmwareTag(tag)) return;
  try {
    if (typeof localStorage !== "undefined") {
      localStorage.setItem(INSTALLED_FIRMWARE_TAG_STORAGE_KEY, tag);
    }
  } catch {
    // Ignore storage unavailability; rollback protection degrades to off.
  }
}

/**
 * Fetch and verify the manifest served next to the app.
 *
 * `fetchImpl` is injected so the branching can be tested without a server. The
 * request uses `cache: "no-store"`: a stale manifest would point at binaries a
 * newer release replaced.
 *
 * `publicKey` defaults to the pinned release key; tests pass their own.
 * `allowDowngrade` lets the caller accept a signed manifest older than the
 * installed floor after an explicit user confirmation.
 */
export async function loadServedManifest(
  fetchImpl: typeof fetch,
  url: string = `/firmware/${MANIFEST_FILE}`,
  publicKey: FirmwarePublicKey = PINNED_FIRMWARE_KEY,
  options?: { allowDowngrade?: boolean },
): Promise<ManifestLoadResult> {
  let response: Response;
  try {
    response = await fetchImpl(url, { cache: "no-store" });
  } catch (error) {
    return { trust: "unavailable", error: describe(error) };
  }
  if (!response.ok) {
    return { trust: "unavailable", error: `Failed to load firmware list (${response.status})` };
  }

  let served: unknown;
  try {
    served = await response.json();
  } catch (error) {
    return { trust: "unavailable", error: describe(error) };
  }
  if (typeof served !== "object" || served === null) {
    return { trust: "rejected", error: "Firmware list is not an object" };
  }
  const signature = (served as { signature?: unknown }).signature;
  if (typeof signature !== "string" || signature.length === 0) {
    // The document loaded but carries no signature: this is a manifest-level
    // rejection, not a transport problem — do not offer a retry that cannot help.
    return { trust: "rejected", error: "Firmware list carries no signature" };
  }

  let manifest: FirmwareManifest;
  try {
    manifest = validateManifest(served);
  } catch (error) {
    return { trust: "rejected", error: describe(error) };
  }
  try {
    await verifyManifestSignature(manifest, signature, publicKey);
  } catch (error) {
    return { trust: "rejected", error: describe(error) };
  }
  if (!options?.allowDowngrade) {
    const floorTag = readInstalledFirmwareTag();
    if (floorTag) {
      const cmp = compareFirmwareTags(manifest.tag, floorTag);
      if (cmp !== null && cmp < 0) {
        return {
          trust: "rejected",
          rollback: true,
          error: `Firmware rollback rejected: ${manifest.tag} is older than installed floor ${floorTag}`,
        };
      }
    }
  }
  return { trust: "ok", manifest };
}
