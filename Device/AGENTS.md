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
  - All playback stops; current progress is persisted immediately (same flush path as graceful shutdown).
  - Card-insert events are suppressed at the playback orchestrator — the web UI reads the current UID directly (Phase 7c) so cards don't kick off fresh playback mid-configuration.
  - Physical controls are effectively no-ops (audio is stopped, no playlist loaded) except the exit chord. Locking of volume/button input beyond that stays on the TODO list for Phase 7b.
  - Wi-Fi starts in AP mode (SSID `Mito-Setup-XXXX` with a **fresh** 4-letter random suffix each bring-up, open auth) and an HTTP management UI is served directly from the ESP32 at `http://192.168.4.1/`.
    - Fresh suffix per session is intentional: phones only auto-open the captive-portal page when the SSID is new to them. Reusing one kills the prompt for returning phones.
    - Captive-portal discovery is two-pronged:
      1. DHCP option 114 (RFC 8910) advertises the portal URL — modern iOS/Android/macOS pop the modal on connect without any DNS magic.
      2. A tiny DNS server on the AP answers every A query with `192.168.4.1`, and the HTTP wildcard handler 302-redirects any unknown path to the portal root. This catches the classic captive-portal probes (`/hotspot-detect.html`, `/generate_204`, `/connecttest.txt`) so older OSes / Windows also get the modal.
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
| Rotary encoder, hold 3 s | **Shutdown priming**: ring starts filling one LED at a time at half brightness; complete circle at the 5 s mark. Release before 5 s cancels. |
| Rotary encoder, hold 5 s | **Graceful shutdown**: ring fades to black; firmware flushes state + volume NVS, stops audio, then enters ESP32 deep sleep with encoder EXT0 wake. |
| Rotary encoder, hold 10 s | **Panic reset**: `esp_restart()`. Meant for "did you try turning it off and on again" moments when the firmware is unresponsive. A dedicated high-priority watchdog task polls the button directly so a wedged message bus can't prevent the reset. |
| Rotary encoder press (device in deep sleep OR fully off) | Wake / power on. See "Power model" below. |
| 5 minutes of no user activity | **Idle shutdown**: same graceful path as the 5 s encoder hold, with a 2 s ring-fill warning immediately before. Threshold is configurable (NVS; Phase 7c will expose a web-UI control). Suspended entirely while in web-management mode. |
| Next button | Skip to next track. |
| Previous button | Within the first 5 s of the current track → previous track; after 5 s → restart the current track. |
| Prev + Next held together (5 s) | Enter web-management mode (stop playback, lock all controls, start AP + HTTP server). Same chord held again (or a button in the web UI) exits the mode. |

### Power model

Deep sleep is the firmware's "off" state; the DFR1026 is treated as a rail controller, not as the authoritative power-state owner. Three reasons:

1. The DFR's KEY input is ignored while charging — we can't use it to power down reliably when USB-C is connected.
2. The DFR auto-cuts the rail at ~35 s if load falls below its detection threshold (normal idle does). Firmware pulses KEY every 20 s during awake operation to keep the DFR alive; once we enter deep sleep we deliberately stop, and accept the auto-cut.
3. Encoder wake needs the ESP still to have power, which deep sleep provides cheaply (~8 µA) on line-power; on battery, after ~35 s the DFR cuts and only the DFR button (or the encoder, wired in parallel to KEY) boots it.

Consequence:
- **Graceful shutdown** (5 s hold, or 5 min idle) → deep sleep with encoder EXT0 wake.
- **On battery**, the DFR's auto-cut triggers within ~35 s after we enter sleep → true hard-off; pressing the encoder grounds KEY → DFR enables output → ESP cold-boots.
- **On line power**, the rail stays up; encoder press wakes the ESP directly (still a cold boot; deep-sleep wake is a reset on ESP32-S3).
- **Panic reset** (10 s hold) → `esp_restart()`, system reboots immediately. Doesn't enter sleep, doesn't flush state. Rescue path only.

## LED Ring Behaviors

Two WS2812 strands owned by `leds/`:
- **Ring** (12 LEDs behind a diffuser, user-facing): all the animations below.
- **Debug** (1 on-board WS2812): low-brightness heartbeat while alive; mirrors the error state as solid red.

### Ring animation priority (highest → lowest)
Higher-priority animations preempt lower ones immediately. Lower-priority messages that arrive during a higher-priority animation are **dropped**, not queued — rationale: the user changed something (volume, track) but the ring is busy with something they care about more (error, web mode); missing the visual feedback for the lower-priority change is acceptable, the underlying state still changes.

1. **Error display** — solid red, `N` LEDs lit for error code `N`. **Latches** until power-cycle (re-flashing or pressing reset).
2. **Web-mode pulse** — all 12 LEDs breathing blue, ~2 s period. Runs for the duration of web mode.
3. **Volume indicator** — warm yellow-orange (≈`#FFB41E`). Pops up immediately on encoder rotation, holds 3 s, fades out over ~500 ms.
4. **Track-identity indicator** — coloured LEDs by track position (scheme below). Shows on track change, holds 5 s, fades out.
5. **Boot volume preview** — same look as the volume indicator but **fades in** instead of popping. Fires once at startup. Yields to anything above.

### Volume indicator — 24-position mapping
12 physical LEDs × 2 brightness levels per LED = 24 perceptual positions through the diffuser. Position `p = ⌈volume × 24 / 100⌉` (ceiling division, so any non-zero volume shows at least a half-lit LED — critical for the 1 %-step kid-quiet range). `full_leds = p / 2`; if `p` is odd, LED `full_leds` is lit at 50 % brightness to simulate the half-step.

### Track-identity palette (v1)
4 colours, cycling every time the track index wraps the 12-LED ring. Track index `i` (zero-based):
- `lit_count = (i mod 12) + 1`
- `colour = palette[(i / 12) mod 4]`

Palette chosen to be distinct through a diffuser:
1. Green `#00FF00`
2. Blue `#003CFF`
3. Purple `#B400FF`
4. Bright yellow `#FFFF00` (distinct from the warm yellow-orange used for volume)

Logic is isolated in one function (`led_pattern_for_track(index)`) so the scheme can be replaced later without touching animation/precedence code.

### Error codes
Displayed as `N` red LEDs on the ring. Codes:

| Code | LEDs | Meaning |
|---|---|---|
| 1 | 1 red | SD card not present / mount failed |
| 2 | 2 red | SD card filesystem error (read/write failure during operation) |
| 3 | 3 red | I2S / MAX98357A init failed |
| 4 | 4 red | RC522 / RFID init failed |
| 5 | 5 red | Content state load failure (JSON files unparseable on boot) |
| 6 | 6 red | Wi-Fi / AP init failed (reserved for Phase 7) |
| 7 | 7 red | NVS init failed |

Codes 8–12 reserved for future use. Once latched, the device stays in the error display until power-cycle.

### Debug LED (on-board, GPIO 48)
Low-brightness dim-white heartbeat (100 ms on, 900 ms off) while running. Switches to solid red when the ring is in error state, so the error is visible even if the external ring cable isn't connected / is faulty.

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
- `power/` — graceful shutdown + deep-sleep entry, DFR KEY keep-alive pulse, panic-reset watchdog.
- `idle/` — 5-min-no-activity watchdog; publishes shutdown-priming + timeout; suspended during web mode.
- `webui/` — captive AP, HTTP server, static UI assets, JSON API for files/playlists/cards.
- `usbmsc/` — USB mass-storage mode (deferred).

See `memory/project_speaker_bringup.md` for audio/I2S findings captured during the Apr 2026 bring-up (pin picks, decoder choice, two-task streaming architecture, open power-supply question).
