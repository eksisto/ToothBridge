import react from '@vitejs/plugin-react';
import { VitePWA } from 'vite-plugin-pwa';
// vitest's defineConfig extends vite's with the `test` field
import { defineConfig } from 'vitest/config';

export default defineConfig({
  test: {
    environment: 'node',
    include: ['src/**/*.test.ts'],
  },
  plugins: [
    react(),
    VitePWA({
      registerType: 'autoUpdate',
      // Register from src/main.tsx instead of an injected <script>. The injected
      // registrar runs before any app code and cannot tell a Tauri window from a
      // browser page, and the desktop window can never own a worker: it loads
      // tauri://localhost, where WebKit rejects a register() call outright.
      injectRegister: false,
      includeAssets: ['favicon.ico', 'ToothPaste.png', 'ToothPaste.svg', 'ToothPaste.glb', 'ToothPaste_GLB.glb'],
      manifest: {
        // Browser install surface: this is ToothBrush (the client UI), not
        // ToothBridge (the project / the device). index.html's <title> says the
        // same. The theme color matches index.html's <meta name="theme-color">
        // so an installed window and the page share one background.
        name: 'ToothBrush',
        short_name: 'ToothBrush',
        description: 'Wireless clipboard and input bridge over Bluetooth Low Energy',
        theme_color: '#0B0E12',
        background_color: '#ffffff',
        display: 'standalone',
        display_override: ['standalone', 'window-controls-overlay'],
        orientation: 'any',
        scope: '/',
        start_url: '/',
        icons: [
          {
            src: 'ToothPaste.ico',
            sizes: '64x64 32x32 24x24 16x16',
            type: 'image/x-icon',
            purpose: 'any maskable'
          },
          {
            src: 'ToothPaste.png',
            sizes: '192x192',
            type: 'image/png',
            purpose: 'any maskable'
          },
          {
            src: 'ToothPaste.png',
            sizes: '512x512',
            type: 'image/png',
            purpose: 'any maskable'
          }
        ]
      },
      workbox: {
        maximumFileSizeToCacheInBytes: 10 * 1024 * 1024, // 10 MB limit
        // Firmware manifests are signature-checked on every load
        // (services/firmware/manifest.ts). Precaching would serve a stale
        // signed manifest from an older release after an app update.
        //
        // index.html stays out too: it names the hashed chunks of one build, so
        // a precached copy outlives the files it references, and the load 404s
        // into a blank window with no error. Navigations go network-first below;
        // the worker's own cached copy is the offline fallback.
        globIgnores: ['firmware/**', 'index.html'],
        globPatterns: ['**/*.{js,css,html,ico,png,svg,glb,json}'],
        // vite-plugin-pwa defaults this to 'index.html'. Workbox then answers
        // every navigation from the precache and registers that route ahead of
        // the runtimeCaching below, so NetworkFirst would never run; and with
        // index.html out of the manifest the handler throws `non-precached-url`
        // and the worker fails to install. Navigations belong to NetworkFirst.
        navigateFallback: null,
        // vite-plugin-pwa already forces this on for generateSW; stated here
        // because the behavior matters. Entries from older builds are dropped on
        // activation, which cannot rescue a page that already loaded a stale
        // index.html - that is why index.html is not precached at all.
        cleanupOutdatedCaches: true,
        runtimeCaching: [
          // Workbox matches in registration order: navigations are answered
          // here and must not sit below a cache-first route (see above).
          {
            urlPattern: ({ request }) => request.mode === 'navigate',
            handler: 'NetworkFirst',
            options: {
              cacheName: 'pages',
              networkTimeoutSeconds: 3,
            },
          },
          {
            // Same-origin firmware manifests and images are signature-checked
            // on every load (services/firmware/manifest*.ts), so they must never
            // be replayed from a cache. The blanket https rule below matches
            // same-origin absolute URLs too, and `cache: "no-store"` only
            // affects the HTTP cache, not CacheStorage. Workbox matches in
            // registration order, so this route comes first.
            urlPattern: ({ url }) => url.pathname.startsWith('/firmware/'),
            handler: 'NetworkOnly',
          },
          {
            urlPattern: /^https:\/\/.*$/i,
            handler: 'StaleWhileRevalidate',
            options: {
              cacheName: 'dynamic-cache',
              expiration: {
                maxEntries: 50,
                maxAgeSeconds: 24 * 60 * 60 // 24 hours
              },
              cacheableResponse: {
                statuses: [0, 200]
              }
            }
          }
        ]
      },
      devOptions: {
        // The dev server serves http://localhost:1420, which WebKit does accept a
        // worker for, and that origin is the only place a desktop window ever got
        // one. A worker there caches the bundle by content hash and keeps serving
        // it after a rebuild replaced the file, which looks exactly like a
        // rendering failure. The offline behaviour being tested lives in build
        // output anyway.
        enabled: false,
      }
    })
  ],
  server: {
    host: '0.0.0.0', // Listen on all network interfaces
    port: 1420, // must match tauri.conf.json's devUrl
    strictPort: true, // fail rather than silently shifting ports (tauri window would load a dead devUrl)
  },
});
