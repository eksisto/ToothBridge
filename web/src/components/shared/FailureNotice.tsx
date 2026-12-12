import { useTranslation } from "react-i18next";
import { ChevronRightIcon } from "@heroicons/react/24/outline";
import type { ConnectionFailure } from "../../services/connection/failure";

interface FailureNoticeProps {
    failure: ConnectionFailure;
    /** The banner colors its headline per status; the dialog keeps the default. */
    messageClassName?: string;
}

/**
 * The one place a connection failure is rendered: what happened, what to do
 * next, and the branch id under a disclosure for a report. The navbar banner
 * and the pairing dialog both use it, so a new category cannot render two
 * different texts.
 *
 * Three levels, each with its own weight: the message is body text, the next
 * step is secondary text, the disclosure is a small tracked label, and the
 * branch id is a code chip. The disclosure marker is drawn, not the platform
 * triangle: a filled glyph next to monospace text reads as a different font.
 */
export function FailureNotice({ failure, messageClassName }: FailureNoticeProps) {
    const { t } = useTranslation();
    return (
        <>
            <span className={`block text-sm font-body leading-snug break-words ${messageClassName ?? ""}`}>
                {t(`failure.${failure.category}.message`)}
            </span>
            <span className="block text-dust text-xs font-body leading-relaxed break-words mt-1">
                {t(`failure.${failure.category}.next`)}
            </span>
            <details className="group mt-2">
                <summary className="inline-flex items-center gap-1.5 cursor-pointer select-none list-none font-header text-[10px] uppercase tracking-[0.18em] text-dust/75 transition-colors hover:text-dust [&::-webkit-details-marker]:hidden">
                    <ChevronRightIcon className="h-3 w-3 shrink-0 transition-transform duration-150 group-open:rotate-90" />
                    {t('failure.diagnostics')}
                </summary>
                <code className="mt-1.5 inline-block max-w-full align-top rounded border border-ash/70 bg-well/60 px-2 py-1 font-mono text-[11px] leading-relaxed text-text/80 break-all">
                    {failure.step}
                </code>
            </details>
        </>
    );
}
