# Mito web UI — source

This folder holds the static assets for the device's setup UI. They're both:

1. **Embedded into the firmware** via ESP-IDF's `EMBED_FILES` directive in
   `Device/src/CMakeLists.txt`, served by the device at `http://192.168.4.1/`
   whenever the owner enters web-management mode (hold prev+next for 5 s).
2. **Servable locally** from this directory, so UI iteration doesn't require
   a device flash every time.

## Running locally

From this directory:

```sh
python3 -m http.server 8000
```

Open <http://localhost:8000>.

The page renders identically to how it will on-device. API calls (once they
exist) will be broken locally because there's no Mito API on `localhost`,
but layout / CSS / page structure all iterate instantly.

## File layout

- `index.html` — single page; all navigation is client-side JS.
- `style.css` — all styles; no preprocessor, no build step.
- `app.js` — client logic. Loaded as a regular `<script>`, no modules.

Plain vanilla on purpose. When we want framework scaffolding, reactive
state, routing, etc., Phase 9 will reshape this into a proper SPA (likely
Vite + a small framework) and the build step will produce the files that
`EMBED_FILES` picks up. This folder is deliberately structured so that
migration is straightforward.

## What this phase delivers

**Phase 7a (current)**: placeholder page, proves the embed + serve path.
No API, no forms, no functionality beyond "the page renders".

Later phases:

- **7b**: proper static-file handler (MIME types, caching headers) +
  captive-portal DNS so a phone connecting to the AP auto-opens the UI.
- **7c**: JSON API for tracks, playlists, card bindings, config, exit.
- **7d**: real UI for uploading, playlist editing, card association,
  per-playlist config, "Done" exit button.

## Conventions

- **Relative URLs** only. `fetch("/api/tracks")` resolves to either the
  device's IP or `localhost` automatically.
- **No external CDN deps**. Everything ships in these files; the device
  is offline-first by design.
- **Mobile-friendly layout**. Owners will mostly configure from phones,
  since that's the easiest device to connect to the AP.
