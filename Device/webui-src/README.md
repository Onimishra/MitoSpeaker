# Mito management SPA — source

React + Vite, compiled to a single self-contained `manage.html` that
the firmware embeds and serves at `http://192.168.4.1/` (with `/manage`
kept as an alias) whenever the device is in web-management mode.
`/` is where iOS / Android land the captive-portal modal after the
DHCP option-114 hint, so the management UI pops automatically when the
owner joins the AP.

## Build

```sh
cd Device/webui-src
npm install            # first time only
npm run build          # → dist/manage.html
```

After `npm run build`, the next `pio run` in `Device/` picks up the
fresh `dist/manage.html` via `target_add_binary_data()` in
`Device/src/CMakeLists.txt` and embeds it into the firmware image.

**The firmware build doesn't auto-run the JS build** — that would couple
two unrelated toolchains. If you've edited files under `src/` but didn't
run `npm run build`, the embedded `manage.html` reflects the previous
build. A stub page (`manage-stub.html`) is embedded as a fallback on
fresh checkouts where `dist/manage.html` doesn't exist yet; hitting
`/manage` then shows a "run npm build" message.

## Local dev

```sh
npm run dev            # http://localhost:5173/manage.html
```

`src/api.js` dispatches to `src/mock-api.js` whenever
`import.meta.env.DEV` is true — i.e. during `npm run dev`. So the UI
runs against a fat in-memory fixture on your laptop with no AP, no
device, no network at all. Same method shapes, same error types,
~120 ms of fake latency so loading states are visible.

State lives at module scope, which means Vite HMR preserves your
mock edits across hot updates (edit a view → save → tab refreshes,
the playlists you created in the UI are still there). A hard page
reload (ctrl-R) resets to the seed data.

The mock is tree-shaken out of the production bundle — the final
`manage.html` embedded in firmware contains only `fetch("/api/...")`
against the real device.

When you're happy with the changes, `npm run build` + reflash.

### Exercising the real upload code path locally

`npm run dev` routes everything through the mock, which means the
real XHR upload code in `api.js` never runs on your laptop. To
debug actual upload behavior without flashing, set
`VITE_UPLOAD_URL` to any CORS-open endpoint:

```sh
VITE_UPLOAD_URL=https://httpbin.org/post npm run dev
```

Only `POST /api/tracks` is redirected — every other call still
hits the mock, so the UI stays functional. httpbin echoes headers
+ size and returns 201-ish, which exercises the `load` handler.
For a target where you can watch requests land, use a fresh
`webhook.site` URL instead.

### Firmware rebuild doesn't pick up SPA changes

Known PlatformIO quirk: editing files under `src/` and running
`npm run build` produces a fresh `dist/manage.html`, but the next
`pio run` sometimes still embeds the previous version. The CMake
`CMAKE_CONFIGURE_DEPENDS` hook catches most cases but not all.
If `/manage` on the device shows stale content after a reflash:

```sh
rm -rf Device/.pio/build/esp32-s3-devkitc-1
pio run
```

Rebuilds from scratch and picks up the new `manage.html`.

## Layout

- `manage.html` — the HTML entry point. Vite's single-file plugin
  inlines the compiled JS + CSS here.
- `src/main.jsx` — React entry. Mounts `<App/>` on `#root`.
- `src/App.jsx` — the shell. Fetches playlists + tracks on mount.
- `src/api.js` — thin `fetch()` wrapper keyed to the device API
  surface (see [`Device/AGENTS.md`](../AGENTS.md) and
  [`src/webui/api.c`](../src/webui/api.c)).
- `src/styles/` — colors, paper grain, components CSS. Ported from
  the Claude Design handoff (`mito-speaker/project/styles/`) with
  Google-Fonts imports replaced by a system-serif fallback.

## Missing / deliberately simplified vs the design handoff

See [`PLAN.md`](../PLAN.md) Phase 9 for the running list of fields the
design used that the server doesn't expose yet (play counts, created
date, last-read timestamps, per-playlist notes, etc). These are
flagged in code with `TODO Phase-9-followup` and render as `null` /
blank in the UI for now.

## Why not Preact?

Considered it. Preact saves ~10 KB gzipped over React but the flash
budget isn't tight (at ~40 % used, 3 MB free) and React is the tool
the dev already knows for design iteration. Size wasn't worth the
familiarity hit. See the Phase 9 commit message for the full reasoning.
