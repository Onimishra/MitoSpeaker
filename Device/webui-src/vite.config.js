// Vite config — builds a single self-contained HTML file for the
// Mito device management UI. The firmware embeds the output via
// EMBED_FILES and serves it from web-management mode.
//
// Goals:
//   - One file out. No separate JS/CSS assets to hunt for in the
//     esp_http_server wildcard handler. vite-plugin-singlefile
//     inlines everything into <script> / <style> tags.
//   - Production build only — dev server still works via `npm run
//     dev`, which serves http://localhost:5173 with the Vite HMR
//     runtime. Dev builds must NOT feed EMBED_FILES.
//   - /api/* calls are relative so the same bundle works in dev
//     (with a proxy) and on device.

import { defineConfig } from 'vite';
import { resolve } from 'node:path';
import react from '@vitejs/plugin-react';
import { viteSingleFile } from 'vite-plugin-singlefile';

export default defineConfig({
  plugins: [react(), viteSingleFile()],
  build: {
    // One chunk, one HTML; vite-plugin-singlefile forbids code-splitting.
    target: 'es2020',
    assetsInlineLimit: 100_000_000,   // inline everything
    cssCodeSplit: false,
    rollupOptions: {
      // Entry is `manage.html` so the built artifact lands at
      // `dist/manage.html` — matches the EMBED_FILES symbol
      // `_binary_manage_html_start` the firmware expects.
      input: resolve(__dirname, 'manage.html'),
      output: {
        inlineDynamicImports: true,
        manualChunks: undefined,
      },
    },
  },
  // No dev proxy — src/api.js dispatches to src/mock-api.js when
  // import.meta.env.DEV is true, so local dev doesn't need the AP
  // up. The mock preserves state across HMR; ctrl-R resets.
});
