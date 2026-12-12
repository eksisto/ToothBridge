// Two-level attribution for a connection that could not become `ready`.
//
// `status` alone was too coarse: every suite-2 failure collapsed into
// `handshakeFailed`, every VERIFY failure into `mismatch`, and the UI could only
// offer one sentence. A failure now carries:
//
//   - `category`, which decides the user-facing message and the offered action;
//   - `step`, a unique id for the branch that failed, so a single log line
//     points at the exact call site.
//
// The step -> category mapping lives here instead of at the call sites, which
// keeps a category from drifting away from its branch and lets the test assert
// that every id is used exactly once in BLEContext.
//
// Kept out of BLEContext so the rules are testable without a provider.

/** How the user has to react. One category maps to one message + one next step. */
export type FailureCategory =
  | "commitment-mismatch"
  | "handshake-fragment"
  | "handshake-timeout"
  | "verify-timeout"
  | "decrypt-failed"
  | "key-load-failed"
  | "board-identity-changed"
  | "mtu-too-small"
  // Log-only: a plaintext write failed before a suite was chosen.
  | "link-error";

/**
 * Categories that can occupy the context's `failure` slot and are rendered.
 *
 * Two categories stay out of it: a wrong pairing code is logged only because
 * the pairing dialog owns that error and the link stays usable, and a plaintext
 * write failure is logged only because it never reaches a failure state.
 */
export type UiFailureCategory = Exclude<
  FailureCategory,
  "commitment-mismatch" | "link-error"
>;

/**
 * Metadata allowed next to a failure. Same whitelist as the diagnostics log:
 * counts, lengths and a short reason from a known branch — never key material,
 * user input or a raw packet.
 */
export interface FailureDetail {
  len?: number;
  mtu?: number;
  caps?: number;
  /** Short reason from a known branch; whitespace is folded out of the log. */
  reason?: string;
}

/** What a call site produced, including log-only steps. */
export interface FailureRecord {
  category: FailureCategory;
  step: FailureStep;
  detail?: FailureDetail;
}

/** What the context stores and the UI renders; log-only steps are excluded. */
export interface ConnectionFailure {
  category: UiFailureCategory;
  step: ReportedFailureStep;
  detail?: FailureDetail;
}

/**
 * Every fatal branch of the handshake, plus the log-only ones.
 *
 * Ids are `<suite>.<direction>.<what failed>`. Change an id only together with
 * the branch it names: the id is the only handle a log reader gets.
 */
export const FAILURE_STEPS = {
  // --- suite 2 (pure-PQC)
  "v3.tx.auth.no_stored_identity": "key-load-failed",
  "v3.start.no_transport": "handshake-timeout",
  "v3.start.mtu_too_small": "mtu-too-small",
  "v3.rx.board_identity.read_failed": "handshake-timeout",
  "v3.rx.board_identity.missing": "board-identity-changed",
  "v3.tx.client_identity.failed": "handshake-fragment",
  "v3.tx.client_identity.mtu_rejected": "mtu-too-small",
  "v3.rx.board_message_timeout": "handshake-timeout",
  "v3.rx.board_fragment_too_small": "mtu-too-small",
  "v3.complete.state_missing": "handshake-fragment",
  "v3.complete.board_identity_missing": "handshake-fragment",
  "v3.complete.board_identity_changed": "board-identity-changed",
  "v3.tx.kem_ct_client_sig.failed": "handshake-fragment",
  "v3.tx.kem_ct_client_sig.mtu_rejected": "mtu-too-small",
  "v3.rx.fragment.rejected": "handshake-fragment",
  "v3.rx.kem_pub.bad_length": "handshake-fragment",
  "v3.rx.board_sig.bad_length": "handshake-fragment",
  "v3.rx.unexpected_message": "handshake-fragment",
  "v3.rx.decode_failed": "handshake-fragment",
  "v3.rx.unhandled_action": "handshake-fragment",
  "v3.rx.decrypt_failed": "decrypt-failed",
  "v3.rx.board_report_mtu_too_small": "mtu-too-small",
  "v3.rx.peer_unknown.identity_unrecognized": "board-identity-changed",
  "v3.rx.peer_unknown.legacy_label": "board-identity-changed",

  // --- hybrid v2
  "v2.start.prepare_failed": "key-load-failed",
  "v2.rx.kem_pub_timeout": "handshake-timeout",
  "v2.rx.missing_state": "handshake-fragment",
  "v2.tx.kem_ct.failed": "handshake-fragment",
  "v2.rx.fragment.rejected": "handshake-fragment",
  "v2.rx.unexpected_message": "handshake-fragment",
  "v2.rx.kem_pub_decrypt_failed": "decrypt-failed",
  "v2.rx.unsupported_suite": "board-identity-changed",
  "v2.rx.decrypt_failed": "decrypt-failed",

  // --- VERIFY/PONG, written straight to `mismatch`
  "verify.timeout": "verify-timeout",
  "verify.key_load_failed": "key-load-failed",
  "verify.decrypt_failed": "decrypt-failed",

  // --- plaintext writes (AUTH, pairing label, v1 public key), before a suite
  "handshake.tx.plaintext_mtu_rejected": "mtu-too-small",
  "handshake.tx.plaintext_failed": "link-error",

  // --- logged but never rendered: the dialog shows this, the link stays up
  "pair.commitment_mismatch": "commitment-mismatch",
} as const satisfies Record<string, FailureCategory>;

export type FailureStep = keyof typeof FAILURE_STEPS;

/** Steps whose category can be published to the context and rendered. */
type StepsFor<C extends FailureCategory> = {
  [K in FailureStep]: (typeof FAILURE_STEPS)[K] extends C ? K : never;
}[FailureStep];

export type ReportedFailureStep = StepsFor<UiFailureCategory>;

/** Which banner actions are worth offering for a category. */
export interface FailureGuidance {
  retryVerify: boolean;
  reconnect: boolean;
  repair: boolean;
}

/**
 * Actions follow the category, not the status: retrying VERIFY on a key
 * mismatch only produces a second mismatch, and re-pairing cannot fix an MTU.
 */
export const FAILURE_GUIDANCE: Record<UiFailureCategory, FailureGuidance> = {
  "handshake-fragment": { retryVerify: false, reconnect: true, repair: false },
  "handshake-timeout": { retryVerify: false, reconnect: true, repair: false },
  "verify-timeout": { retryVerify: true, reconnect: false, repair: true },
  "decrypt-failed": { retryVerify: false, reconnect: false, repair: true },
  "key-load-failed": { retryVerify: false, reconnect: false, repair: true },
  "board-identity-changed": { retryVerify: false, reconnect: false, repair: true },
  "mtu-too-small": { retryVerify: false, reconnect: false, repair: false },
};

/** Build the record for a known step; the category comes from the table. */
export function connectionFailure(step: FailureStep, detail?: FailureDetail): FailureRecord {
  return detail
    ? { category: FAILURE_STEPS[step], step, detail }
    : { category: FAILURE_STEPS[step], step };
}

/**
 * Same record, narrowed for the context. Callers pass a `ReportedFailureStep`,
 * so the cast can only narrow a step the table already marks as renderable.
 */
export function reportedFailure(
  step: ReportedFailureStep,
  detail?: FailureDetail,
): ConnectionFailure {
  return connectionFailure(step, detail) as ConnectionFailure;
}

/**
 * One line per failure, greppable by `step` and safe to paste into a report.
 * Known fields keep their order so two runs of the same branch diff cleanly.
 */
export function formatFailure(failure: FailureRecord): string {
  const parts = [`category=${failure.category}`, `step=${failure.step}`];
  const detail = failure.detail;
  if (detail) {
    for (const key of ["reason", "len", "mtu", "caps"] as const) {
      const value = detail[key];
      if (value === undefined) continue;
      // Fold whitespace: the reason is free text from an error message and must
      // not split the line (a log reader treats each line as one event).
      parts.push(`${key}=${typeof value === "string" ? value.replace(/\s+/g, "_") : value}`);
    }
  }
  return `[failure] ${parts.join(" ")}`;
}
