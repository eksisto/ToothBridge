import { useTranslation } from "react-i18next";
import { LinkIcon } from "@heroicons/react/24/outline";
import { Button } from "../ui/button";
import { requestConnect } from "../../lib/appEvents";

interface ConnectBannerProps {
    message: string;
}

// The "link is not ready" strip shared by the tool views. One action, one
// place: the navbar connection button stays the global control, this is the
// in-context prompt next to the disabled work surface.
export function ConnectBanner({ message }: ConnectBannerProps) {
    const { t } = useTranslation();
    return (
        <div className="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-ash bg-ink px-4 py-3">
            <span className="text-sm text-dust">{message}</span>
            <Button variant="secondary" size="sm" onClick={requestConnect}>
                <LinkIcon className="h-4 w-4" />
                {t('liveCapture.connectAction')}
            </Button>
        </div>
    );
}
