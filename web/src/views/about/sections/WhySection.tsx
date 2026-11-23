import type { ComponentType, SVGProps } from 'react';
import {
    CpuChipIcon, RssIcon, LockClosedIcon, KeyIcon, CursorArrowRaysIcon,
    FolderIcon, ArrowPathIcon, ComputerDesktopIcon, SparklesIcon,
} from "@heroicons/react/24/outline";
import { useMemo } from 'react';
import { useTranslation } from 'react-i18next';
import SectionHeader from './SectionHeader';

interface FeatureCard {
    icon: ComponentType<SVGProps<SVGSVGElement>>;
    title?: string;
    body: string;
}

// Card texts are translated, so the array is built inside the component
// (rebuilding on language change) instead of as a module-level constant.
function buildCards(t: (key: string) => string): FeatureCard[] {
    return [
        {
            icon: CpuChipIcon,
            title: t('about.why.card1Title'),
            body: t('about.why.card1Body'),
        },
        {
            icon: RssIcon,
            body: t('about.why.card2Body'),
        },
        {
            icon: LockClosedIcon,
            body: t('about.why.card3Body'),
        },
        {
            icon: KeyIcon,
            body: t('about.why.card4Body'),
        },
        {
            icon: CursorArrowRaysIcon,
            body: t('about.why.card5Body'),
        },
        {
            icon: FolderIcon,
            body: t('about.why.card6Body'),
        },
        {
            icon: ArrowPathIcon,
            body: t('about.why.card7Body'),
        },
        {
            icon: ComputerDesktopIcon,
            body: t('about.why.card8Body'),
        },
        {
            icon: SparklesIcon,
            body: t('about.why.card9Body'),
        },
    ];
}

export default function WhySection() {
    const { t } = useTranslation();
    const cards = useMemo(() => buildCards(t), [t]);

    return (
        <section className="mt-16 md:mt-24">
            <div className="mx-auto w-full max-w-6xl">
                <SectionHeader
                    eyebrow={t('about.why.eyebrow')}
                    title={t('about.why.heading')}
                />

                <div className="grid grid-cols-1 sm:grid-cols-2 lg:grid-cols-3 gap-3 md:gap-4">
                    {cards.map((card, i) => {
                        const Icon = card.icon;
                        return (
                            <div
                                key={i}
                                className="flex flex-col gap-3 rounded-xl border border-ash bg-ink p-4 md:p-5"
                            >
                                <Icon className="h-7 w-7 md:h-8 md:w-8 text-dust" />
                                {card.title && (
                                    <div className="font-header font-bold text-text text-sm md:text-base">
                                        {card.title}
                                    </div>
                                )}
                                <p className="text-sm leading-relaxed text-text/75">
                                    {card.body}
                                </p>
                            </div>
                        );
                    })}
                </div>
            </div>
        </section>
    );
}
