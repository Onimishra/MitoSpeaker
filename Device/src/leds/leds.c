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

#include "led_strip.h"

#include <math.h>
#include <string.h>

// --------------------------- configuration ---------------------------

#define LEDS_QUEUE_DEPTH          8
#define LEDS_TASK_STACK        4096
#define LEDS_TASK_PRIO            4
#define LEDS_TASK_CORE            0
#define LEDS_TICK_MS             30   // ~33 Hz

// Animation timing.
#define BOOT_FADE_IN_MS         500
#define BOOT_HOLD_MS           3000
#define BOOT_FADE_OUT_MS        500
#define VOLUME_HOLD_MS         3000
#define VOLUME_FADE_OUT_MS      500
#define TRACK_HOLD_MS          5000
#define TRACK_FADE_OUT_MS       500
#define WEB_PULSE_PERIOD_MS    2000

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

// Debug heartbeat.
#define HEARTBEAT_PERIOD_MS   1000
#define HEARTBEAT_ON_MS        100
#define HEARTBEAT_R            16
#define HEARTBEAT_G            16
#define HEARTBEAT_B            16   // dim white

static const char *TAG = "leds";

// --------------------------- state ---------------------------

typedef enum {
    RING_OFF,
    RING_BOOT_PREVIEW,
    RING_VOLUME_SHOW,
    RING_TRACK_SHOW,
    RING_WEB_PULSE,
    RING_ERROR,    // latched
} ring_state_t;

typedef enum {
    PHASE_FADE_IN,
    PHASE_HOLD,
    PHASE_FADE_OUT,
} phase_t;

// Each state's priority for preemption. Higher number wins.
static int ring_priority(ring_state_t s) {
    switch (s) {
        case RING_OFF:           return 0;
        case RING_BOOT_PREVIEW:  return 1;
        case RING_TRACK_SHOW:    return 2;
        case RING_VOLUME_SHOW:   return 3;
        case RING_WEB_PULSE:     return 4;
        case RING_ERROR:         return 5;
    }
    return 0;
}

static QueueHandle_t     s_queue;
static led_strip_handle_t s_ring;
static led_strip_handle_t s_debug;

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

static const char *state_name(ring_state_t s) {
    switch (s) {
        case RING_OFF:          return "OFF";
        case RING_BOOT_PREVIEW: return "BOOT_PREVIEW";
        case RING_VOLUME_SHOW:  return "VOLUME_SHOW";
        case RING_TRACK_SHOW:   return "TRACK_SHOW";
        case RING_WEB_PULSE:    return "WEB_PULSE";
        case RING_ERROR:        return "ERROR";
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
    }
}

static void handle_clear(void) {
    // No-op in error state (latched).
    if (s_ring_state == RING_ERROR) return;
    ESP_LOGI(TAG, "ring %s -> OFF", state_name(s_ring_state));
    s_ring_state = RING_OFF;
}

static void handle_error(uint8_t code) {
    if (code < 1 || code > LEDS_RING_COUNT) {
        ESP_LOGW(TAG, "error code %u out of range, clamping", (unsigned)code);
        code = (code == 0) ? 1 : LEDS_RING_COUNT;
    }
    s_error_code = code;
    ESP_LOGE(TAG, "entering ERROR state (code %u, latched until reboot)", (unsigned)code);
    s_ring_state = RING_ERROR;  // skip priority check; error wins unconditionally
}

// --------------------------- animation ticking ---------------------------

static void advance_phase_if_due(void) {
    if (s_ring_state == RING_OFF || s_ring_state == RING_ERROR ||
        s_ring_state == RING_WEB_PULSE) {
        return;  // these states are continuous or done-until-preemption
    }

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
            ESP_LOGI(TAG, "ring %s -> OFF", state_name(s_ring_state));
            s_ring_state = RING_OFF;
            break;
    }
    s_phase_start_tick = xTaskGetTickCount();
}

// Returns [0.0, 1.0] representing the current brightness envelope for the
// active animation (fade-in goes 0→1, hold stays 1, fade-out goes 1→0).
static float current_brightness(void) {
    if (s_ring_state == RING_OFF || s_ring_state == RING_ERROR) return 1.0f;
    uint32_t elapsed = pdTICKS_TO_MS(xTaskGetTickCount() - s_phase_start_tick);
    if (elapsed >= s_phase_duration_ms) return (s_phase == PHASE_FADE_OUT) ? 0.0f : 1.0f;
    float f = (float)elapsed / (float)s_phase_duration_ms;
    switch (s_phase) {
        case PHASE_FADE_IN:  return f;
        case PHASE_HOLD:     return 1.0f;
        case PHASE_FADE_OUT: return 1.0f - f;
    }
    return 1.0f;
}

// --------------------------- rendering ---------------------------

static inline uint8_t scale_u8(uint8_t v, float f) {
    float r = (float)v * f;
    if (r < 0) r = 0; if (r > 255) r = 255;
    return (uint8_t)r;
}

static void render_volume_bar(float fade) {
    // See AGENTS.md: position = ceil(volume * 24 / 100), full LEDs = pos/2,
    // half LED if pos is odd. Ensures any non-zero volume shows >= half LED.
    int position = (s_volume_percent == 0)
                   ? 0
                   : (int)(((uint32_t)s_volume_percent * 24u + 99u) / 100u);
    if (position > 24) position = 24;
    int num_full = position / 2;
    bool has_half = (position % 2) == 1;

    for (int i = 0; i < LEDS_RING_COUNT; i++) {
        float b = 0.0f;
        if (i < num_full)            b = fade;
        else if (i == num_full && has_half) b = fade * 0.5f;
        led_strip_set_pixel(s_ring, i,
            scale_u8(VOL_R, b), scale_u8(VOL_G, b), scale_u8(VOL_B, b));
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

static void render_ring(void) {
    switch (s_ring_state) {
        case RING_OFF:
            led_strip_clear(s_ring);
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
    }
    led_strip_refresh(s_ring);
}

static void render_debug(void) {
    // Mirror error: solid red overrides heartbeat so a dev sees the error
    // even if the ring cable is unplugged.
    if (s_ring_state == RING_ERROR) {
        led_strip_set_pixel(s_debug, 0, ERR_R, ERR_G, ERR_B);
        led_strip_refresh(s_debug);
        return;
    }

    // 1 Hz heartbeat: 100 ms on, 900 ms off.
    uint32_t ms_in_period = pdTICKS_TO_MS(xTaskGetTickCount()) % HEARTBEAT_PERIOD_MS;
    bool on = ms_in_period < HEARTBEAT_ON_MS;
    led_strip_set_pixel(s_debug, 0,
        on ? HEARTBEAT_R : 0, on ? HEARTBEAT_G : 0, on ? HEARTBEAT_B : 0);
    led_strip_refresh(s_debug);
}

// --------------------------- message dispatch ---------------------------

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

esp_err_t leds_start(void) {
    s_queue = xQueueCreate(LEDS_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    esp_err_t err = init_strip(PIN_LEDS_RING, LEDS_RING_COUNT, &s_ring);
    if (err != ESP_OK) return err;
    err = init_strip(PIN_LEDS_DEBUG, LEDS_DEBUG_COUNT, &s_debug);
    if (err != ESP_OK) return err;

    bus_subscribe(MSG_TEST_BLINK,         s_queue);
    bus_subscribe(MSG_LED_BOOT_PREVIEW,   s_queue);
    bus_subscribe(MSG_LED_VOLUME_SHOW,    s_queue);
    bus_subscribe(MSG_LED_TRACK_SHOW,     s_queue);
    bus_subscribe(MSG_LED_WEB_MODE_PULSE, s_queue);
    bus_subscribe(MSG_LED_CLEAR,          s_queue);
    bus_subscribe(MSG_LED_ERROR,          s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        leds_task, "leds_task", LEDS_TASK_STACK, NULL,
        LEDS_TASK_PRIO, NULL, LEDS_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
