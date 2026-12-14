import { useCallback, useEffect, useRef, useState } from "react";
import { useTranslation } from "react-i18next";
import {
    ArrowUpTrayIcon,
    CheckCircleIcon,
    DocumentIcon,
    ExclamationTriangleIcon,
    FolderOpenIcon,
    LinkIcon,
    TrashIcon,
    XMarkIcon,
} from "@heroicons/react/24/outline";
import { useBLEContext, ConnectionStatus, MIN_FIRMWARE_VERSION } from "../context/BLEContext";
import type { FileCaps, FilePhase } from "../context/BLEContext";
import {
    FILE_BACKEND_INTERNAL,
    FILE_BACKEND_SD,
    FILE_CAPS_PROTOCOL_V2,
    capsFormatAllowed,
    capsSecureErase,
    capsSdError,
    capsSdForeign,
    capsSdNeedsAttention,
    capsSdNeedsFormat,
    capsSdPresent,
} from "../services/fileTransfer/caps";
import { formatErrorKey } from "../services/fileTransfer/format";
import { getErrorMessage, formatBytes, formatCapsBytes } from "../lib/utils";
import { isFileTransferCancelled, localizeFileTransferError } from "../services/fileTransfer/errors";
import PageHeader from "../components/shared/PageHeader";
import { StatusDot, useLinkLabel } from "../components/shared/console";
import { requestConnect } from "../lib/appEvents";

function phaseLabel(phase: FilePhase, t: (key: string) => string): string {
    if (phase === "storing") return t("files.storing");
    if (phase === "hashing") return t("files.hashing");
    return t("files.sending");
}

function ReadoutCell({ label, value, detail }: { label: string; value: string; detail?: string }) {
    return (
        <div className="bg-ink p-3.5">
            <div className="font-display text-[10px] uppercase tracking-[0.16em] text-dust">{label}</div>
            <div className="mt-1.5 font-display text-base font-semibold text-text">{value}</div>
            {detail && <div className="mt-0.5 font-header text-[10px] text-dust/80">{detail}</div>}
        </div>
    );
}

export default function Files() {
    const { t } = useTranslation();
    const { status, fileCaps, requestFileCaps, sendFile, cancelFileTransfer, clearUploads, formatSd, unsupportedFirmwareVersion } = useBLEContext()!;
    const linkLabel = useLinkLabel(status);

    const [files, setFiles] = useState<File[]>([]);
    const [busy, setBusy] = useState(false);
    const [formatting, setFormatting] = useState(false);
    const [confirmFormat, setConfirmFormat] = useState(false);
    const [secureErase, setSecureErase] = useState(false);
    // Guards the destructive action against a double click that lands before
    // React re-renders the disabled button. State alone is not synchronous.
    const formattingRef = useRef(false);
    const [dragOver, setDragOver] = useState(false);
    const [current, setCurrent] = useState<{ index: number; sent: number; total: number; phase: FilePhase } | null>(null);
    const [message, setMessage] = useState<string | null>(null);
    const [error, setError] = useState<string | null>(null);
    const inputRef = useRef<HTMLInputElement | null>(null);

    useEffect(() => {
        if (status === ConnectionStatus.ready && !fileCaps) {
            void requestFileCaps();
        }
    }, [status, fileCaps, requestFileCaps]);

    const addFiles = useCallback((incoming: FileList | File[]) => {
        const list = Array.from(incoming);
        if (list.length === 0) return;
        setError(null);
        setMessage(null);
        setFiles(prev => {
            const existing = new Set(prev.map(f => `${f.name}:${f.size}:${f.lastModified}`));
            const added = list.filter(f => !existing.has(`${f.name}:${f.size}:${f.lastModified}`));
            return [...prev, ...added];
        });
    }, []);

    useEffect(() => {
        const onPaste = (event: ClipboardEvent) => {
            const items = event.clipboardData?.items;
            if (!items) return;
            const pasted: File[] = [];
            for (const item of items) {
                if (item.kind !== "file") continue;
                const file = item.getAsFile();
                if (!file) continue;
                const name = file.name && file.name !== "image.png"
                    ? file.name
                    : `pasted-${Date.now()}.png`;
                pasted.push(new File([file], name, { type: file.type || "image/png" }));
            }
            if (pasted.length > 0) {
                event.preventDefault();
                addFiles(pasted);
            }
        };
        window.addEventListener("paste", onPaste);
        return () => window.removeEventListener("paste", onPaste);
    }, [addFiles]);

    const chooseFiles = () => inputRef.current?.click();

    const sendAll = async () => {
        if (!fileCaps || busy || files.length === 0) return;
        setBusy(true);
        setError(null);
        setMessage(null);

        let caps: FileCaps = fileCaps;
        try {
            for (let i = 0; i < files.length; i++) {
                const file = files[i];
                setCurrent({ index: i, sent: 0, total: file.size, phase: "sending" });
                await sendFile(file, caps, (p) => {
                    setCurrent({ index: i, sent: p.sent, total: p.total, phase: p.phase });
                });
                const refreshed = await requestFileCaps();
                if (refreshed) caps = refreshed;
            }
            setFiles([]);
            setMessage(t("files.done"));
        } catch (err) {
            if (isFileTransferCancelled(err)) {
                // The user cancelled: an outcome, not a failure. Keep it in the
                // neutral line so it is not rendered with the red error style.
                setMessage(t("files.cancelled"));
            } else {
                const localized = localizeFileTransferError(t, err);
                setError(t("files.error", { message: localized ?? getErrorMessage(err) }));
            }
        } finally {
            // The row's progress bar and phase label describe a transfer that is
            // over on both paths. Leaving them up on failure froze the bar at the
            // last reported byte and kept saying "sending" for a transfer that had
            // already stopped.
            setCurrent(null);
            setBusy(false);
        }
    };

    const clear = async () => {
        if (busy) return;
        setBusy(true);
        setError(null);
        setMessage(null);
        try {
            const ok = await clearUploads();
            if (!ok) throw new Error(t("files.clearFailed"));
            setMessage(t("files.cleared"));
        } catch (err) {
            const localized = localizeFileTransferError(t, err);
            setError(t("files.error", { message: localized ?? getErrorMessage(err) }));
        } finally {
            setBusy(false);
        }
    };

    const doFormat = async () => {
        if (!fileCaps || busy || formattingRef.current) return;
        formattingRef.current = true;
        setBusy(true);
        setFormatting(true);
        setError(null);
        setMessage(null);
        try {
            const result = await formatSd(secureErase);
            if (!result.ok) {
                // The device's message is English. Translate by code when this
                // App knows it; an unknown code falls back to the firmware text
                // so a newer firmware is still more useful than a generic line.
                const key = formatErrorKey(result.code);
                throw new Error(key ? t(key) : (result.message || t("files.formatFailed")));
            }
            setMessage(t("files.formatted"));
            setConfirmFormat(false);
            setSecureErase(false);
            // The firmware re-enumerates USB and sends FILE_CAPS itself, but a
            // client that connected during the format may have missed it.
            await requestFileCaps();
        } catch (err) {
            const localized = localizeFileTransferError(t, err);
            setError(t("files.error", { message: localized ?? getErrorMessage(err) }));
        } finally {
            formattingRef.current = false;
            setFormatting(false);
            setBusy(false);
        }
    };

    const notReady = status !== ConnectionStatus.ready && status !== ConnectionStatus.unsupported;
    // The device answered, but with a firmware this build refuses to talk to.
    // The banner names the version it reported and the floor to reach, so the
    // upgrade path is on screen instead of "unsupported".
    const firmwareTooOld = status === ConnectionStatus.unsupported;
    const unsupported = status === ConnectionStatus.ready && fileCaps === null;
    const noTransfer = status === ConnectionStatus.ready && fileCaps !== null && fileCaps.maxFile <= 0;
    const linkTooSmall = status === ConnectionStatus.ready && fileCaps !== null && fileCaps.maxChunk <= 0;
    // A device on unsupported firmware never yields caps, so canSend is already
    // false there; stating it keeps the reason next to the disable.
    const canSend = !busy && !firmwareTooOld && files.length > 0 && fileCaps !== null
        && fileCaps.maxFile > 0 && fileCaps.maxChunk > 0;

    const totalSelected = files.reduce((sum, file) => sum + file.size, 0);

    // Version 1 reports no backend and no card state. Saying "internal" there
    // would be a guess; keep those cells neutral until the device answers v2.
    const capsV2 = fileCaps !== null && fileCaps.protocol >= FILE_CAPS_PROTOCOL_V2;
    const sdPresent = capsSdPresent(fileCaps);
    const sdNeedsFormat = capsSdNeedsFormat(fileCaps);
    const sdForeign = capsSdForeign(fileCaps);
    const sdError = capsSdError(fileCaps);
    const sdNeedsAttention = capsSdNeedsAttention(fileCaps);
    // A kiosk build with formatting compiled out reports that in the flags. The
    // entry point must disappear then, not offer a request the device refuses.
    const canFormat = status === ConnectionStatus.ready && !busy && capsV2
        && sdPresent && capsFormatAllowed(fileCaps);

    const backendLabel = !capsV2
        ? t("files.backendLegacy")
        : fileCaps?.backend === FILE_BACKEND_SD
            ? t("files.backendSd")
            : fileCaps?.backend === FILE_BACKEND_INTERNAL
                ? t("files.backendInternal")
                : t("files.backendNone");

    const sdLabel = !capsV2
        ? t("files.sdUnknown")
        : !sdPresent
            ? t("files.sdAbsent")
            : sdNeedsFormat
                ? t("files.sdNeedsFormat")
                : sdForeign
                    ? t("files.sdForeign")
                    : sdError
                        ? t("files.sdError")
                        : fileCaps?.backend === FILE_BACKEND_SD
                            ? t("files.sdReady")
                            : t("files.sdNotActive");

    return (
        <div className="flex flex-col flex-1 w-full p-4 md:p-6 bg-transparent text-text z-10 overflow-auto">
            <div className="max-w-5xl w-full mx-auto flex flex-col gap-4">

                <PageHeader
                    title={t("files.title")}
                    description={t("files.subtitle")}
                    aside={
                        status === ConnectionStatus.ready ? (
                            <span className="inline-flex items-center gap-2 rounded-full border border-ash bg-face px-3 py-1.5 font-header text-[11px] text-dust">
                                <StatusDot status={status} pulse />
                                {linkLabel}
                            </span>
                        ) : undefined
                    }
                />

                {notReady && (
                    <div className="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-ash bg-ink px-4 py-3">
                        <span className="text-sm text-dust">{t("files.notReady")}</span>
                        <button
                            type="button"
                            onClick={requestConnect}
                            className="inline-flex items-center gap-2 rounded-md border border-ash px-3 py-1.5 text-xs font-medium text-text transition-colors hover:bg-ash/60 cursor-pointer"
                        >
                            <LinkIcon className="h-4 w-4" />
                            {t("files.connectAction")}
                        </button>
                    </div>
                )}

                {firmwareTooOld && (
                    <div className="flex flex-col gap-1.5 rounded-lg border border-orange/40 bg-orange/10 px-4 py-3 text-sm text-orange">
                        <span className="font-medium">
                            {t("files.firmwareTooOld", {
                                version: unsupportedFirmwareVersion ?? t("files.firmwareVersionUnknown"),
                                min: MIN_FIRMWARE_VERSION,
                            })}
                        </span>
                        <span className="text-xs text-orange/80">{t("files.firmwareTooOldHint")}</span>
                    </div>
                )}

                {unsupported && (
                    <div className="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-ash bg-ink px-4 py-3 text-sm text-dust">
                        <span>{t("files.unsupported")}</span>
                        <button className="rounded-md border border-ash px-3 py-1.5 text-xs hover:bg-ash/60 transition-colors cursor-pointer" onClick={() => void requestFileCaps()}>
                            {t("files.refresh")}
                        </button>
                    </div>
                )}

                {noTransfer && (
                    <div className="rounded-lg border border-ash bg-ink px-4 py-3 text-sm text-dust">{t("files.noStorage")}</div>
                )}

                {linkTooSmall && (
                    <div className="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-orange/40 bg-orange/10 px-4 py-3 text-sm text-orange">
                        <span>{t("files.linkTooSmall")}</span>
                        {/* FILE_CAPS read before the MTU exchange reports maxChunk 0 and
                            never refreshes itself, so without this the only way out was
                            to disconnect and reconnect. */}
                        <button
                            type="button"
                            className="rounded-md border border-orange/40 px-3 py-1.5 text-xs hover:bg-orange/10 transition-colors cursor-pointer"
                            onClick={() => void requestFileCaps()}
                        >
                            {t("files.refresh")}
                        </button>
                    </div>
                )}

                {fileCaps && (
                    <div className="grid grid-cols-2 overflow-hidden rounded-xl border border-ash md:grid-cols-3 gap-px bg-ash">
                        <ReadoutCell
                            label={t("files.capacity")}
                            value={`${formatCapsBytes(fileCaps.freeBytes)} / ${formatCapsBytes(fileCaps.totalBytes)}`}
                            detail={t("files.capacityFree")}
                        />
                        <ReadoutCell label={t("files.maxFile")} value={formatBytes(fileCaps.maxFile)} />
                        <ReadoutCell
                            label={t("files.backend")}
                            value={backendLabel}
                            detail={t("files.backendDetail")}
                        />
                        <ReadoutCell label={t("files.sdCard")} value={sdLabel} />
                        <ReadoutCell
                            label={t("files.link")}
                            value={`MTU ${fileCaps.mtu}`}
                            detail={fileCaps.phy === 2 ? "PHY 2M" : fileCaps.phy === 1 ? "PHY 1M" : "PHY ?"}
                        />
                        <ReadoutCell label={t("files.chunk")} value={`${fileCaps.maxChunk} B`} />
                    </div>
                )}

                {capsV2 && sdPresent && (
                    <div className={`rounded-xl border bg-ink ${sdNeedsAttention ? "border-orange/40" : "border-ash"}`}>
                        <div className="flex flex-wrap items-center gap-3 px-4 py-3">
                            <ExclamationTriangleIcon
                                className={`h-4 w-4 shrink-0 ${sdNeedsAttention ? "text-orange" : "text-dust"}`}
                            />
                            <div className="min-w-0 flex-1">
                                <div className="text-sm text-text">
                                    {sdNeedsFormat
                                        ? t("files.sdFormatHint")
                                        : sdForeign
                                            ? t("files.sdForeignHint")
                                            : sdError
                                                ? t("files.sdErrorHint")
                                                : fileCaps?.backend === FILE_BACKEND_SD
                                                    ? t("files.sdReadyHint")
                                                    : t("files.sdNotActiveHint")}
                                </div>
                                {formatting && (
                                    <div className="mt-1 font-header text-[11px] text-dust">
                                        {t("files.formattingHint")}
                                    </div>
                                )}
                            </div>
                            <button
                                type="button"
                                disabled={!canFormat || confirmFormat}
                                className="inline-flex items-center gap-2 rounded-md border border-ash px-3 py-1.5 text-xs font-medium text-text transition-colors hover:bg-ash/60 disabled:cursor-not-allowed disabled:opacity-40 disabled:hover:bg-transparent cursor-pointer"
                                onClick={() => { setConfirmFormat(true); setError(null); setMessage(null); }}
                            >
                                <TrashIcon className="h-4 w-4" />
                                {t("files.formatAction")}
                            </button>
                        </div>

                        {confirmFormat && (
                            <div className="border-t border-ash bg-face/60 px-4 py-3">
                                <div className="text-sm font-semibold text-text">{t("files.formatConfirmTitle")}</div>
                                <p className="mt-1 max-w-2xl text-xs leading-relaxed text-dust">
                                    {t("files.formatConfirmBody")}
                                </p>
                                {capsSecureErase(fileCaps) && (
                                    <label className="mt-3 flex max-w-2xl items-start gap-2 text-xs leading-relaxed text-dust">
                                        <input
                                            type="checkbox"
                                            className="mt-0.5 accent-primary"
                                            checked={secureErase}
                                            onChange={(e) => setSecureErase(e.target.checked)}
                                            disabled={formatting}
                                        />
                                        <span>{t("files.secureErase")}</span>
                                    </label>
                                )}
                                <div className="mt-3 flex flex-wrap items-center gap-2">
                                    <button
                                        type="button"
                                        disabled={busy}
                                        className="inline-flex items-center gap-2 rounded-md bg-secondary px-3 py-1.5 text-xs font-semibold text-white transition-colors hover:bg-secondary/85 disabled:cursor-not-allowed disabled:bg-ash disabled:text-dust cursor-pointer"
                                        onClick={() => void doFormat()}
                                    >
                                        <TrashIcon className="h-4 w-4" />
                                        {formatting ? t("files.formatting") : t("files.formatConfirmAction")}
                                    </button>
                                    <button
                                        type="button"
                                        disabled={busy}
                                        className="rounded-md border border-ash px-3 py-1.5 text-xs font-medium text-text transition-colors hover:bg-ash/60 disabled:cursor-not-allowed disabled:opacity-40 cursor-pointer"
                                        onClick={() => { setConfirmFormat(false); setSecureErase(false); }}
                                    >
                                        {t("files.cancelFormat")}
                                    </button>
                                </div>
                            </div>
                        )}
                    </div>
                )}

                <div
                    className={`flex min-h-[220px] flex-col items-center justify-center rounded-xl border border-dashed px-6 py-10 text-center transition-colors outline-none ${
                        dragOver
                            ? "border-primary/70 bg-primary/5"
                            : "border-graphite/60 bg-ink/60 hover:border-graphite hover:bg-ink"
                    } ${busy ? "opacity-60 pointer-events-none" : "cursor-pointer"}`}
                    onClick={chooseFiles}
                    onDragOver={(e) => { e.preventDefault(); setDragOver(true); }}
                    onDragLeave={() => setDragOver(false)}
                    onDrop={(e) => {
                        e.preventDefault();
                        setDragOver(false);
                        if (e.dataTransfer.files) addFiles(e.dataTransfer.files);
                    }}
                >
                    <span className="mb-4 flex h-12 w-12 items-center justify-center rounded-lg border border-ash bg-face text-dust">
                        <FolderOpenIcon className="h-6 w-6" />
                    </span>
                    <div className="font-display text-base font-semibold text-text">{t("files.drop")}</div>
                    <div className="mt-1 text-xs text-dust">{t("files.dropHint")}</div>
                    <div className="mt-4 flex flex-wrap items-center justify-center gap-3">
                        <button
                            type="button"
                            className="inline-flex items-center gap-2 rounded-md border border-ash bg-ink px-3 py-2 text-xs font-medium text-text transition-colors hover:bg-ash/60 cursor-pointer"
                            onClick={(e) => { e.stopPropagation(); chooseFiles(); }}
                        >
                            <FolderOpenIcon className="h-4 w-4" />
                            {t("files.choose")}
                        </button>
                        <span className="inline-flex items-center gap-2 font-header text-[11px] text-dust">
                            <kbd className="rounded border border-ash bg-well px-1.5 py-0.5 text-[10px] text-text">Ctrl/⌘+V</kbd>
                            {t("files.pasteHint")}
                        </span>
                    </div>
                    <input
                        ref={inputRef}
                        type="file"
                        multiple
                        className="hidden"
                        onChange={(e) => {
                            if (e.target.files) addFiles(e.target.files);
                            e.target.value = "";
                        }}
                    />
                </div>

                {files.length > 0 && (
                    <div className="overflow-hidden rounded-xl border border-ash bg-ink">
                        <div className="flex h-10 items-center justify-between border-b border-ash bg-face px-3.5">
                            <span className="font-display text-[10px] uppercase tracking-[0.2em] text-dust">
                                {t("files.selected", { count: files.length })}
                            </span>
                            <span className="font-header text-[11px] text-dust">{formatBytes(totalSelected)}</span>
                        </div>
                        <ul className="divide-y divide-ash/70">
                            {files.map((file, index) => (
                                <li key={`${file.name}-${file.size}-${file.lastModified}`} className="flex items-center gap-3 px-3.5 py-2.5">
                                    <span className="w-5 shrink-0 font-display text-[11px] text-graphite">
                                        {String(index + 1).padStart(2, "0")}
                                    </span>
                                    <DocumentIcon className="h-4 w-4 text-dust shrink-0" />
                                    <div className="min-w-0 flex-1">
                                        <div className="truncate text-sm text-text">{file.name}</div>
                                        <div className="font-header text-[11px] text-dust">{formatBytes(file.size)}</div>
                                    </div>
                                    {current?.index === index && (
                                        <div className="w-24 md:w-40 shrink-0">
                                            <div className="h-1 bg-ash rounded-full overflow-hidden">
                                                <div
                                                    className="h-full bg-primary transition-all"
                                                    style={{ width: `${current.total ? Math.round((current.sent / current.total) * 100) : 0}%` }}
                                                />
                                            </div>
                                            <div className="mt-1 text-right font-header text-[10px] text-dust">
                                                {phaseLabel(current.phase, t)}
                                            </div>
                                        </div>
                                    )}
                                    <button
                                        disabled={busy}
                                        className="p-1 rounded-md text-dust hover:text-text hover:bg-ash/60 disabled:opacity-40 transition-colors cursor-pointer"
                                        title={t("files.remove")}
                                        aria-label={`${t("files.remove")} ${file.name}`}
                                        onClick={() => setFiles(prev => prev.filter((_, i) => i !== index))}
                                    >
                                        <XMarkIcon className="h-4 w-4" />
                                    </button>
                                </li>
                            ))}
                        </ul>
                    </div>
                )}

                {(error || message) && (
                    <div className={`flex items-start gap-2.5 rounded-lg border px-4 py-3 text-sm ${
                        error
                            ? "border-secondary/50 bg-secondary/10 text-secondary"
                            : "border-primary/40 bg-primary/10 text-primary"
                    }`}>
                        {error
                            ? <ExclamationTriangleIcon className="mt-px h-4 w-4 shrink-0" />
                            : <CheckCircleIcon className="mt-px h-4 w-4 shrink-0" />}
                        <span className="whitespace-pre-wrap">{error ?? message}</span>
                    </div>
                )}

                <div className="flex flex-wrap items-center gap-3 border-t border-ash pt-4">
                    <button
                        type="button"
                        disabled={!canSend}
                        className="inline-flex items-center gap-2 rounded-md bg-primary px-4 py-2 text-sm font-semibold text-white transition-colors hover:bg-primary/85 disabled:cursor-not-allowed disabled:bg-ash disabled:text-dust cursor-pointer"
                        onClick={() => void sendAll()}
                    >
                        <ArrowUpTrayIcon className="h-4 w-4" />
                        {busy ? t("files.working") : t("files.send")}
                    </button>
                    {busy && (current?.phase === "sending" || current?.phase === "hashing") && (
                        <button
                            type="button"
                            className="inline-flex items-center gap-2 rounded-md border border-ash px-4 py-2 text-sm font-medium text-text transition-colors hover:bg-ash/60 cursor-pointer"
                            onClick={cancelFileTransfer}
                        >
                            <XMarkIcon className="h-4 w-4" />
                            {t("files.cancel")}
                        </button>
                    )}
                    <button
                        type="button"
                        disabled={busy || status !== ConnectionStatus.ready}
                        className="inline-flex items-center gap-2 rounded-md border border-ash px-4 py-2 text-sm font-medium text-text transition-colors hover:bg-ash/60 disabled:cursor-not-allowed disabled:opacity-40 disabled:hover:bg-transparent cursor-pointer"
                        onClick={() => void clear()}
                    >
                        <TrashIcon className="h-4 w-4" />
                        {t("files.clear")}
                    </button>
                    <span className="ml-auto max-w-sm text-right font-header text-[11px] leading-relaxed text-dust/80">
                        {t("files.note")}
                    </span>
                </div>
            </div>
        </div>
    );
}
