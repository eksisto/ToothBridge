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
  | { trust: "rejected"; error: string };

export type ManifestTrust = ManifestLoadResult["trust"];

function describe(error: unknown): string {
  return error instanceof Error ? error.message : String(error);
}

/**
 * Fetch and verify the manifest served next to the app.
 *
 * `fetchImpl` is injected so the branching can be tested without a server. The
 * request uses `cache: "no-store"`: a stale manifest would point at binaries a
 * newer release replaced.
 *
 * `publicKey` defaults to the pinned release key; tests pass their own.
 */
export async function loadServedManifest(
  fetchImpl: typeof fetch,
  url: string = `/firmware/${MANIFEST_FILE}`,
  publicKey: FirmwarePublicKey = PINNED_FIRMWARE_KEY,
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
  return { trust: "ok", manifest };
}
