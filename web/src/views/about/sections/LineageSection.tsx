import { useTranslation } from "react-i18next";
import { ArrowRightIcon } from "@heroicons/react/24/outline";
import { FaGithub } from 'react-icons/fa';
import SectionHeader from './SectionHeader';

// One repository in the lineage diagram: the project name and what it contributes.
// The fork gets the two-tone wordmark treatment to echo the hero.
function LineageNode({ name, meta, highlight }: { name: string; meta: string; highlight?: boolean }) {
    return (
        <div className="flex flex-col items-center gap-1.5 border border-ash bg-ink rounded-lg px-6 py-4 min-w-[240px] md:min-w-[280px] shadow-panel">
            <span className="font-header text-xl md:text-2xl font-bold text-text">
                {highlight ? (
                    <>{name.slice(0, 5)}<span className="text-primary">{name.slice(5)}</span></>
                ) : (
                    name
                )}
            </span>
            <span className="text-dust text-xs md:text-sm text-center">{meta}</span>
        </div>
    );
}

// The "fork" connector between the two nodes; rotates on narrow screens where the
// diagram stacks vertically
function ForkLink({ label }: { label: string }) {
    return (
        <div className="flex md:flex-col items-center gap-2 py-1">
            <span className="hidden md:block w-px flex-1 bg-ash" aria-hidden="true" />
            <span className="flex items-center gap-1.5 border border-ash bg-background rounded-full px-3 py-1">
                <span className="font-header text-[11px] uppercase tracking-[0.14em] text-dust">{label}</span>
                <ArrowRightIcon className="h-3.5 w-3.5 text-dust md:rotate-90" aria-hidden="true" />
            </span>
            <span className="hidden md:block w-px flex-1 bg-ash" aria-hidden="true" />
        </div>
    );
}

export default function LineageSection() {
    const { t } = useTranslation();

    return (
        <section className="mt-16 md:mt-24">
            <div className="mx-auto w-full max-w-6xl">
                <SectionHeader
                    eyebrow={t('about.lineage.eyebrow')}
                    title={t('about.lineage.title')}
                />

                {/* Lineage diagram: the original project this fork builds on */}
                <div className="flex flex-col md:flex-row items-stretch justify-center gap-3 md:gap-4">
                    <LineageNode
                        name="ToothPaste"
                        meta={t('about.lineage.originalMeta')}
                    />
                    <ForkLink label={t('about.lineage.forkLabel')} />
                    <LineageNode
                        name="ToothBridge"
                        meta={t('about.lineage.forkMeta')}
                        highlight
                    />
                </div>

                {/* Attribution */}
                <p className="font-body text-base md:text-lg leading-relaxed text-text/80 text-center max-w-2xl mx-auto mt-8">
                    {t('about.lineage.attribution')}
                </p>

                {/* Links */}
                <div className="flex flex-col sm:flex-row items-center justify-center gap-3 mt-8">
                    <a
                        href="https://github.com/eksisto/ToothBridge"
                        target="_blank"
                        rel="noreferrer"
                        className="flex items-center gap-2.5 bg-primary hover:bg-primary/85 text-white font-header font-medium px-5 py-3 rounded-lg transition-colors"
                    >
                        <FaGithub className="h-5 w-5" />
                        {t('about.lineage.toothbrushRepo')}
                    </a>
                    <a
                        href="https://github.com/Brisk4t/ToothPaste"
                        target="_blank"
                        rel="noreferrer"
                        className="flex items-center gap-2.5 border border-ash hover:border-graphite hover:bg-ash/40 text-text font-header font-medium px-5 py-3 rounded-lg transition-colors"
                    >
                        <FaGithub className="h-5 w-5 text-dust" />
                        {t('about.lineage.upstreamRepo')}
                    </a>
                    <a
                        href="https://www.toothpasteapp.com"
                        target="_blank"
                        rel="noreferrer"
                        className="flex items-center gap-2.5 border border-ash hover:border-graphite hover:bg-ash/40 text-text font-header font-medium px-5 py-3 rounded-lg transition-colors"
                    >
                        {t('about.lineage.website')}
                    </a>
                </div>

                {/* Footer note */}
                <p className="text-dust text-sm text-center mt-6">
                    {t('about.lineage.license')} · {t('about.lineage.issues')}
                </p>
            </div>
        </section>
    );
}
