import type { ReactNode } from "react";

interface PageHeaderProps {
    title: string;
    description?: string;
    // Status chip, readout, or action aligned to the baseline of the title block
    aside?: ReactNode;
}

// One page-header system for the tool views, so Paste / Files open the same
// way: title, optional one-line description, an aside, and a hairline rule.
export default function PageHeader({ title, description, aside }: PageHeaderProps) {
    return (
        <header className="flex flex-wrap items-end justify-between gap-x-6 gap-y-3 border-b border-ash pb-4">
            <div className="min-w-0">
                <h1 className="font-display text-[24px] font-semibold leading-tight text-text md:text-[28px]">
                    {title}
                </h1>
                {description && (
                    <p className="mt-1 max-w-xl text-sm leading-relaxed text-dust">{description}</p>
                )}
            </div>
            {aside && <div className="hidden shrink-0 items-center gap-2 sm:flex">{aside}</div>}
        </header>
    );
}
