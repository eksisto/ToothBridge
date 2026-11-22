import type { ComponentType, ReactNode, SVGProps } from 'react';
import {
    CogIcon, EyeSlashIcon, HeartIcon,
    RssIcon, LockClosedIcon, KeyIcon, EyeIcon,
    ItalicIcon, LockOpenIcon, CpuChipIcon, LightBulbIcon,
} from "@heroicons/react/24/outline";
import { useMemo } from 'react';
import { useTranslation } from 'react-i18next';
import { BentoGridItem } from '../../../components/ui/bento-grid';
import { masonryLayout, useMasonryColumns, useMeasure } from './masonryLayout';

interface SectionProps {
    currentSlide: number;
    getSectionOpacity: (index: number) => number;
}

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
            icon: CogIcon,
            body: t('about.why.card1Body'),
        },
        {
            icon: EyeSlashIcon,
            title: t('about.why.card2Title'),
            body: t('about.why.card2Body'),
        },
        {
            icon: HeartIcon,
            body: t('about.why.card3Body'),
        },
        {
            icon: RssIcon,
            body: t('about.why.card4Body'),
        },
        {
            icon: LockClosedIcon,
            body: t('about.why.card5Body'),
        },
        {
            icon: KeyIcon,
            body: t('about.why.card6Body'),
        },
        {
            icon: ItalicIcon,
            body: t('about.why.card7Body'),
        },
        {
            icon: LockOpenIcon,
            body: t('about.why.card8Body'),
        }
    ];
}

// The tile's header, holding its icon, with a radially-faded divider line above the text. It soaks up whatever height
// a tile has spare (the page doesn't scroll, so rows are viewport-sized), but never shrinks below
// 2.5rem so the icon stays visible.
function Skeleton({ children }: { children?: ReactNode }) {
    return (
        <div
            className="flex flex-1 items-center justify-center w-full min-h-10 border-b border-white/[0.2] [mask-image:radial-gradient(ellipse_at_center,white,transparent)]"
        >
            {children}
        </div>
    );
}

const TILE_BASE_WEIGHT = 120;
const TILE_GAP = 16;

export default function WhySection({ getSectionOpacity }: SectionProps) {
    const { t } = useTranslation();
    const cards = useMemo(() => buildCards(t), [t]);
    const columns = useMasonryColumns();
    const [gridRef, { width, height }] = useMeasure<HTMLDivElement>();
    // Each tile's weight is a rough natural height: a fixed base for the icon header/padding,
    // plus its text length. Adding/removing/rewording a card reflows the grid on its own.
    const tiles = useMemo(
        () => masonryLayout(
            cards.map(card => TILE_BASE_WEIGHT + (card.title?.length ?? 0) + card.body.length),
            columns, width, height, TILE_GAP
        ),
        [columns, width, height]
    );

    return (
        // Positioning + opacity/pointer-events are what the About page's slide scrolling relies on.
        // z-10 keeps it above App's checkered GridBackground overlay (z-0).
        <section
            className="absolute inset-0 z-10 flex flex-col overflow-hidden p-4 md:p-6"
            style={{
                opacity: getSectionOpacity(1),
                transition: 'opacity 0.3s ease-in-out',
                pointerEvents: getSectionOpacity(1) > 0.5 ? 'auto' : 'none'
            }}
        >
            <h2 className="text-center text-xl md:text-xl">{t('about.why.heading')}</h2>

            <div ref={gridRef} className="relative flex-1 min-h-0 w-full max-w-6xl mx-auto my-6 md:my-10">
                {tiles.length > 0 && cards.map((card, i) => {
                    const Icon = card.icon;
                    const { x, y, w, h } = tiles[i];
                    return (
                        <BentoGridItem
                            key={i}
                            className="absolute top-0 left-0 bg-neutral-800 min-h-0 overflow-hidden p-3 md:p-5 space-y-2 transition-[transform,width,height] duration-500 ease-out"
                            style={{ transform: `translate(${x}px, ${y}px)`, width: w, height: h }}
                            header={<Skeleton><Icon className="h-8 w-8 md:h-10 md:w-10 text-neutral-500" /></Skeleton>}
                            title={card.title && <span className="text-sm md:text-lg">{card.title}</span>}
                            description={<span className="text-xs md:text-sm xl:text-base">{card.body}</span>}
                        />
                    );
                })}
            </div>

            <p className="text-center text-lg md:text-2xl">{t('about.why.like')}</p>
        </section>
    );
}
