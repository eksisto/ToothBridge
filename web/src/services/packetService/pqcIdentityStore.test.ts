import { beforeEach, describe, expect, it, vi } from "vitest";

import { bytesToBase64, generateIdentity } from "./v3";
import {
    COMMITTED_BOARD_KEY,
    COMMITTED_SEED_KEY,
    PENDING_BOARD_KEY,
    PENDING_SEED_KEY,
    clearStoredPqcIdentity,
    commitPendingPqcIdentity,
    createPendingPqcIdentity,
    discardPendingPqcIdentity,
    hasStoredPqcIdentity,
    loadPqcIdentityForHandshake,
} from "./pqcIdentityStore";

const h = vi.hoisted(() => ({
    store: new Map<string, string>(),
}));

vi.mock("../localSecurity/EncryptedStorage", () => ({
    saveBase64: async (clientID: string, key: string, value: unknown) => {
        h.store.set(`${clientID}/${key}`, String(value));
        return true;
    },
    loadBase64: async (clientID: string, key: string) =>
        h.store.get(`${clientID}/${key}`) ?? null,
    deleteBase64: async (clientID: string, key: string) =>
        h.store.delete(`${clientID}/${key}`),
}));

const DEVICE = "aa:bb:cc:dd:ee:ff";
const keyOf = (name: string) => `${DEVICE}/${name}`;
const seedB64 = (seed: number) =>
    bytesToBase64(Uint8Array.from({ length: 32 }, (_, i) => (seed + i) & 0xff));

// Valid identity packages for the board side of the pinned value.
const boardA = generateIdentity(Uint8Array.from({ length: 32 }, (_, i) => (0x10 + i) & 0xff)).packageBytes;
const boardB = generateIdentity(Uint8Array.from({ length: 32 }, (_, i) => (0x20 + i) & 0xff)).packageBytes;

beforeEach(() => {
    h.store.clear();
});

describe("pending suite-2 identity", () => {
    it("does not touch the committed pair when a re-pair starts", async () => {
        const committedSeed = seedB64(1);
        const committedBoard = bytesToBase64(boardA);
        h.store.set(keyOf(COMMITTED_SEED_KEY), committedSeed);
        h.store.set(keyOf(COMMITTED_BOARD_KEY), committedBoard);

        await createPendingPqcIdentity(DEVICE, boardB);

        expect(h.store.get(keyOf(COMMITTED_SEED_KEY))).toBe(committedSeed);
        expect(h.store.get(keyOf(COMMITTED_BOARD_KEY))).toBe(committedBoard);
        expect(h.store.get(keyOf(PENDING_SEED_KEY))).toBeDefined();
        expect(h.store.get(keyOf(PENDING_BOARD_KEY))).toBe(bytesToBase64(boardB));
    });

    it("keeps the committed pair when the board rejects the attempt", async () => {
        const committedSeed = seedB64(2);
        const committedBoard = bytesToBase64(boardA);
        h.store.set(keyOf(COMMITTED_SEED_KEY), committedSeed);
        h.store.set(keyOf(COMMITTED_BOARD_KEY), committedBoard);
        await createPendingPqcIdentity(DEVICE, boardB);

        // PEER_UNKNOWN path: drop the attempt, leave the registration alone.
        await discardPendingPqcIdentity(DEVICE);

        expect(h.store.get(keyOf(PENDING_SEED_KEY))).toBeUndefined();
        expect(h.store.get(keyOf(PENDING_BOARD_KEY))).toBeUndefined();
        expect(h.store.get(keyOf(COMMITTED_SEED_KEY))).toBe(committedSeed);
        expect(await hasStoredPqcIdentity(DEVICE)).toBe(true);

        const loaded = await loadPqcIdentityForHandshake(DEVICE);
        expect(loaded.pending).toBe(false);
        expect(bytesToBase64(loaded.identity.seed)).toBe(committedSeed);
        expect(bytesToBase64(loaded.boardPackage)).toBe(committedBoard);
    });

    it("promotes the pending pair after PONG and removes the pending keys", async () => {
        h.store.set(keyOf(COMMITTED_SEED_KEY), seedB64(3));
        h.store.set(keyOf(COMMITTED_BOARD_KEY), bytesToBase64(boardA));
        await createPendingPqcIdentity(DEVICE, boardB);
        const pendingSeed = h.store.get(keyOf(PENDING_SEED_KEY));

        const before = await loadPqcIdentityForHandshake(DEVICE);
        expect(before.pending).toBe(true);
        expect(bytesToBase64(before.identity.seed)).toBe(pendingSeed);
        expect(bytesToBase64(before.boardPackage)).toBe(bytesToBase64(boardB));

        expect(await commitPendingPqcIdentity(DEVICE)).toBe(true);

        expect(h.store.get(keyOf(COMMITTED_SEED_KEY))).toBe(pendingSeed);
        expect(h.store.get(keyOf(COMMITTED_BOARD_KEY))).toBe(bytesToBase64(boardB));
        expect(h.store.get(keyOf(PENDING_SEED_KEY))).toBeUndefined();
        expect(h.store.get(keyOf(PENDING_BOARD_KEY))).toBeUndefined();

        const after = await loadPqcIdentityForHandshake(DEVICE);
        expect(after.pending).toBe(false);
        expect(bytesToBase64(after.identity.seed)).toBe(pendingSeed);
    });

    it("works for a fresh install where only the pending pair exists", async () => {
        await createPendingPqcIdentity(DEVICE, boardB);
        expect(await hasStoredPqcIdentity(DEVICE)).toBe(true);

        expect(await commitPendingPqcIdentity(DEVICE)).toBe(true);
        const loaded = await loadPqcIdentityForHandshake(DEVICE);
        expect(loaded.pending).toBe(false);
        expect(bytesToBase64(loaded.boardPackage)).toBe(bytesToBase64(boardB));
    });

    it("reports nothing to promote on a normal reconnect", async () => {
        h.store.set(keyOf(COMMITTED_SEED_KEY), seedB64(4));
        h.store.set(keyOf(COMMITTED_BOARD_KEY), bytesToBase64(boardA));
        expect(await commitPendingPqcIdentity(DEVICE)).toBe(false);
    });

    it("clears both slots", async () => {
        h.store.set(keyOf(COMMITTED_SEED_KEY), seedB64(5));
        h.store.set(keyOf(COMMITTED_BOARD_KEY), bytesToBase64(boardA));
        await createPendingPqcIdentity(DEVICE, boardB);
        h.store.set(keyOf("IdentityScheme"), "pending");

        await clearStoredPqcIdentity(DEVICE);

        expect(h.store.size).toBe(0);
        expect(await hasStoredPqcIdentity(DEVICE)).toBe(false);
    });
});
