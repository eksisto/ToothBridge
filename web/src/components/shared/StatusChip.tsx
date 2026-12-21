import { ConnectionStatus } from "../../context/BLEContext";
import { StatusDot, useLinkLabel } from "./console";
import { cn } from "../../lib/utils";

interface StatusChipProps {
    status: ConnectionStatus;
    className?: string;
}

// The link-state pill used in tool page headers. Same dot and vocabulary as
// the navbar and the capture console, so a state reads the same everywhere.
export function StatusChip({ status, className }: StatusChipProps) {
    const linkLabel = useLinkLabel(status);
    return (
        <span
            className={cn(
                "inline-flex items-center gap-2 rounded-full border border-ash bg-face px-3 py-1.5 text-xs text-dust",
                className
            )}
        >
            <StatusDot status={status} pulse />
            {linkLabel}
        </span>
    );
}
