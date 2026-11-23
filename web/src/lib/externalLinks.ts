// Tauri's WebView cannot open target="_blank" links in the system browser by
// itself: the click is swallowed, and following the href would replace the app
// window. Route external http(s) anchors through the Rust `open_external`
// command instead. Web builds keep the browser's native behavior, so this
// listener is only installed inside Tauri.

import { isTauriHost } from "../services/transport";

export function installExternalLinkHandler(): void {
    if (!isTauriHost()) return;

    document.addEventListener(
        "click",
        (event) => {
            if (event.defaultPrevented || event.button !== 0) return;
            if (!(event.target instanceof Element)) return;

            const anchor = event.target.closest<HTMLAnchorElement>("a[href]");
            if (!anchor) return;

            const href = anchor.getAttribute("href");
            if (!href || href.startsWith("#")) return;

            let url: URL;
            try {
                url = new URL(href, window.location.href);
            } catch {
                return;
            }
            if (url.protocol !== "http:" && url.protocol !== "https:") return;
            // Same-origin links (in-page anchors, future routes) stay in the app.
            if (url.origin === window.location.origin) return;

            event.preventDefault();
            event.stopPropagation();

            void import("@tauri-apps/api/core")
                .then(({ invoke }) => invoke("open_external", { url: url.href }))
                .catch((error) => console.error("Failed to open external link:", error));
        },
        true
    );
}
