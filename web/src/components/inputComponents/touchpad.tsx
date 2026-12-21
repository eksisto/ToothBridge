import { useState, useRef, useEffect } from "react";
import type { ReactNode } from "react";
import { useTranslation } from "react-i18next";
import { Typography } from "@material-tailwind/react";
import { ClickButtonGroup } from "../shared/buttons";
import type { ClickButtonConfig } from "../shared/buttons";
import { KeyComposer } from "./sharedComponents";
import {
    ArrowPathIcon,
    ArrowUpOnSquareStackIcon,
    CursorArrowRaysIcon,
    ExclamationTriangleIcon,
    LinkIcon,
    SignalSlashIcon,
} from "@heroicons/react/24/outline";
import { ConnectionStatus, isFailureStatus } from "../../context/BLEContext";
import { useLinkLabel } from "../shared/console";
import { Button } from "../ui/button";
import { requestConnect } from "../../lib/appEvents";

interface TouchpadProps {
    captureMouse: boolean;
    commandPassthrough: boolean;
    onTouchStart: (e: TouchEvent) => void;
    onTouchMove: (e: TouchEvent) => void;
    onTouchEnd: (e: TouchEvent) => void;
    onSendMouseClick: (leftClick: number, rightClick: number, middleClick?: number) => void;
    onSendKeyboardShortcut: (keySequence: string[]) => void;
    onSendScroll?: (delta: number) => void;
    leftButtonColumn?: ReactNode;
    rightButtonColumn?: ReactNode;
    status?: ConnectionStatus;
    deviceName?: string | null;
}

export default function Touchpad({
    captureMouse,
    commandPassthrough,
    onTouchStart,
    onTouchMove,
    onTouchEnd,
    onSendMouseClick,
    onSendKeyboardShortcut,
    onSendScroll,
    leftButtonColumn,
    rightButtonColumn,
    status = ConnectionStatus.ready,
    deviceName,
}: TouchpadProps) {
    const { t } = useTranslation();
    const ready = status === ConnectionStatus.ready;
    const offline = status === ConnectionStatus.disconnected;
    const failed = isFailureStatus(status);
    const busy = status === ConnectionStatus.scanning || status === ConnectionStatus.verifying;
    const linkLabel = useLinkLabel(status);
    const StatusIcon = offline
        ? SignalSlashIcon
        : failed
            ? ExclamationTriangleIcon
            : busy
                ? ArrowPathIcon
                : LinkIcon;
    const statusRingClass = offline
        ? "border-ash bg-well text-dust"
        : failed
            ? "border-secondary/40 bg-secondary/10 text-secondary"
            : busy
                ? "border-blueish/40 bg-blueish/10 text-blueish"
                : "border-orange/40 bg-orange/10 text-orange";
    // Multi-touch tracking for scroll
    const lastTwoFingerDistanceRef = useRef<number | null>(null);
    const touchSurfaceRef = useRef<HTMLDivElement | null>(null);
    const SCROLL_SENSITIVITY = 5; // pixels per scroll unit

    // Mouse button configuration and handlers
    const MOUSE_BUTTONS: ClickButtonConfig[] = [
        { id: 'left', label: t('inputs.mouseLeft'), flex: 2, rounded: 'rounded-bl-xl' },
        { id: 'mid', label: t('inputs.mouseMid'), flex: 1, rounded: '' },
        { id: 'right', label: t('inputs.mouseRight'), flex: 2, rounded: 'rounded-br-xl' }
    ];

    const MOUSE_PRESS_MAP: Record<string, [number, number, number]> = {
        'left': [1, 0, 0],
        'mid': [0, 0, 1],
        'right': [0, 1, 0]
    };

    const MOUSE_RELEASE_MAP: Record<string, [number, number, number]> = {
        'left': [2, 0, 0],
        'mid': [0, 0, 2],
        'right': [0, 2, 0]
    };

    const handleMouseButtonPress = (buttonId: string | number) => {
        if (!captureMouse) return;
        const [leftClick, rightClick, middleClick] = MOUSE_PRESS_MAP[buttonId];
        onSendMouseClick(leftClick, rightClick, middleClick);
    };

    const handleMouseButtonRelease = (buttonId: string | number) => {
        if (!captureMouse) return;
        const [leftClick, rightClick, middleClick] = MOUSE_RELEASE_MAP[buttonId];
        onSendMouseClick(leftClick, rightClick, middleClick);
    };

    const getFingerDistance = (touches: TouchList): number | null => {
        if (touches.length < 2) return null;
        const dx = touches[1].clientX - touches[0].clientX;
        const dy = touches[1].clientY - touches[0].clientY;
        return Math.sqrt(dx * dx + dy * dy);
    };

    const handleTouchStart = (e: TouchEvent) => {
        lastTwoFingerDistanceRef.current = null;
        onTouchStart(e);
    };

    const handleTouchMove = (e: TouchEvent) => {
        // Handle 2-finger scroll
        if (e.touches.length === 2 && onSendScroll && captureMouse) {
            e.preventDefault();
            const currentDistance = getFingerDistance(e.touches)!;

            if (lastTwoFingerDistanceRef.current !== null) {
                const delta = lastTwoFingerDistanceRef.current - currentDistance;
                const scrollAmount = Math.round(delta / SCROLL_SENSITIVITY);

                if (scrollAmount !== 0) {
                    onSendScroll(scrollAmount);
                }
            }

            lastTwoFingerDistanceRef.current = currentDistance;
        } else {
            // Single touch - normal cursor movement
            e.preventDefault();
            lastTwoFingerDistanceRef.current = null;
            onTouchMove(e);
        }
    };

    const handleTouchEnd = (e: TouchEvent) => {
        lastTwoFingerDistanceRef.current = null;
        onTouchEnd(e);
    };

    // Attach non-passive event listeners
    useEffect(() => {
        const element = touchSurfaceRef.current;
        if (!element) return;

        element.addEventListener("touchstart", handleTouchStart, { passive: false });
        element.addEventListener("touchmove", handleTouchMove, { passive: false });
        element.addEventListener("touchend", handleTouchEnd, { passive: false });
        element.addEventListener("touchcancel", handleTouchEnd, { passive: false });

        return () => {
            element.removeEventListener("touchstart", handleTouchStart);
            element.removeEventListener("touchmove", handleTouchMove);
            element.removeEventListener("touchend", handleTouchEnd);
            element.removeEventListener("touchcancel", handleTouchEnd);
        };
    }, [captureMouse, onTouchStart, onTouchMove, onTouchEnd, onSendScroll]);

    return (
        <div className="lg:hidden flex flex-col flex-1 my-4 min-h-[15rem] rounded-xl transition-all border border-ash bg-ink relative group overflow-hidden">
            <div className="absolute top-2 left-2 z-30">
                {leftButtonColumn}
            </div>
            
            <div className="absolute top-2 right-2 z-30">
                {rightButtonColumn}
            </div>

            {/* Status panel owns the space between the corner chrome and the
                bottom dock. It is in flow, so a shrinking window squeezes it
                instead of letting it slide under the passthrough hint. */}
            <div className="pointer-events-none relative z-10 flex min-h-0 flex-1 flex-col items-center justify-center gap-2 overflow-hidden px-16 py-2 text-center select-none">
                {ready ? (
                    <>
                        <span className={`flex h-12 w-12 items-center justify-center rounded-full border ${
                            captureMouse ? "border-primary/50 bg-primary/10 text-primary" : "border-ash bg-well text-dust"
                        }`}>
                            <CursorArrowRaysIcon className="h-5 w-5" />
                        </span>
                        <span className="text-sm font-light text-text/85">
                            {captureMouse ? t('inputs.dragToMove') : t('inputs.enableCaptureToUse')}
                        </span>
                        {captureMouse && (
                            <span className="font-header text-xs text-dust" aria-hidden="true">
                                {t('inputs.tapToClick')}
                            </span>
                        )}
                        {deviceName && (
                            <span className="mt-1 font-header text-xs text-dust/80">
                                {deviceName}
                            </span>
                        )}
                    </>
                ) : (
                    <>
                        <span className={`flex h-12 w-12 items-center justify-center rounded-full border ${statusRingClass}`}>
                            <StatusIcon className={`h-5 w-5 ${busy ? "animate-spin" : ""}`} />
                        </span>
                        <span className="font-display text-base font-medium text-text">
                            {offline ? t('liveCapture.offlineTitle') : linkLabel}
                        </span>
                        <span className="max-w-[240px] font-body text-sm leading-relaxed text-dust">
                            {offline ? t('inputs.touchpadOffline') : t('liveCapture.fixLink')}
                        </span>
                        {offline && (
                            <Button
                                type="button"
                                size="sm"
                                className="pointer-events-auto mt-1"
                                onClick={requestConnect}
                            >
                                <LinkIcon className="h-4 w-4" />
                                {t('liveCapture.connectAction')}
                            </Button>
                        )}
                    </>
                )}
            </div>

            {/* Mobile touch surface */}
            <div
                ref={touchSurfaceRef}
                className={`absolute inset-0 rounded-t-xl z-5 touch-none top-0 bottom-16 ${captureMouse ? "bg-background" : ""}`}
            />

            {/* Bottom dock: key composer or the passthrough hint, stacked in
                flow above the click buttons instead of overlapping them. */}
            {commandPassthrough ? (
                <div className="relative z-20 shrink-0">
                    <KeyComposer onSendKeyboardShortcut={onSendKeyboardShortcut} />
                </div>
            ) : (
                <div className="relative z-20 flex shrink-0 flex-col items-center justify-center gap-1 px-2 py-1 mb-2 text-center text-text opacity-70 pointer-events-none select-none">
                    <ArrowUpOnSquareStackIcon className="h-5 w-5 opacity-70 flex-shrink-0" />
                    <Typography
                        type="small"
                        className="font-light"
                        aria-hidden="true"
                    >
                        {t('inputs.enablePassthroughHint')}
                    </Typography>
                </div>
            )}

            {/* The click buttons are absolutely positioned on the bottom edge;
                this spacer reserves their strip so the dock never runs into them. */}
            <div className="h-16 shrink-0" aria-hidden="true" />

            {/* Mobile Click Buttons - 2:1:2 ratio */}
            <ClickButtonGroup
                buttons={MOUSE_BUTTONS}
                onButtonPress={handleMouseButtonPress}
                onButtonRelease={handleMouseButtonRelease}
            />
        </div>
    );
}
