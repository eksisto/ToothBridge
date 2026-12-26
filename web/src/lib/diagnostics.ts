// Host-side diagnostics: one line per lifecycle, state-transition or invariant
// event. Unlike console.*, these lines are meant to be read after the fact (by
// a developer or an assistant) and to merge with the Rust and firmware logs.
//
// Every line:
//   - starts with the host clock in ISO-8601 UTC with milliseconds, so a board
//     reboot or a Vite hot reload cannot make timestamps run backwards;
//   - carries the active connection session (`s<n>`, assigned by Rust) and the
//     transport instance (`t<n>`), so a WebView log can be joined with the
//     `[ble s<n>]` lines the Rust side writes;
//   - is forwarded to the Rust sink unconditionally on the desktop host. That
//     is the point of this module: `localStorage.debugLog=1` gates developer
//     chatter, not the timeline needed to debug a failed connection.
//
// Fields are whitelisted. Only lengths, counts, MTUs, capability masks, public
// labels, protocol-level reason codes and the device id can be attached;
// objects, typed arrays and unknown keys are dropped, so no user input or key
// material can reach the log file through this path. The device id is the one
// identifier here: without it a failed connect cannot be matched to the Rust
// `connect device=<id>` line, because Rust hands out `s<n>` only on success.
//
// The last 200 lines are kept in memory. That buffer feeds the menu's "copy
// diagnostics" action: `recentDiagnosticsText()` is the only reader, and it
// re-sanitizes every entry before the text leaves the app.

import { isTauriHost } from "../services/transport";

type DiagLevel = "debug" | "info" | "warn" | "error";

const DIAG_FIELD_NAMES = [
    "len",
    "bytes",
    "index",
    "count",
    "mtu",
    "caps",
    "label",
    "source",
    "reason",
    "step",
    "device",
    "active_listeners",
    "expected_session",
    "actual_session",
] as const;

type DiagFieldName = (typeof DIAG_FIELD_NAMES)[number];
type DiagFieldValue = string | number | boolean;
export type DiagFields = Partial<Record<DiagFieldName, DiagFieldValue>>;

export interface DiagEntry {
    /** ISO-8601 UTC at millisecond precision. */
    time: string;
    level: DiagLevel;
    tag: string;
    message: string;
    fields: DiagFields;
    /**
     * The `s<n> t<m>` segment this line was written under. Stored, not looked
     * up: the copy action runs later, and formatting the buffer with the scope
     * of that moment would relabel every earlier line with the current session.
     */
    scope: string;
}

const RING_CAPACITY = 200;
const MAX_FIELD_CHARS = 120;
const MAX_MESSAGE_CHARS = 400;
const TAG_PATTERN = /^[a-z0-9_.-]{1,24}$/;

const ring: DiagEntry[] = [];

// Session id comes from Rust: `ble_connect` assigns it, so both sides share one
// counter even across Vite hot reloads.
let sessionId: number | null = null;
let transportId: number | null = null;
let nextTransportId = 1;

/** Publish the Rust session id for every following line. Null between links. */
export function setDiagnosticSession(id: number | null): void {
    sessionId = id;
}

/**
 * Register a transport instance and make it the current one. Returns the id to
 * pass back to closeDiagnosticTransport(); the id is what `t<n>` prints.
 */
export function openDiagnosticTransport(): number {
    const id = nextTransportId++;
    transportId = id;
    return id;
}

/** Drop the transport scope, but only if a newer instance has not replaced it. */
export function closeDiagnosticTransport(id: number): void {
    if (transportId === id) transportId = null;
}

/** `s3 t2` / `s3` / `t2` / `""` — the segment between `[web` and `]`. */
function diagnosticScope(): string {
    const parts: string[] = [];
    if (sessionId !== null) parts.push(`s${sessionId}`);
    if (transportId !== null) parts.push(`t${transportId}`);
    return parts.join(" ");
}

export function recentDiagnostics(): readonly DiagEntry[] {
    return ring;
}

/**
 * The ring buffer as text for the clipboard, one line per entry.
 *
 * The buffer is re-sanitized here rather than trusted as stored: the copy path
 * leaves the machine by hand, and a bad entry would carry user input or key
 * material out with it. Every value goes through the same whitelist as write
 * time, so a future field name (or a hand-inserted entry) cannot leak through
 * this path. The scope comes from the entry, so a copy after a reconnect still
 * shows each line under the session that produced it.
 */
export function recentDiagnosticsText(): string {
    return recentDiagnostics()
        .map((entry) =>
            formatLine(
                entry.time,
                entry.level,
                entry.tag,
                entry.message,
                sanitizeFields(entry.fields),
                entry.scope,
            ),
        )
        .join("\n");
}

/** Test hook: drop the buffer and the scope counters. */
export function resetDiagnostics(): void {
    ring.length = 0;
    sessionId = null;
    transportId = null;
    nextTransportId = 1;
}

/**
 * Record one diagnostic event and forward it to the Rust sink.
 * Returns the formatted line, which is what the tests assert on.
 */
export function diag(
    level: DiagLevel,
    tag: string,
    message: string,
    fields: DiagFields = {},
): string {
    const line = record(level, tag, message, fields);
    // Both sinks on purpose: the devtools console stays useful while the Rust
    // log file gets the same line. main.tsx recognises a timestamped line and
    // does not forward it a second time through the console bridge.
    writeToConsole(level, line);
    return line;
}

/**
 * Push one entry into the ring and forward its line to the host sink.
 *
 * The ring stores the parts, not the rendered line: the copy action formats
 * again, so a later change to the field whitelist reaches entries that were
 * already buffered.
 */
function record(
    level: DiagLevel,
    tag: string,
    message: string,
    fields: DiagFields,
): string {
    const cleanFields = sanitizeFields(fields);
    const time = timestamp();
    const scope = diagnosticScope();
    const line = formatLine(time, level, tag, message, cleanFields, scope);
    ring.push({
        time,
        level,
        tag: TAG_PATTERN.test(tag) ? tag : "app",
        message: sanitizeMessage(message),
        fields: cleanFields,
        scope,
    });
    if (ring.length > RING_CAPACITY) {
        ring.splice(0, ring.length - RING_CAPACITY);
    }
    forward(line);
    return line;
}

/**
 * Mirror a console.warn/error line into the same sink and the same ring.
 *
 * An uncaught error reaches this path as `console.error`, and that line is
 * often the only one a failure report needs, so it belongs in the copied
 * timeline too. `console.log` stays out: it is behind the debugLog opt-in, and
 * developer chatter would push the timeline out of the 200-line ring.
 */
export function forwardConsole(level: "log" | "warn" | "error", text: string): void {
    if (level === "log") {
        forward(formatLine(timestamp(), level, "console", text, {}));
        return;
    }
    record(level, "console", text, {});
}

/**
 * True for a line this module already produced (and forwarded). main.tsx uses
 * it to keep its console bridge from writing the same event twice.
 */
export function isDiagnosticLine(text: string): boolean {
    return /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z /.test(text);
}

function timestamp(): string {
    return new Date().toISOString();
}

function formatLine(
    time: string,
    level: DiagLevel | "log",
    tag: string,
    message: string,
    fields: DiagFields,
    scope: string = diagnosticScope(),
): string {
    const prefix = scope ? `[web ${scope}]` : `[web]`;
    const segments = [time, prefix, `[${level}]`, `${TAG_PATTERN.test(tag) ? tag : "app"}:`, sanitizeMessage(message)];
    for (const name of DIAG_FIELD_NAMES) {
        const value = fields[name];
        if (value !== undefined) segments.push(`${name}=${value}`);
    }
    return segments.join(" ");
}

// console.warn/error arguments are arbitrary page values, so free-form
// messages go through the same idea as the field whitelist: anything that
// looks like key material is folded out before it reaches the ring or the
// Rust log file.
//
// The key pattern anchors at a token boundary instead of scanning from every
// position: a bare `[A-Za-z0-9_.-]*` prefix made a long alphanumeric run
// O(n^2). The input cap keeps every pass bounded while leaving room past
// MAX_MESSAGE_CHARS so a token straddling the output cut is still redacted
// whole.
const REDACTION_INPUT_CHARS = MAX_MESSAGE_CHARS * 10;
const SENSITIVE_ASSIGNMENT =
    /(^|[^A-Za-z0-9_.-])(["']?)([A-Za-z0-9_.-]*(?:seed|secret|key|token|password|passphrase|private)[A-Za-z0-9_.-]*)\2(\s*[=:]\s*)("[^"]*"|'[^']*'|\S+)/gi;
const BEARER_TOKEN = /\b(Bearer)\s+\S+/gi;
const HEX_BLOB = /\b[0-9a-fA-F]{32,}\b/g;
const BASE64_BLOB = /(^|[^A-Za-z0-9+/=])([A-Za-z0-9+/]{40,}={0,2})(?![A-Za-z0-9+/=])/g;

function redactSecrets(message: string): string {
    return message
        .replace(SENSITIVE_ASSIGNMENT, "$1$2$3$2$4<redacted>")
        .replace(BEARER_TOKEN, "$1 <redacted>")
        .replace(HEX_BLOB, "<redacted>")
        .replace(BASE64_BLOB, "$1<redacted>");
}

function sanitizeMessage(message: string): string {
    // One event per line: newlines and control characters would let a value
    // split the record or rewrite the terminal.
    return redactSecrets(message.slice(0, REDACTION_INPUT_CHARS))
        .replace(/[\u0000-\u001f\u007f]+/g, " ")
        .slice(0, MAX_MESSAGE_CHARS);
}

function sanitizeFields(fields: DiagFields): DiagFields {
    const clean: DiagFields = {};
    for (const name of DIAG_FIELD_NAMES) {
        const value = sanitizeValue(fields[name]);
        if (value !== undefined) clean[name] = value;
    }
    return clean;
}

function sanitizeValue(value: unknown): DiagFieldValue | undefined {
    if (typeof value === "number") {
        return Number.isFinite(value) ? value : undefined;
    }
    if (typeof value === "boolean") {
        return value;
    }
    if (typeof value !== "string") {
        // Uint8Array, objects, errors: never serialized into the log.
        return undefined;
    }
    const folded = value
        .replace(/[\u0000-\u001f\u007f\s]+/g, "_")
        .slice(0, MAX_FIELD_CHARS);
    return folded.length > 0 ? folded : undefined;
}

let hostInvoke: Promise<(command: string, args: Record<string, unknown>) => Promise<unknown>> | null = null;

function writeToConsole(level: DiagLevel | "log", line: string): void {
    if (level === "error") console.error(line);
    else if (level === "warn") console.warn(line);
    else console.log(line);
}

function forward(line: string): void {
    if (!isTauriHost()) return;
    hostInvoke ??= import("@tauri-apps/api/core").then(({ invoke }) => invoke);
    void hostInvoke
        .then((invoke) => invoke("diag_log", { line }))
        .catch(() => {
            // The sink is best-effort: a diagnostics failure must not break the
            // feature it was observing.
        });
}
