import { describe, expect, it } from "vitest";

import {
    APP_TAG_PREFIX,
    FIRMWARE_TAG_PREFIX,
    isFirmwareRelease,
    pickFirmwareRelease,
    type ReleaseSummary,
} from "./releases";

function release(tag_name: string, overrides: Partial<ReleaseSummary> = {}): ReleaseSummary {
    return { tag_name, assets: [], ...overrides };
}

describe("firmware release selection", () => {
    it("uses distinct tag prefixes for firmware and app releases", () => {
        expect(FIRMWARE_TAG_PREFIX).toBe("fw-v");
        expect(APP_TAG_PREFIX).toBe("app-v");
        expect(FIRMWARE_TAG_PREFIX.startsWith(APP_TAG_PREFIX)).toBe(false);
        expect(APP_TAG_PREFIX.startsWith(FIRMWARE_TAG_PREFIX)).toBe(false);
    });

    it("accepts fw-v tags", () => {
        expect(isFirmwareRelease(release("fw-v1.2.3"))).toBe(true);
        expect(isFirmwareRelease(release("fw-v0.0.1-test"))).toBe(true);
    });

    it("rejects app releases and bare v tags", () => {
        expect(isFirmwareRelease(release("app-v1.2.3"))).toBe(false);
        expect(isFirmwareRelease(release("v1.2.3"))).toBe(false);
        expect(isFirmwareRelease(release("firmware"))).toBe(false);
    });

    it("rejects drafts, which clients without a write token cannot see", () => {
        expect(isFirmwareRelease(release("fw-v1.2.3", { draft: true }))).toBe(false);
    });

    it("rejects prereleases, which are readable but not shippable", () => {
        // `gh release create --prerelease` is one flag away; a `-rc` tag that
        // leaked into the app would ship an unverified firmware.
        expect(isFirmwareRelease(release("fw-v2.0.0-rc1", { prerelease: true }))).toBe(false);
        expect(isFirmwareRelease(release("fw-v1.2.3", { prerelease: false }))).toBe(true);
    });

    it("skips a newer prerelease and returns the newest stable one", () => {
        const list = [
            release("fw-v2.0.0-rc1", { prerelease: true }),
            release("fw-v1.4.0"),
            release("fw-v1.3.0"),
        ];
        expect(pickFirmwareRelease(list)?.tag_name).toBe("fw-v1.4.0");
    });

    it("rejects entries without a tag name", () => {
        expect(isFirmwareRelease(undefined)).toBe(false);
        expect(isFirmwareRelease(null)).toBe(false);
        expect(isFirmwareRelease({} as ReleaseSummary)).toBe(false);
    });

    it("skips newer app releases and returns the newest firmware release", () => {
        const list = [
            release("app-v2.0.0"),
            release("app-v1.9.0"),
            release("fw-v1.4.0"),
            release("fw-v1.3.0"),
        ];
        expect(pickFirmwareRelease(list)?.tag_name).toBe("fw-v1.4.0");
    });

    it("returns nothing when a page holds no firmware release", () => {
        const list = [release("app-v2.0.0"), release("v1.0.0")];
        expect(pickFirmwareRelease(list)).toBeUndefined();
        expect(pickFirmwareRelease([])).toBeUndefined();
    });
});
