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
