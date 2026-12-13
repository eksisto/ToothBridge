import { clsx } from 'clsx';
import type { ClassValue } from 'clsx';
import { twMerge } from 'tailwind-merge';

export function cn(...inputs: ClassValue[]) {
    return twMerge(clsx(inputs));
}

/**
 * Turn anything thrown into a message a human can act on.
 *
 * `String(error)` on a plain object yields "[object Object]" and loses the only
 * diagnostic the desktop shell reported (`Connection failed {}` in the logs).
 * Errors, strings, `{ message }` shapes, and JSON-serialisable payloads are all
 * covered; circular objects fall back to their type.
 */
export function getErrorMessage(error: unknown): string {
    if (error instanceof Error) return error.message || error.name;
    if (typeof error === "string") return error;
    if (error && typeof error === "object") {
        const message = (error as { message?: unknown }).message;
        if (typeof message === "string" && message.trim() !== "") return message;
        try {
            const json = JSON.stringify(error);
            if (json && json !== "{}") return json;
        } catch {
            // circular structure: fall back to the type tag
        }
        return Object.prototype.toString.call(error);
    }
    return String(error);
}

/** Human-readable byte count for file sizes and volumes. */
export function formatBytes(bytes: number): string {
    if (!Number.isFinite(bytes) || bytes <= 0) return "0 B";
    const units = ["B", "KB", "MB", "GB"];
    const i = Math.min(units.length - 1, Math.floor(Math.log(bytes) / Math.log(1024)));
    return `${(bytes / Math.pow(1024, i)).toFixed(i === 0 ? 0 : 1)} ${units[i]}`;
}

/**
 * FILE_CAPS v1 carries 32-bit byte counts, so old firmware reports anything
 * larger as exactly `UINT32_MAX` (docs/PROTOCOL.md "FILE_CAPS"). Rendering that
 * as "4.0 GB" would tell a user their 64 GB card is a 4 GB card, so the
 * sentinel becomes a lower bound instead.
 *
 * The comparison is equality, not `>=`: v2 reports the real 64-bit value, and a
 * 32 GB card is larger than UINT32_MAX. Treating every value above the sentinel
 * as saturated would hide the real size of exactly the volumes v2 was added
 * for.
 */
export const FILE_CAPS_SATURATED = 0xffffffff;

export function formatCapsBytes(bytes: number): string {
    return bytes === FILE_CAPS_SATURATED ? `≥ ${formatBytes(FILE_CAPS_SATURATED)}` : formatBytes(bytes);
}
