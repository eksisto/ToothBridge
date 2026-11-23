import type { ReactNode } from 'react';

interface SectionHeaderProps {
    // Uppercase micro-label with the LED dot; the section's identity in the page rhythm
    eyebrow: string;
    // Big title underneath; omit for demo sections that explain themselves
    title?: string;
    // Optional side content (e.g. a link), vertically centered against the eyebrow row
    aside?: ReactNode;
}

export default function SectionHeader({ eyebrow, title, aside }: SectionHeaderProps) {
    return (
        <div className="mb-6 border-b border-ash pb-3.5 md:mb-8">
            <div className="flex items-center justify-between gap-4">
                <span className="flex items-center gap-2 font-display text-[10px] font-semibold uppercase tracking-[0.22em] text-dust">
                    <span className="h-1 w-1 rounded-[1px] bg-primary" aria-hidden="true" />
                    {eyebrow}
                </span>
                {aside}
            </div>
            {title && (
                <h2 className="mt-2.5 font-display text-2xl font-semibold text-text md:text-[28px]">
                    {title}
                </h2>
            )}
        </div>
    );
}
