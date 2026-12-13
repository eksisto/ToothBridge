import { describe, expect, it } from "vitest";

import {
    ACK_TIMEOUT_MS,
    BEGIN_TIMEOUT_MS,
    FORMAT_TIMEOUT_MS,
    STORE_TIMEOUT_BASE_MS,
    STORE_TIMEOUT_PER_MB_MS,
    storeTimeoutMs,
} from "./timeouts";

const MB = 1_048_576;

describe("storeTimeoutMs", () => {
    it("covers the measured write rate with headroom", () => {
        // docs/FILE_TRANSFER.md measured 15.97 s/MB to store a 1 MB file.
        const measuredSecondsPerMb = 15.97;
        for (const megabytes of [1, 2, 4, 8]) {
            const budget = storeTimeoutMs(megabytes * MB) / 1000;
            expect(budget).toBeGreaterThan(megabytes * measuredSecondsPerMb * 1.4);
        }
    });

    it("no longer fails a file at the advertised maxFile", () => {
        // FILE_CAPS on a 2 MB-PSRAM SuperMini reports maxFile = 1.83 MB; the
        // fixed 30 s budget extrapolated to 28.9 s and was breached as soon as
        // the storage layer got slower.
        const budget = storeTimeoutMs(1_830_000);
        expect(budget / 1000).toBeGreaterThan(28.9 * 1.3);
    });

    it("keeps small files on a short budget", () => {
        expect(storeTimeoutMs(1)).toBe(STORE_TIMEOUT_BASE_MS + STORE_TIMEOUT_PER_MB_MS);
        expect(storeTimeoutMs(MB)).toBe(STORE_TIMEOUT_BASE_MS + STORE_TIMEOUT_PER_MB_MS);
    });

    it("rounds the megabyte term up, never down", () => {
        expect(storeTimeoutMs(MB + 1)).toBe(STORE_TIMEOUT_BASE_MS + 2 * STORE_TIMEOUT_PER_MB_MS);
        expect(storeTimeoutMs(2 * MB)).toBe(STORE_TIMEOUT_BASE_MS + 2 * STORE_TIMEOUT_PER_MB_MS);
        expect(storeTimeoutMs(3 * MB)).toBe(STORE_TIMEOUT_BASE_MS + 3 * STORE_TIMEOUT_PER_MB_MS);
        expect(storeTimeoutMs(3 * MB + 1)).toBe(STORE_TIMEOUT_BASE_MS + 4 * STORE_TIMEOUT_PER_MB_MS);
    });

    it("grows monotonically with size", () => {
        let previous = 0;
        for (const size of [0, 1, 1024, MB, 2 * MB, 6 * MB]) {
            const budget = storeTimeoutMs(size);
            expect(budget).toBeGreaterThanOrEqual(previous);
            previous = budget;
        }
    });

    it("falls back to the base budget for nonsense input", () => {
        for (const value of [0, -1, Number.NaN, Number.POSITIVE_INFINITY]) {
            expect(storeTimeoutMs(value)).toBe(STORE_TIMEOUT_BASE_MS);
        }
    });

    it("keeps the begin and ack timeouts small and explicit", () => {
        // Control-plane waits stay short: the firmware answers BEGIN and every
        // 8th chunk from the packet task, not from the flash write.
        expect(BEGIN_TIMEOUT_MS).toBe(5_000);
        expect(ACK_TIMEOUT_MS).toBe(5_000);
        expect(STORE_TIMEOUT_BASE_MS).toBeGreaterThan(BEGIN_TIMEOUT_MS);
    });

    it("gives a secure erase room to run for minutes", () => {
        // CMD38 over a full card is not bounded by file size; the firmware only
        // answers after it mounts the new volume.
        expect(FORMAT_TIMEOUT_MS).toBeGreaterThanOrEqual(10 * 60_000);
    });
});
