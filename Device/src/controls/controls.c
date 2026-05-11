// controls.c — owns buttons + rotary encoder.
//
// Architecture note: this actor deviates slightly from the pure single-queue
// template because the upstream components (espressif/button, espressif/knob)
// deliver events via their own internal timer tasks. To serialize all state
// mutation on one task, we use a FreeRTOS queue set:
//
//   s_events_q   — internal hardware events posted from upstream callbacks
//   s_bus_q      — bus-subscribed messages (MSG_WEB_MODE_* for state gate)
//
// The controls task selects from both queues and dispatches. All s_*
// variables below are only touched by that task. Callbacks do nothing beyond
// xQueueSend(), keeping them short per the button lib's "no blocking" rule.

#include "controls.h"

#include "bus.h"
#include "messages.h"
#include "pins.h"
#include "power.h"  // power_keepalive_pulse_active() — see below

#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/timers.h"

#include "iot_button.h"
#include "button_gpio.h"
#include "iot_knob.h"

// --------------------------- configuration ---------------------------

#define CONTROLS_EVENTS_Q_DEPTH   16
#define CONTROLS_BUS_Q_DEPTH       4
#define CONTROLS_TASK_STACK     4096
#define CONTROLS_TASK_PRIO         5
#define CONTROLS_TASK_CORE         1

#define CHORD_HOLD_MS           5000
#define ENC_LONG_3S_MS          3000
#define ENC_LONG_5S_MS          5000

// EC11 encoders emit a quadrature event per half-step; two half-steps make
// one tactile detent. Accumulate raw events and emit one rotation per
// |accumulator| reaching this threshold. Tune if a different encoder is used.
#define KNOB_STEPS_PER_DETENT   2

static const char *TAG = "controls";

// --------------------------- internal event type ---------------------------

typedef enum {
    CE_BTN_NEXT_DOWN,   CE_BTN_NEXT_UP,   CE_BTN_NEXT_CLICK,
    CE_BTN_PREV_DOWN,   CE_BTN_PREV_UP,   CE_BTN_PREV_CLICK,
    CE_BTN_ENC_UP,
    CE_BTN_ENC_CLICK,
    CE_BTN_ENC_LONG_3S, CE_BTN_ENC_LONG_5S,
    CE_KNOB_LEFT,       CE_KNOB_RIGHT,
    CE_CHORD_TIMER,     // 5s software timer fired
} ctrl_event_kind_t;

typedef struct { ctrl_event_kind_t kind; } ctrl_event_t;

// --------------------------- actor state ---------------------------

typedef enum {
    CTRL_NORMAL,
    CTRL_LOCKED,     // web-management mode: only the chord exits
    CTRL_SHUTDOWN,   // shutdown sequence in progress; drop ALL input until power cuts
} ctrl_state_t;

static QueueHandle_t     s_events_q;
static QueueHandle_t     s_bus_q;
static QueueSetHandle_t  s_qset;
static TimerHandle_t     s_chord_timer;

static button_handle_t   s_btn_next;
static button_handle_t   s_btn_prev;
static button_handle_t   s_btn_enc;
static knob_handle_t     s_knob;

static ctrl_state_t s_state         = CTRL_NORMAL;
static bool         s_prev_down     = false;
static bool         s_next_down     = false;
static bool         s_chord_emitted = false;  // one chord event per sim-hold
static int8_t       s_knob_accum    = 0;      // half-step accumulator
static bool         s_enc_priming   = false;  // in 3s-5s shutdown-priming window

static const char *state_name(ctrl_state_t s) {
    switch (s) {
        case CTRL_NORMAL:   return "NORMAL";
        case CTRL_LOCKED:   return "LOCKED";
        case CTRL_SHUTDOWN: return "SHUTDOWN";
        default:            return "?";
    }
}

static void set_state(ctrl_state_t next) {
    if (next != s_state) {
        ESP_LOGI(TAG, "state %s -> %s", state_name(s_state), state_name(next));
        s_state = next;
    }
}

// --------------------------- callback → queue plumbing ---------------------------

static inline void post(ctrl_event_kind_t k) {
    ctrl_event_t ev = { .kind = k };
    // Callbacks run on the button/knob/timer daemon tasks. We just forward to
    // the actor task — no logging here to keep callbacks fast.
    xQueueSend(s_events_q, &ev, 0);
}

static void cb_btn_next_down (void *a, void *d) { (void)a;(void)d; post(CE_BTN_NEXT_DOWN ); }
static void cb_btn_next_up   (void *a, void *d) { (void)a;(void)d; post(CE_BTN_NEXT_UP   ); }
static void cb_btn_next_click(void *a, void *d) { (void)a;(void)d; post(CE_BTN_NEXT_CLICK); }
static void cb_btn_prev_down (void *a, void *d) { (void)a;(void)d; post(CE_BTN_PREV_DOWN ); }
static void cb_btn_prev_up   (void *a, void *d) { (void)a;(void)d; post(CE_BTN_PREV_UP   ); }
static void cb_btn_prev_click(void *a, void *d) { (void)a;(void)d; post(CE_BTN_PREV_CLICK); }
static void cb_btn_enc_up    (void *a, void *d) { (void)a;(void)d; post(CE_BTN_ENC_UP    ); }
static void cb_btn_enc_click (void *a, void *d) { (void)a;(void)d; post(CE_BTN_ENC_CLICK ); }
static void cb_btn_enc_3s    (void *a, void *d) { (void)a;(void)d; post(CE_BTN_ENC_LONG_3S); }
static void cb_btn_enc_5s    (void *a, void *d) { (void)a;(void)d; post(CE_BTN_ENC_LONG_5S); }
static void cb_knob_left     (void *a, void *d) { (void)a;(void)d; post(CE_KNOB_LEFT  ); }
static void cb_knob_right    (void *a, void *d) { (void)a;(void)d; post(CE_KNOB_RIGHT ); }

static void cb_chord_timer(TimerHandle_t t) { (void)t; post(CE_CHORD_TIMER); }

// --------------------------- publish helpers ---------------------------

// Temporary verbose publish logging for Phase 1 bring-up; demote to DEBUG
// once consumers are in place.
static void publish_simple(msg_kind_t k) {
    ESP_LOGI(TAG, "  -> publish kind=%d", (int)k);
    msg_t m = { .kind = k };
    bus_publish(&m);
}

static void publish_rotation(int8_t delta) {
    ESP_LOGI(TAG, "  -> publish MSG_ENC_ROTATED delta=%+d", (int)delta);
    msg_t m = { .kind = MSG_ENC_ROTATED };
    m.payload.rotation.delta = delta;
    bus_publish(&m);
}

// --------------------------- event handlers ---------------------------

// Temporary verbose logging for Phase 1 hardware bring-up. Once other actors
// actually subscribe to these kinds, demote to ESP_LOG_DEBUG to keep the
// runtime monitor output from being spammed on every click/rotate.
static const char *event_name(ctrl_event_kind_t k) {
    switch (k) {
        case CE_BTN_NEXT_DOWN:    return "NEXT_DOWN";
        case CE_BTN_NEXT_UP:      return "NEXT_UP";
        case CE_BTN_NEXT_CLICK:   return "NEXT_CLICK";
        case CE_BTN_PREV_DOWN:    return "PREV_DOWN";
        case CE_BTN_PREV_UP:      return "PREV_UP";
        case CE_BTN_PREV_CLICK:   return "PREV_CLICK";
        case CE_BTN_ENC_UP:       return "ENC_UP";
        case CE_BTN_ENC_CLICK:    return "ENC_CLICK";
        case CE_BTN_ENC_LONG_3S:  return "ENC_LONG_3S";
        case CE_BTN_ENC_LONG_5S:  return "ENC_LONG_5S";
        case CE_KNOB_LEFT:        return "KNOB_LEFT";
        case CE_KNOB_RIGHT:       return "KNOB_RIGHT";
        case CE_CHORD_TIMER:      return "CHORD_TIMER";
        default:                  return "?";
    }
}

static void handle_hw_event(const ctrl_event_t *ev) {
    // Once shutdown is in progress, every input is deliberately ignored so
    // stray button mashes or encoder bumps can't affect audio/playback
    // while state is being flushed and the DFR is asserting KEY. Suppress
    // the event log too — the monitor output stays clean during shutdown.
    if (s_state == CTRL_SHUTDOWN) return;

    ESP_LOGI(TAG, "ev=%s state=%s prev_down=%d next_down=%d",
             event_name(ev->kind), state_name(s_state),
             (int)s_prev_down, (int)s_next_down);
    switch (ev->kind) {
        // --- chord tracking (always active, regardless of locked state) ---
        case CE_BTN_NEXT_DOWN:
            s_next_down = true;
            s_chord_emitted = false;
            if (s_prev_down) xTimerReset(s_chord_timer, 0);
            break;
        case CE_BTN_PREV_DOWN:
            s_prev_down = true;
            s_chord_emitted = false;
            if (s_next_down) xTimerReset(s_chord_timer, 0);
            break;
        case CE_BTN_NEXT_UP:
            s_next_down = false;
            xTimerStop(s_chord_timer, 0);
            break;
        case CE_BTN_PREV_UP:
            s_prev_down = false;
            xTimerStop(s_chord_timer, 0);
            break;
        case CE_CHORD_TIMER:
            if (s_prev_down && s_next_down && !s_chord_emitted) {
                s_chord_emitted = true;
                ESP_LOGI(TAG, "chord: prev+next held 5s");
                publish_simple(MSG_CHORD_HELD_5S);
            }
            break;

        // --- buttons (gated by LOCKED) ---
        case CE_BTN_NEXT_CLICK:
            if (s_state == CTRL_NORMAL) publish_simple(MSG_BTN_NEXT_PRESSED);
            break;
        case CE_BTN_PREV_CLICK:
            if (s_state == CTRL_NORMAL) publish_simple(MSG_BTN_PREV_PRESSED);
            break;
        case CE_BTN_ENC_CLICK:
            // The encoder SW pin is wired in parallel to the DFR1026's
            // KEY pad (so the knob can power the device on from a
            // fully-off state). With no diode decoupling the two,
            // power/'s 100 ms keep-alive pulse on KEY also drives SW
            // low, and iot_button reports it as a real click. Drop the
            // event whenever a keep-alive pulse is in flight (or just
            // ended) — power.c sets a small post-pulse window around
            // its pulse that's wide enough to capture the
            // release-debounced CLICK event.
            if (power_keepalive_pulse_active()) {
                ESP_LOGD(TAG, "encoder click suppressed: keep-alive pulse phantom");
                break;
            }
            if (s_state == CTRL_NORMAL) publish_simple(MSG_ENC_SHORT_PRESS);
            break;

        // --- encoder shutdown path: always on, ignores LOCKED so users can ---
        // --- always power off. 3s enters the priming window, 5s commits    ---
        // --- to shutdown. Release between 3s and 5s publishes a cancel.    ---
        case CE_BTN_ENC_LONG_3S:
            s_enc_priming = true;
            publish_simple(MSG_SHUTDOWN_PRIMING);
            break;
        case CE_BTN_ENC_LONG_5S:
            s_enc_priming = false;  // moved past priming into commit
            publish_simple(MSG_ENC_HELD_5S);
            // Lock inputs immediately; no waiting for MSG_SHUTDOWN_GRACEFUL
            // to round-trip the bus. Any events already queued behind this
            // one will be dropped at the top of handle_hw_event.
            set_state(CTRL_SHUTDOWN);
            break;
        case CE_BTN_ENC_UP:
            if (s_enc_priming) {
                s_enc_priming = false;
                publish_simple(MSG_SHUTDOWN_PRIMING_CANCELLED);
            }
            break;

        // --- knob: accumulate half-steps, emit one click per detent ---
        case CE_KNOB_LEFT:
            if (--s_knob_accum <= -KNOB_STEPS_PER_DETENT) {
                s_knob_accum = 0;
                if (s_state == CTRL_NORMAL) publish_rotation(-1);
            }
            break;
        case CE_KNOB_RIGHT:
            if (++s_knob_accum >= KNOB_STEPS_PER_DETENT) {
                s_knob_accum = 0;
                if (s_state == CTRL_NORMAL) publish_rotation(+1);
            }
            break;
    }
}

static void handle_bus_message(const msg_t *m) {
    switch (m->kind) {
        case MSG_WEB_MODE_ENTERED:
            // Don't downgrade SHUTDOWN to LOCKED — once shutting down, stay.
            if (s_state != CTRL_SHUTDOWN) set_state(CTRL_LOCKED);
            break;
        case MSG_WEB_MODE_EXITED:
            if (s_state != CTRL_SHUTDOWN) set_state(CTRL_NORMAL);
            break;
        case MSG_SHUTDOWN_GRACEFUL:
            // Cover paths where shutdown is triggered by something other
            // than our own 5s hold (e.g. a future low-battery or web-UI
            // shutdown command). Redundant with the CE_BTN_ENC_LONG_5S
            // self-transition but harmless since set_state is idempotent.
            set_state(CTRL_SHUTDOWN);
            break;
        default: /* ignore */ break;
    }
}

// --------------------------- task body ---------------------------

static void controls_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, state=%s", state_name(s_state));
    for (;;) {
        QueueSetMemberHandle_t q = xQueueSelectFromSet(s_qset, portMAX_DELAY);
        if (q == s_events_q) {
            ctrl_event_t ev;
            if (xQueueReceive(s_events_q, &ev, 0) == pdTRUE) {
                handle_hw_event(&ev);
            }
        } else if (q == s_bus_q) {
            msg_t m;
            if (xQueueReceive(s_bus_q, &m, 0) == pdTRUE) {
                handle_bus_message(&m);
            }
        }
    }
}

// --------------------------- hardware init ---------------------------

static esp_err_t make_button(int gpio, button_handle_t *out) {
    const button_config_t cfg = { 0 };  // defaults: 50ms debounce, 1500ms long-press
    const button_gpio_config_t gpio_cfg = {
        .gpio_num = gpio,
        .active_level = 0,       // button wires pin to GND
        .enable_power_save = false,
    };
    return iot_button_new_gpio_device(&cfg, &gpio_cfg, out);
}

static esp_err_t init_buttons(void) {
    ESP_RETURN_ON_ERROR(make_button(PIN_BTN_NEXT, &s_btn_next), TAG, "btn_next");
    ESP_RETURN_ON_ERROR(make_button(PIN_BTN_PREV, &s_btn_prev), TAG, "btn_prev");
    ESP_RETURN_ON_ERROR(make_button(PIN_ENC_BTN,  &s_btn_enc ), TAG, "btn_enc");

    iot_button_register_cb(s_btn_next, BUTTON_PRESS_DOWN,   NULL, cb_btn_next_down,  NULL);
    iot_button_register_cb(s_btn_next, BUTTON_PRESS_UP,     NULL, cb_btn_next_up,    NULL);
    iot_button_register_cb(s_btn_next, BUTTON_SINGLE_CLICK, NULL, cb_btn_next_click, NULL);

    iot_button_register_cb(s_btn_prev, BUTTON_PRESS_DOWN,   NULL, cb_btn_prev_down,  NULL);
    iot_button_register_cb(s_btn_prev, BUTTON_PRESS_UP,     NULL, cb_btn_prev_up,    NULL);
    iot_button_register_cb(s_btn_prev, BUTTON_SINGLE_CLICK, NULL, cb_btn_prev_click, NULL);

    iot_button_register_cb(s_btn_enc, BUTTON_PRESS_UP,     NULL, cb_btn_enc_up,    NULL);
    iot_button_register_cb(s_btn_enc, BUTTON_SINGLE_CLICK, NULL, cb_btn_enc_click, NULL);
    // Two long-press thresholds on the encoder: 3 s primes the shutdown
    // animation, 5 s commits. 10 s is deliberately not registered — the
    // DFR1026 handles the hard-cut in hardware if the user keeps holding.
    button_event_args_t arg3 = { .long_press = { .press_time = ENC_LONG_3S_MS } };
    button_event_args_t arg5 = { .long_press = { .press_time = ENC_LONG_5S_MS } };
    iot_button_register_cb(s_btn_enc, BUTTON_LONG_PRESS_START, &arg3, cb_btn_enc_3s, NULL);
    iot_button_register_cb(s_btn_enc, BUTTON_LONG_PRESS_START, &arg5, cb_btn_enc_5s, NULL);

    return ESP_OK;
}

static esp_err_t init_knob(void) {
    knob_config_t cfg = {
        .default_direction = 0,
        .gpio_encoder_a    = PIN_ENC_A,
        .gpio_encoder_b    = PIN_ENC_B,
    };
    s_knob = iot_knob_create(&cfg);
    if (!s_knob) return ESP_FAIL;
    iot_knob_register_cb(s_knob, KNOB_LEFT,  cb_knob_left,  NULL);
    iot_knob_register_cb(s_knob, KNOB_RIGHT, cb_knob_right, NULL);
    return ESP_OK;
}

// --------------------------- public start ---------------------------

esp_err_t controls_start(void) {
    s_events_q = xQueueCreate(CONTROLS_EVENTS_Q_DEPTH, sizeof(ctrl_event_t));
    s_bus_q    = xQueueCreate(CONTROLS_BUS_Q_DEPTH,    sizeof(msg_t));
    if (!s_events_q || !s_bus_q) return ESP_ERR_NO_MEM;

    s_qset = xQueueCreateSet(CONTROLS_EVENTS_Q_DEPTH + CONTROLS_BUS_Q_DEPTH);
    if (!s_qset) return ESP_ERR_NO_MEM;
    xQueueAddToSet(s_events_q, s_qset);
    xQueueAddToSet(s_bus_q,    s_qset);

    s_chord_timer = xTimerCreate("ctrl_chord",
                                 pdMS_TO_TICKS(CHORD_HOLD_MS),
                                 pdFALSE, NULL, cb_chord_timer);
    if (!s_chord_timer) return ESP_ERR_NO_MEM;

    esp_err_t err = init_buttons();
    if (err != ESP_OK) { ESP_LOGE(TAG, "button init: %s", esp_err_to_name(err)); return err; }
    err = init_knob();
    if (err != ESP_OK) { ESP_LOGE(TAG, "knob init: %s",   esp_err_to_name(err)); return err; }

    bus_subscribe(MSG_WEB_MODE_ENTERED,  s_bus_q);
    bus_subscribe(MSG_WEB_MODE_EXITED,   s_bus_q);
    bus_subscribe(MSG_SHUTDOWN_GRACEFUL, s_bus_q);

    BaseType_t ok = xTaskCreatePinnedToCore(
        controls_task, "controls_task", CONTROLS_TASK_STACK, NULL,
        CONTROLS_TASK_PRIO, NULL, CONTROLS_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
