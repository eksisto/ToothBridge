import React from 'react';
import ReactDOM from 'react-dom/client';
import './styles/index.css';
import i18n from "./i18n";
import App from './App';
import { ErrorBoundary } from "react-error-boundary";
import type { FallbackProps } from "react-error-boundary";
import { installExternalLinkHandler } from "./lib/externalLinks";
import { registerServiceWorker } from "./lib/serviceWorker";
import { isTauriHost } from "./services/transport";

// The boundary sits above every provider, so it cannot use useTranslation();
// t() against the same instance keeps the crash screen in the user's language.
function ErrorFallback({ error }: FallbackProps) {
  return <div>{i18n.t("common.appError", { message: error.message })}</div>;
}

// The startup notice in index.html waits for this: the entry chunk arrived, so
// a slow download is no longer what it should report. Fired before anything
// below can throw, which leaves the notice to report that instead.
window.dispatchEvent(new Event("toothbrush:app-module"));

// Desktop links must leave the WebView; browser builds keep native behavior
installExternalLinkHandler();

// The web build keeps its offline worker. The desktop window cannot have one:
// it loads tauri://localhost, where WebKit rejects a non-HTTP(S) worker script,
// so register() here would only throw on every launch.
registerServiceWorker();


// Desktop: mirror warnings and errors to the Rust process stdout for
// diagnostics. Plain logs stay local unless the user opts in (localStorage
// debugLog=1): input paths used to log every keystroke, and that became a
// plaintext trace in the terminal/journal as soon as forwarding existed.
if (isTauriHost()) {
    const debugLogs = (() => {
        try {
            return localStorage.getItem("debugLog") === "1";
        } catch {
            return false;
        }
    })();
    const forward = (level: string, original: (...args: unknown[]) => void) => (...args: unknown[]) => {
        const text = args
            .map((a) => {
                try {
                    return typeof a === "string" ? a : JSON.stringify(a);
                } catch {
                    return String(a);
                }
            })
            .join(" ");
        void import("@tauri-apps/api/core").then(({ invoke }) =>
            invoke("debug_log", { message: `[${level}] ${text}` }).catch(() => {})
        );
        original(...args);
    };
    if (debugLogs) {
        console.log = forward("log", console.log.bind(console));
    }
    console.warn = forward("warn", console.warn.bind(console));
    console.error = forward("error", console.error.bind(console));
}

ReactDOM.createRoot(document.getElementById('root')!).render(
  <React.StrictMode>
    <ErrorBoundary FallbackComponent={ErrorFallback} onError={(error) => console.error(error)}>
      <App />
    </ErrorBoundary>
  </React.StrictMode>
);
