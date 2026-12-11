import { describe, expect, it, vi } from "vitest";

import { chooseAuthPayload } from "./auth";

const noIdentity = () => Promise.resolve(false);
const noLegacyKey = () => Promise.resolve(null);

describe("chooseAuthPayload", () => {
    it("uses the suite-2 label when an ML-DSA identity is stored", async () => {
        const load = vi.fn(async () => "label-from-identity");
        await expect(chooseAuthPayload({
            hasPqcIdentity: async () => true,
            loadPqcIdentityLabel: load,
            loadLegacyPublicKey: noLegacyKey,
        })).resolves.toEqual({ kind: "pqc", label: "label-from-identity" });
        expect(load).toHaveBeenCalledTimes(1);
    });

    it("falls back to the stored P-256 key with cryptoSuite 1", async () => {
        await expect(chooseAuthPayload({
            hasPqcIdentity: noIdentity,
            loadPqcIdentityLabel: async () => {
                throw new Error("must not load a missing suite-2 identity");
            },
            loadLegacyPublicKey: async () => "BAAAP256...",
        })).resolves.toEqual({ kind: "legacy", publicKey: "BAAAP256..." });
    });

    it("reports none when nothing is stored", async () => {
        await expect(chooseAuthPayload({
            hasPqcIdentity: noIdentity,
            loadPqcIdentityLabel: async () => "unused",
            loadLegacyPublicKey: async () => undefined,
        })).resolves.toEqual({ kind: "none" });
    });

    it("surfaces a stored-identity failure instead of swallowing it", async () => {
        // A corrupt BoardIdentity/seed used to make sendAuth log and return,
        // leaving the UI on "verifying" with no packet sent.
        const failure = new Error("Stored suite-2 identity is missing");
        await expect(chooseAuthPayload({
            hasPqcIdentity: async () => true,
            loadPqcIdentityLabel: async () => {
                throw failure;
            },
            loadLegacyPublicKey: noLegacyKey,
        })).rejects.toBe(failure);
    });
});
