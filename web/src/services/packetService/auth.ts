// Decide what the AUTH packet carries, without touching the transport.
//
// A stored suite-2 identity selects the ML-DSA label and cryptoSuite=2;
// otherwise a stored P-256 key asks for the v2 hybrid handshake and old
// firmware ignores the field. Kept out of BLEContext so a load failure has a
// test of its own: swallowing it used to leave the UI on "verifying" forever,
// because no AUTH meant no CHALLENGE and no failure reply either.
//
// Errors from the loaders propagate unchanged; the caller reports them with
// failV3().

export type AuthPayload =
    | { kind: "pqc"; label: string }
    | { kind: "legacy"; publicKey: string }
    | { kind: "none" };

export interface AuthPayloadSources {
    hasPqcIdentity: () => Promise<boolean>;
    /** Load the suite-2 identity and return its pairing label. */
    loadPqcIdentityLabel: () => Promise<string>;
    /** Read SelfPublicKey; anything but a non-empty string means "no pairing". */
    loadLegacyPublicKey: () => Promise<unknown>;
}

export async function chooseAuthPayload(sources: AuthPayloadSources): Promise<AuthPayload> {
    if (await sources.hasPqcIdentity()) {
        return { kind: "pqc", label: await sources.loadPqcIdentityLabel() };
    }
    const stored = await sources.loadLegacyPublicKey();
    if (typeof stored === "string" && stored.length > 0) {
        return { kind: "legacy", publicKey: stored };
    }
    return { kind: "none" };
}
