import { useState, useContext, useRef, useEffect, useCallback } from 'react';
import type { KeyboardEvent as ReactKeyboardEvent } from 'react';
import { useTranslation } from 'react-i18next';
import { BLEContext } from '../context/BLEContext';
import { ClipboardIcon, ExclamationTriangleIcon, InformationCircleIcon, SparklesIcon, LockClosedIcon, XMarkIcon } from "@heroicons/react/24/outline";
import { keyboardHandler } from '../services/inputHandlers/keyboardHandler';
import { toHidAscii } from '../lib/hidText';
import DuckyscriptEditor from '../components/duckyscript/DuckyscriptEditor';
import { parseDuckyscript, executeDuckyscript } from '../services/duckyscript/DuckyscriptParser';
import { DuckyscriptContext } from '../context/DuckyscriptContext';
import type { ScriptMetadata } from '../services/duckyscript/DuckyscriptService';
import { getErrorMessage } from '../lib/utils';
import PageHeader from '../components/shared/PageHeader';
import { StatusChip } from '../components/shared/StatusChip';
import { ConnectBanner } from '../components/shared/ConnectBanner';
import { Notice } from '../components/shared/Notice';
import { Button } from '../components/ui/button';

// Structurally matches both the native KeyboardEvent (window listener) and
// React's synthetic KeyboardEvent<T> (onKeyDown prop) — handleShortcut is used as both.
interface ShortcutKeyEvent {
    ctrlKey: boolean;
    metaKey: boolean;
    altKey: boolean;
    key: string;
    preventDefault: () => void;
    stopPropagation: () => void;
}

type SendTab = "text" | "duckyscript";

export default function BulkSend() {
    const { t } = useTranslation();
    const [input, setInput] = useState('');
    const [tab, setTab] = useState<SendTab>("text");
    const [selectedScript, setSelectedScript] = useState<ScriptMetadata | null>(null);
    const [scriptError, setScriptError] = useState<string | null>(null);
    const { status, sendEncrypted } = useContext(BLEContext)!;
    const { isUnlocked } = useContext(DuckyscriptContext)!;
    const editorRef = useRef<HTMLTextAreaElement | null>(null);
    const textTabRef = useRef<HTMLButtonElement | null>(null);
    const duckyTabRef = useRef<HTMLButtonElement | null>(null);

    const charCount = input.length;
    const lineCount = input ? input.split('\n').length : 0;
    // Characters the device cannot type. Sending is not disabled (the ASCII
    // part still goes out), but the user must know how much will be missing.
    const nonAsciiCount = toHidAscii(input).dropped;

    const sendString = useCallback(async () => {
        if (!input) return;

        try {
            keyboardHandler.sendKeyboardString(input, sendEncrypted);
        }

        catch (error) {
            console.error(error);
        }
    }, [input, sendEncrypted]);

    const sendDuckyscript = useCallback(async () => {
        if (!selectedScript) return;
        setScriptError(null);

        try {
            console.log('[BulkSend] Executing duckyscript:', selectedScript.name);

            // Parse the script content to get AST
            const parseResult = parseDuckyscript(selectedScript.content);

            if (!parseResult.isValid) {
                console.error('[BulkSend] Script has parse errors:', parseResult.errors);
                const details = parseResult.errors
                    .map(e => t('bulkSend.scriptLineError', { line: e.line, message: e.message }))
                    .join('\n');
                setScriptError(`${t('bulkSend.scriptParseError')}\n${details}`);
                return;
            }

            // Helper function for async delay
            const delayFn = (ms: number): Promise<void> => new Promise(resolve => setTimeout(resolve, ms));

            // Helper function to send string via keyboardHandler
            const sendStringFn = async (text: string): Promise<void> => {
                return new Promise<void>((resolve, reject) => {
                    try {
                        keyboardHandler.sendKeyboardString(text, sendEncrypted);
                        resolve();
                    } catch (err) {
                        reject(err);
                    }
                });
            };

            // Execute the AST
            await executeDuckyscript(parseResult.ast, sendStringFn, delayFn);

        }

        catch (error: unknown) {
            console.error('[BulkSend] Duckyscript execution error:', error);
            setScriptError(t('bulkSend.scriptRunError', { message: getErrorMessage(error) }));
        }
    }, [selectedScript, sendEncrypted, t]);

    // Use Ctrl + Shift + Enter to send
    const handleShortcut = useCallback((event: ShortcutKeyEvent) => {
        const isCtrl = event.ctrlKey || event.metaKey;
        const isAlt = event.altKey;
        const isEnter = event.key === "Enter";

        if (isCtrl && isAlt && isEnter) {
            console.log("Shortcut detected: Ctrl + Alt + Enter");
            event.preventDefault();
            event.stopPropagation();
            sendString();
        }
        else if (isCtrl && isAlt && !["Control", "Alt"].includes(event.key)) {
            console.log("Shortcut detected: Ctrl + Alt +", event.key);
            event.preventDefault();
            event.stopPropagation();

            const keySequence = event.key === "Backspace" ? ["Control", "Backspace"] : ["Control", event.key];
            keyboardHandler.sendKeyboardShortcut(keySequence, sendEncrypted);
        }

    }, [sendString, sendEncrypted]);


    useEffect(() => {
        const keyListener = (e: KeyboardEvent) => handleShortcut(e);
        window.addEventListener("keydown", keyListener);
        return () => window.removeEventListener("keydown", keyListener);
    }, [handleShortcut]);

    const ready = status === 1;
    const tabClass = (active: boolean) =>
        `flex min-h-11 lg:min-h-0 items-center justify-center gap-2 rounded-md px-3 py-1.5 text-sm font-medium transition-colors cursor-pointer ${
            active ? "bg-ash text-text" : "text-dust hover:text-text"
        }`;
    const handleTabKeyDown = (event: ReactKeyboardEvent<HTMLButtonElement>) => {
        if (!["ArrowLeft", "ArrowRight", "Home", "End"].includes(event.key)) return;
        event.preventDefault();
        let next: SendTab = tab === "text" ? "duckyscript" : "text";
        if (event.key === "Home") next = "text";
        if (event.key === "End") next = "duckyscript";
        setTab(next);
        (next === "text" ? textTabRef : duckyTabRef).current?.focus();
    };

    return (
        <div id="bulk-send-container" className="flex flex-col flex-1 w-full p-4 md:p-6 bg-transparent text-text z-10 overflow-auto">
            <div className="flex flex-1 flex-col gap-4 w-full max-w-5xl mx-auto">

                <PageHeader
                    title={t('bulkSend.title')}
                    description={t('bulkSend.subtitle')}
                    aside={ready ? <StatusChip status={status} /> : undefined}
                />

                {!ready && <ConnectBanner message={t('bulkSend.notConnected')} />}

                <div className="flex flex-col flex-1">
                    <div role="tablist" aria-label={t('bulkSend.title')} className="grid w-full grid-cols-2 gap-1 rounded-lg border border-ash bg-face p-1">
                        <button
                            ref={textTabRef}
                            id="bulk-tab-text"
                            type="button"
                            role="tab"
                            aria-selected={tab === "text"}
                            aria-controls="bulk-panel-text"
                            tabIndex={tab === "text" ? 0 : -1}
                            className={tabClass(tab === "text")}
                            onClick={() => setTab("text")}
                            onKeyDown={handleTabKeyDown}
                        >
                            <ClipboardIcon className="h-4 w-4" />
                            {t('bulkSend.textTab')}
                        </button>
                        <button
                            ref={duckyTabRef}
                            id="bulk-tab-duckyscript"
                            type="button"
                            role="tab"
                            aria-selected={tab === "duckyscript"}
                            aria-controls="bulk-panel-duckyscript"
                            tabIndex={tab === "duckyscript" ? 0 : -1}
                            className={tabClass(tab === "duckyscript")}
                            onClick={() => setTab("duckyscript")}
                            onKeyDown={handleTabKeyDown}
                        >
                            <SparklesIcon className="h-4 w-4" />
                            {t('bulkSend.duckyscriptTab')}
                        </button>
                    </div>

                    {tab === "text" ? (
                        <div id="bulk-panel-text" role="tabpanel" aria-labelledby="bulk-tab-text" className="flex flex-col flex-1 mt-4">
                            <div className="flex flex-1 flex-col overflow-hidden rounded-xl border border-ash bg-ink">
                                <div className="flex h-10 shrink-0 items-center justify-between gap-3 border-b border-ash bg-face px-3.5">
                                    <span className="font-body text-xs font-medium text-dust">
                                        {t('bulkSend.buffer')}
                                    </span>
                                    <span className="font-header text-xs text-dust">
                                        {t('bulkSend.counts', { chars: charCount, lines: lineCount })}
                                    </span>
                                </div>

                                <textarea
                                    ref={editorRef}
                                    value={input}
                                    placeholder={t('bulkSend.placeholder')}
                                    onChange={(e) => setInput(e.target.value)}
                                    onKeyDown={handleShortcut}
                                    spellCheck={false}
                                    className="flex-1 min-h-[280px] w-full resize-none border-0 bg-well p-4 font-body text-sm leading-relaxed text-text placeholder:text-graphite outline-none focus:outline-none"
                                />

                                <div className="flex flex-wrap items-center gap-3 border-t border-ash bg-face px-3.5 py-2.5">
                                    <div className="flex min-w-0 items-start gap-2 font-body text-xs leading-relaxed text-dust">
                                        <InformationCircleIcon className="mt-0.5 h-4 w-4 shrink-0" />
                                        <span>{t('bulkSend.shortcutHint')}</span>
                                    </div>
                                    {nonAsciiCount > 0 && (
                                        <div
                                            role="status"
                                            className="flex min-w-0 items-start gap-2 font-body text-xs leading-relaxed text-orange"
                                        >
                                            <ExclamationTriangleIcon className="mt-0.5 h-4 w-4 shrink-0" />
                                            <span>{t('inputs.asciiOnlyDropped', { count: nonAsciiCount })}</span>
                                        </div>
                                    )}
                                    <div className="ml-auto flex shrink-0 items-center gap-2">
                                        <Button
                                            type="button"
                                            variant="secondary"
                                            size="sm"
                                            onClick={() => setInput('')}
                                            disabled={!input}
                                        >
                                            <XMarkIcon className="h-4 w-4" />
                                            {t('bulkSend.clear')}
                                        </Button>
                                        <Button
                                            type="button"
                                            size="md"
                                            onClick={sendString}
                                            disabled={!ready || !input}
                                        >
                                            <ClipboardIcon className="h-4 w-4" />
                                            {t('bulkSend.pasteToDevice')}
                                        </Button>
                                    </div>
                                </div>
                            </div>
                        </div>
                    ) : (
                        <div id="bulk-panel-duckyscript" role="tabpanel" aria-labelledby="bulk-tab-duckyscript" className="relative flex flex-col flex-1 gap-4 mt-4">
                            {!isUnlocked && (
                                <div className="absolute inset-0 bg-background/60 rounded-xl flex items-center justify-center z-50 backdrop-blur-sm">
                                    <div className="flex flex-col items-center gap-2">
                                        <LockClosedIcon className="h-7 w-7 text-dust" />
                                        <span className="text-base font-semibold text-dust">
                                            {t('bulkSend.storageLocked')}
                                        </span>
                                        <span className="text-xs text-dust/70">
                                            {t('bulkSend.storageLockedHint')}
                                        </span>
                                    </div>
                                </div>
                            )}
                            <div className={`flex flex-col flex-1 gap-4 min-h-0 ${isUnlocked ? '' : 'pointer-events-none opacity-50'}`}>
                                <div className="flex text-orange">
                                    <InformationCircleIcon className="h-4 w-4 mr-2 stroke-2 shrink-0" />
                                    <span className="text-sm">
                                        {t('bulkSend.duckyWip')}
                                    </span>
                                </div>
                                <div className="flex-1 min-h-0 overflow-auto">
                                    <DuckyscriptEditor
                                        onScriptSelected={(script) => {
                                            setSelectedScript(script);
                                            setScriptError(null);
                                        }}
                                    />
                                </div>

                                {scriptError && (
                                    <Notice tone="error" role="alert" className="shrink-0">
                                        {scriptError}
                                    </Notice>
                                )}

                                {selectedScript && (
                                    <div className="flex flex-col gap-3 rounded-xl border border-ash bg-ink p-3">
                                        <div>
                                            <span className="text-xs font-semibold text-dust mr-4">
                                                {t('bulkSend.selectedScript', { name: selectedScript.name })}
                                            </span>
                                            <span className="text-xs text-text">
                                                {t('bulkSend.scriptStats', { lines: selectedScript.content.split('\n').length, time: Math.round(selectedScript.estimatedTime) })}
                                            </span>
                                        </div>
                                        <Button
                                            type="button"
                                            size="md"
                                            onClick={sendDuckyscript}
                                            disabled={!ready || !isUnlocked}
                                            className="w-full"
                                        >
                                            <SparklesIcon className="h-4 w-4" />
                                            {t('bulkSend.executeScript')}
                                        </Button>
                                    </div>
                                )}
                            </div>
                        </div>
                    )}
                </div>
            </div>
        </div>
    )

}
