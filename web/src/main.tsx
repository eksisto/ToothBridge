import React from 'react';
import ReactDOM from 'react-dom/client';
import './styles/index.css';
import './i18n';
import App from './App';
import { ErrorBoundary } from "react-error-boundary";
import type { FallbackProps } from "react-error-boundary";
import { installExternalLinkHandler } from "./lib/externalLinks";

function ErrorFallback({ error }: FallbackProps) {
  return <div>Oops: {error.message}</div>;
}

// Desktop links must leave the WebView; browser builds keep native behavior
installExternalLinkHandler();


// Desktop: mirror warnings and errors to the Rust process stdout for
// diagnostics. Plain logs stay local unless the user opts in (localStorage
// debugLog=1): input paths used to log every keystroke, and that became a
// plaintext trace in the terminal/journal as soon as forwarding existed.
if (typeof window !== "undefined" && "__TAURI_INTERNALS__" in window) {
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
