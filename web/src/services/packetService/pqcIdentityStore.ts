/**
 * Suite-2 identity storage, split into a pending and a committed slot.
 *
 * A re-pair overwrites the local ML-DSA identity, but the board only accepts a
 * new label while it is in pairing mode. Writing the new identity straight over
 * the committed one meant a re-pair attempt that the board rejected
 * (PEER_UNKNOWN) destroyed the registration that still worked. Every attempt
 * therefore lands in the pending slot first; only a verified PONG may promote
 * it, and a rejected attempt drops it while the committed identity survives.
 *
 * The pending seed is written last: if the process dies between the two writes
 * the pending pair is not mistaken for a complete one.
 */

import { deleteBase64, loadBase64, saveBase64 } from "../localSecurity/EncryptedStorage";
import {
    base64ToBytes,
    bytesToBase64,
    generateIdentity,
    parseIdentityPackage,
    type IdentityKeys,
} from "./v3";

export const COMMITTED_SEED_KEY = "PqcIdentitySeed";
export const COMMITTED_BOARD_KEY = "BoardIdentity";
export const PENDING_SEED_KEY = "PqcIdentitySeedPending";
export const PENDING_BOARD_KEY = "BoardIdentityPending";

export interface LoadedPqcIdentity {
    identity: IdentityKeys;
    boardPackage: Uint8Array;
    /** True when the loaded pair is an unconfirmed pairing attempt. */
    pending: boolean;
}

async function readString(clientID: string, key: string): Promise<string | null> {
    const value = await loadBase64(clientID, key);
    return typeof value === "string" ? value : null;
}

/**
 * True when a suite-2 identity is stored, committed or still pending. A
 * pending attempt counts: the next connection must present that label so the
 * board can accept it (fresh install) or reject it and let us discard it.
 */
export async function hasStoredPqcIdentity(clientID: string): Promise<boolean> {
    return (await readString(clientID, PENDING_SEED_KEY)) !== null
        || (await readString(clientID, COMMITTED_SEED_KEY)) !== null;
}

/**
 * Generate a new identity and write it to the pending slot. Never touches the
 * committed keys, so an attempt the board does not accept leaves the working
 * registration intact.
 */
export async function createPendingPqcIdentity(
    clientID: string,
    boardPackage: Uint8Array
): Promise<IdentityKeys> {
    parseIdentityPackage(boardPackage); // reject malformed reads before storing
    const seed = crypto.getRandomValues(new Uint8Array(32));
    const identity = generateIdentity(seed);
    // Drop any earlier attempt before its board package can start disagreeing
    // with a seed written by a failed run, then write board first and seed
    // last so a crash never leaves a complete-looking pending pair.
    await deleteBase64(clientID, PENDING_SEED_KEY);
    await saveBase64(clientID, PENDING_BOARD_KEY, bytesToBase64(boardPackage));
    await saveBase64(clientID, PENDING_SEED_KEY, bytesToBase64(seed));
    return identity;
}

/**
 * Load the identity the next handshake must present: the pending pair when a
 * pairing attempt is in flight, otherwise the committed one.
 */
export async function loadPqcIdentityForHandshake(clientID: string): Promise<LoadedPqcIdentity> {
    const pendingSeed = await readString(clientID, PENDING_SEED_KEY);
    const usePending = pendingSeed !== null;
    const seedB64 = usePending ? pendingSeed : await readString(clientID, COMMITTED_SEED_KEY);
    const boardB64 = await readString(
        clientID,
        usePending ? PENDING_BOARD_KEY : COMMITTED_BOARD_KEY
    );
    if (seedB64 === null || boardB64 === null) {
        throw new Error("Stored suite-2 identity is missing");
    }
    const seed = base64ToBytes(seedB64);
    const boardPackage = base64ToBytes(boardB64);
    parseIdentityPackage(boardPackage);
    return { identity: generateIdentity(seed), boardPackage, pending: usePending };
}

/**
 * Promote the pending pair after the board proved it accepts it (PONG verified
 * the session key). Returns false when there was nothing to promote, which is
 * the normal reconnect path.
 */
export async function commitPendingPqcIdentity(clientID: string): Promise<boolean> {
    const seedB64 = await readString(clientID, PENDING_SEED_KEY);
    const boardB64 = await readString(clientID, PENDING_BOARD_KEY);
    if (seedB64 === null) return false;
    if (boardB64 === null) {
        throw new Error("Pending suite-2 identity is incomplete");
    }
    await saveBase64(clientID, COMMITTED_SEED_KEY, seedB64);
    await saveBase64(clientID, COMMITTED_BOARD_KEY, boardB64);
    // Seed first: a crash between the deletes leaves a board-only pending
    // record, which no loader mistakes for an attempt.
    await deleteBase64(clientID, PENDING_SEED_KEY);
    await deleteBase64(clientID, PENDING_BOARD_KEY);
    return true;
}

/** Drop a pairing attempt the board did not accept; the committed pair stays. */
export async function discardPendingPqcIdentity(clientID: string): Promise<void> {
    await deleteBase64(clientID, PENDING_SEED_KEY);
    await deleteBase64(clientID, PENDING_BOARD_KEY);
}

/** Drop every suite-2 identity, committed and pending. */
export async function clearStoredPqcIdentity(clientID: string): Promise<void> {
    await deleteBase64(clientID, COMMITTED_SEED_KEY);
    await deleteBase64(clientID, COMMITTED_BOARD_KEY);
    await deleteBase64(clientID, PENDING_SEED_KEY);
    await deleteBase64(clientID, PENDING_BOARD_KEY);
    await deleteBase64(clientID, "IdentityScheme");
}
