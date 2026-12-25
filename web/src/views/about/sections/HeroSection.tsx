import { useEffect, useRef, useState } from 'react';
import { useTranslation } from 'react-i18next';
import { Typography } from "@material-tailwind/react";
import { ArrowDownIcon } from "@heroicons/react/24/outline";
import { FaGithub } from 'react-icons/fa';
import TypingAnimation from '../../../components/shared/TypingAnimation';
import SectionHeader from './SectionHeader';
import DesktopBox from './demo/DesktopBox';
import LiveCaptureBox from './demo/LiveCaptureBox';
import { OVERLAY_DURATION_MS } from './demo/MediaOverlay';
import type { MediaOverlayState } from './demo/MediaOverlay';

interface Point {
    x: number;
    y: number;
}

const clamp = (value: number, min: number, max: number) => Math.min(max, Math.max(min, value));
// Keep the cursor a few px off the true edge (so its icon doesn't get clipped), rather than
// a fixed percentage - a percentage bound stops reaching fixed-height chrome like the
// taskbar once the box (and so the taskbar's share of its height) grows.
const CURSOR_EDGE_PADDING_PX = 4;

// Each demo box is a 16:10 screen plus a label row above it. Size them off whichever runs
// out first - half the demo area's width, or its height (minus the label row) at 16:10 -
// so the pair always fits without squashing or clipping, whatever the viewport shape.
// cqw/cqh resolve against the demo area, which is a size container (see below).
const DEMO_GAP = 'clamp(1.5rem, 2.5cqw, 2.5rem)';
const DEMO_LABEL_ROW = '2.25rem';
const DEMO_BOX_WIDTH = `min((100cqw - ${DEMO_GAP}) / 2, (100cqh - ${DEMO_LABEL_ROW}) * 1.6)`;

export default function HeroSection() {
    const { t } = useTranslation();
    // Shared notepad text - the live capture box (the real LiveCapture UI) owns it, the
    // paired device box just mirrors it.
    const [notepadValue, setNotepadValue] = useState('');
    const [notepadOpenB, setNotepadOpenB] = useState(true);

    // Simulated cursor position (percentage of the paired box's screen), driven by the
    // live capture box's mouse displacement tracking - the same relative-movement idea
    // used by the real HID mouse reports in LiveCapture, minus the BLE transport.
    // Kept in a ref and written straight to the cursor element: putting it in state
    // re-rendered the whole demo (both boxes, the full Keyboard) on every pointer move.
    const cursorPosRef = useRef<Point>({ x: 50, y: 50 });
    const cursorElRef = useRef<SVGSVGElement | null>(null);
    // Movement that arrived since the last frame, applied once per animation frame
    const pendingDeltaRef = useRef<Point>({ x: 0, y: 0 });
    const frameRef = useRef<number | null>(null);
    // The click ripple only needs a position when a click happens, so that one stays state
    const [clickPulse, setClickPulse] = useState(0);
    const [ripplePos, setRipplePos] = useState<Point>({ x: 50, y: 50 });
    const hoveredElRef = useRef<HTMLElement | null>(null);
    const boxBScreenRef = useRef<HTMLDivElement | null>(null);

    // Drop any frame still queued when the section unmounts
    useEffect(() => () => {
        if (frameRef.current !== null) cancelAnimationFrame(frameRef.current);
    }, []);

    // Media key HUD - the live capture box just reports what was pressed, it's shown on the paired device.
    const [mediaOverlay, setMediaOverlay] = useState<MediaOverlayState | null>(null);
    // Bumped on every press so the paired box can remount the HUD (via key=) even when it's
    // already showing - otherwise the fadeout animation just keeps playing from wherever it
    // was instead of popping back to full opacity.
    const [mediaOverlayKey, setMediaOverlayKey] = useState(0);
    const mediaOverlayTimeoutRef = useRef<ReturnType<typeof setTimeout> | null>(null);

    function flashMediaOverlay(next: MediaOverlayState) {
        setMediaOverlay(next);
        setMediaOverlayKey(prev => prev + 1);
        if (mediaOverlayTimeoutRef.current) clearTimeout(mediaOverlayTimeoutRef.current);
        mediaOverlayTimeoutRef.current = setTimeout(() => setMediaOverlay(null), OVERLAY_DURATION_MS);
    }

    // Find the real interactive element sitting under the mirrored cursor in the paired box.
    function elementAtCursor(pos: Point): HTMLElement | null {
        const screenEl = boxBScreenRef.current;
        if (!screenEl) return null;

        const rect = screenEl.getBoundingClientRect();
        const x = rect.left + (pos.x / 100) * rect.width;
        const y = rect.top + (pos.y / 100) * rect.height;

        const target = document.elementFromPoint(x, y) as HTMLElement | null;
        return target?.closest('button, textarea, input') ?? null;
    }

    // Since the paired box never receives a real :hover (the browser cursor is over the
    // other box), fake it with a data attribute that mirrors hover: via data-[fake-hover=true]:.
    function updateHoverTarget(pos: Point) {
        const interactive = elementAtCursor(pos);
        if (hoveredElRef.current && hoveredElRef.current !== interactive) {
            hoveredElRef.current.removeAttribute('data-fake-hover');
        }
        interactive?.setAttribute('data-fake-hover', 'true');
        hoveredElRef.current = interactive;
    }

    // Move the cursor element directly, without a React render
    function placeCursor(pos: Point) {
        const el = cursorElRef.current;
        if (!el) return;
        el.style.left = `${pos.x}%`;
        el.style.top = `${pos.y}%`;
    }

    // Apply the movement collected since the last frame. Pointer events can fire several
    // times per frame; measuring the screen and hit-testing once per frame keeps that cheap.
    function flushCursorDelta() {
        frameRef.current = null;
        const screenEl = boxBScreenRef.current;
        const { x: displacementX, y: displacementY } = pendingDeltaRef.current;
        pendingDeltaRef.current = { x: 0, y: 0 };
        if (!screenEl) return;

        const rect = screenEl.getBoundingClientRect();
        const minXPercent = (CURSOR_EDGE_PADDING_PX / rect.width) * 100;
        const minYPercent = (CURSOR_EDGE_PADDING_PX / rect.height) * 100;
        const next = {
            x: clamp(cursorPosRef.current.x + (displacementX / rect.width) * 100, minXPercent, 100 - minXPercent),
            y: clamp(cursorPosRef.current.y + (displacementY / rect.height) * 100, minYPercent, 100 - minYPercent),
        };
        cursorPosRef.current = next;
        placeCursor(next);
        updateHoverTarget(next);
    }

    // The live capture box reports raw pixel displacement (same idea as a relative HID
    // mouse report); scale it against the paired box's own screen so movement feels
    // consistent regardless of the live capture box's internal layout.
    function handleCursorDelta(displacementX: number, displacementY: number) {
        pendingDeltaRef.current.x += displacementX;
        pendingDeltaRef.current.y += displacementY;
        if (frameRef.current === null) {
            frameRef.current = requestAnimationFrame(flushCursorDelta);
        }
    }

    function handleRemoteClick() {
        setRipplePos(cursorPosRef.current);
        setClickPulse(prev => prev + 1);

        // Drive whatever's actually under the fake cursor, so it can open/close
        // the notepad window etc. just like a real remote-controlled screen.
        const interactive = elementAtCursor(cursorPosRef.current);
        if (!interactive) return;

        if (interactive.tagName === 'TEXTAREA' || interactive.tagName === 'INPUT') {
            interactive.focus();
        } else {
            interactive.click();
        }
    }

    // Only let typed text reach the notepad while it's actually open on the paired device -
    // otherwise closing it and typing would silently pre-fill it for whenever it reopens.
    function handleNotepadValueChange(next: string) {
        if (!notepadOpenB) return;
        setNotepadValue(next);
    }

    return (
        <section className="pt-12 md:pt-20">
            {/* Title area */}
            <div className="flex flex-col xl:flex-row xl:items-start xl:justify-between gap-8 2xl:gap-16 mx-auto w-full max-w-6xl">
                <div className="flex-shrink-0">
                    <span className="mb-3 flex items-center gap-2 font-body text-xs font-semibold text-dust">
                        <span className="h-1 w-1 rounded-[1px] bg-primary" aria-hidden="true" />
                        {t('about.hero.eyebrow')}
                    </span>
                    <Typography className="font-display text-5xl font-semibold leading-none tracking-tight sm:text-6xl">
                        <span className="text-text">Tooth</span><span className="text-primary">Brush</span>
                    </Typography>
                    <Typography className="font-body text-xl sm:text-2xl font-light italic leading-snug mt-3 text-primary">
                        {t('about.hero.taglineInstall')} {t('about.hero.taglinePair')} {t('about.hero.taglineType')}
                    </Typography>
                </div>

                <div className="flex flex-col gap-1.5 max-w-xl">
                    <Typography type="h5" className="font-body text-text leading-relaxed mb-0">
                        {t('about.hero.line1')}
                    </Typography>
                    <Typography type="h5" className="font-body text-text leading-relaxed">
                        {t('about.hero.line2')}
                    </Typography>
                    {/* The device only types US ASCII, so the examples stay ASCII:
                        a kaomoji or arrow glyphs would be dropped on the target. */}
                    <TypingAnimation
                        texts={[
                            'Hello, world!',
                            'MySecurePassword123!',
                            'Up Up Down Down Left Right Left Right B A Start'
                        ]}
                        typingSpeed={10}
                        pauseTime={1000}
                        repeat={true}
                        className="font-body font-light text-xl text-dust block my-0"
                    />
                    
                    {/* CTA row */}
                    <div className="flex flex-wrap items-center gap-3 mt-5">
                        <a
                            href="https://github.com/eksisto/ToothBridge"
                            target="_blank"
                            rel="noreferrer"
                            className="flex items-center gap-2.5 bg-primary hover:bg-primary/85 text-white font-header font-medium px-5 py-2.5 rounded-lg transition-colors"
                        >
                            <FaGithub className="h-5 w-5" />
                            GitHub
                        </a>
                        {/* The demo only renders on xl+; the anchor would go nowhere smaller */}
                        <a
                            href="#about-demo"
                            className="hidden xl:flex items-center gap-2 border border-ash hover:border-graphite hover:bg-ash/40 text-text font-header font-medium px-5 py-2.5 rounded-lg transition-colors"
                        >
                            {t('about.hero.cta')}
                            <ArrowDownIcon className="h-4 w-4" />
                        </a>
                    </div>
                </div>
            </div>

            {/* Interactive demo - the real capture UI driving a simulated paired device.
                Needs xl+ (KeyboardMouse inside is desktop-only). Runs wider than the text
                sections so both screens stay readable. */}
            <div id="about-demo" className="hidden xl:block mt-14 scroll-mt-4 mx-auto w-full max-w-[1600px]">
                <SectionHeader
                    eyebrow={t('about.demo.eyebrow')}
                    aside={
                        <span className="font-body text-sm text-dust">{t('about.demo.hint')}</span>
                    }
                />
                {/* Size container - the boxes measure themselves against this area via cqw/cqh */}
                <div className="h-[64vh] min-h-[480px] [container-type:size]">
                    <div className="h-full flex flex-row items-center justify-center" style={{ gap: DEMO_GAP }}>
                        <div className="flex" style={{ width: DEMO_BOX_WIDTH }}>
                            <LiveCaptureBox
                                value={notepadValue}
                                onValueChange={handleNotepadValueChange}
                                onCursorDelta={handleCursorDelta}
                                onRemoteClick={handleRemoteClick}
                                onMediaOverlay={flashMediaOverlay}
                            />
                        </div>
                        <div className="flex" style={{ width: DEMO_BOX_WIDTH }}>
                            <DesktopBox
                                label={t('about.hero.pairedDevice')}
                                statusText={t('about.hero.receiving')}
                                screenRef={boxBScreenRef}
                                cursorRef={cursorElRef}
                                initialCursorPos={cursorPosRef.current}
                                ripplePos={ripplePos}
                                clickPulse={clickPulse}
                                mediaOverlay={mediaOverlay}
                                mediaOverlayKey={mediaOverlayKey}
                                notepadOpen={notepadOpenB}
                                onNotepadOpenChange={setNotepadOpenB}
                                notepadValue={notepadValue}
                                notepadReadOnly
                            />
                        </div>
                    </div>
                </div>
            </div>
        </section>
    );
}
