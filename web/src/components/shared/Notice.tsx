import type { ReactNode } from "react";
import {
    CheckCircleIcon,
    ExclamationTriangleIcon,
    InformationCircleIcon,
} from "@heroicons/react/24/outline";

export type NoticeTone = "error" | "warning" | "success" | "info";

const TONE = {
    error: {
        frame: "border-secondary/50 bg-secondary/10 text-secondary",
        icon: ExclamationTriangleIcon,
        iconClass: "",
    },
    warning: {
        frame: "border-orange/50 bg-orange/10 text-text",
        icon: ExclamationTriangleIcon,
        iconClass: "text-orange",
    },
    success: {
        frame: "border-primary/40 bg-primary/10 text-primary",
        icon: CheckCircleIcon,
        iconClass: "",
    },
    info: {
        frame: "border-ash bg-ink text-dust",
        icon: InformationCircleIcon,
        iconClass: "",
    },
} as const;

interface NoticeProps {
    tone?: NoticeTone;
    children: ReactNode;
    className?: string;
    role?: "status" | "alert";
}

// Inline feedback strip for view-level results and errors. Replaces native
// alert()/inline one-offs so success, warning and failure read the same way
// in every view.
export function Notice({ tone = "info", children, className = "", role = "status" }: NoticeProps) {
    const { frame, icon: Icon, iconClass } = TONE[tone];
    return (
        <div role={role} className={`flex items-start gap-2.5 rounded-lg border px-4 py-3 text-sm ${frame} ${className}`}>
            <Icon className={`mt-px h-4 w-4 shrink-0 ${iconClass}`} />
            <span className="min-w-0 whitespace-pre-wrap">{children}</span>
        </div>
    );
}
