// Picking the release whose firmware the app embeds (docs/PQC.md "发布资产签名").
//
// Firmware and desktop releases use different tag prefixes (fw-v* / app-v*, see
// .github/workflows). The build script cannot use `releases/latest`: it returns
// whichever of the two was published last, and a desktop release carries no
// signed manifest. Walking the release list for the first fw-v* match keeps the
// build reading a release that has one.
//
// Lives in src/ rather than next to web/scripts/fetch-firmware.mjs so vitest can
// cover it; the script runs under plain Node and is outside the test include.

/** Firmware releases: signed binaries plus manifest.json (firmware-release.yml). */
export const FIRMWARE_TAG_PREFIX = "fw-v";

/** Desktop releases: deb/rpm bundles, no manifest (desktop-release.yml). */
export const APP_TAG_PREFIX = "app-v";

export interface ReleaseAssetSummary {
    name: string;
    browser_download_url: string;
}

/** The subset of the GitHub release object this module reads. */
export interface ReleaseSummary {
    tag_name: string;
    draft?: boolean;
    prerelease?: boolean;
    assets?: ReleaseAssetSummary[];
}

/**
 * A draft is skipped on purpose: drafts are not visible to clients that hold no
 * write token, so embedding one would publish a build pointing at assets nobody
 * else can download.
 *
 * A prerelease is skipped for a different reason: it is readable by everyone,
 * but it is not a release the maintainers consider shippable. Without this
 * check a `fw-v2.0.0-rc1` published with `--prerelease` would be picked as the
 * newest firmware and baked into the next app build.
 */
export function isFirmwareRelease(release: ReleaseSummary | null | undefined): boolean {
    if (!release || typeof release.tag_name !== "string") return false;
    if (release.draft) return false;
    if (release.prerelease) return false;
    return release.tag_name.startsWith(FIRMWARE_TAG_PREFIX);
}

/** One page of the release API, newest first, so the first match is the newest. */
export function pickFirmwareRelease(releases: ReleaseSummary[]): ReleaseSummary | undefined {
    return releases.find(isFirmwareRelease);
}
