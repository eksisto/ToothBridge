import { useState, useEffect, useRef, useCallback } from "react";
import type { Dispatch, SetStateAction, ChangeEvent, KeyboardEvent } from "react";
import { useTranslation } from "react-i18next";
import {
    PlayCircleIcon,
    Bars3Icon,
    XMarkIcon,
    ClipboardIcon,
    PlayIcon,
    LinkIcon,
    ArrowPathIcon,
    ExclamationTriangleIcon,
    QuestionMarkCircleIcon,
    CpuChipIcon,
    SignalSlashIcon,
    LanguageIcon,
    CheckIcon,
    FolderIcon,
    SunIcon,
    MoonIcon,
    EllipsisHorizontalIcon,
} from "@heroicons/react/24/outline";

import { useBLEContext, ConnectionStatus, isFailureStatus } from "../../context/BLEContext";
import { FAILURE_GUIDANCE } from "../../services/connection/failure";
import { FailureNotice } from "../shared/FailureNotice";
import AuthenticationOverlay from "../overlays/AuthenticationOverlay";
import { authStateManager, AuthState } from "../../services/localSecurity/AuthStateManager";
import { persistLanguage, type SupportedLanguage } from "../../i18n";
import { useTheme } from "../../context/ThemeContext";
import { isTauriHost } from "../../services/transport";
import { createRenamePacket } from "../../services/packetService/packetFunctions";
import { StatusDot } from "../shared/console";
import { Button } from "../ui/button";
import { CopyDiagnosticsItem } from "./CopyDiagnosticsItem";
import { REQUEST_CONNECT_EVENT } from "../../lib/appEvents";

export function useClickOrLongPress(longPressTime = 2000) {
    const timerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
    const [longPressed, setLongPressed] = useState(false);

    const start = useCallback(
        (onLongPress?: () => void) => {
            setLongPressed(false);
            // Start a timeout for long press
            timerRef.current = setTimeout(() => {
                setLongPressed(true);
                if (onLongPress) onLongPress();
            }, longPressTime);
        },
        [longPressTime]
    );

    const cancel = useCallback(() => {
        if (timerRef.current) clearTimeout(timerRef.current);
        timerRef.current = null;
    }, []);

    const end = useCallback(
        (onClick?: () => void) => {
            if (timerRef.current) clearTimeout(timerRef.current);
            timerRef.current = null;
            if (!longPressed && onClick) {
                onClick();
            }
        },
        [longPressed]
    );

    return { start, cancel, end, longPressed };
}

interface EditableDeviceNameProps {
    name: string;
    setName: Dispatch<SetStateAction<string>>;
    isEditing: boolean;
    setIsEditing: Dispatch<SetStateAction<boolean>>;
    isHovering: boolean;
}

function EditableDeviceName({ name, setName, isEditing, setIsEditing, isHovering }: EditableDeviceNameProps) {
    const { t } = useTranslation();
    // Once user unfocuses from editing
    const handleBlur = () => {
        setIsEditing(false);
    };

    // Once user presses "Enter" while editing
    const handleKeyPress = (e: KeyboardEvent<HTMLInputElement>) => {
        if (e.key === "Enter") {
            setIsEditing(false);
        }
    };

    if (isEditing) {
        return (
            <input
                value={name}
                onChange={(e: ChangeEvent<HTMLInputElement>) => setName(e.target.value)}
                onBlur={handleBlur}
                onKeyDown={handleKeyPress}
                className="bg-transparent border-b border-primary outline-none text-sm font-medium flex-1 min-w-0 py-0.5"
                autoFocus
            />
        );
    }

    return (
        <div className="relative flex-1 min-w-0">
            <span
                className={`block text-sm font-medium truncate transition-opacity duration-150 ${isHovering ? "opacity-0" : "opacity-100"}`}
            >
                {name}
            </span>
            <span
                className={`absolute inset-0 flex items-center text-xs text-dust truncate transition-opacity duration-150 ${isHovering ? "opacity-100" : "opacity-0"}`}
            >
                {t('navbar.holdToRename')}
            </span>
        </div>
    );
}

// Border colour for each connection status, shared by the device button and
// the mobile menu toggle (upstream's scheme: the border itself is the indicator).
// Disconnected is neutral, not an error: the status LED carries the state, and a
// red outline on first launch would read as a fault.
function statusBorderClass(status: ConnectionStatus): string {
    return (
        {
            [ConnectionStatus.disconnected]: "border-ash",
            [ConnectionStatus.ready]: "border-success",
            [ConnectionStatus.connected]: "border-orange",
            [ConnectionStatus.unsupported]: "border-orange",
            [ConnectionStatus.verifying]: "border-blueish animate-pulse",
            [ConnectionStatus.mismatch]: "border-secondary",
            [ConnectionStatus.downgrade]: "border-secondary",
            [ConnectionStatus.legacyPairing]: "border-secondary",
            [ConnectionStatus.hostMtuTooSmall]: "border-orange",
            [ConnectionStatus.handshakeFailed]: "border-secondary",
            [ConnectionStatus.scanning]: "border-blueish animate-pulse",
        }[status] || "border-orange"
    );
}

interface ConnectionBannerProps {
    onChangeOverlay: (overlay: string | null) => void;
    /** Runs the auth gate and starts a new connection (same path as the navbar button). */
    onReconnect: () => void;
}

// Language selector: the trigger is icon-only so it does not add a long label
// to the right cluster; the menu lists each language in its native name so
// users can always find theirs regardless of the current UI language.
function LanguageSwitcher() {
    const { i18n, t } = useTranslation();
    const [open, setOpen] = useState(false);
    const label = t('language.label');

    const languages: { code: SupportedLanguage; label: string }[] = [
        { code: "en", label: t('language.en') },
        { code: "zh-CN", label: t('language.zhCN') },
    ];

    return (
        <div className="relative">
            <button
                id="language-switcher"
                aria-label={label}
                title={label}
                aria-haspopup="menu"
                aria-expanded={open}
                onClick={() => setOpen((prev) => !prev)}
                className="flex h-11 w-11 items-center justify-center rounded-md text-dust hover:text-text hover:bg-ash/60 transition-colors cursor-pointer"
            >
                <LanguageIcon className="h-5 w-5" />
            </button>

            {open && (
                <>
                    {/* Invisible backdrop: clicking anywhere else closes the menu */}
                    <div className="fixed inset-0 z-[9990]" onClick={() => setOpen(false)} />
                    <div
                        className="absolute right-0 top-full mt-1 rounded-lg bg-ink border border-ash shadow-panel z-[9991] py-1 min-w-[160px]"
                        role="menu"
                    >
                        {languages.map((lang) => (
                            <button
                                key={lang.code}
                                role="menuitem"
                                onClick={() => {
                                    i18n.changeLanguage(lang.code);
                                    persistLanguage(lang.code);
                                    setOpen(false);
                                }}
                                className={`w-full min-h-11 flex items-center justify-between px-4 py-2 text-sm hover:bg-ash/60 transition-colors ${
                                    i18n.language === lang.code ? "text-primary font-semibold" : "text-text"
                                }`}
                            >
                                <span>{lang.label}</span>
                                {i18n.language === lang.code && <CheckIcon className="h-4 w-4" />}
                            </button>
                        ))}
                    </div>
                </>
            )}
        </div>
    );
}

// Persistent banner for states that need user action. The failure object says
// *why* the link did not become ready; the status only says which surface
// shows it. Copy and actions come from the failure's category, so two different
// branches can no longer share one vague sentence. Every writer of these
// statuses also publishes a failure (BLEContext's failConnection is the only
// one), so there is no status-only fallback to drift out of date.
function ConnectionBanner({ onChangeOverlay, onReconnect }: ConnectionBannerProps) {
    const { t } = useTranslation();
    const { status, failure, lastFailure, dismissFailure, retryVerify, disconnect } = useBLEContext()!;

    if (isFailureStatus(status) && failure) {
        const guidance = FAILURE_GUIDANCE[failure.category];
        const tone = status === ConnectionStatus.hostMtuTooSmall
            ? {
                frame: 'bg-orange/20 border-orange',
                icon: 'text-orange',
                action: 'bg-orange text-white hover:bg-orange/85',
            }
            : {
                frame: 'bg-secondary/20 border-secondary',
                icon: 'text-secondary',
                action: 'bg-secondary text-white hover:bg-secondary/85',
            };

        return (
            <div className={`w-full ${tone.frame} border-b px-5 py-2 flex flex-wrap items-center justify-between gap-2`}>
                <div className="flex items-start gap-2 min-w-0">
                    <ExclamationTriangleIcon className={`h-5 w-5 shrink-0 mt-0.5 ${tone.icon}`} />
                    <div className="min-w-0">
                        <FailureNotice failure={failure} />
                    </div>
                </div>
                {(guidance.retryVerify || guidance.repair || guidance.reconnect) && (
                    <div className="flex items-center gap-2 shrink-0">
                        {guidance.retryVerify && (
                            <Button variant="secondary" size="sm" onClick={retryVerify}>
                                <ArrowPathIcon className="h-4 w-4" />
                                {t('navbar.banner.retryVerify')}
                            </Button>
                        )}
                        {guidance.repair && (
                            <Button size="sm" className={tone.action} onClick={() => onChangeOverlay("pair")}>
                                <LinkIcon className="h-4 w-4" />
                                {t('navbar.banner.repair')}
                            </Button>
                        )}
                        {guidance.reconnect && (
                            <Button size="sm" className={tone.action} onClick={() => void disconnect()}>
                                {t('navbar.banner.reconnect')}
                            </Button>
                        )}
                    </div>
                )}
            </div>
        );
    }

    // A failure that outlived its link. sessionLost() clears `failure`, so a
    // handshake that fails and then drops would leave nothing but a bare
    // "disconnected". Only reconnect and dismiss are offered: retrying VERIFY
    // needs a live transport, and re-pairing starts from a connection too.
    // This button starts a new link, unlike the live banner's `reconnect`,
    // which tears the broken one down. That is why it has its own copy key.
    if (status === ConnectionStatus.disconnected && lastFailure) {
        return (
            <div className="w-full bg-secondary/20 border-b border-secondary px-5 py-2 flex flex-wrap items-center justify-between gap-2">
                <div className="flex items-start gap-2 min-w-0">
                    <ExclamationTriangleIcon className="h-5 w-5 shrink-0 mt-0.5 text-secondary" />
                    <div className="min-w-0">
                        <span className="block text-text text-sm font-body break-words">
                            {lastFailure.deviceName
                                ? t('navbar.banner.lastFailureDevice', { device: lastFailure.deviceName })
                                : t('navbar.banner.lastFailure')}
                        </span>
                        <FailureNotice failure={lastFailure} />
                    </div>
                </div>
                <div className="flex items-center gap-2 shrink-0">
                    <Button variant="danger" size="sm" onClick={onReconnect}>
                        {t('navbar.banner.connectAgain')}
                    </Button>
                    <Button variant="secondary" size="sm" onClick={dismissFailure}>
                        {t('navbar.banner.dismiss')}
                    </Button>
                </div>
            </div>
        );
    }

    if (status === ConnectionStatus.downgrade) {
        return (
            <div className="w-full bg-secondary/20 border-b border-secondary px-5 py-2 flex flex-wrap items-center justify-between gap-2">
                <div className="flex items-center gap-2 min-w-0">
                    <ExclamationTriangleIcon className="h-5 w-5 text-secondary shrink-0" />
                    <span className="text-text text-sm font-body break-words">
                        {t('navbar.banner.downgrade')}
                    </span>
                </div>
                <Button variant="danger" size="sm" className="shrink-0" onClick={() => onChangeOverlay("pair")}>
                    <LinkIcon className="h-4 w-4" />
                    {t('navbar.banner.repair')}
                </Button>
            </div>
        );
    }

    if (status === ConnectionStatus.connected) {
        return (
            <div className="w-full bg-orange/20 border-b border-orange px-5 py-2 flex flex-wrap items-center justify-between gap-2">
                <div className="flex items-center gap-2 min-w-0">
                    <ExclamationTriangleIcon className="h-5 w-5 text-orange shrink-0" />
                    <span className="text-text text-sm font-body break-words">
                        {t('navbar.banner.notRecognized')}
                    </span>
                </div>
                <Button
                    size="sm"
                    className="shrink-0 bg-orange text-white hover:bg-orange/85"
                    onClick={() => onChangeOverlay("pair")}
                >
                    <LinkIcon className="h-4 w-4" />
                    {t('navbar.pairDevice')}
                </Button>
            </div>
        );
    }

    return null;
}

// One-shot toast for the first send failure of a connection (sends are
// write-without-response, so failures are otherwise invisible)
function SendErrorToast() {
    const { lastSendError, dismissSendError } = useBLEContext()!;

    useEffect(() => {
        if (!lastSendError) return;
        const timer = setTimeout(dismissSendError, 6000);
        return () => clearTimeout(timer);
    }, [lastSendError, dismissSendError]);

    if (!lastSendError) return null;

    return (
        <div
            className="fixed bottom-4 right-4 z-[10000] bg-ink border border-orange/60 text-text text-sm font-body rounded-lg px-4 py-3 shadow-panel cursor-pointer max-w-xs"
            onClick={dismissSendError}
            role="alert"
        >
            {lastSendError}
        </div>
    );
}

interface ConnectionButtonProps {
    onConnect: () => void;
}

// Status icon for a given device
function ConnectionButton({ onConnect }: ConnectionButtonProps) {
    const { t } = useTranslation();
    const LONG_PRESS_DURATION = 2000;
    const { status, device, sendEncrypted } = useBLEContext()!;
    const { start, end, cancel, longPressed } = useClickOrLongPress(LONG_PRESS_DURATION);
    const [progress, setProgress] = useState(0);
    const [isEditing, setIsEditing] = useState(false);
    const [isHovering, setIsHovering] = useState(false);
    const [wasLongPressed, setWasLongPressed] = useState(false);
    const intervalRef = useRef<ReturnType<typeof setInterval> | null>(null); // track interval across renders
    const longPressTriggered = useRef(false);


    const [name, setName] = useState(device?.name || t('navbar.connectToDevice'));
    // Sync name when device changes
    useEffect(() => {
        setName(device?.name || t('navbar.connectToDevice'));
    }, [device, t]);
    // Show progress while the desktop scan runs (it takes several seconds
    // with no other visual feedback)
    useEffect(() => {
        if (status === ConnectionStatus.scanning) setName(t('navbar.scanning'));
    }, [status, t]);

    const borderClass = statusBorderClass(status);


    // Once isEditing becmes false, if the device name was changed by the user, notify the device
    useEffect(() => {
        if (isEditing === false && wasLongPressed) {
            // This runs only when isEditing becomes false
            if(device?.name !== name){
                setName(name+'\0')

                var renamePacket = createRenamePacket(name);
                sendEncrypted(renamePacket) // 3 indicated a rename packet
                setWasLongPressed(false);
            }
        }
    }, [isEditing, device?.name, name, sendEncrypted]); // Trigger whenever these change

    // Wrapper for start that also increments progress
    const handleStart = (callback: () => void) => {
        if (!device) return;

        setProgress(0);
        longPressTriggered.current = false;
        const startTime = Date.now();

        intervalRef.current = setInterval(() => {
            const elapsed = Date.now() - startTime;
            const percentage = Math.min((elapsed / LONG_PRESS_DURATION) * 100, 100);
            setProgress(percentage);

            if (elapsed >= LONG_PRESS_DURATION) {
                clearInterval(intervalRef.current!);
                intervalRef.current = null;
                longPressTriggered.current = true;
                setWasLongPressed(true);
                callback(); // long press action
            }
        }, 16);
    };

    // On cancel or end
    const handleEnd = (clickFn?: () => void) => {
        if (intervalRef.current) {
            clearInterval(intervalRef.current);
            intervalRef.current = null;
        }
        setProgress(0);

        // One-shot flag: a long press that ended with the device gone (rename
        // then esp_restart) left it set, and the next mouseup was swallowed
        // even though mousedown could no longer reach handleStart() without a
        // device. Clear it on every end so the button cannot stay dead.
        const wasLongPress = longPressTriggered.current;
        longPressTriggered.current = false;
        if (!wasLongPress) {
            clickFn?.();
        }
    };

    // Wrapper to check auth before connecting
    const handleConnectClick = onConnect;

    return (
        <button
            id="connection-button"
            title={t('navbar.connectTooltip')}
            className={`relative flex items-center gap-2.5 w-full h-11 px-3.5 rounded-lg border bg-well/60 transition-colors overflow-hidden min-w-0 cursor-pointer
                ${borderClass} hover:border-text`}
            style={{
                backgroundImage: `linear-gradient(to right, var(--progress-fill) 0%, var(--progress-fill) ${progress}%, transparent ${progress}%, transparent 100%)`,
                backgroundRepeat: 'no-repeat',
                transition: 'background-image 0.016s linear'
            }}
            onMouseDown={() => {if (device && status === ConnectionStatus.ready) handleStart(() => setIsEditing(true));}}
            onMouseLeave={() => {handleEnd(cancel); setIsHovering(false);}}
            onMouseUp={() => handleEnd(handleConnectClick)}
            onTouchStart={() => {if (device && status === ConnectionStatus.ready) handleStart(() => setIsEditing(true));}}
            onTouchCancel={() => {handleEnd(cancel);}}
            onTouchEnd={() => handleEnd(handleConnectClick)}
            onMouseEnter={() => {if (status === ConnectionStatus.ready) setIsHovering(true)}}
        >
            <StatusDot status={status} pulse />
            <EditableDeviceName
                isEditing={isEditing}
                setIsEditing={setIsEditing}
                name={name}
                setName={setName}
                isHovering={isHovering}
            ></EditableDeviceName>
        </button>
    );
}

interface NavbarProps {
    onChangeOverlay: (overlay: string | null) => void;
    onNavigate: (view: string) => void;
    activeView: string;
    activeOverlay: string | null;
}

interface NavItemProps {
    active: boolean;
    disabled: boolean;
    onClick: () => void;
    Icon: typeof PlayIcon;
    label: string;
}

// Theme toggle: one click flips the whole app. The icon is the theme being
// switched *to*, so the dark instrument offers a sun ("turn the light on").
function ThemeSwitcher() {
    const { t } = useTranslation();
    const { theme, toggleTheme } = useTheme();
    const label = theme === "dark" ? t('theme.switchToLight') : t('theme.switchToDark');

    return (
        <button
            id="theme-switcher"
            aria-label={label}
            title={label}
            onClick={toggleTheme}
            className="flex h-11 w-11 items-center justify-center rounded-md text-dust hover:text-text hover:bg-ash/60 transition-colors cursor-pointer"
        >
            {theme === "dark" ? <SunIcon className="h-5 w-5" /> : <MoonIcon className="h-5 w-5" />}
        </button>
    );
}

// Primary navigation: view tabs with an underline indicator that meets the
// navbar's bottom hairline
function NavItem({ active, disabled, onClick, Icon, label }: NavItemProps) {
    return (
        <button
            disabled={disabled}
            onClick={onClick}
            className={`relative flex items-center gap-2 px-3 min-w-0 self-stretch text-sm font-medium border-b-2 -mb-px transition-colors
                ${active
                    ? "border-primary text-text"
                    : "border-transparent text-dust hover:text-text"}
                ${disabled ? "cursor-not-allowed text-graphite hover:text-graphite" : "cursor-pointer"}`}
        >
            <Icon className="h-[18px] w-[18px] shrink-0" />
            <span className="font-body truncate">{label}</span>
        </button>
    );
}

// Item in the desktop utilities menu (and the mobile action list): quiet row
// with an icon, full-width target, disabled state explained by a wrapper title.


export default function Navbar({ onChangeOverlay, onNavigate, activeView, activeOverlay }: NavbarProps) {
    const { t } = useTranslation();
    const [isOpen, setIsOpen] = useState(false);
    const [toolsOpen, setToolsOpen] = useState(false);
    const [showAuthOverlay, setShowAuthOverlay] = useState(false);
    const [authState, setAuthState] = useState<AuthState | null>(null);
    const { status, device, connectToDevice, disconnect, fileTransferActive } = useBLEContext()!;

    // Subscribe to auth state
    useEffect(() => {
        const unsubscribe = authStateManager.subscribe((newState) => {
            console.log("[Navbar] Auth state changed to:", newState);
            setAuthState(newState);

            // Auto-hide auth overlay if it becomes unlocked (prevents flashing)
            if (newState === AuthState.UNLOCKED && showAuthOverlay) {
                setShowAuthOverlay(false);
            }
        });

        // Initialize auth state on mount - do NOT show overlay automatically
        authStateManager.initialize();

        return unsubscribe;
    }, [showAuthOverlay]);

    // Auth is checked in exactly one place: every "connect" affordance in the
    // app (navbar button, empty-state CTAs) funnels through this callback, so a
    // locked vault always raises the unlock overlay first.
    const requestConnect = useCallback(() => {
        if (authState === null) return;
        if (authState !== AuthState.UNLOCKED) {
            setShowAuthOverlay(true);
            return;
        }
        void connectToDevice();
    }, [authState, connectToDevice]);

    useEffect(() => {
        const handler = () => requestConnect();
        window.addEventListener(REQUEST_CONNECT_EVENT, handler);
        return () => window.removeEventListener(REQUEST_CONNECT_EVENT, handler);
    }, [requestConnect]);

    // Input views stay reachable without a link: each one explains what is
    // missing and holds its send controls disabled, which is clearer than tabs
    // that silently refuse to open. Firmware update needs a link that is not
    // carrying user traffic: flashing re-enumerates USB and any active BLE
    // session would be torn down mid-flash.
    const updatesBlocked = fileTransferActive
        || status === ConnectionStatus.ready
        || status === ConnectionStatus.connected
        || status === ConnectionStatus.unsupported
        || status === ConnectionStatus.verifying
        || status === ConnectionStatus.mismatch
        || status === ConnectionStatus.downgrade
        || status === ConnectionStatus.legacyPairing
        || status === ConnectionStatus.handshakeFailed
        || status === ConnectionStatus.hostMtuTooSmall;
    const updateBlockedTitle = updatesBlocked
        ? t(status === ConnectionStatus.disconnected ? 'navbar.updateNeedsIdleLink' : 'navbar.disconnectToUpdate')
        : undefined;

    // Auto-close the pair overlay when pairing just succeeded or the device
    // dropped — but NOT when it was opened while already ready (Re-pair
    // entry), so only act on a status change, not on the status at open time
    const prevStatusRef = useRef(status);
    useEffect(() => {
        const prevStatus = prevStatusRef.current;
        prevStatusRef.current = status;

        if (activeOverlay !== "pair") return;

        const becameReady = prevStatus !== ConnectionStatus.ready && status === ConnectionStatus.ready;
        const becameDisconnected = prevStatus !== ConnectionStatus.disconnected && status === ConnectionStatus.disconnected;
        if (becameReady || becameDisconnected) {
            onChangeOverlay(null);
        }
    }, [activeOverlay, status, onChangeOverlay]);

    // Mobile menu entry, shared by the view and action lists
    const mobileItemClass = (active: boolean) =>
        `flex min-h-11 font-body items-center gap-3 px-3 py-2 rounded-md text-sm transition-colors ${
            active ? "bg-ash/60 text-text" : "hover:bg-ash/60 text-dust hover:text-text"
        }`;
    const toolsItemClass = (active: boolean) =>
        `w-full min-h-11 flex items-center gap-2.5 px-3 py-2 rounded-md text-sm transition-colors text-left ${
            active ? "bg-ash/60 text-text" : "text-dust hover:text-text hover:bg-ash/60"
        } disabled:cursor-not-allowed disabled:opacity-40 disabled:hover:bg-transparent disabled:hover:text-dust`;

    return (
        <>
        <div id="navbar" className="w-full bg-ink text-text border-b border-ash">
            <ConnectionBanner onChangeOverlay={onChangeOverlay} onReconnect={requestConnect} />
            <div className="relative flex justify-between gap-4 h-14 items-stretch px-5">
                {/* Left: Logo */}
                <div className="flex items-center gap-2.5 shrink-0 cursor-pointer select-none" onClick={() => setIsOpen(false)}>
                    <span role="img" aria-label="ToothBrush" className="brand-mark h-8 w-8 text-text" />
                    <span className="hidden md:block font-display font-semibold text-[17px] tracking-[0.02em] text-text">
                        ToothBrush
                    </span>
                </div>

                {/* Center: Desktop menu. In flow between logo and right cluster,
                    not absolutely centred: an absolute box kept its content width
                    and overlapped the right cluster once the row got narrow (the
                    diagnostics button landed on the theme switch). flex-1 lets it
                    take the space that is actually left. The view tabs stretch to
                    the row height so their underline meets the navbar's bottom border. */}
                <div className="hidden lg:flex flex-1 min-w-0 justify-center items-center gap-1">
                    <NavItem
                        active={activeView === "live"}
                        disabled={false}
                        onClick={() => onNavigate("live")}
                        Icon={PlayIcon}
                        label={t('navbar.liveCapture')}
                    />
                    <NavItem
                        active={activeView === "paste"}
                        disabled={false}
                        onClick={() => onNavigate("paste")}
                        Icon={ClipboardIcon}
                        label={t('navbar.paste')}
                    />
                    <NavItem
                        active={activeView === "files"}
                        disabled={false}
                        onClick={() => onNavigate("files")}
                        Icon={FolderIcon}
                        label={t('navbar.files')}
                    />
                    <NavItem
                        active={activeView === "about"}
                        disabled={false}
                        onClick={() => onNavigate("about")}
                        Icon={QuestionMarkCircleIcon}
                        label={t('navbar.about')}
                    />

                </div>

                {/* Right: utilities menu, theme/language switchers, the single
                    connection control, and the mobile hamburger. Utility actions
                    live in the menu so the tab row stays pure navigation. */}
                <div className="flex items-center gap-1.5 shrink-0">
                    <div className="relative hidden lg:block">
                        <button
                            id="navbar-tools"
                            type="button"
                            aria-label={t('navbar.tools')}
                            title={t('navbar.tools')}
                            aria-haspopup="menu"
                            aria-expanded={toolsOpen}
                            onClick={() => setToolsOpen((prev) => !prev)}
                            className="flex h-11 w-11 items-center justify-center rounded-md text-dust hover:text-text hover:bg-ash/60 transition-colors cursor-pointer"
                        >
                            <EllipsisHorizontalIcon className="h-5 w-5" />
                        </button>
                        {toolsOpen && (
                            <>
                                <div className="fixed inset-0 z-[9990]" onClick={() => setToolsOpen(false)} />
                                <div role="menu" className="absolute right-0 top-full mt-1 z-[9991] min-w-[210px] rounded-lg border border-ash bg-ink p-1.5 shadow-panel">
                                    <button
                                        type="button"
                                        role="menuitem"
                                        disabled={updatesBlocked}
                                        title={updateBlockedTitle}
                                        className={toolsItemClass(activeOverlay === "update")}
                                        onClick={() => { onChangeOverlay("update"); setToolsOpen(false); }}
                                    >
                                        <CpuChipIcon className="h-4 w-4 shrink-0" />
                                        <span>{t('navbar.update')}</span>
                                    </button>
                                    <button
                                        type="button"
                                        role="menuitem"
                                        title={t('navbar.showQuickStartTooltip')}
                                        className={toolsItemClass(false)}
                                        onClick={() => { onChangeOverlay("quickstart"); setToolsOpen(false); }}
                                    >
                                        <PlayCircleIcon className="h-4 w-4 shrink-0" />
                                        <span>{t('navbar.quickStart')}</span>
                                    </button>
                                    {isTauriHost() && (
                                        <CopyDiagnosticsItem itemClassName={toolsItemClass(false)} role="menuitem" />
                                    )}
                                    {(device !== null || status !== ConnectionStatus.disconnected) && (
                                        <div className="my-1 h-px bg-ash" role="separator" />
                                    )}
                                    {device !== null && (
                                        <button
                                            type="button"
                                            role="menuitem"
                                            className={toolsItemClass(activeOverlay === "pair")}
                                            onClick={() => { onChangeOverlay("pair"); setToolsOpen(false); }}
                                        >
                                            {status === ConnectionStatus.connected
                                                ? <LinkIcon className="h-4 w-4 shrink-0" />
                                                : <ArrowPathIcon className="h-4 w-4 shrink-0" />}
                                            <span>{status === ConnectionStatus.connected ? t('navbar.pairDevice') : t('navbar.repairDevice')}</span>
                                        </button>
                                    )}
                                    {status !== ConnectionStatus.disconnected && (
                                        // A disabled button swallows hover events in some
                                        // webviews, so the reason lives on a wrapper: the
                                        // pointer still gets a tooltip while the item is greyed
                                        // out during a transfer.
                                        <div
                                            className="block"
                                            title={fileTransferActive
                                                ? t('navbar.disconnectDuringTransfer')
                                                : t('navbar.disconnectTooltip')}
                                        >
                                            <button
                                                type="button"
                                                role="menuitem"
                                                disabled={fileTransferActive}
                                                className={toolsItemClass(false)}
                                                onClick={() => { void disconnect(); setToolsOpen(false); }}
                                            >
                                                <SignalSlashIcon className="h-4 w-4 shrink-0" />
                                                <span>{t('navbar.disconnect')}</span>
                                            </button>
                                        </div>
                                    )}
                                </div>
                            </>
                        )}
                    </div>
                    <ThemeSwitcher />
                    <LanguageSwitcher />

                    {/* Desktop */}
                    <div className="hidden lg:block min-w-[190px] ml-1">
                        <ConnectionButton onConnect={requestConnect} />
                    </div>

                    {/* Mobile Hamburger */}
                    <button
                        id="navbar-toggle"
                        onClick={() => setIsOpen(!isOpen)}
                        className={`lg:hidden flex items-center gap-2 h-11 px-3 rounded-lg border ${statusBorderClass(status)} hover:border-text transition-colors cursor-pointer focus:outline-none max-w-[220px] overflow-hidden`}
                        aria-label={t('navbar.toggleMenu')}
                    >
                        <StatusDot status={status} pulse />
                        <span className="font-body font-medium text-sm truncate min-w-0 flex-1 text-left">
                            {device?.name || t('navbar.notConnected')}
                        </span>
                        {isOpen ? <XMarkIcon className="h-5 w-5 text-dust shrink-0" /> : <Bars3Icon className="h-5 w-5 text-dust shrink-0" />}
                    </button>
                </div>
            </div>

            {/* Mobile Dropdown Menu */}
            {isOpen && (
                <div className="lg:hidden flex flex-col gap-1 px-5 pb-4">
                    <button
                        disabled={false}
                        className={mobileItemClass(activeView === "live")}
                        onClick={() => {
                            onNavigate("live");
                            setIsOpen(false);
                        }}
                    >
                        <PlayIcon className="h-5 w-5" />
                        <span>{t('navbar.liveCapture')}</span>
                    </button>

                    <button
                        disabled={false}
                        className={mobileItemClass(activeView === "paste")}
                        onClick={() => {
                            onNavigate("paste");
                            setIsOpen(false);
                        }}
                    >
                        <ClipboardIcon className="h-5 w-5" />
                        <span>{t('navbar.paste')}</span>
                    </button>

                    <button
                        disabled={false}
                        className={mobileItemClass(activeView === "files")}
                        onClick={() => {
                            onNavigate("files");
                            setIsOpen(false);
                        }}
                    >
                        <FolderIcon className="h-5 w-5" />
                        <span>{t('navbar.files')}</span>
                    </button>

                    <button
                        disabled={false}
                        className={mobileItemClass(activeView === "about")}
                        onClick={() => {
                            onNavigate("about");
                            setIsOpen(false);
                        }}
                    >
                        <QuestionMarkCircleIcon className="h-5 w-5" />
                        <span>{t('navbar.about')}</span>
                    </button>

                    {/* Horizontal Separator */}
                    <div className="h-px bg-ash my-2"></div>

                    <div className="flex flex-col gap-1">
                        <button
                            disabled={updatesBlocked}
                            className={mobileItemClass(activeOverlay === "update")}
                            title={updateBlockedTitle}
                            onClick={() => {
                                onChangeOverlay("update");
                                setIsOpen(false);
                            }}
                        >
                            <CpuChipIcon className="h-5 w-5" />
                            <span>{t('navbar.update')}</span>
                        </button>

                        <button
                            disabled={false}
                            className={mobileItemClass(false)}
                            onClick={() => {
                                onChangeOverlay("quickstart");
                                setIsOpen(false);
                            }}
                        >
                            <PlayCircleIcon className="h-5 w-5" />
                            <span>{t('navbar.quickStart')}</span>
                        </button>

                        {isTauriHost() && (
                            <CopyDiagnosticsItem
                                itemClassName={mobileItemClass(false)}
                                iconClassName="h-5 w-5"
                            />
                        )}

                        {device !== null && (
                            <button
                                className={mobileItemClass(false)}
                                onClick={() => {
                                    onChangeOverlay("pair");
                                    setIsOpen(false);
                                }}
                            >
                                {status === ConnectionStatus.connected ? (
                                    <LinkIcon className="h-5 w-5" />
                                ) : (
                                    <ArrowPathIcon className="h-5 w-5" />
                                )}
                                <span>{status === ConnectionStatus.connected ? t('navbar.pairDevice') : t('navbar.repairDevice')}</span>
                            </button>
                        )}

                        {status !== ConnectionStatus.disconnected && (
                            <div
                                className="block"
                                title={fileTransferActive
                                    ? t('navbar.disconnectDuringTransfer')
                                    : t('navbar.disconnectTooltip')}
                            >
                                <button
                                    disabled={fileTransferActive}
                                    className={mobileItemClass(false)}
                                    onClick={() => {
                                        void disconnect();
                                        setIsOpen(false);
                                    }}
                                >
                                    <SignalSlashIcon className="h-5 w-5" />
                                    <span>{t('navbar.disconnect')}</span>
                                </button>
                            </div>
                        )}
                    </div>

                    <ConnectionButton onConnect={requestConnect} />
                </div>
            )}
        </div>

        {showAuthOverlay && (
            <AuthenticationOverlay
                onAuthSuccess={() => {
                    setShowAuthOverlay(false);
                    connectToDevice();
                }}
                onClose={() => setShowAuthOverlay(false)}
            />
        )}

        <SendErrorToast />
        </>
    );
}
