import { useState, useContext, useRef, useEffect, useCallback } from 'react';
import { useTranslation } from 'react-i18next';
import { Tabs } from "@material-tailwind/react";
import { BLEContext } from '../context/BLEContext';
import { ClipboardIcon, ExclamationTriangleIcon, InformationCircleIcon, SparklesIcon, LockClosedIcon, LinkIcon, XMarkIcon } from "@heroicons/react/24/outline";
import { keyboardHandler } from '../services/inputHandlers/keyboardHandler';
import { toHidAscii } from '../lib/hidText';
import DuckyscriptEditor from '../components/duckyscript/DuckyscriptEditor';
import { parseDuckyscript, executeDuckyscript } from '../services/duckyscript/DuckyscriptParser';
import { DuckyscriptContext } from '../context/DuckyscriptContext';
import type { ScriptMetadata } from '../services/duckyscript/DuckyscriptService';
import { getErrorMessage } from '../lib/utils';
import PageHeader from '../components/shared/PageHeader';
import { StatusDot, useLinkLabel } from '../components/shared/console';
import { requestConnect } from '../lib/appEvents';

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

export default function BulkSend() {
    const { t } = useTranslation();
    const [input, setInput] = useState('');
    const [selectedScript, setSelectedScript] = useState<ScriptMetadata | null>(null);
    const { status, sendEncrypted } = useContext(BLEContext)!;
    const { isUnlocked, scripts } = useContext(DuckyscriptContext)!;
    const editorRef = useRef<HTMLTextAreaElement | null>(null);
    const linkLabel = useLinkLabel(status);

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

        try {
            console.log('[BulkSend] Executing duckyscript:', selectedScript.name);
            
            // Parse the script content to get AST
            const parseResult = parseDuckyscript(selectedScript.content);
            
            if (!parseResult.isValid) {
                console.error('[BulkSend] Script has parse errors:', parseResult.errors);
                alert('Script has errors:\n' + parseResult.errors.map(e => `Line ${e.line}: ${e.message}`).join('\n'));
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
            alert('Error executing script: ' + getErrorMessage(error));
        }
    }, [selectedScript, sendEncrypted]);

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

    return (
        <div className="flex flex-col flex-1 w-full p-4 md:p-6 bg-transparent text-text z-10 overflow-auto">
            <div className="flex flex-1 flex-col gap-4 w-full max-w-5xl mx-auto">

                <PageHeader
                    title={t('bulkSend.title')}
                    description={t('bulkSend.subtitle')}
                    aside={
                        ready ? (
                            <span className="inline-flex items-center gap-2 rounded-full border border-ash bg-face px-3 py-1.5 font-header text-[11px] text-dust">
                                <StatusDot status={status} pulse />
                                {linkLabel}
                            </span>
                        ) : undefined
                    }
                />

                {!ready && (
                    <div className="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-ash bg-ink px-4 py-3">
                        <span className="text-sm text-dust">{t('bulkSend.notConnected')}</span>
                        <button
                            type="button"
                            onClick={requestConnect}
                            className="inline-flex items-center gap-2 rounded-md border border-ash px-3 py-1.5 text-xs font-medium text-text transition-colors hover:bg-ash/60 cursor-pointer"
                        >
                            <LinkIcon className="h-4 w-4" />
                            {t('liveCapture.connectAction')}
                        </button>
                    </div>
                )}

                <Tabs defaultValue="text" className="flex flex-col flex-1">
                    <Tabs.List className="w-full bg-face border border-ash rounded-lg p-1">
                        <Tabs.Trigger className="w-full rounded-md text-dust data-[state=active]:text-text" value="text">
                            <div className="flex items-center gap-2 text-sm">
                                <ClipboardIcon className="h-4 w-4" />
                                {t('bulkSend.textTab')}
                            </div>
                        </Tabs.Trigger>
                        <Tabs.Trigger className="w-full rounded-md text-dust data-[state=active]:text-text" value="duckyscript">
                            <div className="flex items-center gap-2 text-sm">
                                <SparklesIcon className="h-4 w-4" />
                                {t('bulkSend.duckyscriptTab')}
                            </div>
                        </Tabs.Trigger>
                        <Tabs.TriggerIndicator className="bg-ash rounded-md" />
                    </Tabs.List>

                    <Tabs.Panel value="text" className="flex flex-col flex-1 mt-4">
                        <div className="flex flex-1 flex-col overflow-hidden rounded-xl border border-ash bg-ink">
                            <div className="flex h-10 shrink-0 items-center justify-between gap-3 border-b border-ash bg-face px-3.5">
                                <span className="font-display text-[10px] uppercase tracking-[0.2em] text-dust">
                                    {t('bulkSend.buffer')}
                                </span>
                                <span className="font-header text-[11px] text-dust">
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
                                <div className="flex min-w-0 items-start gap-2 font-header text-[11px] leading-relaxed text-dust">
                                    <InformationCircleIcon className="mt-0.5 h-4 w-4 shrink-0" />
                                    <span>{t('bulkSend.shortcutHint')}</span>
                                </div>
                                {nonAsciiCount > 0 && (
                                    <div
                                        role="status"
                                        className="flex min-w-0 items-start gap-2 font-header text-[11px] leading-relaxed text-orange"
                                    >
                                        <ExclamationTriangleIcon className="mt-0.5 h-4 w-4 shrink-0" />
                                        <span>{t('inputs.asciiOnlyDropped', { count: nonAsciiCount })}</span>
                                    </div>
                                )}
                                <div className="ml-auto flex shrink-0 items-center gap-2">
                                    <button
                                        type="button"
                                        onClick={() => setInput('')}
                                        disabled={!input}
                                        className="inline-flex items-center gap-1.5 rounded-md border border-ash px-3 py-2 text-xs font-medium text-text transition-colors hover:bg-ash/60 disabled:cursor-not-allowed disabled:opacity-40 disabled:hover:bg-transparent cursor-pointer"
                                    >
                                        <XMarkIcon className="h-4 w-4" />
                                        {t('bulkSend.clear')}
                                    </button>
                                    <button
                                        type="button"
                                        onClick={sendString}
                                        disabled={!ready || !input}
                                        className="inline-flex items-center gap-2 rounded-md bg-primary px-4 py-2 text-sm font-semibold text-white transition-colors hover:bg-primary/85 disabled:cursor-not-allowed disabled:bg-ash disabled:text-dust cursor-pointer"
                                    >
                                        <ClipboardIcon className="h-4 w-4" />
                                        {t('bulkSend.pasteToDevice')}
                                    </button>
                                </div>
                            </div>
                        </div>
                    </Tabs.Panel>

                    <Tabs.Panel value="duckyscript" className="flex flex-col flex-1 gap-4 mt-4 relative">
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
                                <DuckyscriptEditor onScriptSelected={setSelectedScript} />
                            </div>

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
                                    <button
                                        type="button"
                                        onClick={sendDuckyscript}
                                        disabled={!ready || !isUnlocked}
                                        className='inline-flex items-center justify-center gap-2 rounded-md bg-primary py-2.5 text-sm font-semibold text-white transition-colors hover:bg-primary/85 disabled:bg-ash disabled:text-dust disabled:cursor-not-allowed cursor-pointer'>
                                        <SparklesIcon className="h-4 w-4" />
                                        {t('bulkSend.executeScript')}
                                    </button>
                                </div>
                            )}
                        </div>
                    </Tabs.Panel>
                </Tabs>
            </div>
        </div>
    )

}
