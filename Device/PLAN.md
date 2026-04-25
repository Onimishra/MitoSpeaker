# PLAN.md — Device firmware implementation

Living document. Update the status markers as phases progress. Don't treat this as a contract — reorder or break phases apart if reality demands it, but record why here.

**Status legend:** ⬜ not started · 🟡 in progress · ✅ done · ⏸ paused · ❌ dropped

**Canonical references:**
- Product vision — [`AGENTS.md`](AGENTS.md) (top-level) and [`Device/AGENTS.md`](AGENTS.md)
- Concurrency / communication model — [`ARCHITECTURE.md`](ARCHITECTURE.md)
- Hardware BOM — [`BOM.md`](BOM.md)
- Audio bring-up findings (from Apr 2026) — `memory/project_speaker_bringup.md`

---

## Phase 0 — Teardown & foundation ✅

Clear dead code. Land the architectural foundation (bus + template actor + first real actor) so every later phase is just "copy the template."

- ✅ Decide fate of `Server/`, `App/`, `Web/` top-level dirs — **straight delete** (with git-init baseline first for recovery).
- ✅ In `Device/src/`: delete `server_client.[ch]`, `wifi_portal.[ch]`, `storage.[ch]`, `status_led.[ch]`, `app_config.h`; strip `main.c` down to platform init + actor boot sequence.
- ✅ Create module directory layout matching `ARCHITECTURE.md` roster (started with `src/bus/` and `src/leds/`; other actor dirs created as each phase needs them).
- ✅ Land `msg_t` + `msg_kind_t` enum in `include/messages.h` with the full kind enum and payload union for all planned actors.
- ✅ Implement `src/bus/` (path updated from `lib/bus/`) — `bus_init`, `bus_subscribe`, `bus_publish`, `bus_publish_from_isr`. ~50 LOC.
- ✅ Canonical actor template established as `src/leds/leds.c` itself (well-commented; pointer from ARCHITECTURE.md).
- ✅ Build `leds/` actor end-to-end. Drives the on-board WS2812 (GPIO 48) via `espressif/led_strip` v3. Subscribes to `MSG_TEST_BLINK` plus placeholders for Phase 5 message kinds.
- ✅ From `app_main`, publish a test message; ring responds (verified Apr 2026: 3 × green blink on DevKitC GPIO 48, correct state-machine trace in logs).

**Exit criterion:** firmware builds and runs; publishing a message from `app_main` causes a visible effect on the LED ring. The architecture is proven livable.

**Hardware needed:** DevKitC + WS2812 ring.

**Risks:** low. LED strip API is well-trodden.

---

## Phase 1 — Foundation actors ✅

Replicate the template for the remaining hardware-facing actors. Order picked during implementation: storage → controls → rfid (biggest-risk first).

- ✅ `storage/` — mount SD over SPI2 (pins 10/11/12/13), ensure `/sdcard/mito/`, `storage_write_atomic()` helper, boot self-test. Subscribes to `MSG_STATE_SAVE_REQUEST` (handler lands in Phase 2).
  - *Lessons learned:* ESP-IDF default `CONFIG_FATFS_LFN_NONE=y` breaks every `.json` path; flipped to `LFN_HEAP=y` in `sdkconfig.defaults`. FatFs `f_rename` does not replace existing targets (returns `FR_EXIST` / `EEXIST`); `storage_write_atomic` now does `remove()` → `rename()`. Both gotchas are the motivating cases for the fresh-docs-check rule in `AGENTS.md`.
- ✅ `controls/` — GPIO debounce, rotary quadrature decode, long-press state machine, **locked/normal substate** (locked mode gates all output except the prev+next chord and the 10 s emergency encoder hold). Uses `espressif/button` v4.1.6 + `espressif/knob` v1.0.2 from the ESP registry. Queue-set pattern for two input streams (hardware events + bus messages) serialized on one task. Chord detection via FreeRTOS software timer. Pins: BTN_NEXT=4, BTN_PREV=14, ENC_A=15, ENC_B=16, ENC_BTN=17.
  - *Lesson learned:* `iot_knob` emits two events per EC11 detent (one per half-step); handled in-actor with a `KNOB_STEPS_PER_DETENT` accumulator that collapses half-steps into one detent click and cleanly handles mid-detent reversal. Tunable per encoder type.
- ✅ `rfid/` — RC522 on SPI3 (pins CS=9, MOSI=8, SCLK=21, MISO=18, RST=2). Uses `abobija/rc522` v3.4.3; library owns the ISO-14443 state machine, we surface `ACTIVE`-enter → `MSG_RFID_CARD_INSERTED` and `ACTIVE`-exit-to-IDLE → `MSG_RFID_CARD_REMOVED`. Thin-adapter actor (no substates). Two distinct MIFARE cards verified on hardware.
  - *Lesson learned:* library delivers events via the default `esp_event` loop, so `esp_event_loop_create_default()` must run once in `app_main` before any actor that consumes events. Wi-Fi and HTTP server will reuse the same loop later.
  - *Open hardware TODO:* concurrent storage+rfid verification pending a breadboard with shared 3V3 rails; each actor works standalone.

**Exit criterion:** each actor has a self-test routine that exercises it. `storage/` round-trips a test playlist through disk. `rfid/` reports UIDs. `controls/` prints every button/rotary event.

**Hardware needed:** SD breakout (done), RC522, buttons, rotary encoder on breadboard.

**Risks:** SPI bus separation (SD on SPI2, RC522 on SPI3) should be uneventful on ESP32-S3 but double-check pin constraints first.

---

## Phase 2 — Content model ✅

Turn raw storage access into a playback-shaped API inside `storage/`.

### Phase 2a — In-RAM content model + persistence ✅
- ✅ Split storage module into `storage.c` (actor / mount / atomic IO) + `content.c` (data model / JSON / accessors / mutators), sharing one state + one mutex. Public API in `include/content.h`.
- ✅ Boot load of `/mito/{playlists,cards,state,tracks}.json` with version-tagged schemas. Corrupt file → treat as empty in RAM, don't overwrite (next mutation replaces it atomically). Missing file → create empty valid-shape default on first boot.
- ✅ Accessors: `content_playlist_for_card`, `content_get_playlist_info`, `content_get_playlist_track`, `content_get_playback_state`, `content_get_counts`. All mutex-protected, copy-out semantics.
- ✅ Mutators: `content_create_playlist`, `content_add_track_to_playlist`, `content_set_playlist_config`, `content_bind_card`, `content_set_playback_state`. Each publishes `MSG_STATE_SAVE_REQUEST` with the right `collection_id`.
- ✅ Storage task dispatches `MSG_STATE_SAVE_REQUEST` → `content_save_collection()` → `storage_write_atomic()`.
- ✅ Boot self-test reworked: creates a `SelfTest` playlist bound to sentinel UID `FF:FF:FF:FF` on first boot; subsequent boots verify the binding round-trips through disk.
- ✅ Temporary `MSG_RFID_CARD_INSERTED` subscription inside `storage/` logs `card UID -> playlist N (name)` or `no binding yet` on every tap. Removed when `playback/` takes over in Phase 4.
- ✅ Hardware verification: first boot seeded, power-cycle confirmed `(persisted)` (Apr 2026).

### Phase 2b — File indexer ✅
- ✅ Recursive scan of `/sdcard/music/` for `.mp3` files (case-insensitive extension; depth-capped at 8 to guard against surprises).
- ✅ Reconciliation: adds new paths to `tracks.json`, drops entries whose files are gone, preserves cached metadata (`duration_ms`, `sample_rate`, `channels`) on still-present entries.
- ✅ `content_reindex_tracks(&added, &removed)` exposed; called once from `storage_start` after `content_self_test`. Same entry point usable later from webui (Phase 7) and usbmsc (Phase 8).
- ✅ `track_info_t` + `content_get_track(index)` accessor for the eventual web-UI track listing.
- ✅ `/sdcard/music/` auto-created on first boot so owners have an obvious drop target when the SD is mounted on a PC.
- ✅ Hardware verification: two test `.mp3` files in `/sdcard/music/` picked up by the indexer and reflected in `tracks.json` on disk (Apr 2026).

**Exit criterion:** via log inspection and a power-cycle, the self-test confirms persistence works; real cards resolve (or report "no binding yet") in the log.

**Risks:** none surfaced in 2a beyond the mutex-taken-briefly-during-read pattern, which needs holding up when Phase 4 actually exercises it concurrently.

---

## Phase 3 — Audio path ✅ (one minor crackle open, deferred)

Port the speaker bring-up pipeline to read from SD instead of HTTP. Actor-style control surface over messages.

- ✅ Added `chmorgan/esp-libhelix-mp3 ^1.0.3` as a permanent dependency.
- ✅ **Single-task pipeline** (not two-task + StreamBuffer). SD sequential reads are fast and predictable enough that the jitter buffer we needed for Wi-Fi was overkill here; simpler code. Can split later if we ever see underruns.
- ✅ I2S pin config, DMA sizing, clock reconfig on rate change all carried over from bring-up.
- ✅ Control-surface messages: `MSG_AUDIO_PLAY`, `PAUSE`, `RESUME`, `STOP`, `SET_VOLUME`. `start_ms` ignored for now — real seek comes with persistence resume in Phase 4.
- ✅ Emits `MSG_AUDIO_TRACK_ENDED` on natural EOF, `MSG_AUDIO_POSITION_TICK` ~1 Hz.
- ✅ Software volume scaling + in-place mono→stereo expansion (backward-iteration, same buffer).
- ✅ I2S channel disabled on `PAUSED`/`IDLE` so the DMA doesn't loop its last buffer and the MAX98357A auto-silences.
- ✅ Temporary Phase 3 dev hooks: `MSG_ENC_SHORT_PRESS` toggles play/pause (auto-plays first indexed track on first press), `MSG_ENC_ROTATED` changes volume ±5 %. Removed when `playback/` takes over in Phase 4.

**Exit criterion:** tap encoder → music plays from SD; rotate encoder → volume changes; tap again → pauses cleanly; track finishes naturally → `MSG_AUDIO_TRACK_ENDED` fires.

**Verified on hardware**: ✅ plays, pauses, resumes, ends. 

**Open audio-quality item deferred to a later pass:** low-level continuous crackle ("specs of dust on vinyl") during any non-zero-volume playback, uncorrelated with music content but scaling linearly with signal amplitude. Updated diagnosis during Phase 4: NOT volume-loop truncation (would scale inversely). Likely signal-correlated noise on the ESP32's shared power rail, which the DFR1026's dedicated supply in the final build should resolve. Full triage log in `memory/project_speaker_bringup.md`. Doesn't block MVP.

---

## Phase 4 — Card-to-playback wiring (MVP) ✅

The product starts working here. Insert card → music plays.

- ✅ New `playback/` actor. Subscribes to RFID + buttons + encoder + audio feedback; publishes `MSG_AUDIO_*` and `MSG_STATE_SAVE_REQUEST`.
- ✅ State machine: `IDLE`, `PLAYING`, `PAUSED`, `TRACK_BOUNDARY` (between tracks with `auto_advance=off`), `END_OF_PLAYLIST`.
- ✅ Honors per-playlist config: `resume_mode` picks saved track on insert; `auto_advance` determines whether track-end flows into next or parks at a boundary.
- ✅ State-save triggers land on every required event: play, pause, track change (natural + skip), card removal. Graceful shutdown trigger waits for Phase 6's `power/`.
- ✅ Button semantics: NEXT skips forward; PREV < 5 s → previous track, ≥ 5 s → restart current; encoder short-press → play / pause / resume / advance-from-boundary; encoder rotation → volume.
- ✅ Volume stepping: 5 % above 5 %, 1 % at or below 5 % — direction-aware so `5 → 4` is fine-grained but `5 → 10` is coarse. Matches the kid-can-go-whisper-quiet requirement.
- ✅ Volume persistence via NVS with a 5 s debounce (debounce resets on every rotation). Loaded at startup; avoids the silent-bedtime-to-full-blast-on-reboot UX disaster.
- ✅ Phase 3's temporary subscriptions removed: `audio/` no longer listens to `MSG_ENC_*`; `storage/` no longer listens to `MSG_RFID_CARD_INSERTED`.
- ✅ Dev conveniences (both gated, remove when web UI lands in Phase 7):
  - `content_self_test` now seeds the `SelfTest` playlist with up to 8 indexed tracks if empty.
  - `playback/` auto-binds an unknown card to `SelfTest` on first tap so testing doesn't require manual `cards.json` editing.
- ✅ Hardware verified: insert card → music plays; pause/resume/next/prev all work; volume persists across reboot via NVS; resume_mode picks up last-played track. Transitions between states are pop-free after the DMA-flush-on-disable + preload-on-enable fixes.

**Exit criterion:** with cards and music on the SD, tapping a card plays its playlist; buttons work per spec; reboot with resume_mode returns to the previous position (track-index level; mid-track seek deferred).

**Phase 4 polish landed after initial MVP verification (Apr 2026):**
- `resume_mode` promoted from `bool` to tri-state `resume_mode_t`: `PLAYLIST_START` / `TRACK_START` / `POSITION`. JSON still accepts legacy booleans on load (true → POSITION, false → PLAYLIST_START). Default for new playlists: `POSITION`.
- `audio/` now implements CBR-approximation seek: probe first frame for bitrate, `fseek` to byte offset proportional to target_ms. Accurate for CBR, imprecise for VBR — acceptable for resume UX.
- End-of-playlist wraps cursor to track 0 (state saved as such), so card re-insert or play-press after playlist end kicks off fresh from the beginning.
- Phase 3's audio-path crackle confirmed as shared-power-rail coupling (Apr 2026 phone-charger A/B): disappears with a dedicated supply, which the DFR1026 provides on final hardware. Not a code issue; memory updated.

---

## Phase 5 — LED feedback ✅

Visual feedback per the full LED spec in AGENTS.md.

- ✅ Two WS2812 strands on separate RMT channels: debug (on-board GPIO 48) and user-facing ring (external 12-LED on GPIO 38). User ring confirmed as AZ-Delivery AZ217 (WS2812B, 12 LEDs, 5 V, GRB).
- ✅ Ring state machine with 5 animation states + latched error overlay. Explicit priority ladder (error > web > volume > track > boot) enforced by `try_enter()`; higher preempts lower, lower is dropped during higher.
- ✅ Fade engine with FADE_IN / HOLD / FADE_OUT phases, 33 Hz tick.
- ✅ Volume indicator: warm yellow-orange, ceil-mapped to 24 perceptual positions (12 LEDs × 2 brightness levels), any non-zero volume shows ≥ half-lit LED. 3 s hold + 500 ms fade-out.
- ✅ Track indicator: 4-color palette (green / blue / purple / bright yellow), `(idx % 12) + 1` LEDs lit, palette advances every 12 tracks. Isolated in `led_pattern_for_track()` for later redesign.
- ✅ Boot volume preview: volume bar with 500 ms fade-in. Fired once from `playback_start` after NVS volume load. Lowest priority — anything higher (including volume change during the preview) preempts.
- ✅ Error display: `N` solid-red LEDs for code `N`, latches until power-cycle. Debug LED mirrors as solid red (error visible even if ring cable is loose).
- ✅ Debug heartbeat: 1 Hz dim-white blink on the on-board LED when running.
- ✅ Web-mode breathing blue pulse (2 s period). Publisher landed in Phase 7a; hardware-verified Apr 2026 alongside the AP bring-up.
- ✅ Error publishes wired from `main.c` startup: NVS, SD mount, audio init, RFID init → codes 7 / 1 / 3 / 4.
- ✅ Hardware verification (Apr 2026): boot preview, volume bar with 0–5 % fine-grain ramp + half-step bar above 5 %, track-identity palette, error codes + debug-LED mirror, 1 s green boot burst. Web-mode pulse subscriber wired but untested until Phase 7 publishes it.
  - *Wiring note logged:* the ring must share the ESP32's 5 V / VBUS rail, NOT the amp's supply. Shared rail with the amp causes audible crackle from WS2812 data-line HF noise. Production star-topology planning captured in `memory/project_speaker_bringup.md`.
  - *Brightness default:* 10 % (open hardware); NVS-tunable via `MSG_LED_SET_MAX_BRIGHTNESS` from Phase 7 web UI.

**Exit criterion:** all five animations visible and priority-correct on hardware; errors latch solid red; debug heartbeat visible.

**Hardware needed:** 12-LED WS2812B ring. Wiring:
- `VCC` → 5 V (VBUS from DevKitC, or the phone-charger rail)
- `GND` → shared GND (bond to DevKitC GND near the 5 V pin)
- `DIN` → GPIO 38

---

## Phase 6 — Power management ✅

Initial pass was blind-implemented (no DFR yet). Hardware verification with the actual DFR1026 exposed two structural issues that forced a rethink:

1. **KEY is invalid while charging.** Per datasheet and confirmed on bench: "the KEY function is invalid in charging mode". So our firmware `KEY low for 11 s` long-press emulation does nothing when USB-C is plugged in.
2. **DFR auto-off on idle load.** Device draws below DFR's current threshold during idle / low-volume playback → DFR cuts the rail at ~35 s regardless of what firmware wants. Bench-confirmed: a short KEY press (or high-volume playback) resets the timer by ~30 s; we already run a 20 s keep-alive pulse to keep the DFR awake during normal operation.

These are structural limits of the DFR — we can't rely on it to be the single source of truth for "powered on / off" state. Phase 6-redux reframes the product's power model around **ESP32 deep sleep as the authoritative "off" state**, with the DFR reduced to "rail on vs. rail off" mechanics that the firmware works with, not through.

### Phase 6 — Initial (original scope, landed) ✅
- ✅ Encoder hold thresholds in `controls/` (3 s priming, 5 s commit, 10 s panic).
- ✅ `leds/` shutdown-priming fill + shutdown-fade animations (priority just below ERROR).
- ✅ Initial `power/` actor with `MSG_ENC_HELD_5S` → graceful flush → KEY long-press.
- ✅ `playback/` flushes `playback_state` + volume on `MSG_SHUTDOWN_GRACEFUL`.
- ✅ `pins.h`: `PIN_POWER_KEY=GPIO 47`, `PIN_BATTERY_ADC=GPIO 1` reserved.
- ✅ Shutdown lockouts (`CTRL_SHUTDOWN`, `PB_SHUTTING_DOWN`) so mid-shutdown card swaps / encoder events don't kick off new activity.
- ✅ Keep-alive task pulses KEY 100 ms every 20 s during normal operation so the DFR's idle auto-off doesn't fire (Apr 2026 bench: confirmed working on DFR hardware).
- ✅ Hardware-verified Apr 2026 on real DFR: KEY polarity matches assumption (active-low = press). Graceful shutdown path runs end-to-end on battery when KEY is not gated by charging mode.

### Phase 6-redux — Deep-sleep model ✅

Reshapes the shutdown / power-down story around ESP32-S3 deep sleep.

- ✅ **6r-a: Deep sleep as "off".** `power/` shutdown path ends in `esp_deep_sleep_start()` with EXT0 wake on `PIN_ENC_BTN` (GPIO 17, RTC-capable). Cold boot and sleep-wake both run the full boot sequence — the user perspective is "was off, now on", no warm-boot special case. Log-reports `esp_sleep_get_wakeup_cause()` early in `power_start()` for triage.
- ✅ **6r-a: KEY open-drain.** `PIN_POWER_KEY` is now `GPIO_MODE_OUTPUT_OD`. The encoder button is wired in parallel to both GPIO 17 and the DFR's KEY pad, so pressing the encoder on a dead-battery device grounds KEY → DFR enables output → ESP cold-boots. Open-drain is required so our GPIO driving HIGH doesn't short-circuit through the button to GND on press.
- ✅ **6r-a: Encoder-release guard.** `enter_deep_sleep_with_encoder_wake()` polls GPIO 17 until released (or 10 s cap) before arming EXT0, else the level-triggered wake would fire immediately. RTC-domain pull-up configured on PIN_ENC_BTN so the pin is reliably high during sleep.
- ✅ **6r-c: Message rename.** `MSG_ENC_HOLD_3S → MSG_SHUTDOWN_PRIMING`, `MSG_ENC_HOLD_CANCELLED → MSG_SHUTDOWN_PRIMING_CANCELLED`. Accurate naming for the new world where both encoder-hold and idle-timeout emit the same priming warning. New `MSG_IDLE_TIMEOUT` equivalent to `MSG_ENC_HELD_5S` for the graceful-shutdown handler.
- ✅ **6r-c: Panic 10 s reset.** `controls/` already publishes `MSG_ENC_HELD_10S`; `power/` now subscribes + calls `esp_restart()`. Plus a dedicated high-priority watchdog task in `power/` polling GPIO 17 directly every 50 ms — if the button is held low ≥10 s regardless of bus state, `esp_restart()` fires independently. Two layers: message bus for the normal case, hardware-poll for "bus / controls wedged" scenarios. True scheduler lock-up is outside reach (no external hardware watchdog).
- ✅ **6r-b: Idle watchdog** (`src/idle/`). Lenient: playback progress, button presses, encoder rotation / click, card insert / remove all reset the timer. Threshold NVS-backed (`mito` namespace, key `idle_sec`), default 300 s. At (threshold − 2 s) publishes `MSG_SHUTDOWN_PRIMING` so the ring fills as a warning; activity during that 2 s cancels; at threshold publishes `MSG_IDLE_TIMEOUT` which power/ converts to the standard graceful-shutdown path. Disabled entirely during web mode (`MSG_WEB_MODE_ENTERED` suspends; `MSG_WEB_MODE_EXITED` resumes with a fresh window).
- ✅ Hardware: all six paths verified end-to-end (Apr 2026):
  1. 5 s encoder hold → graceful flush + deep sleep; encoder press wakes; cold-boot resumes from last track.
  2. 10 s encoder hold → immediate reset; cold-boot as usual.
  3. 5 min of no activity → ring fills at 4 min 58 s, shutdown at 5 min.
  4. Activity during priming window → ring clears, countdown restarts.
  5. Web mode entry → timer suspended; sitting in web mode for >5 min does NOT trigger shutdown.
  6. On battery: deep sleep → DFR auto-off 35 s later → true hard off. Encoder press grounds KEY → DFR enables → cold boot.

### Phase 6 follow-ups / open TODO
- Peripheral power-gating via a MOSFET to the amp / SD / RFID rail. Today deep sleep puts the ESP at ~8 µA but the other chips may still draw; proper gating drops whole-system to <100 µA. Production-build concern; bench is fine at current numbers.
- Battery-level readback via voltage divider on `PIN_BATTERY_ADC` once the divider is physically added. Publishes a `MSG_BATTERY_LEVEL` that leds/ can react to.

**Exit criterion (phase 6-redux):** all six hardware checks above pass. DFR auto-off then becomes a behaviour to design around (and it already is, via the keep-alive pulse during awake operation).

**Hardware needed:** DFR1026 + LiPo (have). Encoder SW pin wired to BOTH GPIO 17 and DFR KEY pad in parallel (one extra wire vs. the existing build).

---

## Phase 7 — Web management mode 🟡 (7d UI pending)

Biggest standalone chunk; split into sub-phases.

### 7a — Mode gate + placeholder page ✅
- ✅ `controls/` detects prev+next held 5 s, publishes `MSG_CHORD_HELD_5S` (delivered earlier while landing the chord primitive).
- ✅ `webui/` subscribes, toggles AP+HTTP server, publishes `MSG_WEB_MODE_ENTERED/EXITED`.
- ✅ `playback/` persists progress + stops audio + locks card-insert on `MSG_WEB_MODE_ENTERED`; unlocks on `MSG_WEB_MODE_EXITED` (no auto-resume — owner reseats card or taps play).
- ✅ `leds/` already subscribed to `MSG_LED_WEB_MODE_PULSE` / `MSG_LED_CLEAR` from Phase 5; `webui/` is now the publisher.
- ✅ SPA assets embedded via `EMBED_FILES` (placeholder `index.html` + `style.css` + `app.js` under `Device/webui/`, also runnable via `python3 -m http.server 8000` so UI iteration doesn't require a flash).
- ✅ AP SSID "Mito-Setup-XXXX" with a **fresh** 4-letter random suffix per bring-up (so phones treat it as a new SSID and re-open the captive portal each session). Open auth.
- ✅ Graceful-shutdown teardown: `webui/` collapses AP on `MSG_SHUTDOWN_GRACEFUL` so Wi-Fi is quiet before the DFR cuts the rail.
- ✅ Hardware verification (Apr 2026): entry chord brings up AP with fresh `Mito-Setup-XXXX` suffix each session, DHCP hands out `192.168.4.2` to the phone, placeholder page serves at `http://192.168.4.1/`, exit chord tears AP down cleanly, card re-insert after exit re-triggers playback via a normal RFID insert event (no auto-resume by design; see `on_web_mode_exited`).
- ✅ RFC 8910 captive-portal DHCP option (114) set post-bring-up — modern iOS/Android pop the modal without needing the DNS hijack; older OSes still need type-in. DNS hijack deferred to 7b.

### 7b — Captive portal + proper static handler ✅
- ✅ Captive-portal DNS hijack (`src/webui/dns_server.{c,h}`) — UDP server on :53 that answers every A query with `192.168.4.1` and returns ANCOUNT=0 for AAAA / MX / TXT so clients don't stall on non-A retries. Lifecycle is wired into `enter_active`/`tear_down_ap`; best-effort — if bind fails we still have an AP.
- ✅ Wildcard URI handler (`handle_any`) backed by a static-asset table; unknown paths serve `index.html` with 200 OK (not a 302 redirect — see next point).
- ✅ `req->uri` query-string tolerance — table lookup compares the path portion only, so cache-buster params don't break matching.
- ✅ Captive-modal content must be a single self-contained HTML response: 302 redirects produced flaky "works once, black next time, doesn't open third time" behaviour in iOS's Captive Network Assistant, and the CNA sandbox unreliably loads external `<link>` / `<script>` subresources. Phase 7b's placeholder inlines all CSS into `index.html`; `style.css` and `app.js` stay as embedded assets so the same folder works in real Safari + for Phase 9's SPA rework.
- ✅ Socket pool sizing: `CONFIG_LWIP_MAX_SOCKETS=16` in `sdkconfig.defaults` + `max_open_sockets=13` + `lru_purge_enable=true` in the httpd config. Without this the default 10 / 7 combo hit `accept: errno 23` (ENFILE) under iOS's captive-probe traffic. Note: PlatformIO caches `sdkconfig.<env>` — changes to `sdkconfig.defaults` alone don't propagate; patch both files or delete the env-specific one.
- ✅ Captive-portal advertisement order: `esp_netif_dhcps_option(ESP_NETIF_CAPTIVEPORTAL_URI, ...)` must be called BEFORE `esp_wifi_start()`. Post-start races the DHCP auto-start and returns `ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED` (would-be silent-ish except we log-warn).
- ✅ Wi-Fi event listener: `WIFI_EVENT_AP_START` / `..._STACONNECTED` / `..._STADISCONNECTED` registered per bring-up and unregistered on teardown. Log shows ~10 ms between `esp_wifi_start()` returning and real beacon broadcast; confirms phone-side scan latency (not firmware) is what causes "AP visible only after a while" UX.
- ✅ Hardware verification (Apr 2026): captive modal pops and renders the placeholder page fully styled on iPhone; station join/leave events log cleanly; exit chord tears DNS + AP + event handler down cleanly.

### 7b follow-up / open TODO
- Lock volume knob + play/pause during web mode. Controls transitions to `LOCKED` on `MSG_WEB_MODE_ENTERED` (hardware-observed: `controls: state NORMAL -> LOCKED`, and UP/CLICK events during LOCKED are not re-published). Looks correct in logs, but hasn't been exhaustively exercised. Revisit if any action starts bleeding through during 7c/7d testing.
- "AP not visible for a while" on phone side — confirmed in 7b as phone scan cadence, not firmware. Optional future refinement: only rotate SSID if last session ended >N s ago, so quick re-entries reconnect instantly (at the cost of captive modal not re-popping for those). Not implementing now — user's stated preference in 7a was rotate-every-session.

### 7c — JSON API 🟡

Split into three sub-phases by write risk: 7c-a (read-only + exit), 7c-b (playlist / card mutation), 7c-c (track upload + delete).

#### 7c-a — Read-only + exit ✅
- ✅ `GET /api/tracks` — array of `{path, duration_ms, sample_rate, channels}` from the indexer.
- ✅ `GET /api/playlists` — array of `{id, name, track_count, cards[]}`.
- ✅ `GET /api/playlists/:id` — `{id, name, tracks[], cards[], config{resume_mode, auto_advance}}`. `resume_mode` as string for readability.
- ✅ `GET /api/current-card` — `{uid, playlist_id}`, either field nullable.
- ✅ `POST /api/exit` — 204, publishes `MSG_WEB_MODE_EXIT_REQUEST` (new message; distinct from the chord-toggle so the semantics are unambiguous).
- ✅ Supporting infra:
  - `content_get_playlist_id_at(index, *id)` + `content_get_card_at(index, *uid, *len, *pid)` iteration accessors.
  - `playback_get_current_card_uid(...)` getter + spinlock around `s_card_uid`/`s_card_len` so cross-task reads are race-safe.
  - `src/webui/api.{h,c}` holds all JSON handlers; `webui.c` is still the lifecycle/static-file owner.
  - cJSON for response building; heap usage flagged for revisit once real libraries (hundreds of tracks) land — stream via `httpd_resp_send_chunk` if we blow the heap.
- ✅ Hardware verification (Apr 2026): all five endpoints serve correct JSON on phone browser; `/api/current-card` reflects insert/remove in real-time; `POST /api/exit` tears AP down cleanly.

#### 7c-b — Playlist + card mutation ✅
- ✅ `POST /api/playlists` — create. Returns 201 + the full new playlist object (caller doesn't need a follow-up GET). Accepts optional `config` on create.
- ✅ `PATCH /api/playlists/:id` — partial update. Body may contain `name`, `config`, or both. `resume_mode` accepts either string form (`"position"` etc.) or numeric (round-trip-friendly with our GET output).
- ✅ `DELETE /api/playlists/:id` — cascades: removes every card binding to this playlist, drops any saved playback state. Queues saves on all affected collections.
- ✅ `PATCH /api/playlists/:id/tracks` — atomic full replace of the track list. Same wildcard URI as the parent PATCH; handler dispatches on trailing `/tracks`.
- ✅ `POST /api/cards/:uid/playlist` — bind/rebind. Refactored `content_bind_card` to "remove all matching UID entries, then append" so the one-card-one-playlist invariant is enforced structurally (not just assumed). Verifies target playlist exists before binding, else 404.
- ✅ `DELETE /api/cards/:uid` — unbind. Idempotent (missing UID returns 204).
- ✅ Supporting infra: request-body JSON reader with 4 KB cap, path-segment extractor for UID paths, colon-hex UID parser. `httpd_config_t.max_uri_handlers` bumped to 16 to fit all the new routes plus 7c-c headroom.
- ✅ Hardware verification (Apr 2026): all six endpoints round-trip correctly; JSON on SD updates within ~100 ms of mutation; cascade delete removes card + state entries as expected.

#### 7c-d — ID-keyed track model (refactor) ✅

Landed after 7c-c. Scope expansion the user called out: with metadata editable in the UI, filesystem paths as identifiers are a leaky abstraction — a title change shouldn't force a URL change or break playlist references.

- ✅ Every track gets a server-assigned integer `id` (monotonic u16, 0 reserved for CONTENT_INVALID_ID). `tracks.json` persists the id per entry; first boot after upgrade assigns ids to any legacy entry and writes them on next save.
- ✅ Playlists store `uint16_t track_ids[]` instead of heap-string `track_paths[]`. `playlists.json` schema changes `track_paths: ["music/foo.mp3"]` → `tracks: [1, 2, 3]`. Legacy shape still parsed on load: each path string is resolved to an id via the (loaded-first) track index; unresolvable paths are dropped with a log line.
- ✅ External API never mentions paths. URLs are `/api/tracks/:id`. JSON payloads return `id` + metadata; `tracks` arrays in playlists are integers. Filesystem layout becomes a pure implementation detail.
- ✅ Upload flow switches from `PUT /api/tracks/<path>` to `POST /api/tracks` with the filename in an `X-Filename` header. Server sanitizes the filename and resolves collisions with a `-N` suffix (`song.mp3`, `song-1.mp3`, … up to 999). Two-phase commit via `content_begin_new_track` → stream bytes → `content_commit_new_track` / `content_abort_new_track` so a crashed upload never leaves a half-written entry in tracks.json.
- ✅ Playback resolves playlist entries via id: `content_get_playlist_track_id(pid, i) → track_id → content_get_track_by_id → path → fopen`. One extra lookup per track change, invisible in practice. Dangling ids (referenced track was deleted) are skipped with a log line, same behaviour as missing files always had.
- ✅ New content APIs:
  - `content_get_track_at(index, &info)` — iteration, skips pending uploads
  - `content_get_track_by_id(id, &info)` — lookup
  - `content_begin_new_track(filename, &path_out, &id_out)` / `commit_new_track` / `abort_new_track` — two-phase upload
  - `content_delete_track(id)` — unlink + index removal, no cascade
  - `content_set_track_metadata(id, ...)` — key changed from path to id
  - `content_get_playlist_track_id(pid, index, &id_out)` — playback uses this
  - `content_replace_playlist_tracks(pid, uint16_t *ids, count)` — signature changed
- ✅ Hardware verification (Apr 2026): POST upload returns 201 + new id; PATCH by id 204s and round-trips through GET; DELETE by id 204s; playlist detail returns `tracks: [1, 2]`; PATCH `{"track_ids":[2,1]}` reorders; SelfTest playback still works after reboot with the new schema.

#### 7c-c — Track upload, delete, and metadata ✅
- ✅ `PUT /api/tracks/<path>` — raw-body streaming upload (no multipart parsing needed; fresh-docs check confirmed `httpd_req_recv` is the primitive, no chunked-transfer support in `esp_http_server`, which is fine for our fetch-with-body clients). 4 KB chunks → `fwrite` → atomic rename via `.tmp` sibling, same pattern as the JSON state writes. 50 MB upload cap.
- ✅ `DELETE /api/tracks/<path>` — `unlink` + reindex. Doesn't cascade into playlists (intentional — accidental delete shouldn't mass-destroy playlist references; UI cross-references `GET /api/tracks` to flag dangling entries).
- ✅ Track metadata (title / artist / album / track_number / year) — scope expansion so users can browse by album instead of sifting hundreds of untagged filenames.
  - Internal `track_entry_t` uses heap-allocated strings (NULL = unknown) so untagged tracks cost zero bytes of metadata; public `track_info_t` snapshot uses fixed buffers (96/64/64) at the API boundary so callers don't manage lifetimes.
  - `content_set_track_metadata(path, title, artist, album, tn, keep_tn, year, keep_year)` mutator: NULL strings leave fields alone, `""` clears, values replace; numeric fields use a `keep_*` flag for the same semantic.
  - `tracks.json` round-trips all fields; unknown values are omitted rather than written as `""` / `0`, keeping the file compact for large libraries.
- ✅ `GET /api/tracks` returns full metadata; unknown fields render as JSON `null` so clients can distinguish "not set" from "empty".
- ✅ `PATCH /api/tracks/<path>` body accepts any subset of `{title, artist, album, track_number, year}`; string field sent as `""` clears, field omitted leaves alone.
- ✅ **Path normalization at the API boundary** — this was the bite during 7c-c bring-up. The track indexer stores absolute paths (`/sdcard/music/foo.mp3`) because playback / `fopen` need them in that form. The public API uses relative paths (`music/foo.mp3`) so URLs don't leak the VFS layout. Translation is centralized in `strip_sd_prefix` / `build_internal_path` helpers in api.c — every handler that touches a track path calls through them. Pre-existing dev-seed paths (SelfTest playlist, auto-bind) were already internal-form so no data migration needed.
- ✅ Hardware verification (Apr 2026): upload 6 MB MP3 → 201 Created, file lands at `/sdcard/music/` and appears in `GET /api/tracks`; PATCH metadata 204, round-trips through GET with correct values; PATCH with `""` clears a field (renders `null` on read); DELETE returns 204 and file disappears from the index.

### 7d — UI pages ✅ (subsumed by Phase 9)

Originally a plain server-rendered page on top of the Phase 7c API. Scope grew beyond what string-concat HTML could carry cleanly — see Phase 9 for the full SPA rework that delivered every bullet below and more.

- ✅ Track list with upload button.
- ✅ Playlist editor (reorder, add/remove tracks).
- ✅ Card association view (highlights current UID).
- ✅ Per-playlist config toggles.
- ✅ "Done — back to playback" button.

**Exit criterion:** empty SD → fully-configured working mito using only the web UI. Met via Phase 9.

**Risks:** upload throughput if SD writes stall the HTTP server. Did not materialize in practice — synchronous FatFs writes keep up with a single phone uploading over a 2.4 GHz AP.

---

## Phase 8 — USB Mass Storage (deferred) ⬜

- ⬜ Integrate ESP-IDF TinyUSB MSC class.
- ⬜ Expose SD filesystem over USB on cable connect.
- ⬜ On disconnect, `storage/` re-runs the file indexer and refreshes `tracks.json`; clean up orphan entries.

**Why deferred:** the web UI is already required for playlist/card ops. MSC is pure bulk-copy convenience.

---

## Phase 9 — Management SPA ✅

Replaces the 7d placeholder with a real single-page app. React + Vite compiled to one self-contained `manage.html` (vite-plugin-singlefile) that the firmware embeds and serves at `http://192.168.4.1/manage`. Source lives under `Device/webui-src/`; build output is committed as `Device/webui-src/dist/manage.html` and pulled into the firmware image at CMake-configure time.

### 9a — Shell + views ✅
- ✅ App shell: `AppSidebar` (nav + 3-state card-slot indicator: empty / bound / unbound) + hash-based routing + mobile drawer.
- ✅ `LibraryView` — Playlists + Tracks tabs. Empty-state handoff to the Onboarding view.
- ✅ `PlaylistDetail` — reorder tracks, add/remove, edit name, configure `resume_mode` / `auto_advance`, bind/unbind a card.
- ✅ `CardsView` — pairing ribbon reacts to the currently-inserted card (empty / bound / unbound); paired cards table; "playlists waiting for a card" grid.
- ✅ `UploadView` — four-phase flow (pick → review → upload → complete): client-side ID3 extraction via `jsmediatags`, per-file progress via XHR, per-group + per-track metadata cleanup, then create-new-playlist / add-to-existing / leave-in-library options.
- ✅ `SettingsView` — LED brightness slider + idle-timeout selector + Exit management mode.
- ✅ `Onboarding` — three-step first-run walkthrough (ported from the design handoff). Shown when no playlists + no tracks + not previously dismissed. Dismissal persists in `localStorage`.
- ✅ `Farewell` — terminal screen shown after POST /api/exit fires. Card polling stops so the tab doesn't hammer a dead AP.

### 9b — Dev loop ✅
- ✅ In-memory mock (`src/mock-api.js`) dispatched via `import.meta.env.DEV` so the UI runs standalone on a laptop without joining the Mito AP. Mock is tree-shaken out of the production bundle.
- ✅ `DevToolbar` visible only in dev mode; simulates card insert/remove and lets the dev flip between bound and unbound UIDs.
- ✅ `VITE_UPLOAD_URL` env var routes the real XHR upload path at a configurable target (e.g. `https://httpbin.org/post`) so the production upload code can be exercised locally without a device. All other endpoints stay mocked.

### 9c — Ergonomics + bugs fixed during hardware bring-up ✅
- ✅ Inline ID3 metadata editor: pencil button on every track row in the Tracks tab opens a modal that PATCHes `/api/tracks/:id`.
- ✅ Track delete: trash button on every track row. Server doesn't cascade into playlist entries (intentional — accidental delete shouldn't mass-destroy references); dangling ids are skipped on playback with a log line.
- ✅ `POST /api/exit` handoff: SPA transitions to the Farewell screen on success *or* error (socket-died-mid-response is indistinguishable from 204 and both mean the AP is tearing down).
- ✅ `on_web_mode_exited` primes playback for the currently-inserted card: FSM parks in `PB_TRACK_BOUNDARY` with the saved resume position, play button starts audio in place. Avoids the "reseat the card you never removed" UX trap after re-binding.
- ✅ Card polling: `setInterval` → `setTimeout` recursion so a slow device response doesn't stack overlapping requests against the 13-socket HTTPD budget.
- ✅ URL-decode percent-encoded UIDs server-side (`url_decode_inplace`) — client `encodeURIComponent(":")` was choking the server's colon-hex parser.
- ✅ Dedup playlist track lists on PATCH (server + client) to survive legacy migrations that could append duplicates.
- ✅ `httpd_config_t.max_uri_handlers` 16 → 24, plus explicit error checks on URI_ROOT / URI_ANY registration so silent-overflow failures (which caused 404s on `/manage` when we added the Settings endpoints) can't recur.
- ✅ Retired the two Phase-4 dev seeds: no more `SelfTest` playlist auto-creation in `content_self_test` (function removed entirely) and no more "auto-bind unknown card to SelfTest" in `playback/`. Owners pair via the SPA now.

### 9d — Build integration ✅
- ✅ `target_add_binary_data(... manage.html ...)` in `src/CMakeLists.txt` embeds the compiled SPA; a stub is used as fallback on fresh checkouts that haven't run `npm run build`.
- ✅ `CMAKE_CONFIGURE_DEPENDS` covers the embedded HTML/CSS/JS paths so CMake reconfigures when they change — mostly. Known PlatformIO gotcha: occasionally `.pio/build/<env>` still holds the previous `manage.html`; documented in `Device/webui-src/README.md` with the `rm -rf .pio/build/<env>` escape hatch.
- ✅ Firmware build doesn't auto-run the JS build — two toolchains stay decoupled; if the SPA source is edited the dev has to `npm run build` themselves.

**Scope deliberately cut** (inferred from design mocks but no real user need):
- Device rename — mito doesn't have a user-facing name.
- Per-playlist notes — no persistence path to justify the UX.
- Per-playlist LED color override — the LED palette is a visual-identity thing, not per-playlist config.

**Scope deferred to Phase 10** (ported from design that we couldn't support today): play-count / last-played fields render blank until Phase 10c.

**Exit criterion:** empty SD → fully-configured working mito using only the web UI, plus iteration on SPA code without flashing. Met (verified Apr 2026 on real hardware across all five views, onboarding, farewell, upload, metadata edit, track delete, card pair/unbind, web-exit playback prime).

**Risks that did not materialize:** upload throughput was fine for phone-sized transfers over 2.4 GHz; heap pressure from cJSON serialization stayed comfortable through a few dozen tracks. Revisit if someone fills the SD card.

---

## Phase 10 — Smaller follow-ups deferred from Phase 9 ⬜

Two real things, one nice-to-have. A previous draft of this section sprawled into six items inferred from design mocks (device rename, per-playlist notes, per-playlist color override) — none of them mapped to actual user needs; cut.

### 10a — Max-volume cap ✅

- ✅ Per-device max-volume cap in NVS (`mito` namespace, key `vol_max`), persisted synchronously since writes are rare. New `MSG_PLAYBACK_SET_MAX_VOLUME` published from the web UI's Settings slider.
- ✅ `playback.c` adjust-volume logic clamps to `min(current, max)`. Encoder step sizes also scaled to the cap (small_step = max / 100, big_step = max / 20, boundary = max / 20, all floored at 1) so a capped device still takes ~20 detents from silent to full and the LED ring fills the same way.
- ✅ LED ring shows volume as percent-of-max instead of percent-of-100, so a cap of 40 % still produces a fully-lit ring at the cap. The audio actor still receives absolute 0..100; only the LED messages are rescaled.
- ✅ If the new cap is below the current volume, snap current down immediately + republish to audio + flash the ring at the new level. Persisted alongside, so a reboot mid-cap-change doesn't snap back.

**Why:** parent-of-toddler use case. Common ask; didn't build in Phase 6 because it wasn't MVP-blocking.

### 10b — AAC / M4A decoding ⬜

- ⬜ Integrate ESP-ADF's AAC decoder alongside our existing Helix MP3 decoder in `src/audio/`.
- ⬜ Accept `.m4a` / `.aac` on upload: extend `valid_track_path` + `has_mp3_extension` + the web UI's `ACCEPTED_MIME` + the pick-phase copy.
- ⬜ Fresh-docs check on ESP-ADF AAC decoder — different API surface from Helix MP3; need to verify the I2S writeout path stays the same.

**Why:** iOS-only workflow is broken today for iTunes purchasers. Purchased iTunes Store tracks since 2009 are DRM-free AAC (`.m4a`, iTunes Plus), but our device rejects them and iOS has no reliable free path for Music-app → MP3 → Files where our uploader can see them (reviewed Apr 2026; free converters on the App Store are ad-supported with mixed reviews + server-side-upload privacy questions). Cleanest fix is to decode AAC on the device so the conversion step disappears.

**Scope estimate:** medium. Helix MP3 ≈ 40 KB flash; AAC is similar order of magnitude. Audio actor's pipeline structure (probe for frame sync → decode → feed I2S) stays; only the decoder library + file-type dispatch change.

### 10c — Plays / last-played telemetry (nice-to-have) ⬜

- ⬜ Track a per-playlist play counter + per-card last-read timestamp.
- ⬜ Surface in the web UI (Library tile + Cards table).

**Why:** design mocked these fields; they render as blank in the UI today. Not blocking.

---

## Dependency graph

```
Phase 0 ──► Phase 1 ──► Phase 2 ──► Phase 3 ──► Phase 4 (MVP)
                              │          │           │
                              │          │           ├──► Phase 5
                              │          │           │
                              │          │           ├──► Phase 6 (needs assembled board)
                              │          │           │
                              │          └─►─────────┼──► Phase 7
                              │                      │
                              └──────────────────────┴──► Phase 8
```

## Assembly checkpoints

- **Phases 0–5, 7**: possible on DevKitC + breadboard. Incremental as each peripheral is wired.
- **Phase 6**: requires the assembled board with DFR1026 KEY line wired to an ESP32 GPIO.
- **Phases 4 and 5 are much more satisfying** with the final hardware but not blocking.

## Open questions logged

These don't block any phase but should be resolved by the end of the corresponding phase:

- **Phase 0**: Server/App/Web fate — delete or archive branch?
- **Phase 1**: SPI bus pin assignments; confirm RC522 + SD don't collide with the audio GPIOs (5/6/7) or the WS2812 RMT pin.
- **Phase 3**: bass-crackle open item from the bring-up — validate with caps installed.
- **Phase 5**: v1 color palette (pick 6–8 visually distinct on low-brightness WS2812).
- **Phase 7**: upload throughput plan — sync or async write queue.

## Log of significant plan changes

- *(Apr 2026)* — Initial plan written. Architecture chosen as actor-on-FreeRTOS with event bus. SQLite swapped out for JSON + RAM-authoritative state before any code was written.
- *(Apr 2026)* — Phase 0 complete. Git initialized with baseline snapshot; `Server/App/Web` deleted; event bus + leds actor live; pattern verified on hardware. Speaker bring-up open item (bass crackle) also closed in this window: 470 µF + 100 nF at amp VIN/GND is the confirmed fix.
- *(Apr 2026)* — Phase 1a: storage actor live on SPI2, JSON round-trip self-test verified on real SD card. Added "fresh-docs check" working rule to `Device/AGENTS.md` after hitting FatFs LFN + `f_rename` surprises. `sdkconfig.defaults` introduced with `LFN_HEAP=y` so the setting survives regenerations.
- *(Apr 2026)* — Phase 1b: controls actor live; buttons, encoder, chord, long-press, NORMAL/LOCKED substates all exercised on hardware. Half-step-per-detent quirk in `iot_knob` handled in-actor via accumulator. Queue-set pattern documented as an acceptable deviation from single-queue actor template when upstream components have their own thread contexts.
- *(Apr 2026)* — Phase 1c: rfid actor live on SPI3 using `abobija/rc522`. Two MIFARE cards verified standalone. `esp_event_loop_create_default()` now part of platform init so future event-based libraries (Wi-Fi, HTTP server) can share it. Phase 1 fully complete pending one concurrent-integration test once user has a breadboard with shared 3V3 rails.
- *(Apr 2026)* — Phase 2a: content model landed and verified on hardware. Storage split into actor plumbing + content data model sharing one mutex. Four JSON collections load at boot, save via `MSG_STATE_SAVE_REQUEST`. Boot self-test verifies round-trip across reboots via a sentinel `SelfTest` playlist. Caught and fixed a boot-order bug: subscription has to happen before mutators publish, otherwise their save requests fire into the void. Also added a 3 s `vTaskDelay` at the top of `app_main` for dev ergonomics (USB-CDC reconnect window); remove before shipping.
- *(Apr 2026)* — Phase 2b: file indexer. Recursive `.mp3` scan of `/sdcard/music/`, depth-capped, case-insensitive extension match. Reconciles with in-RAM `tracks.json`, preserves any cached metadata on surviving entries, saves only if something changed. Synchronous on boot; exit path usable for the web UI / USB-MSC re-index triggers later.
- *(Apr 2026)* — Phase 3: audio pipeline live. Single-task fread → Helix MP3 → I2S writes cleanly at typical MP3 bitrates; pause/resume/stop/volume all clean. DMA-loop-on-pause gotcha resolved by disabling I2S channel on non-PLAYING states (MAX98357A auto-silences after ~17 ms without LRC). One unresolved low-level crackle logged to the speaker-bringup memory for a later audio-quality pass; doesn't block MVP.
- *(Apr 2026)* — Phase 4: playback orchestrator live, **MVP reached**. Card → playlist → audio, with full state machine (IDLE/PLAYING/PAUSED/TRACK_BOUNDARY/END_OF_PLAYLIST), resume_mode + auto_advance honored, prev/next semantics per AGENTS.md, volume with 1 %/5 % direction-aware stepping, NVS-persisted with 5 s debounce. Phase 3 dev hooks retired from `audio/` and `storage/`. Two new dev seeds (SelfTest auto-track-population, unknown-card auto-bind) temporarily in place until web UI. Along the way: fixed a type-pun bug in `content.c` (uint16_t capacity vs size_t* cast clobbered `playlist_config_t`; replaced with a bridge variable), bumped `CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH` to 4096 (NVS writes from the timer callback overflowed the default 2048), and cleaned up I2S enable/disable transitions with `i2s_channel_preload_data` on enable + full DMA-flush-then-wait on disable. Open crackle hypothesis updated from truncation to power-rail coupling.
- *(Apr 2026)* — Phase 4 polish: tri-state `resume_mode` (PLAYLIST_START / TRACK_START / POSITION), CBR-approximation MP3 seek with ID3v2 skip, end-of-playlist cursor wrap. Confirmed the Phase 3 crackle was shared-power-rail coupling (phone-charger A/B); DFR1026 in final build will solve it.
- *(Apr 2026)* — Phase 5: LED feedback actor. Two WS2812 strands (debug + user-facing ring on GPIO 38), state-machine with explicit priority ladder (error > web > volume > track > boot), fade engine with FADE_IN/HOLD/FADE_OUT phases, warm-yellow volume bar with 24-position mapping through a diffuser, 4-color track palette (green/blue/purple/bright-yellow), solid-red error codes with debug-LED mirror, 1 Hz heartbeat on the on-board LED. Startup errors from main.c now surface on the ring.
- *(Apr 2026)* — Phase 5 verified on hardware. LEDs actor live with ring (GPIO 38) and debug (GPIO 48) on separate RMT channels, priority-laddered animations, NVS-backed global brightness cap (default 10 %), 0–5 % fine-grain volume ramp on LED 0, 4-colour track palette. On-board LED now silent except for a 1 s dim-green burst after all actors start. New wiring rule logged: ring must be on the ESP32's 5 V rail, not the amp's — otherwise WS2812 data-line noise makes the speaker crackle.
- *(Apr 2026)* — Phase 6 closed (blind-verified, awaiting DFR hardware). Power actor drives PIN_POWER_KEY after a 1.5 s settle; controls + playback both gain shutdown states that drop all input during the 11 s KEY window so a card swap or stray button press can't kick off fresh playback mid-power-off. LED ring priming fills 3→5 s, fades to black once on commit, debug LED solid until cut. The DFR1026 doesn't expose battery voltage to the MCU; PIN_BATTERY_ADC (GPIO 1) reserved for a future voltage-divider-based reading. 10 s hard shutdown stays entirely in DFR hardware — no firmware counterpart.
- *(Apr 2026)* — Phase 6-redux verified end-to-end on real hardware; all six deep-sleep paths confirmed. Phase 6 fully closed.
- *(Apr 2026)* — Phase 10a: max-volume cap. NVS-persisted in the same `mito` namespace as the current volume, web-UI slider in Settings, encoder step sizes scaled to the cap so the knob feel + LED ring fill stay consistent regardless of the cap value. Setting a cap below the current level snaps current down immediately and refires the LED bar.
- *(Apr 2026)* — Captive-portal landing reworked. The full SPA can't run reliably inside iOS CNA / Android CaptivePortalLogin (file inputs, native `<select>`, `alert` / `confirm` / `prompt` all break). New tiny `captive.html` is served at Host: 192.168.4.1; the SPA serves at Host: mito.setup (DNS hijack already wildcards every name, so the friendly hostname Just Works). Landing page UA-detects iOS/Android/desktop to give platform-specific dismiss instructions; offers a copyable URL with `navigator.clipboard.writeText` + auto-select fallback for sandboxed clipboard restrictions; "Using private DNS?" disclosure reveals the IP fallback for the ~10–20 % of Android users who break the hostname path. Researched escape options before building: `target="_blank"` and `x-safari-https://` are both unreliable in CNA; QR codes work but don't help PCs. `192.168.4.1/manage` is kept as the IP-fallback URL for Android Private DNS users.
- *(Apr 2026)* — Phase 9 closed and Phase 7d rolled into it. Full React+Vite SPA (`Device/webui-src/`) compiled to one embedded `manage.html`, with five views + onboarding + farewell screen, in-memory mock for offline dev, and a `VITE_UPLOAD_URL` escape hatch to exercise the production upload path against httpbin. Retired the two Phase-4 dev seeds (SelfTest playlist auto-creation, auto-bind of unknown cards) now that the owner can pair through the UI. `on_web_mode_exited` primes playback for the currently-inserted card so the play button starts audio in place — no more reseat-the-card-you-never-removed UX trap. Card polling switched from `setInterval` to `setTimeout` recursion to keep one request in flight at a time. Bumped HTTPD `max_uri_handlers` 16→24 with explicit registration error checks after Settings endpoints silently overflowed the previous cap. Cut three design-inferred features with no real user need (device rename, per-playlist notes, per-playlist LED color); Phase 10 down to three items.
