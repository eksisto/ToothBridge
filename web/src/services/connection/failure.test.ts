// Guards the two-level attribution in services/connection/failure.ts:
// a unique, registered `step` per branch, a category that has copy in both
// locales, and actions that follow the category rather than the status.
//
// The BLEContext source is imported as text: the point of a step id is that it
// appears at exactly one call site, which only a source scan can prove. The
// scan is textual, so it does not see a step passed through a variable or a
// template string — every call site must spell the id as a literal.

import { describe, expect, expectTypeOf, it } from "vitest";

import source from "../../context/BLEContext.tsx?raw";
import en from "../../locales/en/translation.json";
import zhCN from "../../locales/zh-CN/translation.json";
import {
    connectionFailure,
    FAILURE_GUIDANCE,
    FAILURE_STEPS,
    formatFailure,
} from "./failure";
import type {
    ConnectionFailure,
    FailureCategory,
    FailureDetail,
    FailureStep,
    ReportedFailureStep,
} from "./failure";

const CATEGORIES: FailureCategory[] = [
    "commitment-mismatch",
    "handshake-fragment",
    "handshake-timeout",
    "verify-timeout",
    "decrypt-failed",
    "key-load-failed",
    "board-identity-changed",
    "mtu-too-small",
    "link-error",
];

/** Categories that are logged but never rendered: no guidance, no locale copy. */
const LOG_ONLY: FailureCategory[] = ["commitment-mismatch", "link-error"];

const STEP_IDS = Object.keys(FAILURE_STEPS) as FailureStep[];

/** Every literal step handed to an attribution helper, in source order. */
const CALL_SITES = [...source.matchAll(
    /(failV3|failV2|failMtuTooSmall|failConnection|logFailure)\(\s*(?:ConnectionStatus\.[a-zA-Z]+\s*,\s*)?"([a-z0-9._-]+)"/g,
)].map((match) => ({ helper: match[1], step: match[2] }));

const stepsOf = (helper: string) => CALL_SITES
    .filter((call) => call.helper === helper)
    .map((call) => call.step);

const localeHas = (locale: Record<string, unknown>, path: string): boolean => {
    const value = path.split(".").reduce<unknown>(
        (node, key) => (node && typeof node === "object"
            ? (node as Record<string, unknown>)[key]
            : undefined),
        locale,
    );
    return typeof value === "string" && value.trim().length > 0;
};

describe("failure steps", () => {
    it("keeps one registered step per call site", () => {
        const used = CALL_SITES.map((call) => call.step);
        expect(used.length).toBeGreaterThan(0);
        expect(new Set(used).size).toBe(used.length);
    });

    it("uses every registered step exactly once and nothing else", () => {
        expect([...new Set(CALL_SITES.map((call) => call.step))].sort())
            .toEqual([...STEP_IDS].sort());
    });

    it("keeps the branch counts the attribution is built on", () => {
        // 16 fatal suite-2 branches and 9 hybrid ones. The MTU and status
        // helpers are counted separately because they also carry non-handshake
        // branches (a plaintext AUTH write, the pairing dialog).
        expect(stepsOf("failV3")).toHaveLength(16);
        expect(stepsOf("failV2")).toHaveLength(9);
        expect(stepsOf("failMtuTooSmall")).toHaveLength(6);
        expect(stepsOf("logFailure")).toHaveLength(2);
        expect(stepsOf("failConnection")).toEqual([
            "verify.timeout",
            "verify.key_load_failed",
            "v3.complete.board_identity_changed",
            "v3.rx.peer_unknown.identity_unrecognized",
            "v3.rx.peer_unknown.legacy_label",
            "verify.decrypt_failed",
        ]);
    });

    it("writes a failure status only through the attribution helper", () => {
        // The banner renders straight from `failure` and has no status-only
        // fallback, so a setStatus() outside failConnection() would produce a
        // banner-less failure state. The regex only sees a call whose argument
        // is a literal on the same line, so keep those writes on one line.
        const direct = source.match(
            /setStatus\(ConnectionStatus\.(mismatch|handshakeFailed|hostMtuTooSmall|legacyPairing)\)/g,
        ) ?? [];
        expect(direct).toEqual([]);
    });

    it("names steps as dotted branch ids", () => {
        for (const step of STEP_IDS) {
            expect(step).toMatch(/^[a-z0-9]+(\.[a-z0-9_]+)+$/);
        }
    });

    it("derives the category from the table, not from the call site", () => {
        for (const step of STEP_IDS) {
            expect(connectionFailure(step).category).toBe(FAILURE_STEPS[step]);
        }
    });

    it("classifies a wrong pairing code as its own category", () => {
        // A rejected commitment is not a handshake failure: the link stays up
        // and the dialog keeps the typed code, so it must not be grouped with
        // "reconnect" advice.
        const failure = connectionFailure("pair.commitment_mismatch");
        expect(failure.category).toBe("commitment-mismatch");
        expect(failure.category).not.toBe("handshake-fragment");
        expect(failure.category).not.toBe("handshake-timeout");
    });

    it("keeps the log-only categories out of the context slot", () => {
        // The dialog owns a wrong pairing code and the link stays usable, so
        // publishing it would overwrite the reason the link failed (a VERIFY
        // timeout, say) and hide its Retry action. A plaintext write failure
        // never reaches a failure state at all.
        for (const category of LOG_ONLY) {
            expect(Object.keys(FAILURE_GUIDANCE)).not.toContain(category);
            expect(localeHas(zhCN, `failure.${category}.message`)).toBe(false);
            expect(localeHas(en, `failure.${category}.message`)).toBe(false);
        }
    });

    it("covers every category with at least one branch", () => {
        const covered = new Set(Object.values(FAILURE_STEPS));
        expect([...covered].sort()).toEqual([...CATEGORIES].sort());
    });
});

describe("failure guidance", () => {
    it("has guidance for every rendered category", () => {
        const rendered = CATEGORIES.filter((category) => !LOG_ONLY.includes(category));
        expect(Object.keys(FAILURE_GUIDANCE).sort()).toEqual(rendered.sort());
    });

    it("does not offer a re-pair for an MTU limit", () => {
        // Pairing again cannot grow the ATT MTU: the banner has no action.
        expect(FAILURE_GUIDANCE["mtu-too-small"]).toEqual({
            retryVerify: false,
            reconnect: false,
            repair: false,
        });
    });

    it("offers a re-pair, not a retry, when the session key is wrong", () => {
        expect(FAILURE_GUIDANCE["decrypt-failed"].repair).toBe(true);
        expect(FAILURE_GUIDANCE["decrypt-failed"].retryVerify).toBe(false);
    });

    it("offers reconnect advice for an interrupted handshake", () => {
        expect(FAILURE_GUIDANCE["handshake-timeout"].reconnect).toBe(true);
        expect(FAILURE_GUIDANCE["handshake-timeout"].repair).toBe(false);
    });
});

describe("failure types", () => {
    it("keeps log-only steps out of the context slot", () => {
        // Compile-time assertions: tsc is part of the gate, vitest erases them.
        expectTypeOf<"pair.commitment_mismatch">().not.toMatchTypeOf<ReportedFailureStep>();
        expectTypeOf<"handshake.tx.plaintext_failed">().not.toMatchTypeOf<ReportedFailureStep>();
        expectTypeOf<"verify.timeout">().toMatchTypeOf<ReportedFailureStep>();
        expectTypeOf<ConnectionFailure["category"]>().not.toEqualTypeOf<FailureCategory>();
    });
});

describe("failure logging", () => {
    it("writes one ordered, greppable line", () => {
        const detail: FailureDetail = { reason: "no message in progress", len: 20, mtu: 23 };
        const line = formatFailure(connectionFailure("v3.rx.fragment.rejected", detail));
        expect(line).toBe(
            "[failure] category=handshake-fragment step=v3.rx.fragment.rejected"
            + " reason=no_message_in_progress len=20 mtu=23",
        );
        expect(line).not.toContain("\n");
    });

    it("drops detail fields outside the whitelist", () => {
        // TypeScript rejects them at the call site; the runtime check keeps a
        // cast from smuggling an arbitrary payload into a shared log.
        const smuggled = connectionFailure("v3.rx.fragment.rejected", {
            reason: "ok",
            secret: "leak-me",
        } as unknown as FailureDetail);
        const line = formatFailure(smuggled);
        expect(line).toContain("reason=ok");
        expect(line).not.toContain("secret");
        expect(line).not.toContain("leak-me");
    });
});

describe("failure copy", () => {
    it.each(Object.keys(FAILURE_GUIDANCE))("localizes %s in zh-CN and en", (category) => {
        for (const locale of [zhCN, en] as unknown as Record<string, unknown>[]) {
            expect(localeHas(locale, `failure.${category}.message`)).toBe(true);
            expect(localeHas(locale, `failure.${category}.next`)).toBe(true);
        }
    });

    it("labels the expandable branch id in both locales", () => {
        expect(localeHas(zhCN, "failure.diagnostics")).toBe(true);
        expect(localeHas(en, "failure.diagnostics")).toBe(true);
    });

    it("keeps the pairing-code copy for a rejected commitment only", () => {
        // ECDHOverlay uses `ecdh.mismatch` for PairingCodeMismatchError; the
        // connection-level mismatch states now read from `failure.*`.
        expect(localeHas(zhCN, "ecdh.mismatch")).toBe(true);
        expect(localeHas(en, "ecdh.mismatch")).toBe(true);
    });
});
