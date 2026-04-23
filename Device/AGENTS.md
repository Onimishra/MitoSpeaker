# AGENTS.md — Device

## Scope

`Device/` contains the entire Mito product: ESP32-S3 firmware for audio playback, RFID/NFC scanning, physical controls, LED ring feedback, on-device content management via USB MSC and embedded web UI, and playback state persistence.

There is no cloud, no companion app, no external API. The device is self-contained and owner-managed directly.

## Hardware Baseline

Canonical BOM in `Device/BOM.md`. Functional summary:

- **MCU**: ESP32-S3 (Wi-Fi, USB OTG with D+/D- routed to the USB-C port so the device can present as USB Mass Storage).
- **Audio**: MAX98357A I2S amp → 4 Ω / 3 W speaker (speaker already comes with an enclosure).
- **RFID**: RC522 module over SPI.
- **Storage**: microSD card over SPI.
- **Power**: DFR1026-style 1S LiPo charge/boost module, 5 V / 2 A output, KEY-controlled power behavior; 1S LiPo battery (2000–3000 mAh, protected).
- **Controls**: 1× rotary encoder with push switch, 1× next button, 1× previous button.
- **Feedback**: WS2812-style LED ring.

## Content Model

### Files on SD
- **Audio files** — MP3 to start. AAC may follow if/when a suitable decoder fits the resource budget.
- **Content state** — stored as a small set of JSON files under `/mito/` on the SD, read once into RAM at boot by the `storage/` actor and written back on change. No database engine. See `ARCHITECTURE.md` for the crash-safety pattern (atomic-rename writes).

### File layout on SD
```
/mito/
  playlists.json   # all playlists and their ordered track lists
  cards.json       # RFID UID → playlist_id bindings
  tracks.json      # cached index of audio files on the SD (path, duration, etc.)
  state.json       # per-playlist playback state (last track index + position_ms)
```
Audio files live wherever the owner uploads them (typically `/music/` or user-chosen subdirectories); the `tracks.json` index references them by path.

### State shape (shape, not final schema — refine in implementation)
- **playlists.json** — array of `{id, name, track_paths[], config: {resume_mode, auto_advance}}`.
- **cards.json** — map of `uid_hex` → `playlist_id`.
- **tracks.json** — map of `path` → `{duration_ms, sample_rate, channels, ...}`.
- **state.json** — map of `playlist_id` → `{track_index, position_ms, updated_at}`.

A `"version": 1` field at the top of each file lets us migrate in code if shape changes.

### Persistence triggers for `state.json`
Rewrite on every:
- Play
- Pause
- Track change (natural end or user skip)
- Card removal
- Graceful shutdown

Each rewrite is a whole-file serialize → `*.tmp` → `f_sync` → `rename()`. Crash safety comes from the atomic rename, not from an engine's transaction log. Write rate is low (roughly one per minute during active listening) so full-file rewrite is cheaper than any incremental scheme would be.

### Device-local settings (internal flash, not SD)
Anything that's meaningless without this exact unit lives in NVS on internal flash, not on the SD. Today that's nearly empty; future candidates: device serial/nickname, any factory calibration. Content state stays on the SD so pulling the card carries the user's music and bindings to a new-built unit.

## Content Management

### Mode 1 — Embedded web UI (primary)
- **Activation**: hold **prev + next simultaneously for 5 s**.
- On entry:
  - All playback stops.
  - All physical controls (rotary, next, prev) are **locked** except for the exit chord. The device does nothing except serve the web UI while in this mode.
  - Wi-Fi starts in AP mode and an HTTP management UI is served directly from the ESP32.
- Capabilities:
  - Upload audio files from the owner's device (phone, laptop).
  - Browse and delete files on the SD.
  - Create and edit playlists from the available tracks.
  - Associate a playlist with the **currently-inserted RFID card**.
  - Set per-playlist config (resume mode, auto-advance).
- **Exiting web mode** — two paths, both supported:
  1. Hold **prev + next for 5 s** again (same chord as entry).
  2. Click a "Done — back to playback" button in the web UI. Provides an easy software-initiated exit when the owner is already at the browser.

  On exit, the AP shuts down, controls unlock, and playback returns to the idle-waiting-for-card state.

### Mode 2 — USB Mass Storage (secondary, deferred)
- When the device is plugged into a PC via USB-C, it enumerates as a USB MSC device exposing the SD card filesystem.
- Owner can bulk-copy files using the native OS file manager (no driver needed on PC).
- On disconnect, the device re-indexes the SD and refreshes `tracks.json`.
- Implementation path: ESP-IDF TinyUSB MSC class.
- Deferred because the web UI is already required for playlist/card management; MSC is purely an optional bulk-copy convenience.

## Playback Behavior

- **Card inserted, known UID** → starts associated playlist, honoring per-playlist config.
- **Card inserted, unknown UID** → no playback; during web-management mode, the web UI displays the current UID so the owner can associate it.
- **Card removed** → stop audio, save state.
- **Resume mode = `playlist_start`** → always start at track 0, position 0 (ignore saved state).
- **Resume mode = `track_start`** → start at the saved track, but always from its beginning.
- **Resume mode = `position`** → start at the saved track at the saved position (approximate-seek via CBR assumption for MP3; accurate for CBR, a few seconds off for VBR).
- **Auto-advance = on** → next track plays automatically at end.
- **Auto-advance = off** (bedtime-story mode) → pause at end of each track, await manual press to continue.
- **End of playlist** → cursor wraps to track 0 so the next interaction (card re-insert, play button, next button) starts the playlist fresh.

## Physical Controls

| Control | Behavior |
|---|---|
| Rotary encoder, turn | Volume up/down |
| Rotary encoder, short press | Play / Pause toggle |
| Rotary encoder, hold 5 s | **Graceful shutdown**: finish state-save, then assert power-manager KEY for 10 s, which triggers the power board's hard cut. |
| Rotary encoder, hold 10 s | **Hard shutdown**: direct KEY signal to the power board. Firmware may still attempt a best-effort state flush in this window. |
| Rotary encoder press (device off) | Power on (handled entirely by the power board). |
| Next button | Skip to next track. |
| Previous button | Within the first 5 s of the current track → previous track; after 5 s → restart the current track. |
| Prev + Next held together (5 s) | Enter web-management mode (stop playback, lock all controls, start AP + HTTP server). Same chord held again (or a button in the web UI) exits the mode. |

The hard-shutdown and power-on behaviors are implemented in the DFR1026-style power board's KEY logic. Firmware's job is only to cooperate: finish persistence before signaling, and accept that a hard cut may happen under it.

## LED Ring Behaviors

- **Volume indicator** — when the rotary encoder is turned, the ring fills proportionally to the current volume. Fades out after **5 s of no further change**.
- **Track identity indicator** — on track change, a pattern derived from the track's **position in the playlist** lights up briefly so pre-readers can recognize which track is playing. Fades out after 5 s.
  - **v1 scheme** (simple, refactorable): track index N maps to "N LEDs lit on the ring." When the track count exceeds the ring size (i.e. we wrap), the fill colour advances to the next palette entry. So tracks 1..R are color A, tracks R+1..2R are color B, and so on (R = number of LEDs on the ring).
  - Keep the derivation isolated behind a single function (e.g. `led_pattern_for_track(index)` returning an array of `(led, color)` pairs) so the scheme can be replaced later without touching animation/precedence code.
- **Precedence** — if volume and track indicator are active concurrently, or if volume activates while track indicator is displaying, **volume wins** and the track indicator is aborted immediately.
- **Web-management mode** — ring pulses blue while the AP is up. Overrides both volume and track-identity animations for the duration.

## Architecture

The firmware is built as a set of **actor-shaped modules on FreeRTOS**, communicating over a small in-house event bus, with a dedicated real-time pipeline for audio. See [`ARCHITECTURE.md`](ARCHITECTURE.md) for the full model: actor/message/state-ownership rules, task core/priority layout, startup sequence, and error-handling philosophy. Any new module should follow the patterns described there.

## Implementation plan

The phased implementation plan and current status live in [`PLAN.md`](PLAN.md). Update status markers there as work progresses.

## Working rules

### Fresh-docs check before introducing a new library or peripheral

Before using any library, driver, component, or peripheral API that we haven't already validated in this codebase, fetch current documentation and at least one working example first. Work from a verified baseline, not stale memory.

**Applies to:**
- ESP-IDF components we haven't used yet (`sdmmc`, `esp_http_client`, `tinyusb`, MP3/AAC decoders, etc.).
- Third-party components via the IDF Component Manager.
- Peripheral drivers whose APIs have had breaking revisions across ESP-IDF versions (I2S, LED strip, RMT, SPI, SDSPI all qualify).

**What to confirm:**
- The exact call surface (function signatures, required headers, init sequence).
- Default Kconfig values that change behavior — especially silent defaults. *Motivating example:* `CONFIG_FATFS_LFN_NONE=y` is ESP-IDF's default, which breaks any filename with a 4-char extension or multiple dots. We learned this the hard way while bringing up `storage/`.
- Common pitfalls from recent issues / the library's commit log.
- The minimum `REQUIRES` / component name for CMake.

**Skip the check** for patterns already proven in this repo (the actor template, the two-task streaming audio pipeline from the speaker bring-up, the atomic-rename write helper). Those are recorded in `ARCHITECTURE.md` and memory.

**Record anything non-obvious** as a short comment at the call site so the next reader doesn't have to rediscover it. If the finding is broadly relevant (not just one call), also note it here or in the relevant memory file.

Tools: WebFetch for specific doc pages, WebSearch for current URLs and issue discussions, plus the [ESP Component Registry](https://components.espressif.com/) for dependency names/versions.

## Firmware Principles

1. **Local-first reliability.** Playback must work with no network, no PC, no external service. Network/USB modes are owner-initiated, not always-on.
2. **Deterministic input handling.** All buttons and the encoder go through explicit debouncing; event timestamps are unambiguous.
3. **Persist aggressively, atomically.** Playback state is updated on every meaningful event. Use SQLite WAL and short transactions so a mid-write power cut doesn't corrupt the DB.
4. **Cooperate with the power board.** Never assume we control the rail; assume we can be cut at any moment, and keep the durable state truthful.

## Near-Term Firmware Modules

- `audio/` — decoder (MP3 via Helix, AAC TBD), I2S output, software volume, playlist transport.
- `storage/` — SD card driver, JSON file I/O (cJSON), RAM-authoritative state, file indexing, atomic-rename writes.
- `rfid/` — RC522 UID read + normalization, insertion/removal events.
- `controls/` — debounced buttons and rotary encoder, long-press state machine.
- `leds/` — LED ring driver and precedence-aware animation scheduler.
- `power/` — rotary long-press handling, graceful shutdown, power-board KEY signaling.
- `webui/` — captive AP, HTTP server, static UI assets, JSON API for files/playlists/cards.
- `usbmsc/` — USB mass-storage mode (deferred).

See `memory/project_speaker_bringup.md` for audio/I2S findings captured during the Apr 2026 bring-up (pin picks, decoder choice, two-task streaming architecture, open power-supply question).
