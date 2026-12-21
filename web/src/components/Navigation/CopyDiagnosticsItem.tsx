import { useCallback, useEffect, useRef, useState } from "react";
import { useTranslation } from "react-i18next";
import { ClipboardDocumentIcon, CheckIcon, ExclamationTriangleIcon } from "@heroicons/react/24/outline";

import { copyDiagnosticsToClipboard } from "../../lib/copyDiagnostics";

type CopyState =
    | { kind: "idle" }
    | { kind: "copied"; lines: number }
    | { kind: "failed"; reason: "empty" | "clipboard" };

const FEEDBACK_MS = 2500;

const STATE_ICON = {
    idle: ClipboardDocumentIcon,
    copied: CheckIcon,
    failed: ExclamationTriangleIcon,
};

/**
 * Menu action that puts the last 200 `[web ...]` lines on the clipboard.
 *
 * Exists for the hand-it-to-someone case: a user reporting a failure can paste
 * the timeline instead of describing it. Only the WebView ring is copied. The
 * Rust and UART halves live in `.debug/`, and a menu item cannot reach them.
 *
 * The result is reported in place rather than as a toast: a copy that silently
 * does nothing reads as a broken button, and a clipboard rejection has to be
 * visible where the click happened.
 */
export function CopyDiagnosticsItem({ itemClassName, labelClassName = "", iconClassName = "h-4 w-4", role }: {
    itemClassName: string;
    /** Extra classes for the label span (the desktop bar hides it below 3xl). */
    labelClassName?: string;
    iconClassName?: string;
    role?: "menuitem";
}) {
    const { t } = useTranslation();
    const [state, setState] = useState<CopyState>({ kind: "idle" });
    const timerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

    useEffect(() => () => {
        if (timerRef.current) clearTimeout(timerRef.current);
    }, []);

    const arm = useCallback((next: CopyState) => {
        setState(next);
        if (timerRef.current) clearTimeout(timerRef.current);
        timerRef.current = setTimeout(() => setState({ kind: "idle" }), FEEDBACK_MS);
    }, []);

    const onClick = useCallback(async () => {
        const result = await copyDiagnosticsToClipboard();
        if (result.ok) {
            // Stay in the menu: the label below is the only confirmation the
            // user gets, and closing it here would hide it at once.
            arm({ kind: "copied", lines: result.lines });
            return;
        }
        arm({ kind: "failed", reason: result.reason });
    }, [arm]);

    const label = state.kind === "copied"
        ? t('navbar.copyDiagnostics.copied', { lines: state.lines })
        : state.kind === "failed"
            ? t(`navbar.copyDiagnostics.${state.reason}`)
            : t('navbar.copyDiagnostics.action');
    // The failure colour goes on the label and the icon, not on the button:
    // `itemClassName` carries `hover:text-text`, which would outrank a colour
    // set on the button exactly while the pointer rests on it after the click.
    const tone = state.kind === "failed" ? "text-secondary" : "";
    const Icon = STATE_ICON[state.kind];

    return (
        <button
            type="button"
            role={role}
            className={itemClassName}
            onClick={() => void onClick()}
            title={t('navbar.copyDiagnostics.tooltip')}
        >
            <Icon className={`${iconClassName} shrink-0 ${tone}`.trim()} />
            <span className={`${tone} ${labelClassName}`.trim()}>{label}</span>
        </button>
    );
}
