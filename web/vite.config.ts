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
        globIgnores: ['firmware/**'],
        globPatterns: ['**/*.{js,css,html,ico,png,svg,glb,json}'],
        runtimeCaching: [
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
        enabled: true,
        type: 'module'
      }
    })
  ],
  server: {
    host: '0.0.0.0', // Listen on all network interfaces
    port: 1420, // must match tauri.conf.json's devUrl
    strictPort: true, // fail rather than silently shifting ports (tauri window would load a dead devUrl)
  },
});
