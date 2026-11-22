import { useCallback, useEffect, useRef, useState } from "react";
import { useTranslation } from "react-i18next";
import { ArrowUpTrayIcon, DocumentIcon, FolderOpenIcon, TrashIcon, XMarkIcon } from "@heroicons/react/24/outline";
import { useBLEContext, ConnectionStatus } from "../context/BLEContext";
import type { FileCaps, FilePhase } from "../context/BLEContext";
import { getErrorMessage } from "../lib/utils";

function formatBytes(bytes: number): string {
    if (!Number.isFinite(bytes) || bytes <= 0) return "0 B";
    const units = ["B", "KB", "MB", "GB"];
    const i = Math.min(units.length - 1, Math.floor(Math.log(bytes) / Math.log(1024)));
    return `${(bytes / Math.pow(1024, i)).toFixed(i === 0 ? 0 : 1)} ${units[i]}`;
}

function phaseLabel(phase: FilePhase, t: (key: string) => string): string {
    return phase === "storing" ? t("files.storing") : t("files.sending");
}

export default function Files() {
    const { t } = useTranslation();
    const { status, fileCaps, requestFileCaps, sendFile, clearUploads } = useBLEContext()!;

    const [files, setFiles] = useState<File[]>([]);
    const [busy, setBusy] = useState(false);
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
            setCurrent(null);
            setFiles([]);
            setMessage(t("files.done"));
        } catch (err) {
            setError(t("files.error", { message: getErrorMessage(err) }));
        } finally {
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
            setError(t("files.error", { message: getErrorMessage(err) }));
        } finally {
            setBusy(false);
        }
    };

    const notReady = status !== ConnectionStatus.ready;
    const unsupported = status === ConnectionStatus.ready && fileCaps === null;
    const noTransfer = status === ConnectionStatus.ready && fileCaps !== null && fileCaps.maxFile <= 0;
    const linkTooSmall = status === ConnectionStatus.ready && fileCaps !== null && fileCaps.maxChunk <= 0;
    const canSend = !busy && files.length > 0 && fileCaps !== null
        && fileCaps.maxFile > 0 && fileCaps.maxChunk > 0;

    return (
        <div className="flex flex-col flex-1 w-full p-4 md:p-6 bg-transparent text-text z-10 overflow-auto">
            <div className="max-w-4xl w-full mx-auto flex flex-col gap-4">
                <div>
                    <h1 className="font-header text-2xl md:text-3xl font-bold">{t("files.title")}</h1>
                    <p className="text-sm md:text-base opacity-70 mt-1">{t("files.subtitle")}</p>
                </div>

                {notReady && (
                    <div className="border border-ash rounded p-4 text-sm opacity-80">
                        {t("files.notReady")}
                    </div>
                )}

                {unsupported && (
                    <div className="border border-ash rounded p-4 text-sm opacity-80 flex items-center justify-between gap-3">
                        <span>{t("files.unsupported")}</span>
                        <button className="px-3 py-1 rounded border border-text hover:bg-ash" onClick={() => void requestFileCaps()}>
                            {t("files.refresh")}
                        </button>
                    </div>
                )}

                {noTransfer && (
                    <div className="border border-ash rounded p-4 text-sm opacity-80">{t("files.noStorage")}</div>
                )}

                {fileCaps && (
                    <div className="grid grid-cols-2 md:grid-cols-4 gap-3 text-sm">
                        <div className="border border-ash rounded p-3">
                            <div className="opacity-60 text-xs">{t("files.capacity")}</div>
                            <div className="font-header font-semibold mt-1">
                                {formatBytes(fileCaps.freeBytes)} / {formatBytes(fileCaps.totalBytes)}
                            </div>
                        </div>
                        <div className="border border-ash rounded p-3">
                            <div className="opacity-60 text-xs">{t("files.maxFile")}</div>
                            <div className="font-header font-semibold mt-1">{formatBytes(fileCaps.maxFile)}</div>
                        </div>
                        <div className="border border-ash rounded p-3">
                            <div className="opacity-60 text-xs">{t("files.link")}</div>
                            <div className="font-header font-semibold mt-1">
                                MTU {fileCaps.mtu} · {fileCaps.phy === 2 ? "2M" : fileCaps.phy === 1 ? "1M" : "?"}
                            </div>
                        </div>
                        <div className="border border-ash rounded p-3">
                            <div className="opacity-60 text-xs">{t("files.chunk")}</div>
                            <div className="font-header font-semibold mt-1">{fileCaps.maxChunk} B</div>
                        </div>
                    </div>
                )}

                <div
                    className={`rounded border-2 border-dashed p-6 md:p-10 flex flex-col items-center justify-center text-center transition-colors ${
                        dragOver ? "border-text bg-ash/40" : "border-ash"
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
                    <FolderOpenIcon className="h-10 w-10 mb-3 opacity-70" />
                    <div className="font-header font-semibold">{t("files.drop")}</div>
                    <div className="text-sm opacity-60 mt-1">{t("files.dropHint")}</div>
                    <div className="flex gap-2 mt-4">
                        <button className="px-4 py-2 rounded border border-text hover:bg-ash" onClick={(e) => { e.stopPropagation(); chooseFiles(); }}>
                            {t("files.choose")}
                        </button>
                        <span className="px-4 py-2 text-sm opacity-60">Ctrl/⌘+V {t("files.pasteHint")}</span>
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
                    <div className="border border-ash rounded">
                        <div className="px-3 py-2 border-b border-ash text-sm opacity-70">
                            {t("files.selected", { count: files.length })}
                        </div>
                        <ul className="divide-y divide-ash">
                            {files.map((file, index) => (
                                <li key={`${file.name}-${file.size}-${file.lastModified}`} className="px-3 py-2 flex items-center gap-3">
                                    <DocumentIcon className="h-5 w-5 opacity-60 shrink-0" />
                                    <div className="min-w-0 flex-1">
                                        <div className="truncate text-sm">{file.name}</div>
                                        <div className="text-xs opacity-60">{formatBytes(file.size)}</div>
                                    </div>
                                    {current?.index === index && (
                                        <div className="w-24 md:w-40 shrink-0">
                                            <div className="h-1.5 bg-ash rounded overflow-hidden">
                                                <div
                                                    className="h-full bg-text transition-all"
                                                    style={{ width: `${current.total ? Math.round((current.sent / current.total) * 100) : 0}%` }}
                                                />
                                            </div>
                                            <div className="text-[10px] opacity-60 mt-1 text-right">
                                                {phaseLabel(current.phase, t)}
                                            </div>
                                        </div>
                                    )}
                                    <button
                                        disabled={busy}
                                        className="p-1 rounded hover:bg-ash disabled:opacity-40"
                                        title={t("files.remove")}
                                        onClick={() => setFiles(prev => prev.filter((_, i) => i !== index))}
                                    >
                                        <XMarkIcon className="h-5 w-5" />
                                    </button>
                                </li>
                            ))}
                        </ul>
                    </div>
                )}

                {error && <div className="border border-red-500/60 text-red-400 rounded p-3 text-sm whitespace-pre-wrap">{error}</div>}
                {message && <div className="border border-green-500/60 text-green-400 rounded p-3 text-sm whitespace-pre-wrap">{message}</div>}

                <div className="flex flex-wrap items-center gap-2">
                    <button
                        disabled={!canSend}
                        className="flex items-center gap-2 px-4 py-2 rounded border border-text hover:bg-ash disabled:opacity-40 disabled:hover:bg-transparent"
                        onClick={() => void sendAll()}
                    >
                        <ArrowUpTrayIcon className="h-5 w-5" />
                        {busy ? t("files.working") : t("files.send")}
                    </button>
                    <button
                        disabled={busy || status !== ConnectionStatus.ready}
                        className="flex items-center gap-2 px-4 py-2 rounded border border-ash hover:bg-ash disabled:opacity-40 disabled:hover:bg-transparent"
                        onClick={() => void clear()}
                    >
                        <TrashIcon className="h-5 w-5" />
                        {t("files.clear")}
                    </button>
                    <span className="text-xs opacity-60">{t("files.note")}</span>
                </div>
            </div>
        </div>
    );
}
