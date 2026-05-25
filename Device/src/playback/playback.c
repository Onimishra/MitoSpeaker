// playback.c — session orchestrator.
//
// Subscribes to: MSG_RFID_CARD_INSERTED / _REMOVED, MSG_BTN_NEXT/PREV_PRESSED,
// MSG_ENC_SHORT_PRESS, MSG_ENC_ROTATED, MSG_AUDIO_TRACK_ENDED,
// MSG_AUDIO_POSITION_TICK.
//
// Publishes: MSG_AUDIO_PLAY / PAUSE / RESUME / STOP / SET_VOLUME plus
// MSG_STATE_SAVE_REQUEST on the persistence triggers listed in AGENTS.md.
//
// State machine:
//   IDLE              → no card present, nothing playing
//   PLAYING           → audio actor actively decoding to I2S
//   PAUSED            → mid-track pause; audio decoder state preserved
//   TRACK_BOUNDARY    → finished a track with auto_advance=off; track
//                        index already advanced to the *pending* track
//   END_OF_PLAYLIST   → last track of the playlist finished
//
// Volume is owned by this actor (not audio). Persisted to NVS on a 5 s
// debounce so the kid-nightmare scenario (silent bedtime → reboot →
// full-blast default) doesn't happen.

#include "playback.h"

#include "bus.h"
#include "content.h"
#include "logger.h"
#include "messages.h"

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <errno.h>

#include <stdio.h>
#include <string.h>

// --------------------------- configuration ---------------------------

#define PLAYBACK_QUEUE_DEPTH       16
#define PLAYBACK_TASK_STACK      4096
#define PLAYBACK_TASK_PRIO          5
#define PLAYBACK_TASK_CORE          1

#define PREV_THRESHOLD_MS        5000   // AGENTS.md: <5s → prev track, ≥5s → restart
#define DEFAULT_VOLUME_PERCENT     50

// SD read-error policy. A single transient error stops audio and shows
// the SD-FS error code on the ring. After this many consecutive I/O
// failures with no successful read in between, we call esp_restart() —
// a cold boot remounts the SD which clears the FatFs side of any stuck
// state. Three is empirical: enough to ride out a single bad-cluster
// retry, few enough that the user doesn't keep poking a dead device.
//
// ENOENT (file missing) does NOT increment the counter — a stale track
// reference shouldn't drive the device into a reboot loop. Real I/O
// errors (EIO, ETIMEDOUT, anything not ENOENT) do.
#define SD_ERROR_REBOOT_THRESHOLD    3

// LED error code matching AGENTS.md "SD card filesystem error (read/
// write failure during operation)".
#define LED_ERR_SD_FS                2

#define VOL_NVS_NAMESPACE         "mito"
#define VOL_NVS_KEY               "volume"
#define VOL_MAX_NVS_KEY           "vol_max"
#define DEFAULT_VOLUME_MAX_PERCENT   100
#define VOL_DEBOUNCE_MS          5000

static const char *TAG = "playback";

// --------------------------- state ---------------------------

typedef enum {
    PB_IDLE,
    PB_PLAYING,
    PB_PAUSED,
    PB_TRACK_BOUNDARY,
    PB_END_OF_PLAYLIST,
    PB_SHUTTING_DOWN,   // shutdown sequence in progress; drop all input until power cuts
} pb_state_t;

static QueueHandle_t  s_queue;
static TimerHandle_t  s_vol_debounce;
static pb_state_t     s_state = PB_IDLE;

// Current session.
static uint16_t           s_playlist_id   = CONTENT_INVALID_ID;
static uint16_t           s_track_index   = 0;
static uint16_t           s_track_count   = 0;
static uint32_t           s_position_ms   = 0;
static playlist_config_t  s_config        = {0};

// Currently-inserted card (informational; informs dev-bind).
static uint8_t s_card_uid[CONTENT_MAX_UID_LEN];
static uint8_t s_card_len = 0;
// Guards paired reads of s_card_uid + s_card_len from other tasks
// (e.g. webui's HTTP handlers calling playback_get_current_card_uid).
// The playback task is the only writer; readers take the spinlock
// just long enough to copy the 11-byte pair.
static portMUX_TYPE s_card_mux = portMUX_INITIALIZER_UNLOCKED;

// Volume (0..100). NVS-persisted with a debounce.
static int  s_volume_percent    = DEFAULT_VOLUME_PERCENT;
static bool s_volume_nvs_dirty  = false;
// Per-device volume cap. Encoder rotations can't push s_volume_percent
// above this value. Written rarely (from the web UI) so persistence is
// synchronous; no debounce. Default 100 = no effective cap.
static int  s_volume_max_percent = DEFAULT_VOLUME_MAX_PERCENT;

// Web-management mode takes precedence over playback input. When active,
// card insertion / removal and any button / encoder events are ignored by
// the orchestrator so the owner can calmly configure the device without
// accidentally kicking off fresh playback.
static bool s_web_mode_active = false;

// Count of consecutive SD read failures with no successful read in
// between. Reset on any signal that the SD is fine right now (a
// position tick, a clean track end, a successful gapless advance).
// Reaches SD_ERROR_REBOOT_THRESHOLD → esp_restart.
static uint8_t s_sd_error_streak = 0;

static const char *state_name(pb_state_t s) {
    switch (s) {
        case PB_IDLE:            return "IDLE";
        case PB_PLAYING:         return "PLAYING";
        case PB_PAUSED:          return "PAUSED";
        case PB_TRACK_BOUNDARY:  return "TRACK_BOUNDARY";
        case PB_END_OF_PLAYLIST: return "END_OF_PLAYLIST";
        case PB_SHUTTING_DOWN:   return "SHUTTING_DOWN";
        default:                 return "?";
    }
}

static void set_state(pb_state_t next) {
    if (next == s_state) return;
    ESP_LOGI(TAG, "state %s -> %s", state_name(s_state), state_name(next));
    s_state = next;
}

// --------------------------- formatting helpers ---------------------------

static void format_uid_colon(const uint8_t *uid, uint8_t len, char *out, size_t sz) {
    size_t off = 0;
    for (uint8_t i = 0; i < len && off + 3 < sz; i++) {
        off += snprintf(out + off, sz - off, "%02X%s", uid[i],
                        (i + 1 < len) ? ":" : "");
    }
}

// --------------------------- volume ---------------------------

static void publish_volume(void) {
    msg_t m = { .kind = MSG_AUDIO_SET_VOLUME };
    m.payload.volume.level = (uint8_t)s_volume_percent;
    bus_publish(&m);
}

// The LED ring displays volume as a fraction of the user-set max cap
// rather than the absolute 0..100 scale. That way setting max to 40
// still produces a full ring at max — otherwise the kids ask why 40 %
// "won't go higher when there's still this many LEDs left". Audio
// still receives absolute 0..100; only the LED message is rescaled.
static uint8_t volume_as_pct_of_max(void) {
    if (s_volume_max_percent <= 0) return 0;
    int scaled = (s_volume_percent * 100) / s_volume_max_percent;
    if (scaled < 0)   scaled = 0;
    if (scaled > 100) scaled = 100;
    return (uint8_t)scaled;
}

// Tell leds/ to flash the volume bar for 3 s. Separate from publish_volume()
// so e.g. the first boot-time volume push doesn't fire this (boot uses the
// dedicated MSG_LED_BOOT_PREVIEW with a fade-in).
static void publish_led_volume(void) {
    msg_t m = { .kind = MSG_LED_VOLUME_SHOW };
    m.payload.volume.level = volume_as_pct_of_max();
    bus_publish(&m);
}

static void publish_led_track(uint16_t track_index) {
    msg_t m = { .kind = MSG_LED_TRACK_SHOW };
    m.payload.track.track_index = track_index;
    bus_publish(&m);
}

// Apply N encoder detents, one at a time, so the small/large step boundary
// behaves correctly on a single rotation that crosses it.
//
// Step sizes are scaled to the user-visible 0..max range so a capped
// device still takes ~20 detents from silent to full. At max=100 the
// math collapses to the original small=1 / big=5 / boundary=5. At
// lower caps all three shrink proportionally, floored at 1 so a
// very low cap still moves one step per detent.
static void adjust_volume(int detents) {
    int direction = (detents > 0) ? 1 : -1;
    int count     = (detents > 0) ? detents : -detents;

    int big_step       = s_volume_max_percent / 20;  if (big_step       < 1) big_step       = 1;
    int small_step     = s_volume_max_percent / 100; if (small_step     < 1) small_step     = 1;
    int small_boundary = s_volume_max_percent / 20;  if (small_boundary < 1) small_boundary = 1;

    for (int i = 0; i < count; i++) {
        int step;
        if (direction > 0) {
            // going up: use small steps while strictly below the boundary
            step = (s_volume_percent < small_boundary) ? small_step : big_step;
        } else {
            // going down: use small steps when at or below the boundary
            // (so boundary → boundary-1 is a small step, not a big jump)
            step = (s_volume_percent <= small_boundary) ? small_step : big_step;
        }
        s_volume_percent += direction * step;
        if (s_volume_percent < 0)                        s_volume_percent = 0;
        if (s_volume_percent > s_volume_max_percent)     s_volume_percent = s_volume_max_percent;
    }

    ESP_LOGI(TAG, "volume %d%%", s_volume_percent);
    publish_volume();
    publish_led_volume();  // flash the bar on the ring

    // Schedule a debounced NVS write (reset the timer on every change).
    s_volume_nvs_dirty = true;
    xTimerReset(s_vol_debounce, 0);
}

static void volume_debounce_cb(TimerHandle_t t) {
    (void)t;
    if (!s_volume_nvs_dirty) return;
    nvs_handle_t h;
    esp_err_t err = nvs_open(VOL_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) { ESP_LOGW(TAG, "nvs_open: %s", esp_err_to_name(err)); return; }
    err = nvs_set_u8(h, VOL_NVS_KEY, (uint8_t)s_volume_percent);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved volume=%d%% to NVS", s_volume_percent);
        s_volume_nvs_dirty = false;
    } else {
        ESP_LOGW(TAG, "nvs_set volume: %s", esp_err_to_name(err));
    }
}

// Public early-boot helper: read persisted volume + per-device cap from
// NVS, scale to pct-of-cap, return. Used by main.c to fire the boot LED
// preview before the playback actor is up. Mirrors the math of
// volume_as_pct_of_max() but operates on locally-fetched NVS values
// rather than this actor's static state.
uint8_t playback_peek_persisted_volume_pct(void) {
    nvs_handle_t h;
    if (nvs_open(VOL_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return DEFAULT_VOLUME_PERCENT;
    }
    uint8_t v    = DEFAULT_VOLUME_PERCENT;
    uint8_t vmax = DEFAULT_VOLUME_MAX_PERCENT;
    (void)nvs_get_u8(h, VOL_NVS_KEY,     &v);
    (void)nvs_get_u8(h, VOL_MAX_NVS_KEY, &vmax);
    nvs_close(h);
    if (v    > 100) v    = 100;
    if (vmax > 100) vmax = 100;
    if (vmax == 0)  return 0;
    if (v > vmax)   v = vmax;
    return (uint8_t)((v * 100) / vmax);
}

static void load_volume_from_nvs(void) {
    nvs_handle_t h;
    if (nvs_open(VOL_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = DEFAULT_VOLUME_PERCENT;
    if (nvs_get_u8(h, VOL_NVS_KEY, &v) == ESP_OK) {
        if (v > 100) v = 100;
        s_volume_percent = v;
        ESP_LOGI(TAG, "loaded volume=%d%% from NVS", (int)v);
    }
    uint8_t vmax = DEFAULT_VOLUME_MAX_PERCENT;
    if (nvs_get_u8(h, VOL_MAX_NVS_KEY, &vmax) == ESP_OK) {
        if (vmax > 100) vmax = 100;
        s_volume_max_percent = vmax;
        ESP_LOGI(TAG, "loaded volume max=%d%% from NVS", (int)vmax);
    }
    // Defensive clamp in case the two values got out of sync somehow
    // (shouldn't happen, but a corrupted NVS page shouldn't give a kid
    // unexpected full-volume playback).
    if (s_volume_percent > s_volume_max_percent) {
        s_volume_percent = s_volume_max_percent;
    }
    nvs_close(h);
}

// Apply a new max-volume cap. Persists to NVS synchronously (writes are
// rare — only when the owner adjusts the slider in the web UI). If the
// current volume exceeds the new cap, drop it immediately and tell the
// audio actor + LED ring so a kid mid-blast can't outrun the fix.
static void set_volume_max(uint8_t new_max) {
    if (new_max > 100) new_max = 100;
    if ((int)new_max == s_volume_max_percent) return;
    s_volume_max_percent = new_max;
    ESP_LOGI(TAG, "volume max -> %d%%", s_volume_max_percent);

    nvs_handle_t h;
    esp_err_t err = nvs_open(VOL_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, VOL_MAX_NVS_KEY, (uint8_t)s_volume_max_percent);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "save vol_max: %s", esp_err_to_name(err));

    if (s_volume_percent > s_volume_max_percent) {
        s_volume_percent = s_volume_max_percent;
        publish_volume();
        publish_led_volume();
        // The new lower volume is the real thing now; persist it too so
        // a reboot mid-cap-change doesn't snap back to the old value.
        s_volume_nvs_dirty = true;
        xTimerReset(s_vol_debounce, 0);
    }
}

uint8_t playback_get_max_volume_percent(void) {
    return (uint8_t)s_volume_max_percent;
}

// --------------------------- play helpers ---------------------------

// Ask audio/ to pre-open the track at `index` so the current track's
// EOF can swap into it gaplessly. No-op when there is no such track
// (end of playlist), when auto_advance is off, or when the lookup
// fails. Cheap: a fopen + ~10-byte ID3v2 header read on the audio
// task. Called whenever we know what the "next" track will be — at
// PLAY time and on every TRACK_ADVANCED.
static void schedule_prefetch(uint16_t next_index) {
    if (!s_config.auto_advance) return;
    if (next_index >= s_track_count) return;

    uint16_t track_id = 0;
    if (content_get_playlist_track_id(s_playlist_id, next_index, &track_id) != ESP_OK) return;
    track_info_t info;
    if (content_get_track_by_id(track_id, &info) != ESP_OK) return;

    msg_t m = { .kind = MSG_AUDIO_PREFETCH_NEXT };
    strncpy(m.payload.audio_play.path, info.path,
            sizeof(m.payload.audio_play.path) - 1);
    m.payload.audio_play.path[sizeof(m.payload.audio_play.path) - 1] = '\0';
    m.payload.audio_play.start_ms = 0;   // prefetch always starts from the top
    bus_publish(&m);
}

// Kick off audio playback for a specific track within the current playlist,
// optionally starting mid-track. start_ms=0 means "from the beginning".
// The audio actor will approximate-seek if start_ms > 0 (CBR assumption;
// imprecise for VBR MP3 but good enough for bedtime-story resume).
static bool play_track(uint16_t index, uint32_t start_ms) {
    // Resolve the playlist position → track id → filesystem path.
    // Playlists store ids (stable across metadata edits and filename
    // changes); playback here is the first place that needs the
    // actual path to fopen.
    uint16_t track_id = 0;
    esp_err_t err = content_get_playlist_track_id(s_playlist_id, index, &track_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "playlist %u has no track %u", s_playlist_id, index);
        return false;
    }
    track_info_t info;
    err = content_get_track_by_id(track_id, &info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "playlist %u references unknown track id %u — skipping",
                 s_playlist_id, track_id);
        return false;
    }
    char path[CONTENT_MAX_PATH_LEN];
    strncpy(path, info.path, sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';

    s_track_index = index;
    s_position_ms = start_ms;

    msg_t m = { .kind = MSG_AUDIO_PLAY };
    strncpy(m.payload.audio_play.path, path, sizeof(m.payload.audio_play.path) - 1);
    m.payload.audio_play.path[sizeof(m.payload.audio_play.path) - 1] = '\0';
    m.payload.audio_play.start_ms = start_ms;
    bus_publish(&m);

    if (start_ms == 0) {
        ESP_LOGI(TAG, "play %u/%u: %s", index + 1, s_track_count, path);
    } else {
        ESP_LOGI(TAG, "play %u/%u @ %u.%03u s: %s",
                 index + 1, s_track_count,
                 (unsigned)(start_ms / 1000), (unsigned)(start_ms % 1000), path);
    }

    // Persistence trigger: play event.
    content_set_playback_state(s_playlist_id, index, start_ms);

    // Tell leds/ to briefly show which track this is. Flashes the
    // track-identity pattern on the ring (track-palette color, N LEDs lit).
    publish_led_track(index);

    // Pre-arm the next track for gapless auto-advance. Cheap when not
    // needed (early-returns in schedule_prefetch); doesn't add a real
    // gap-of-its-own at play time because the audio task processes
    // PREFETCH asynchronously.
    schedule_prefetch(index + 1);

    set_state(PB_PLAYING);
    return true;
}

static void stop_audio_and_clear(void) {
    msg_t m = { .kind = MSG_AUDIO_STOP };
    bus_publish(&m);
    s_playlist_id = CONTENT_INVALID_ID;
    s_track_count = 0;
    s_track_index = 0;
    s_position_ms = 0;
    set_state(PB_IDLE);
}

// --------------------------- card handling ---------------------------

// Resolve the currently-inserted card's playlist and hydrate playback
// state (s_playlist_id, s_track_count, s_config, s_track_index,
// s_position_ms) per the playlist's resume_mode. Does NOT start audio
// — callers decide whether to play now (on_card_inserted) or prime
// playback and wait for the user to press play (on_web_mode_exited).
//
// Returns true on success. False on: no card, no binding, missing
// playlist, or empty playlist — state is left untouched in those
// cases so the caller can fall through to its "nothing to do" path.
static bool load_state_for_current_card(void) {
    if (s_card_len == 0) return false;

    uint16_t pid = content_playlist_for_card(s_card_uid, s_card_len);
    if (pid == CONTENT_INVALID_ID) return false;

    uint16_t track_count = 0;
    playlist_config_t config;
    if (content_get_playlist_info(pid, NULL, 0, &track_count, &config) != ESP_OK) return false;
    if (track_count == 0) return false;

    uint16_t start_track = 0;
    uint32_t start_ms    = 0;
    if (config.resume_mode != RESUME_MODE_PLAYLIST_START) {
        playback_state_t st;
        if (content_get_playback_state(pid, &st) == ESP_OK &&
            st.track_index < track_count) {
            start_track = st.track_index;
            if (config.resume_mode == RESUME_MODE_POSITION) start_ms = st.position_ms;
        }
    }

    s_playlist_id = pid;
    s_track_count = track_count;
    s_config      = config;
    s_track_index = start_track;
    s_position_ms = start_ms;
    return true;
}

static void on_card_inserted(const msg_t *m) {
    uint8_t len = m->payload.card.len;
    if (len == 0 || len > CONTENT_MAX_UID_LEN) return;

    // During web mode the UI cares about the current UID (so the owner
    // can bind it to a playlist) but we shouldn't start playback. The
    // web UI reads the card directly via the JSON API in Phase 7c.
    if (s_web_mode_active) {
        char uid_str[CONTENT_MAX_UID_LEN * 3] = {0};
        format_uid_colon(m->payload.card.uid, len, uid_str, sizeof(uid_str));
        ESP_LOGI(TAG, "card %s inserted during web mode; playback suppressed", uid_str);
        taskENTER_CRITICAL(&s_card_mux);
        memcpy(s_card_uid, m->payload.card.uid, len);
        s_card_len = len;
        taskEXIT_CRITICAL(&s_card_mux);
        return;
    }

    taskENTER_CRITICAL(&s_card_mux);
    memcpy(s_card_uid, m->payload.card.uid, len);
    s_card_len = len;
    taskEXIT_CRITICAL(&s_card_mux);

    char uid_str[CONTENT_MAX_UID_LEN * 3] = {0};
    format_uid_colon(s_card_uid, s_card_len, uid_str, sizeof(uid_str));

    if (!load_state_for_current_card()) {
        // No binding, missing playlist, or empty playlist. Log enough
        // to distinguish the "please pair me" case from data issues.
        if (content_playlist_for_card(s_card_uid, s_card_len) == CONTENT_INVALID_ID) {
            ESP_LOGI(TAG, "card %s has no binding — pair it in web mode", uid_str);
        } else {
            ESP_LOGW(TAG, "card %s binds to a playlist we can't play (missing or empty)", uid_str);
        }
        return;
    }

    char name[CONTENT_MAX_NAME_LEN] = {0};
    content_get_playlist_info(s_playlist_id, name, sizeof(name), NULL, NULL);
    ESP_LOGI(TAG, "card %s -> playlist %u (%s), starting at %u/%u @ %u ms",
             uid_str, s_playlist_id, name, s_track_index + 1, s_track_count, (unsigned)s_position_ms);

    // Make sure the audio actor has our current volume before we play.
    publish_volume();
    play_track(s_track_index, s_position_ms);
}

static void on_card_removed(void) {
    if (s_state == PB_IDLE) {
        // Still update the card state so webui sees "no card" correctly
        // even if playback was idle when the physical remove happened.
        taskENTER_CRITICAL(&s_card_mux);
        s_card_len = 0;
        taskEXIT_CRITICAL(&s_card_mux);
        return;
    }
    ESP_LOGI(TAG, "card removed");
    // Persistence trigger: card removal. Save whatever we were last doing.
    content_set_playback_state(s_playlist_id, s_track_index, s_position_ms);
    stop_audio_and_clear();
    taskENTER_CRITICAL(&s_card_mux);
    s_card_len = 0;
    taskEXIT_CRITICAL(&s_card_mux);
}

// --------------------------- button handling ---------------------------

static void on_next_pressed(void) {
    if (s_state == PB_IDLE) return;
    if (s_state == PB_END_OF_PLAYLIST) {
        // Cursor was wrapped to 0 on playlist end; treat NEXT as "play the
        // next track" which, since we're at the "start after wrap", is track 0.
        play_track(0, 0);
        return;
    }
    uint16_t next = s_track_index + 1;
    if (next >= s_track_count) {
        ESP_LOGI(TAG, "already at last track");
        return;
    }
    play_track(next, 0);
}

static void on_prev_pressed(void) {
    if (s_state == PB_IDLE) return;

    if (s_state == PB_END_OF_PLAYLIST) {
        // Cursor is wrapped to 0. PREV could either restart track 0 or go
        // to the last track. "Go back to the end" is more intuitive at EOP.
        uint16_t last = (s_track_count > 0) ? s_track_count - 1 : 0;
        play_track(last, 0);
        return;
    }

    if (s_state == PB_TRACK_BOUNDARY) {
        // User wants to hear what just finished. s_track_index currently
        // points to the *pending* track; step back one to replay the one
        // that just ended.
        uint16_t target = (s_track_index > 0) ? s_track_index - 1 : 0;
        play_track(target, 0);
        return;
    }

    // PLAYING or PAUSED: <5s → prev track (clamped to first), ≥5s → restart.
    if (s_position_ms < PREV_THRESHOLD_MS && s_track_index > 0) {
        play_track(s_track_index - 1, 0);
    } else {
        play_track(s_track_index, 0);
    }
}

static void on_play_pause_pressed(void) {
    switch (s_state) {
        case PB_IDLE:
            break;
        case PB_END_OF_PLAYLIST:
            // Cursor was wrapped to 0 on playlist end; play button kicks
            // the playlist off from the beginning again.
            play_track(0, 0);
            break;
        case PB_PLAYING: {
            msg_t m = { .kind = MSG_AUDIO_PAUSE };
            bus_publish(&m);
            // Persistence trigger: pause.
            content_set_playback_state(s_playlist_id, s_track_index, s_position_ms);
            set_state(PB_PAUSED);
            break;
        }
        case PB_PAUSED: {
            msg_t m = { .kind = MSG_AUDIO_RESUME };
            bus_publish(&m);
            set_state(PB_PLAYING);
            break;
        }
        case PB_TRACK_BOUNDARY:
            // Start the pending track. s_position_ms is normally 0 here
            // (set by on_track_ended when parking at a boundary with
            // auto_advance off); non-zero when web-mode-exit primed
            // playback with a saved resume position.
            publish_volume();
            play_track(s_track_index, s_position_ms);
            break;
        case PB_SHUTTING_DOWN:
            // Unreachable — the task loop drains any incoming messages
            // in PB_SHUTTING_DOWN before they reach dispatch. This case
            // exists only to satisfy -Werror=switch.
            break;
    }
}

// --------------------------- audio feedback ---------------------------

static void on_position_tick(const msg_t *m) {
    s_position_ms = m->payload.position.position_ms;
    // A tick means audio just consumed PCM from a successful decode,
    // which only happens after a successful SD read. The SD is OK
    // right now, so clear any prior error streak.
    s_sd_error_streak = 0;
    // Don't persist every tick — event-driven saves (play, pause, track
    // change, card removal) cover the important cases without SD wear.
}

// Audio reports it couldn't read from the SD. Distinct from TRACK_ENDED
// — we don't auto-advance (the next track would just fail the same
// way). Light the SD-FS error code on the ring and bump the streak
// counter; a run of these flips us to esp_restart() to attempt
// recovery via a cold-boot remount.
//
// ENOENT (file missing) is excluded from the streak: a stale playlist
// reference shouldn't drive the device into a reboot loop. The user
// still sees the LED so they know something went wrong.
static void on_audio_read_error(const msg_t *m) {
    int err_no = m->payload.read_error.err_no;
    uint32_t last_off = m->payload.read_error.last_good_offset;
    bool counts_toward_reboot = (err_no != ENOENT);

    if (counts_toward_reboot && s_sd_error_streak < UINT8_MAX) {
        s_sd_error_streak++;
    }
    ESP_LOGE(TAG, "SD read error: errno=%d last_good_offset=%u streak=%u/%u%s",
             err_no, (unsigned)last_off,
             s_sd_error_streak, SD_ERROR_REBOOT_THRESHOLD,
             counts_toward_reboot ? "" : " (ENOENT, not counted)");

    {
        msg_t led = { .kind = MSG_LED_ERROR };
        led.payload.error.code = LED_ERR_SD_FS;
        bus_publish(&led);
    }

    // Stop any pretense of being mid-playback. The audio actor already
    // went to IDLE before publishing this, so we just sync our own
    // state and clear the session pointers.
    if (s_state == PB_PLAYING || s_state == PB_PAUSED || s_state == PB_TRACK_BOUNDARY) {
        s_playlist_id = CONTENT_INVALID_ID;
        s_track_count = 0;
        s_track_index = 0;
        s_position_ms = 0;
        set_state(PB_IDLE);
    }

    if (s_sd_error_streak >= SD_ERROR_REBOOT_THRESHOLD) {
        ESP_LOGE(TAG, "SD read errors hit threshold (%u) — calling esp_restart() "
                      "to attempt cold-boot remount", SD_ERROR_REBOOT_THRESHOLD);
        // Force both log sinks to flash before the restart so the
        // failure-context lines above are durable. SPIFFS is the
        // critical sink here — SD is likely the one that's broken,
        // so its flush may fail, but SPIFFS will hold the diagnostic
        // for the next-boot recovery copy.
        logger_flush();
        // A small extra pause lets any UART output drain and gives
        // a chance for the LED ring to repaint the SD-FS error code
        // before the visible reboot. Anything still in flight by
        // this point is best-effort.
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
}

// Final persistence pass before the power board cuts the rail. Called
// synchronously from the playback task when MSG_SHUTDOWN_GRACEFUL
// arrives. Saves current playback_state and forces any pending volume
// NVS write through (normally that write is debounced 5 s, which may be
// longer than we have left before KEY asserts).
static void on_shutdown_graceful(void) {
    ESP_LOGI(TAG, "graceful shutdown — flushing state");
    if (s_state == PB_PLAYING || s_state == PB_PAUSED || s_state == PB_TRACK_BOUNDARY) {
        content_set_playback_state(s_playlist_id, s_track_index, s_position_ms);
    }
    if (s_volume_nvs_dirty) {
        // Cancel the pending debounce timer and save immediately.
        xTimerStop(s_vol_debounce, 0);
        volume_debounce_cb(NULL);
    }
    // Lock the orchestrator: any remaining RFID insert/remove, audio
    // TRACK_ENDED or POSITION_TICK, button, or encoder events that land
    // in our queue during the 1.5 s settle + 11 s KEY window get dropped
    // at the top of the task loop so we don't, for example, start playing
    // a different playlist because the user tapped the card mid-shutdown.
    set_state(PB_SHUTTING_DOWN);
}

// Web-management mode entry: save current progress and stop audio so the
// device is quiet and future card insertions are suppressed (handled via
// the s_web_mode_active flag checked in on_card_inserted/removed and the
// button/encoder handlers below as they adopt the check). We persist
// state eagerly here for the same reason on_shutdown_graceful does — the
// owner may cut power from the web UI (Phase 7c) or just yank the
// battery, and the normal 5 s volume debounce can't guarantee a flush.
static void on_web_mode_entered(void) {
    ESP_LOGI(TAG, "web mode entered — pausing playback, locking input");
    if (s_state == PB_PLAYING || s_state == PB_PAUSED || s_state == PB_TRACK_BOUNDARY) {
        content_set_playback_state(s_playlist_id, s_track_index, s_position_ms);
    }
    if (s_volume_nvs_dirty) {
        xTimerStop(s_vol_debounce, 0);
        volume_debounce_cb(NULL);
    }
    // Tear audio down cleanly — this also flushes I2S to silence so the
    // AP bring-up isn't accompanied by a DMA-loop click.
    stop_audio_and_clear();
    s_web_mode_active = true;
}

static void on_web_mode_exited(void) {
    s_web_mode_active = false;

    // If a card is still inserted, prime playback with its (possibly
    // freshly re-bound) playlist so the user can just press play —
    // reseating a card that's already in the slot would be a weird UX.
    // We park in PB_TRACK_BOUNDARY: playlist + cursor are loaded, the
    // play handler starts audio at (s_track_index, s_position_ms).
    if (load_state_for_current_card()) {
        set_state(PB_TRACK_BOUNDARY);
        ESP_LOGI(TAG, "web mode exited — playlist %u primed at %u/%u @ %u ms; press play",
                 s_playlist_id, s_track_index + 1, s_track_count, (unsigned)s_position_ms);
    } else {
        ESP_LOGI(TAG, "web mode exited — no primed card");
    }
}

static void on_track_ended(void) {
    if (s_state != PB_PLAYING) return;

    // Reached real EOF — every byte of the track read cleanly. Whatever
    // SD trouble we had before this is in the past.
    s_sd_error_streak = 0;

    bool has_next = (s_track_index + 1 < s_track_count);

    if (!has_next) {
        // Wrap cursor to the start of the playlist so the NEXT interaction
        // (card re-insert, play button, etc.) kicks off fresh from track 0
        // instead of getting stuck at the last-played track.
        s_track_index = 0;
        s_position_ms = 0;
        content_set_playback_state(s_playlist_id, 0, 0);
        ESP_LOGI(TAG, "end of playlist; cursor wrapped to track 1");
        set_state(PB_END_OF_PLAYLIST);
        return;
    }

    // Persistence trigger: track change at natural end.
    content_set_playback_state(s_playlist_id, s_track_index, 0);

    if (s_config.auto_advance) {
        // Reaches here only if the gapless prefetch path didn't fire
        // (e.g. prefetch failed to open, or the audio actor finished
        // before a prefetch was queued). Fall back to the normal
        // PLAY round-trip — there'll be a small flush gap but
        // playback continues correctly.
        ESP_LOGW(TAG, "track ended without gapless swap; falling back to PLAY");
        play_track(s_track_index + 1, 0);
    } else {
        // Advance cursor but wait for user. Save state pointing at the
        // track we're about to play.
        s_track_index += 1;
        s_position_ms = 0;
        content_set_playback_state(s_playlist_id, s_track_index, 0);
        ESP_LOGI(TAG, "track ended (auto_advance off); waiting for user, pending %u/%u",
                 s_track_index + 1, s_track_count);
        set_state(PB_TRACK_BOUNDARY);
    }
}

// Gapless variant of on_track_ended — audio swapped its file slot
// internally without going through the silence-flush stop path.
// All we have to do is update our index to match and arm the next
// prefetch. No play_track call (audio is already decoding the new
// file).
static void on_track_advanced(void) {
    if (s_state != PB_PLAYING) return;
    // Gapless EOF reached cleanly — same signal as on_track_ended that
    // the SD just delivered a full track without error.
    s_sd_error_streak = 0;
    if (s_track_index + 1 >= s_track_count) {
        // Shouldn't happen — audio wouldn't have had anything to
        // consume — but guard anyway.
        ESP_LOGW(TAG, "TRACK_ADVANCED past last track? index=%u count=%u",
                 s_track_index, s_track_count);
        return;
    }
    s_track_index += 1;
    s_position_ms  = 0;
    content_set_playback_state(s_playlist_id, s_track_index, 0);
    ESP_LOGI(TAG, "gapless advance: now playing %u/%u", s_track_index + 1, s_track_count);
    // Refresh the LED track marker so colors/count match the new track.
    publish_led_track(s_track_index);
    // Queue up the track AFTER this one for the next gapless swap.
    schedule_prefetch(s_track_index + 1);
}

// --------------------------- task body ---------------------------

static void playback_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, state=%s, volume=%d%%",
             state_name(s_state), s_volume_percent);

    // Push the persisted volume to audio so it starts at the right level
    // once someone plays something.
    publish_volume();

    // (Boot LED preview is published from main.c right after leds_start
    // now — that fires ~1.7 s earlier than it did from here, giving the
    // user immediate visual confirmation that the device is booting.
    // It reads the persisted volume directly via
    // playback_peek_persisted_volume_pct(), so the level shown still
    // reflects "how loud it'll be" — same semantics, just earlier.)

    msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) continue;

        // Once shutdown has begun, drain the queue without acting on
        // anything. The MSG_SHUTDOWN_GRACEFUL that flipped us into
        // PB_SHUTTING_DOWN was processed *before* this check — see
        // on_shutdown_graceful() — so the final state flush still runs.
        if (s_state == PB_SHUTTING_DOWN) continue;

        switch (msg.kind) {
            case MSG_RFID_CARD_INSERTED:   on_card_inserted(&msg); break;
            case MSG_RFID_CARD_REMOVED:    on_card_removed();      break;
            case MSG_AUDIO_TRACK_ENDED:    on_track_ended();       break;
            case MSG_AUDIO_TRACK_ADVANCED: on_track_advanced();    break;
            case MSG_AUDIO_POSITION_TICK:  on_position_tick(&msg); break;
            case MSG_AUDIO_READ_ERROR:     on_audio_read_error(&msg); break;
            case MSG_BTN_NEXT_PRESSED:     on_next_pressed();      break;
            case MSG_BTN_PREV_PRESSED:     on_prev_pressed();      break;
            case MSG_ENC_SHORT_PRESS:      on_play_pause_pressed(); break;
            case MSG_ENC_ROTATED:          adjust_volume(msg.payload.rotation.delta); break;
            case MSG_SHUTDOWN_GRACEFUL:    on_shutdown_graceful(); break;
            case MSG_WEB_MODE_ENTERED:     on_web_mode_entered();  break;
            case MSG_WEB_MODE_EXITED:      on_web_mode_exited();   break;
            case MSG_PLAYBACK_SET_MAX_VOLUME:
                set_volume_max((uint8_t)msg.payload.setting.value);
                break;
            default:                       break;
        }
    }
}

// --------------------------- public queries ---------------------------

// s_card_uid / s_card_len are only mutated from the playback task (in
// on_card_inserted / on_card_removed), so a readback from another task
// can race mid-update. We take a local copy under a brief critical
// section — the state is tiny (11 bytes), so the critical section is
// cheap and avoids introducing a mutex for one accessor.
esp_err_t playback_get_current_card_uid(uint8_t *uid_out, uint8_t *len_out) {
    if (!uid_out || !len_out) return ESP_ERR_INVALID_ARG;
    uint8_t local_uid[CONTENT_MAX_UID_LEN];
    uint8_t local_len;
    taskENTER_CRITICAL(&s_card_mux);
    local_len = s_card_len;
    memcpy(local_uid, s_card_uid, sizeof(local_uid));
    taskEXIT_CRITICAL(&s_card_mux);
    if (local_len == 0) return ESP_ERR_NOT_FOUND;
    memcpy(uid_out, local_uid, local_len);
    *len_out = local_len;
    return ESP_OK;
}

// --------------------------- public start ---------------------------

esp_err_t playback_start(void) {
    s_queue = xQueueCreate(PLAYBACK_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    s_vol_debounce = xTimerCreate("vol_save",
                                  pdMS_TO_TICKS(VOL_DEBOUNCE_MS),
                                  pdFALSE, NULL, volume_debounce_cb);
    if (!s_vol_debounce) return ESP_ERR_NO_MEM;

    load_volume_from_nvs();

    bus_subscribe(MSG_RFID_CARD_INSERTED,  s_queue);
    bus_subscribe(MSG_RFID_CARD_REMOVED,   s_queue);
    bus_subscribe(MSG_AUDIO_TRACK_ENDED,   s_queue);
    bus_subscribe(MSG_AUDIO_TRACK_ADVANCED, s_queue);
    bus_subscribe(MSG_AUDIO_POSITION_TICK, s_queue);
    bus_subscribe(MSG_AUDIO_READ_ERROR,    s_queue);
    bus_subscribe(MSG_BTN_NEXT_PRESSED,    s_queue);
    bus_subscribe(MSG_BTN_PREV_PRESSED,    s_queue);
    bus_subscribe(MSG_ENC_SHORT_PRESS,     s_queue);
    bus_subscribe(MSG_ENC_ROTATED,         s_queue);
    bus_subscribe(MSG_SHUTDOWN_GRACEFUL,   s_queue);
    bus_subscribe(MSG_WEB_MODE_ENTERED,    s_queue);
    bus_subscribe(MSG_WEB_MODE_EXITED,     s_queue);
    bus_subscribe(MSG_PLAYBACK_SET_MAX_VOLUME, s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        playback_task, "playback_task", PLAYBACK_TASK_STACK, NULL,
        PLAYBACK_TASK_PRIO, NULL, PLAYBACK_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
