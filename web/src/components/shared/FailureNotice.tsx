import { useTranslation } from "react-i18next";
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
 */
export function FailureNotice({ failure, messageClassName }: FailureNoticeProps) {
    const { t } = useTranslation();
    return (
        <>
            <span className={`block text-sm font-body break-words ${messageClassName ?? ""}`}>
                {t(`failure.${failure.category}.message`)}
            </span>
            <span className="block text-dust text-xs font-body break-words mt-0.5">
                {t(`failure.${failure.category}.next`)}
            </span>
            <details className="mt-1">
                <summary className="text-dust text-xs cursor-pointer select-none">
                    {t('failure.diagnostics')}
                </summary>
                <code className="text-dust text-xs break-all">{failure.step}</code>
            </details>
        </>
    );
}
