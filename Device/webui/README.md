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

- `index.html` — single page; **CSS inlined in `<head>`**, no script tag.
- `style.css` — kept as a reference copy; served via `/style.css` but
  nothing in `index.html` links to it today. See "Captive-portal
  sandbox" below for why.
- `app.js` — same deal: served via `/app.js`, not linked from the page.

### Captive-portal sandbox

iOS's Captive Network Assistant (and Android's equivalent) renders the
initial HTML inside a locked-down WebView that unreliably loads external
`<link>` / `<script>` resources. In testing (Phase 7b), serving a page
that referenced external CSS via `<link rel="stylesheet">` rendered as
a blank white sheet in the captive modal.

So the on-device placeholder inlines its styles and skips JS entirely.
This guarantees the captive modal shows meaningful, styled content in a
single round-trip, regardless of what the OS's sandbox feels like
fetching today.

`style.css` and `app.js` stay in the folder (and embedded in the
firmware) as hooks for Phase 9 — once the real SPA is behind a build
step and the user opens the UI in a full Safari tab (past the captive
sandbox), external resources work normally again.

Plain vanilla on purpose. When we want framework scaffolding, reactive
state, routing, etc., Phase 9 will reshape this into a proper SPA
(likely Vite + a small framework) and the build step will produce the
files that get embedded. This folder is deliberately structured so that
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
