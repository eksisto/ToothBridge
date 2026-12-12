// "Copy diagnostics": hand the in-memory ring buffer to the clipboard as text.
//
// The panel behind this action exists because the ring buffer already held the
// timeline — it just had no way out of the app. What is copied is exactly what
// `[web ...]` lines would have written, re-sanitized by the same whitelist that
// guards the file, so the paste is as safe as the log it duplicates.
//
// Kept out of the component so the empty-buffer and clipboard-failure rules are
// testable without a DOM.
//
// Two write paths, because the async API is a WebView-version dependency:
// `navigator.clipboard.writeText` needs the Async Clipboard API and a secure
// context, and it rejects when the page has no user activation. WebKitGTK builds
// that predate the API fall back to a selection copy through
// `document.execCommand("copy")`, which needs neither. Both paths were checked on
// WebKitGTK 2.54 against `tauri://localhost`, the origin a packaged build loads
// (wry registers that scheme as secure, so the page is a secure context).

import { recentDiagnosticsText } from "./diagnostics";

export type CopyResult =
    | { ok: true; lines: number }
    | { ok: false; reason: "empty" | "clipboard" };

/**
 * Copy the buffered lines to the clipboard.
 *
 * Resolves `empty` instead of copying an empty string: a paste that silently
 * inserts nothing looks like the button is broken. A rejected clipboard write
 * (WebKit outside a user gesture, permissions, no async API at all) is reported
 * rather than thrown, so the menu can show the failure where the click happened.
 */
export async function copyDiagnosticsToClipboard(): Promise<CopyResult> {
    const text = recentDiagnosticsText();
    if (text.length === 0) return { ok: false, reason: "empty" };
    if (!(await writeClipboard(text))) return { ok: false, reason: "clipboard" };
    return { ok: true, lines: text.split("\n").length };
}

/** The first path that succeeds wins; `false` means both failed. */
async function writeClipboard(text: string): Promise<boolean> {
    const clipboard = typeof navigator === "undefined" ? undefined : navigator.clipboard;
    if (clipboard && typeof clipboard.writeText === "function") {
        try {
            await clipboard.writeText(text);
            return true;
        } catch {
            // A denied permission or a lost user activation. The selection path
            // below may still succeed, so only report when it also fails.
        }
    }
    return writeWithSelection(text);
}

/**
 * Copy through a temporary selection, for WebViews without the async API.
 *
 * The textarea sits off-screen and transparent: a visible one would flash and
 * move the menu under the pointer the user just clicked. It is removed again on
 * every path, including the throw from `execCommand`.
 */
function writeWithSelection(text: string): boolean {
    if (typeof document === "undefined" || typeof document.execCommand !== "function") {
        return false;
    }
    const textarea = document.createElement("textarea");
    textarea.value = text;
    textarea.setAttribute("readonly", "");
    textarea.style.position = "fixed";
    textarea.style.top = "0";
    textarea.style.left = "-9999px";
    textarea.style.opacity = "0";
    document.body.appendChild(textarea);
    try {
        textarea.select();
        return document.execCommand("copy");
    } catch {
        return false;
    } finally {
        textarea.remove();
    }
}
