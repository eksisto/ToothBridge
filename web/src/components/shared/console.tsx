import { useEffect, useRef, useState } from "react";
import { useTranslation } from "react-i18next";
import { LockClosedIcon } from "@heroicons/react/24/outline";
import { ConnectionStatus } from "../../context/BLEContext";
import { PACKET_SENT_EVENT } from "../../lib/appEvents";

// The status vocabulary is shared by the navbar, the capture console and the
// page headers so a link state always reads the same words everywhere.
export type LinkTone = "ready" | "offline" | "verifying" | "mismatch" | "caution";

export function linkTone(status: ConnectionStatus): LinkTone {
    switch (status) {
        case ConnectionStatus.ready:
            return "ready";
        case ConnectionStatus.connected:
        case ConnectionStatus.unsupported:
            return "caution";
        case ConnectionStatus.verifying:
        case ConnectionStatus.scanning:
            return "verifying";
        case ConnectionStatus.mismatch:
        case ConnectionStatus.downgrade:
        case ConnectionStatus.legacyPairing:
        case ConnectionStatus.handshakeFailed:
            return "mismatch";
        case ConnectionStatus.hostMtuTooSmall:
            return "caution";
        default:
            return "offline";
    }
}

export function useLinkLabel(status: ConnectionStatus): string {
    const { t } = useTranslation();
    switch (status) {
        case ConnectionStatus.ready:
            return t('link.ready');
        case ConnectionStatus.connected:
            return t('link.unpaired');
        // A refused firmware is not "unpaired": saying so would send the user
        // back to pairing for a problem only a firmware update fixes.
        case ConnectionStatus.unsupported:
            return t('link.unsupported');
        case ConnectionStatus.verifying:
            return t('link.verifying');
        case ConnectionStatus.scanning:
            return t('link.scanning');
        case ConnectionStatus.mismatch:
            return t('link.mismatch');
        case ConnectionStatus.downgrade:
            return t('link.downgrade');
        case ConnectionStatus.legacyPairing:
            return t('link.legacyPairing');
        case ConnectionStatus.handshakeFailed:
            return t('link.handshakeFailed');
        case ConnectionStatus.hostMtuTooSmall:
            return t('link.hostMtuTooSmall');
        default:
            return t('link.offline');
    }
}

const TONE_CLASS = {
    ready: {
        dot: "bg-primary shadow-[0_0_8px_var(--glow-primary)]",
        label: "text-primary",
        edge: "border-primary/35",
    },
    caution: {
        dot: "bg-orange shadow-[0_0_8px_var(--glow-orange)]",
        label: "text-orange",
        edge: "border-orange/35",
    },
    verifying: {
        dot: "bg-blueish shadow-[0_0_8px_var(--glow-blueish)]",
        label: "text-blueish",
        edge: "border-blueish/35",
    },
    mismatch: {
        dot: "bg-secondary shadow-[0_0_8px_var(--glow-secondary)]",
        label: "text-secondary",
        edge: "border-secondary/35",
    },
    offline: {
        dot: "bg-graphite",
        label: "text-dust",
        edge: "border-ash",
    },
} as const;

interface StatusDotProps {
    status: ConnectionStatus;
    pulse?: boolean;
    className?: string;
}

export function StatusDot({ status, pulse = false, className = "" }: StatusDotProps) {
    const tone = linkTone(status);
    return (
        <span
            aria-hidden="true"
            className={`inline-block h-1.5 w-1.5 rounded-full ${TONE_CLASS[tone].dot} ${
                pulse && (tone === "ready" || tone === "verifying") ? "animate-statusBreathe" : ""
            } ${className}`}
        />
    );
}

interface LinkStatusReadoutProps {
    status: ConnectionStatus;
    deviceName?: string | null;
    className?: string;
}

// Micro-label + state word + device name, the console's top-left readout.
export function LinkStatusReadout({ status, deviceName, className = "" }: LinkStatusReadoutProps) {
    const { t } = useTranslation();
    const tone = linkTone(status);
    const label = useLinkLabel(status);

    return (
        <div className={`flex min-w-0 items-center gap-2.5 ${className}`}>
            <StatusDot status={status} pulse />
            <span className={`font-body text-xs font-semibold ${TONE_CLASS[tone].label}`}>
                {label}
            </span>
            <span className="h-3 w-px shrink-0 bg-ash" aria-hidden="true" />
            <span className="truncate font-header text-xs text-text/90">
                {deviceName || t('link.noDevice')}
            </span>
        </div>
    );
}

interface LinkRailProps {
    status: ConnectionStatus;
    className?: string;
}

// The signature element: the encrypted transport drawn as one line,
// YOU -> AES-256-GCM -> HID. The rail carries the link state, not just a
// ready/offline boolean: it runs solid only while the session is proven
// (ready) or verifying (blueish), turns a dashed tone-coloured line for
// caution/mismatch states, and draws a packet crossing the line only when the
// transport actually accepts one — idle means idle. Decorative, so the whole
// rail is hidden from assistive tech; the LinkStatusReadout next to it carries
// the same state as text.
export function LinkRail({ status, className = "" }: LinkRailProps) {
    const { t } = useTranslation();
    const tone = linkTone(status);
    const flowing = tone === "ready" || tone === "verifying";
    const [pulseId, setPulseId] = useState(0);
    const lastPulseRef = useRef(0);

    useEffect(() => {
        if (!flowing) return;
        const onPacketSent = () => {
            const now = performance.now();
            // Typing and file transfer can emit a burst of packets; coalesce
            // them so the rail reads as traffic, not a flickering animation.
            if (now - lastPulseRef.current < 120) return;
            lastPulseRef.current = now;
            setPulseId((id) => id + 1);
        };
        window.addEventListener(PACKET_SENT_EVENT, onPacketSent);
        return () => window.removeEventListener(PACKET_SENT_EVENT, onPacketSent);
    }, [flowing]);
    const lineClass = flowing
        ? tone === "verifying" ? "bg-blueish/35" : "bg-primary/35"
        : tone === "offline"
            ? "border-t border-dashed border-graphite/70"
            : `border-t border-dashed ${tone === "mismatch" ? "border-secondary/50" : "border-orange/50"}`;
    const chipClass = {
        ready: "border-primary/35 bg-primary/5 text-primary",
        verifying: "border-blueish/35 bg-blueish/5 text-blueish",
        caution: "border-orange/35 bg-orange/5 text-orange",
        mismatch: "border-secondary/35 bg-secondary/5 text-secondary",
        offline: "border-ash bg-well text-dust",
    }[tone];
    const pulseColor = tone === "verifying"
        ? "bg-blueish shadow-[0_0_6px_var(--glow-blueish)]"
        : "bg-primary shadow-[0_0_6px_var(--glow-primary)]";

    return (
        <div className={`flex items-center gap-3 ${className}`} aria-hidden="true">
            <span className="w-10 shrink-0 text-center font-header text-xs font-medium text-dust">YOU</span>
            <div className="relative h-px flex-1">
                <div className={`absolute inset-0 ${lineClass}`} />
                {flowing && pulseId > 0 && (
                    <span
                        key={pulseId}
                        className={`absolute -top-[2px] h-[5px] w-[5px] -translate-x-1/2 rounded-full ${pulseColor} animate-linkPulseOnce`}
                    />
                )}
            </div>
            <span
                title={t('link.encryptedHint')}
                className={`inline-flex items-center gap-1.5 rounded-full border px-2.5 py-1 font-display text-xs tracking-[0.1em] ${chipClass}`}
            >
                <LockClosedIcon className="h-3 w-3" />
                AES-256-GCM
            </span>
            <div className="relative h-px flex-1">
                <div className={`absolute inset-0 ${lineClass}`} />
                {flowing && pulseId > 0 && (
                    <span
                        key={`b-${pulseId}`}
                        className={`absolute -top-[2px] h-[5px] w-[5px] -translate-x-1/2 rounded-full ${pulseColor} animate-linkPulseOnce`}
                        style={{ animationDelay: "120ms" }}
                    />
                )}
            </div>
            <span className="w-10 shrink-0 text-center font-header text-xs font-medium text-dust">HID</span>
        </div>
    );
}
