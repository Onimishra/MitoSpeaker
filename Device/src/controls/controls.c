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
#define ENC_LONG_5S_MS          5000
#define ENC_LONG_10S_MS        10000

// EC11 encoders emit a quadrature event per half-step; two half-steps make
// one tactile detent. Accumulate raw events and emit one rotation per
// |accumulator| reaching this threshold. Tune if a different encoder is used.
#define KNOB_STEPS_PER_DETENT   2

static const char *TAG = "controls";

// --------------------------- internal event type ---------------------------

typedef enum {
    CE_BTN_NEXT_DOWN,   CE_BTN_NEXT_UP,   CE_BTN_NEXT_CLICK,
    CE_BTN_PREV_DOWN,   CE_BTN_PREV_UP,   CE_BTN_PREV_CLICK,
    CE_BTN_ENC_CLICK,
    CE_BTN_ENC_LONG_5S, CE_BTN_ENC_LONG_10S,
    CE_KNOB_LEFT,       CE_KNOB_RIGHT,
    CE_CHORD_TIMER,     // 5s software timer fired
} ctrl_event_kind_t;

typedef struct { ctrl_event_kind_t kind; } ctrl_event_t;

// --------------------------- actor state ---------------------------

typedef enum {
    CTRL_NORMAL,
    CTRL_LOCKED,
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

static const char *state_name(ctrl_state_t s) {
    switch (s) {
        case CTRL_NORMAL: return "NORMAL";
        case CTRL_LOCKED: return "LOCKED";
        default:          return "?";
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
static void cb_btn_enc_click (void *a, void *d) { (void)a;(void)d; post(CE_BTN_ENC_CLICK ); }
static void cb_btn_enc_5s    (void *a, void *d) { (void)a;(void)d; post(CE_BTN_ENC_LONG_5S ); }
static void cb_btn_enc_10s   (void *a, void *d) { (void)a;(void)d; post(CE_BTN_ENC_LONG_10S); }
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
        case CE_BTN_ENC_CLICK:    return "ENC_CLICK";
        case CE_BTN_ENC_LONG_5S:  return "ENC_LONG_5S";
        case CE_BTN_ENC_LONG_10S: return "ENC_LONG_10S";
        case CE_KNOB_LEFT:        return "KNOB_LEFT";
        case CE_KNOB_RIGHT:       return "KNOB_RIGHT";
        case CE_CHORD_TIMER:      return "CHORD_TIMER";
        default:                  return "?";
    }
}

static void handle_hw_event(const ctrl_event_t *ev) {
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
            if (s_state == CTRL_NORMAL) publish_simple(MSG_ENC_SHORT_PRESS);
            break;

        // --- encoder long-press: always on (graceful + emergency shutdown) ---
        case CE_BTN_ENC_LONG_5S:
            publish_simple(MSG_ENC_HELD_5S);
            break;
        case CE_BTN_ENC_LONG_10S:
            publish_simple(MSG_ENC_HELD_10S);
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
        case MSG_WEB_MODE_ENTERED: set_state(CTRL_LOCKED); break;
        case MSG_WEB_MODE_EXITED:  set_state(CTRL_NORMAL); break;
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

    iot_button_register_cb(s_btn_enc, BUTTON_SINGLE_CLICK, NULL, cb_btn_enc_click, NULL);
    button_event_args_t arg5  = { .long_press = { .press_time = ENC_LONG_5S_MS  } };
    button_event_args_t arg10 = { .long_press = { .press_time = ENC_LONG_10S_MS } };
    iot_button_register_cb(s_btn_enc, BUTTON_LONG_PRESS_START, &arg5,  cb_btn_enc_5s,  NULL);
    iot_button_register_cb(s_btn_enc, BUTTON_LONG_PRESS_START, &arg10, cb_btn_enc_10s, NULL);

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

    bus_subscribe(MSG_WEB_MODE_ENTERED, s_bus_q);
    bus_subscribe(MSG_WEB_MODE_EXITED,  s_bus_q);

    BaseType_t ok = xTaskCreatePinnedToCore(
        controls_task, "controls_task", CONTROLS_TASK_STACK, NULL,
        CONTROLS_TASK_PRIO, NULL, CONTROLS_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
