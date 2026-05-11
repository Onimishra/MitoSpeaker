// leds.c — owns the user-facing ring (12 LEDs) and the on-board debug LED.
//
// Priority hierarchy (preempts down, drops up):
//   ERROR_DISPLAY (latched)  >  WEB_PULSE  >  VOLUME_SHOW  >  TRACK_SHOW  >  BOOT_PREVIEW
//
// Higher-priority commands interrupt whatever's running. Lower-priority
// commands that arrive during a higher-priority animation are ignored.
// Error is latched — stays until power-cycle.
//
// Task loop ticks at ~33 Hz so fades are smooth and the 1 Hz debug heartbeat
// has a reliable heartbeat tick. See AGENTS.md "LED Ring Behaviors" for the
// complete spec (priority hierarchy, color palette, error-code table,
// volume 24-position mapping).

#include "leds.h"

#include "bus.h"
#include "messages.h"
#include "pins.h"

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"

#include "led_strip.h"

#include <math.h>
#include <string.h>

// --------------------------- configuration ---------------------------

#define LEDS_QUEUE_DEPTH          8
#define LEDS_TASK_STACK        4096
#define LEDS_TASK_PRIO            4
#define LEDS_TASK_CORE            0
#define LEDS_TICK_MS             30   // ~33 Hz

// User-facing max brightness cap (0..100 %) applied to every normal
// animation. Error display uses raw colors (ignores the cap) so the
// diagnostic stays loud. Persisted in NVS so the setting survives reboot;
// the web UI in Phase 7 will expose it as a slider by publishing
// MSG_LED_SET_MAX_BRIGHTNESS.
#define LEDS_DEFAULT_MAX_BRIGHTNESS_PERCENT   10
#define LEDS_NVS_NAMESPACE                    "mito"
#define LEDS_NVS_KEY_MAX_BRIGHTNESS           "led_max"

// Animation timing.
#define BOOT_FADE_IN_MS         500
#define BOOT_HOLD_MS           3000
#define BOOT_FADE_OUT_MS        500
#define VOLUME_HOLD_MS         3000
#define VOLUME_FADE_OUT_MS      500
#define TRACK_HOLD_MS          5000
#define TRACK_FADE_OUT_MS       500
#define WEB_PULSE_PERIOD_MS    2000

// Shutdown: the encoder-hold priming animation fills the ring one LED at
// a time over 2 s (3 s → 5 s of hold). At 5 s the user has committed;
// ring fades to black while the shutdown sequence runs.
#define SHUTDOWN_PRIMING_DURATION_MS  2000
#define SHUTDOWN_PRIMING_BRIGHTNESS   0.5f  // half, same intensity as the volume half-step
#define SHUTDOWN_FADE_OUT_MS           500

// Colors (R, G, B) — WS2812 raw values.
#define VOL_R 255
#define VOL_G 180
#define VOL_B  30   // warm yellow-orange

#define WEB_R   0
#define WEB_G  60
#define WEB_B 255   // cool blue for web mode

#define ERR_R 200
#define ERR_G   0
#define ERR_B   0   // saturated red

// Track-identity palette (see AGENTS.md — chosen to look distinct through
// a diffuser: avoids pink/purple confusion, avoids cyan/teal confusion).
static const uint8_t TRACK_PALETTE[][3] = {
    {   0, 255,   0 },  // green
    {   0,  60, 255 },  // blue
    { 180,   0, 255 },  // purple
    { 255, 255,   0 },  // bright yellow (distinct from warm volume color)
};
#define TRACK_PALETTE_LEN (sizeof(TRACK_PALETTE) / sizeof(TRACK_PALETTE[0]))

// Debug LED — one-shot green burst on successful boot, otherwise off.
// Red overlay when the ring is in error state (so a dev sees the error
// even if the ring cable isn't connected).
#define DEBUG_READY_BURST_MS  1000   // green burst duration
#define DEBUG_READY_R            0
#define DEBUG_READY_G           64
#define DEBUG_READY_B            0   // dim green, easily visible at arm's length

static const char *TAG = "leds";

// --------------------------- state ---------------------------

typedef enum {
    RING_OFF,
    RING_BOOT_PREVIEW,
    RING_VOLUME_SHOW,
    RING_TRACK_SHOW,
    RING_WEB_PULSE,
    RING_SHUTDOWN_PRIMING, // encoder held 3s..5s: fill ring at half brightness
    RING_SHUTDOWN_FADE,    // user committed (≥5s): ring fades to black, power actor is cutting power
    RING_ERROR,            // latched
} ring_state_t;

typedef enum {
    PHASE_FADE_IN,
    PHASE_HOLD,
    PHASE_FADE_OUT,
} phase_t;

// Each state's priority for preemption. Higher number wins.
// SHUTDOWN_FADE sits just below ERROR because once the user has committed
// to power-off we don't want volume/track pops to distract them — the
// ring is on its way to silence.
static int ring_priority(ring_state_t s) {
    switch (s) {
        case RING_OFF:               return 0;
        case RING_BOOT_PREVIEW:      return 1;
        case RING_TRACK_SHOW:        return 2;
        case RING_VOLUME_SHOW:       return 3;
        case RING_WEB_PULSE:         return 4;
        case RING_SHUTDOWN_PRIMING:  return 5;
        case RING_SHUTDOWN_FADE:     return 6;
        case RING_ERROR:             return 7;
    }
    return 0;
}

static QueueHandle_t     s_queue;
static led_strip_handle_t s_ring;
static led_strip_handle_t s_debug;

// 0..100 %. Applied globally by scale_u8() to every rendered color except
// errors (raw) and the debug burst (its own fixed intensity).
static uint8_t s_max_brightness_percent = LEDS_DEFAULT_MAX_BRIGHTNESS_PERCENT;

// Debug LED state.
typedef enum {
    DEBUG_OFF,                 // silent (default, and after the ready-burst fades)
    DEBUG_READY_BURST,         // 1 s dim-green burst, triggered by MSG_SYSTEM_READY
    DEBUG_SHUTDOWN_ACTIVE,     // solid on during graceful shutdown; stays until power cuts
} debug_state_t;

static debug_state_t s_debug_state      = DEBUG_OFF;
static TickType_t    s_debug_start_tick = 0;
static bool          s_debug_dirty      = true;  // force at least one render on state change

static ring_state_t s_ring_state = RING_OFF;
static phase_t      s_phase;
static TickType_t   s_phase_start_tick;
static uint32_t     s_phase_duration_ms;

// Payload for the current animation.
static uint8_t      s_volume_percent;   // for VOLUME_SHOW / BOOT_PREVIEW
static uint16_t     s_track_index;      // for TRACK_SHOW
static uint8_t      s_error_code;       // for ERROR

// WEB_PULSE tracks its own continuous phase (no hold/fade semantics).
static TickType_t   s_web_start_tick;

// Latched once SHUTDOWN_FADE's fade-out completes. Stops advance_phase_if_due
// from re-entering PHASE_FADE_OUT (which would reset the fade envelope and
// make the ring pulse between half brightness and zero every 500 ms while
// we wait for the DFR to cut power).
static bool         s_shutdown_fade_halted = false;

// Refresh-gating flag. Set whenever the ring's visual state needs to be
// pushed to the strip — on a state transition, on a brightness change,
// when entering the SHUTDOWN_FADE-halted condition, etc. Animated
// states render every tick regardless (s_ring_dirty is moot for them);
// static states (OFF, ERROR, halted SHUTDOWN_FADE) only refresh when
// dirty, which avoids spamming an 800 kHz WS2812 frame onto the data
// line 33×/s when nothing visually changed. That continuous frame
// transmission was the dominant audible-noise source coupling into
// the amp through GND bounce — gating it killed ~80 % of the crackle.
static bool         s_ring_dirty = true;   // force first frame

static const char *state_name(ring_state_t s) {
    switch (s) {
        case RING_OFF:               return "OFF";
        case RING_BOOT_PREVIEW:      return "BOOT_PREVIEW";
        case RING_VOLUME_SHOW:       return "VOLUME_SHOW";
        case RING_TRACK_SHOW:        return "TRACK_SHOW";
        case RING_WEB_PULSE:         return "WEB_PULSE";
        case RING_SHUTDOWN_PRIMING:  return "SHUTDOWN_PRIMING";
        case RING_SHUTDOWN_FADE:     return "SHUTDOWN_FADE";
        case RING_ERROR:             return "ERROR";
    }
    return "?";
}

// --------------------------- state transitions ---------------------------

// Try to enter `next` at the given phase/duration. Respects priority:
// if the current state is higher-priority, returns without change.
// Error always wins and latches.
static void try_enter(ring_state_t next, phase_t ph, uint32_t duration_ms) {
    // Error is sticky once set.
    if (s_ring_state == RING_ERROR && next != RING_ERROR) return;

    // Lower priority can't preempt higher.
    if (ring_priority(next) < ring_priority(s_ring_state)) return;

    ESP_LOGI(TAG, "ring %s -> %s", state_name(s_ring_state), state_name(next));
    s_ring_state        = next;
    s_phase             = ph;
    s_phase_start_tick  = xTaskGetTickCount();
    s_phase_duration_ms = duration_ms;
    s_ring_dirty        = true;
}

// --------------------------- message handlers ---------------------------

static void handle_boot_preview(uint8_t volume) {
    s_volume_percent = volume;
    try_enter(RING_BOOT_PREVIEW, PHASE_FADE_IN, BOOT_FADE_IN_MS);
}

static void handle_volume_show(uint8_t volume) {
    s_volume_percent = volume;
    // Volume pops up at full brightness (no fade-in), then fades out.
    try_enter(RING_VOLUME_SHOW, PHASE_HOLD, VOLUME_HOLD_MS);
}

static void handle_track_show(uint16_t track_index) {
    s_track_index = track_index;
    try_enter(RING_TRACK_SHOW, PHASE_HOLD, TRACK_HOLD_MS);
}

static void handle_web_mode_pulse(void) {
    // Only transition if we're not already error-latched.
    if (s_ring_state == RING_ERROR) return;
    if (s_ring_state != RING_WEB_PULSE) {
        ESP_LOGI(TAG, "ring %s -> WEB_PULSE", state_name(s_ring_state));
        s_ring_state     = RING_WEB_PULSE;
        s_web_start_tick = xTaskGetTickCount();
        s_ring_dirty     = true;
    }
}

// Enter the priming animation: one LED per ~167 ms at half brightness,
// filling the ring over 2 s so t=5 s is all 12 lit. Preempts volume/track/
// boot/web-pulse by priority. s_phase is set to HOLD because the per-LED
// timing is driven off s_phase_start_tick directly (no FADE_IN/OUT).
static void handle_shutdown_priming(void) {
    try_enter(RING_SHUTDOWN_PRIMING, PHASE_HOLD, SHUTDOWN_PRIMING_DURATION_MS);
}

// Priming was cancelled (user released between 3 s and 5 s). Drop back to
// OFF so the next real animation can take over.
static void handle_shutdown_cancel(void) {
    if (s_ring_state == RING_SHUTDOWN_PRIMING) {
        ESP_LOGI(TAG, "ring SHUTDOWN_PRIMING -> OFF (cancelled)");
        s_ring_state = RING_OFF;
        s_ring_dirty = true;
    }
}

// User committed to shutdown (held past 5 s). Fade the ring to black over
// ~500 ms so there's a visible "goodbye" before power is cut. Debug LED
// simultaneously goes solid on and stays there until the DFR cuts power.
static void handle_shutdown_active(void) {
    try_enter(RING_SHUTDOWN_FADE, PHASE_FADE_OUT, SHUTDOWN_FADE_OUT_MS);
    s_shutdown_fade_halted = false;   // one fade allowed; latched below after it completes
    s_debug_state = DEBUG_SHUTDOWN_ACTIVE;
    s_debug_dirty = true;
}

static void handle_clear(void) {
    // No-op in error state (latched).
    if (s_ring_state == RING_ERROR) return;
    ESP_LOGI(TAG, "ring %s -> OFF", state_name(s_ring_state));
    s_ring_state = RING_OFF;
    s_ring_dirty = true;
}

static void handle_error(uint8_t code) {
    if (code < 1 || code > LEDS_RING_COUNT) {
        ESP_LOGW(TAG, "error code %u out of range, clamping", (unsigned)code);
        code = (code == 0) ? 1 : LEDS_RING_COUNT;
    }
    s_error_code = code;
    ESP_LOGE(TAG, "entering ERROR state (code %u, latched until reboot)", (unsigned)code);
    s_ring_state = RING_ERROR;  // skip priority check; error wins unconditionally
    s_ring_dirty = true;
}

// --------------------------- animation ticking ---------------------------

static void advance_phase_if_due(void) {
    if (s_ring_state == RING_OFF || s_ring_state == RING_ERROR ||
        s_ring_state == RING_WEB_PULSE) {
        return;  // these states are continuous or done-until-preemption
    }

    // Priming stays lit while the user holds. It never auto-advances from
    // its HOLD — we either transition to SHUTDOWN_FADE (on MSG_ENC_HELD_5S
    // or MSG_IDLE_TIMEOUT) or back to OFF (on MSG_SHUTDOWN_PRIMING_CANCELLED).
    // No time-based exit.
    if (s_ring_state == RING_SHUTDOWN_PRIMING) return;

    // Once the shutdown fade has finished, stay put indefinitely. Without
    // this check, re-entering PHASE_FADE_OUT would reset the tick and the
    // envelope would re-run from 1.0, making the ring visibly pulse until
    // power is cut.
    if (s_ring_state == RING_SHUTDOWN_FADE && s_shutdown_fade_halted) return;

    uint32_t elapsed = pdTICKS_TO_MS(xTaskGetTickCount() - s_phase_start_tick);
    if (elapsed < s_phase_duration_ms) return;

    // Phase complete → advance.
    switch (s_phase) {
        case PHASE_FADE_IN:
            s_phase             = PHASE_HOLD;
            s_phase_duration_ms = (s_ring_state == RING_BOOT_PREVIEW)
                                  ? BOOT_HOLD_MS : VOLUME_HOLD_MS;
            break;
        case PHASE_HOLD:
            s_phase = PHASE_FADE_OUT;
            switch (s_ring_state) {
                case RING_BOOT_PREVIEW:  s_phase_duration_ms = BOOT_FADE_OUT_MS;    break;
                case RING_VOLUME_SHOW:   s_phase_duration_ms = VOLUME_FADE_OUT_MS;  break;
                case RING_TRACK_SHOW:    s_phase_duration_ms = TRACK_FADE_OUT_MS;   break;
                default:                 s_phase_duration_ms = 0;                   break;
            }
            break;
        case PHASE_FADE_OUT:
            if (s_ring_state == RING_SHUTDOWN_FADE) {
                // Stay at RING_SHUTDOWN_FADE at 0 brightness instead of
                // dropping back to OFF: once the fade completes, the
                // DFR is expected to cut power imminently. Dropping to
                // OFF could let a stray volume event light the ring
                // back up during the final moments. Latch so we don't
                // re-enter this case on every tick.
                ESP_LOGI(TAG, "ring SHUTDOWN_FADE complete; waiting for power cut");
                s_shutdown_fade_halted = true;
                s_ring_dirty           = true;   // last frame at zero, then go quiet
                return;  // skip the phase_start_tick reset below
            }
            ESP_LOGI(TAG, "ring %s -> OFF", state_name(s_ring_state));
            s_ring_state = RING_OFF;
            s_ring_dirty = true;
            break;
    }
    s_phase_start_tick = xTaskGetTickCount();
}

// Returns [0.0, 1.0] representing the current brightness envelope for the
// active animation (fade-in goes 0→1, hold stays 1, fade-out goes 1→0).
// For SHUTDOWN_FADE, once the fade completes we stay at 0 (we don't
// auto-transition to OFF; see advance_phase_if_due).
static float current_brightness(void) {
    if (s_ring_state == RING_OFF || s_ring_state == RING_ERROR) return 1.0f;
    if (s_ring_state == RING_SHUTDOWN_FADE && s_shutdown_fade_halted) return 0.0f;
    uint32_t elapsed = pdTICKS_TO_MS(xTaskGetTickCount() - s_phase_start_tick);
    if (elapsed >= s_phase_duration_ms) {
        if (s_phase == PHASE_FADE_OUT) return 0.0f;
        if (s_ring_state == RING_SHUTDOWN_PRIMING) return SHUTDOWN_PRIMING_BRIGHTNESS;
        return 1.0f;
    }
    float f = (float)elapsed / (float)s_phase_duration_ms;
    switch (s_phase) {
        case PHASE_FADE_IN:  return f;
        case PHASE_HOLD:     return 1.0f;
        case PHASE_FADE_OUT: return 1.0f - f;
    }
    return 1.0f;
}

// --------------------------- rendering ---------------------------

// Scale an 8-bit channel by (a) the per-render fade envelope [0..1] and
// (b) the user-configurable global brightness cap (0..100 %). Both factors
// multiply, so a "full" LED during a HOLD phase at 20 % max brightness is
// 20 % of raw; a "half-step" LED (fade × 0.5) at 20 % max is 10 % of raw.
// Error rendering skips this helper — errors always run at raw intensity.
static inline uint8_t scale_u8(uint8_t v, float f) {
    float r = (float)v * f * ((float)s_max_brightness_percent / 100.0f);
    if (r < 0)   r = 0;
    if (r > 255) r = 255;
    return (uint8_t)r;
}

// Volume rendering has two zones:
//   - 0..5 %  (kid-quiet fine-step range): LED 0's brightness ramps with
//     volume, 20 %-of-full per 1 %-step. Vol 5 → LED 0 at 100 % brightness.
//   - 5..100 %: standard half-step bar. position = ceil(vol * 24 / 100);
//     each position is a half-step, two positions per LED.
// The two zones meet smoothly at vol=5 (LED 0 full brightness either way).
static void render_volume_bar(float fade) {
    uint8_t vol = s_volume_percent;

    // Clear all LEDs first so both branches can just fill what they need.
    for (int i = 0; i < LEDS_RING_COUNT; i++) {
        led_strip_set_pixel(s_ring, i, 0, 0, 0);
    }

    if (vol == 0) return;

    if (vol <= 5) {
        // Fine-grained ramp on LED 0.
        float led0 = (float)vol / 5.0f;          // 0.2, 0.4, 0.6, 0.8, 1.0
        float b    = fade * led0;
        led_strip_set_pixel(s_ring, 0,
            scale_u8(VOL_R, b), scale_u8(VOL_G, b), scale_u8(VOL_B, b));
        return;
    }

    // Normal half-step bar for vol > 5.
    int position = (int)(((uint32_t)vol * 24u + 99u) / 100u);
    if (position > 24) position = 24;
    int num_full   = position / 2;
    bool has_half  = (position % 2) == 1;

    for (int i = 0; i < LEDS_RING_COUNT; i++) {
        float b = 0.0f;
        if (i < num_full)                   b = fade;
        else if (i == num_full && has_half) b = fade * 0.5f;
        if (b > 0.0f) {
            led_strip_set_pixel(s_ring, i,
                scale_u8(VOL_R, b), scale_u8(VOL_G, b), scale_u8(VOL_B, b));
        }
    }
}

// Returns (led, color) pattern for a given track index. Isolated here so
// the scheme can be swapped later without touching animation code.
static void led_pattern_for_track(uint16_t index,
                                  int *lit_count_out,
                                  const uint8_t **color_out) {
    *lit_count_out = (int)(index % LEDS_RING_COUNT) + 1;
    size_t palette_idx = (index / LEDS_RING_COUNT) % TRACK_PALETTE_LEN;
    *color_out = TRACK_PALETTE[palette_idx];
}

static void render_track_bar(float fade) {
    int lit_count;
    const uint8_t *color;
    led_pattern_for_track(s_track_index, &lit_count, &color);

    for (int i = 0; i < LEDS_RING_COUNT; i++) {
        float b = (i < lit_count) ? fade : 0.0f;
        led_strip_set_pixel(s_ring, i,
            scale_u8(color[0], b), scale_u8(color[1], b), scale_u8(color[2], b));
    }
}

static void render_web_pulse(void) {
    // Breathing sine wave, period WEB_PULSE_PERIOD_MS, range [0.1, 1.0].
    uint32_t elapsed = pdTICKS_TO_MS(xTaskGetTickCount() - s_web_start_tick);
    float t = (float)(elapsed % WEB_PULSE_PERIOD_MS) / (float)WEB_PULSE_PERIOD_MS;
    float amp = (sinf(t * 2.0f * (float)M_PI) + 1.0f) * 0.5f;
    float b = 0.1f + 0.9f * amp;
    for (int i = 0; i < LEDS_RING_COUNT; i++) {
        led_strip_set_pixel(s_ring, i,
            scale_u8(WEB_R, b), scale_u8(WEB_G, b), scale_u8(WEB_B, b));
    }
}

static void render_error(void) {
    for (int i = 0; i < LEDS_RING_COUNT; i++) {
        bool lit = (i < s_error_code);
        led_strip_set_pixel(s_ring, i,
            lit ? ERR_R : 0, lit ? ERR_G : 0, lit ? ERR_B : 0);
    }
}

// Priming fill: at t=0 LED 0 lights at half brightness, at t=2s all 12
// LEDs lit. lit_count = floor(elapsed / per_led_ms), clamped to 12.
// Color matches the volume indicator (warm yellow-orange) for theme
// consistency.
static void render_shutdown_priming(void) {
    uint32_t elapsed = pdTICKS_TO_MS(xTaskGetTickCount() - s_phase_start_tick);
    int lit_count = (int)((elapsed * LEDS_RING_COUNT) / SHUTDOWN_PRIMING_DURATION_MS);
    if (lit_count > LEDS_RING_COUNT) lit_count = LEDS_RING_COUNT;

    float b = SHUTDOWN_PRIMING_BRIGHTNESS;
    for (int i = 0; i < LEDS_RING_COUNT; i++) {
        if (i < lit_count) {
            led_strip_set_pixel(s_ring, i,
                scale_u8(VOL_R, b), scale_u8(VOL_G, b), scale_u8(VOL_B, b));
        } else {
            led_strip_set_pixel(s_ring, i, 0, 0, 0);
        }
    }
}

// Shutdown fade: 12 LEDs at half brightness × fade envelope (1 → 0 over
// SHUTDOWN_FADE_OUT_MS). Same warm yellow color as priming.
static void render_shutdown_fade(float fade) {
    float b = SHUTDOWN_PRIMING_BRIGHTNESS * fade;
    for (int i = 0; i < LEDS_RING_COUNT; i++) {
        led_strip_set_pixel(s_ring, i,
            scale_u8(VOL_R, b), scale_u8(VOL_G, b), scale_u8(VOL_B, b));
    }
}

// Animated states need a fresh frame every tick (fade envelopes, breath
// pulse, fill animation). Static states are visually constant and only
// need to be pushed when something changes — the dirty flag handles
// those. Keeping the data line silent between meaningful frames
// massively reduces the audible noise the WS2812 800 kHz signalling
// otherwise couples into the amp.
static bool ring_state_is_animated(ring_state_t s) {
    switch (s) {
        case RING_OFF:               return false;   // black, doesn't change
        case RING_ERROR:             return false;   // static red pattern
        case RING_SHUTDOWN_FADE:     return !s_shutdown_fade_halted;  // fading then static
        case RING_BOOT_PREVIEW:
        case RING_VOLUME_SHOW:
        case RING_TRACK_SHOW:
        case RING_WEB_PULSE:
        case RING_SHUTDOWN_PRIMING:  return true;
    }
    return false;
}

static void render_ring(void) {
    bool animated = ring_state_is_animated(s_ring_state);
    // Skip the entire render+refresh if nothing visual has changed.
    // Animated states fall through and refresh every tick.
    if (!animated && !s_ring_dirty) return;

    switch (s_ring_state) {
        case RING_OFF:
            // led_strip_clear() also calls led_strip_refresh() internally,
            // so the all-zeros frame goes out exactly once per dirty cycle.
            led_strip_clear(s_ring);
            s_ring_dirty = false;
            return;
        case RING_ERROR:
            render_error();
            break;
        case RING_WEB_PULSE:
            render_web_pulse();
            break;
        case RING_BOOT_PREVIEW:
        case RING_VOLUME_SHOW:
            render_volume_bar(current_brightness());
            break;
        case RING_TRACK_SHOW:
            render_track_bar(current_brightness());
            break;
        case RING_SHUTDOWN_PRIMING:
            render_shutdown_priming();
            break;
        case RING_SHUTDOWN_FADE:
            render_shutdown_fade(current_brightness());
            break;
    }
    led_strip_refresh(s_ring);
    s_ring_dirty = false;
}

// Debug LED: precedence is
//   ring-in-ERROR > DEBUG_SHUTDOWN_ACTIVE > DEBUG_READY_BURST > DEBUG_OFF.
// Error mirror uses solid red. Shutdown uses dim white. Ready-burst uses
// dim green for 1 s. Otherwise off. Only refreshes on state change to
// avoid hammering RMT every tick.
#define DEBUG_SHUTDOWN_R   48
#define DEBUG_SHUTDOWN_G   48
#define DEBUG_SHUTDOWN_B   48   // dim white
static void render_debug(void) {
    uint8_t r = 0, g = 0, b = 0;

    if (s_ring_state == RING_ERROR) {
        r = ERR_R; g = ERR_G; b = ERR_B;
    } else if (s_debug_state == DEBUG_SHUTDOWN_ACTIVE) {
        r = DEBUG_SHUTDOWN_R; g = DEBUG_SHUTDOWN_G; b = DEBUG_SHUTDOWN_B;
    } else if (s_debug_state == DEBUG_READY_BURST) {
        uint32_t elapsed = pdTICKS_TO_MS(xTaskGetTickCount() - s_debug_start_tick);
        if (elapsed < DEBUG_READY_BURST_MS) {
            r = DEBUG_READY_R; g = DEBUG_READY_G; b = DEBUG_READY_B;
        } else {
            s_debug_state = DEBUG_OFF;
            s_debug_dirty = true;  // force one more refresh to clear the pixel
        }
    }

    // Cache the last pixel to avoid a refresh every tick. The debug LED is
    // static most of the time — no need to spam the RMT peripheral.
    static uint8_t last_r = 0xFF, last_g = 0xFF, last_b = 0xFF;
    if (s_debug_dirty || r != last_r || g != last_g || b != last_b) {
        led_strip_set_pixel(s_debug, 0, r, g, b);
        led_strip_refresh(s_debug);
        last_r = r; last_g = g; last_b = b;
        s_debug_dirty = false;
    }
}

// --------------------------- message dispatch ---------------------------

// NVS-backed brightness. Saves are immediate (no debounce) — brightness
// changes are rare and user-initiated, not rapid like encoder rotations.
// If that changes (e.g. a continuous slider in the web UI), add a
// FreeRTOS-timer debounce the same way playback does for volume.
static void save_max_brightness_to_nvs(uint8_t pct) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(LEDS_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) { ESP_LOGW(TAG, "nvs_open: %s", esp_err_to_name(err)); return; }
    err = nvs_set_u8(h, LEDS_NVS_KEY_MAX_BRIGHTNESS, pct);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved max brightness=%u%% to NVS", (unsigned)pct);
    } else {
        ESP_LOGW(TAG, "nvs_set led_max: %s", esp_err_to_name(err));
    }
}

// Trigger the debug-LED green burst. Ignored if the ring has already
// latched into error state, so a troubled boot doesn't get a misleading
// green celebration on the debug LED.
static void handle_system_ready(void) {
    if (s_ring_state == RING_ERROR) {
        ESP_LOGI(TAG, "system ready arrived, but ring is in ERROR state — skipping debug burst");
        return;
    }
    ESP_LOGI(TAG, "system ready — debug LED green burst for %d ms", DEBUG_READY_BURST_MS);
    s_debug_state      = DEBUG_READY_BURST;
    s_debug_start_tick = xTaskGetTickCount();
    s_debug_dirty      = true;
}

static void handle_set_max_brightness(uint8_t pct) {
    if (pct > 100) pct = 100;
    if (pct == s_max_brightness_percent) return;
    ESP_LOGI(TAG, "max brightness %u%% -> %u%%",
             (unsigned)s_max_brightness_percent, (unsigned)pct);
    s_max_brightness_percent = pct;
    save_max_brightness_to_nvs(pct);
    s_ring_dirty = true;   // re-render with new cap (matters for ERROR's static frame)
}

static void on_msg(const msg_t *m) {
    switch (m->kind) {
        case MSG_TEST_BLINK:
            // Legacy Phase 0 smoke test — drive boot preview at 50% as a
            // visible acknowledgement. Harmless if nobody ever publishes it.
            handle_boot_preview(50);
            break;
        case MSG_LED_BOOT_PREVIEW:
            handle_boot_preview(m->payload.volume.level);
            break;
        case MSG_LED_VOLUME_SHOW:
            handle_volume_show(m->payload.volume.level);
            break;
        case MSG_LED_TRACK_SHOW:
            handle_track_show(m->payload.track.track_index);
            break;
        case MSG_LED_WEB_MODE_PULSE:
            handle_web_mode_pulse();
            break;
        case MSG_LED_CLEAR:
            handle_clear();
            break;
        case MSG_LED_ERROR:
            handle_error(m->payload.error.code);
            break;
        case MSG_LED_SET_MAX_BRIGHTNESS:
            handle_set_max_brightness(m->payload.volume.level);
            break;
        case MSG_SYSTEM_READY:
            handle_system_ready();
            break;
        case MSG_SHUTDOWN_PRIMING:
            handle_shutdown_priming();
            break;
        case MSG_SHUTDOWN_PRIMING_CANCELLED:
            handle_shutdown_cancel();
            break;
        case MSG_ENC_HELD_5S:
        case MSG_IDLE_TIMEOUT:
            handle_shutdown_active();
            break;
        default:
            ESP_LOGD(TAG, "unexpected msg kind %d", (int)m->kind);
            break;
    }
}

// --------------------------- task body ---------------------------

static void leds_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, state=%s", state_name(s_ring_state));
    msg_t msg;
    for (;;) {
        // Short timeout so fades animate smoothly and the heartbeat pulses
        // even when the ring is idle.
        if (xQueueReceive(s_queue, &msg, pdMS_TO_TICKS(LEDS_TICK_MS)) == pdTRUE) {
            on_msg(&msg);
        }
        advance_phase_if_due();
        render_ring();
        render_debug();
    }
}

// --------------------------- hardware init ---------------------------

static esp_err_t init_strip(int gpio, int count, led_strip_handle_t *out) {
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = gpio,
        .max_leds       = count,
        .led_model      = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags = { .invert_out = false },
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src       = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,  // 10 MHz
        .flags = { .with_dma = false },
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, out);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "led_strip gpio=%d init: %s", gpio, esp_err_to_name(err));
        return err;
    }
    led_strip_clear(*out);
    return ESP_OK;
}

// --------------------------- public API ---------------------------

// Load the persisted max brightness. Silently falls back to the
// compile-time default if NVS isn't ready yet, the namespace doesn't
// exist, or the key isn't set (first boot).
static void load_max_brightness_from_nvs(void) {
    nvs_handle_t h;
    if (nvs_open(LEDS_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = LEDS_DEFAULT_MAX_BRIGHTNESS_PERCENT;
    if (nvs_get_u8(h, LEDS_NVS_KEY_MAX_BRIGHTNESS, &v) == ESP_OK) {
        if (v > 100) v = 100;
        s_max_brightness_percent = v;
        ESP_LOGI(TAG, "loaded max brightness=%u%% from NVS", (unsigned)v);
    }
    nvs_close(h);
}

uint8_t leds_get_max_brightness_percent(void) {
    // Single u8 read; atomic. Even if it races with a concurrent
    // write we get one clean value either way.
    return s_max_brightness_percent;
}

esp_err_t leds_start(void) {
    s_queue = xQueueCreate(LEDS_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    load_max_brightness_from_nvs();

    esp_err_t err = init_strip(PIN_LEDS_RING, LEDS_RING_COUNT, &s_ring);
    if (err != ESP_OK) return err;
    err = init_strip(PIN_LEDS_DEBUG, LEDS_DEBUG_COUNT, &s_debug);
    if (err != ESP_OK) return err;

    bus_subscribe(MSG_TEST_BLINK,              s_queue);
    bus_subscribe(MSG_LED_BOOT_PREVIEW,        s_queue);
    bus_subscribe(MSG_LED_VOLUME_SHOW,         s_queue);
    bus_subscribe(MSG_LED_TRACK_SHOW,          s_queue);
    bus_subscribe(MSG_LED_WEB_MODE_PULSE,      s_queue);
    bus_subscribe(MSG_LED_CLEAR,               s_queue);
    bus_subscribe(MSG_LED_ERROR,               s_queue);
    bus_subscribe(MSG_LED_SET_MAX_BRIGHTNESS,  s_queue);
    bus_subscribe(MSG_SYSTEM_READY,            s_queue);
    // Shutdown UX: ring reacts directly to the priming/commit signals
    // so the user gets visual feedback regardless of whether power/ is
    // still responsive. Priming can come from either the encoder hold
    // (controls/) or the idle watchdog (idle/); the ring doesn't care
    // which.
    bus_subscribe(MSG_SHUTDOWN_PRIMING,            s_queue);
    bus_subscribe(MSG_SHUTDOWN_PRIMING_CANCELLED,  s_queue);
    bus_subscribe(MSG_ENC_HELD_5S,                 s_queue);
    bus_subscribe(MSG_IDLE_TIMEOUT,                s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        leds_task, "leds_task", LEDS_TASK_STACK, NULL,
        LEDS_TASK_PRIO, NULL, LEDS_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
