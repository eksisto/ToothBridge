// Build-time firmware download (docs/PQC.md "发布资产签名").
//
// Fetches the newest firmware release, verifies the ML-DSA-65 signature over
// its manifest.json with the pinned public key, downloads every listed binary
// and checks each SHA-256 against the signed manifest. Nothing is written to
// disk until the signature and every hash have passed.
//
// "Newest firmware release" means the newest release tagged fw-v*, not the
// newest release in the repository: desktop releases are tagged app-v* and do
// not carry a manifest, so `releases/latest` would either point at the app
// release or, with a shared tag prefix, at whichever of the two happened to be
// published last.
//
// Output layout (public/firmware/):
//
//   manifest.json         release manifest + a signature field, what the app reads
//   manifest.json.sig     raw signature, for tools/sign_firmware.py verify
//   <tag>/<asset>.bin     verified binaries
//
// Release flow on the publisher side: tools/sign_firmware.py sign produces the
// signed manifest, and the workflow re-verifies the artifacts before creating
// the release (see .github/workflows/firmware-release.yml).
//
// Set GITHUB_TOKEN to avoid the 60 requests/hour unauthenticated rate limit.
// Fails the build in CI (CI env var set); locally it keeps any existing release
// and warns, so `npm run dev` still works offline. Nothing is written on a
// verification failure: a bad signature or hash aborts the whole run.
//
// Offline testing:
//   FIRMWARE_SOURCE_DIR=/tmp/fwtest/out npm run fetch-firmware
// reads manifest.json / manifest.json.sig / *.bin from that directory instead
// of GitHub. The signature and hashes are checked the same way, which makes it
// possible to run the whole pipeline (tools/sign_firmware.py sign → this script
// → UpdateOverlay) without a release.

import { mkdir, rm, writeFile, access, readFile } from "node:fs/promises";
import { join, dirname } from "node:path";
import { fileURLToPath } from "node:url";

import {
    MANIFEST_FILE,
    SIGNATURE_FILE,
    formatPublicKeyFingerprint,
    parseManifest,
    verifyBinary,
    verifyManifestSignature,
} from "../src/services/firmware/manifest.ts";
import {
    FIRMWARE_TAG_PREFIX,
    pickFirmwareRelease,
} from "../src/services/firmware/releases.ts";

const REPO = "eksisto/ToothBridge";
const API = `https://api.github.com/repos/${REPO}`;
const RELEASES_PER_PAGE = 100;
const MAX_RELEASE_PAGES = 5;

const firmwareDir = join(dirname(fileURLToPath(import.meta.url)), "..", "public", "firmware");
const manifestPath = join(firmwareDir, MANIFEST_FILE);

const headers = { Accept: "application/vnd.github+json", "User-Agent": "toothbridge-web-build" };
if (process.env.GITHUB_TOKEN) headers.Authorization = `Bearer ${process.env.GITHUB_TOKEN}`;

class VerificationError extends Error { }

function parseManifestOrFail(text) {
    try {
        return parseManifest(text);
    } catch (err) {
        throw new VerificationError(`Manifest rejected: ${err.message}`);
    }
}

async function fetchText(url, accept) {
    const res = await fetch(url, { headers: accept ? { ...headers, Accept: accept } : headers });
    if (!res.ok) throw new Error(`${url} returned ${res.status} ${res.statusText}`);
    return res.text();
}

async function fetchBytes(url) {
    const res = await fetch(url, { headers: { "User-Agent": headers["User-Agent"] } });
    if (!res.ok) throw new Error(`${url} returned ${res.status} ${res.statusText}`);
    return new Uint8Array(await res.arrayBuffer());
}

// Reads a file from the release's asset set. The signed manifest and its
// signature are published as release assets (see the release workflow), so a
// release without them is not trusted: falling back to a branch URL would move
// the trust anchor to a mutable ref.
async function readReleaseFile(release, tag, name) {
    const asset = release.assets.find((a) => a.name === name);
    if (!asset) {
        throw new VerificationError(`Release ${tag} has no ${name} asset; refusing to flash an unsigned release`);
    }
    return fetchText(asset.browser_download_url, "application/octet-stream");
}

async function main() {
    const localDir = process.env.FIRMWARE_SOURCE_DIR;
    const { tag, manifestText, signatureText, binaryFor } = localDir
        ? await readLocalRelease(localDir)
        : await readGitHubRelease();

    const manifest = parseManifestOrFail(manifestText);
    if (manifest.tag !== tag) {
        throw new VerificationError(`Manifest is for ${manifest.tag} but the release is ${tag}`);
    }
    try {
        await verifyManifestSignature(manifest, signatureText);
    } catch (err) {
        // Without a pinned key there is nothing to check, but a release that
        // ships a signature under a different key must not be trusted silently.
        throw new VerificationError(`Manifest signature rejected: ${err.message}`);
    }
    console.log(`[fetch-firmware] ${tag}: manifest signature verified (key ${formatPublicKeyFingerprint()})`);

    const downloads = [];
    for (const board of manifest.boards) {
        const bytes = await binaryFor(board);
        // A hash or size mismatch is as serious as a bad signature: abort
        // instead of keeping an older manifest around.
        try {
            await verifyBinary(bytes, board);
        } catch (err) {
            throw new VerificationError(err.message);
        }
        downloads.push({ board, bytes });
        console.log(`[fetch-firmware] ${board.file} (${bytes.length} bytes, sha256 ok)`);
    }

    // Start clean so binaries from older releases don't pile up in dist/.
    await rm(firmwareDir, { recursive: true, force: true });
    const tagDir = join(firmwareDir, tag);
    await mkdir(tagDir, { recursive: true });
    for (const { board, bytes } of downloads) {
        await writeFile(join(tagDir, board.file), bytes);
    }

    // The app reads a single JSON document: the signed manifest plus its
    // signature. Both are already verified above; keeping one file keeps the
    // fetch path to /firmware/manifest.json.
    const served = { ...manifest, signature: signatureText.trim() };
    await writeFile(manifestPath, JSON.stringify(served, null, 2) + "\n");
    await writeFile(join(firmwareDir, SIGNATURE_FILE), signatureText.trim() + "\n");
    console.log(`[fetch-firmware] Wrote manifest for ${tag} with ${manifest.boards.length} boards`);
}

async function readLocalRelease(dir) {
    const manifestText = await readFile(join(dir, MANIFEST_FILE), "utf8");
    const signatureText = await readFile(join(dir, SIGNATURE_FILE), "utf8");
    const tag = parseManifestOrFail(manifestText).tag;
    const binaryFor = async (board) => new Uint8Array(await readFile(join(dir, board.file)));
    return { tag, manifestText, signatureText, binaryFor };
}

async function readGitHubRelease() {
    const release = await findNewestFirmwareRelease();
    const tag = release.tag_name;
    const manifestText = await readReleaseFile(release, tag, MANIFEST_FILE);
    const signatureText = await readReleaseFile(release, tag, SIGNATURE_FILE);
    const binaryFor = async (board) => {
        const asset = release.assets.find((a) => a.name === board.file);
        if (!asset) {
            throw new VerificationError(`Release ${tag} has no ${board.file} asset`);
        }
        return fetchBytes(asset.browser_download_url);
    };
    return { tag, manifestText, signatureText, binaryFor };
}

// Pages newest first, so the first firmware release encountered is the newest.
// Without a match on a page, keep walking until the list runs out.
async function findNewestFirmwareRelease() {
    for (let page = 1; page <= MAX_RELEASE_PAGES; page++) {
        const url = `${API}/releases?per_page=${RELEASES_PER_PAGE}&page=${page}`;
        const releases = JSON.parse(await fetchText(url));
        if (!Array.isArray(releases)) {
            throw new Error(`${url} did not return a release list`);
        }
        const firmware = pickFirmwareRelease(releases);
        if (firmware) return firmware;
        if (releases.length < RELEASES_PER_PAGE) break;
    }
    throw new VerificationError(
        `No ${FIRMWARE_TAG_PREFIX}* release found; refusing to fall back to a release without a signed manifest`,
    );
}

main().catch(async (err) => {
    const hasManifest = await access(manifestPath).then(() => true, () => false);
    if (err instanceof VerificationError) {
        // Never fall back to an older manifest here: the whole point is that a
        // tampered release cannot be swapped in.
        console.error(`[fetch-firmware] ${err.message}`);
        process.exit(1);
    }
    if (process.env.CI || !hasManifest) {
        console.error(`[fetch-firmware] ${err.message}`);
        process.exit(1);
    }
    console.warn(`[fetch-firmware] ${err.message} — keeping the existing firmware manifest`);
});
