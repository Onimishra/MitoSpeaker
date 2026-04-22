// leds.c — first real actor in the firmware, and the canonical template for
// the actor pattern described in ARCHITECTURE.md.
//
// When adding a new actor, copy this file's structure:
//   1. File-scope static state; nothing else touches it.
//   2. One FreeRTOS task, one input queue, one state enum, one dispatcher.
//   3. Per-message handler functions do the work. Task just routes.
//   4. *_start() creates the queue, initializes the owned hardware, subscribes
//      to message kinds on the bus, and starts the task.
//   5. No direct calls from outside — the only way to affect this actor is to
//      publish a message it subscribes to.
//
// Phase 0: the actor only handles MSG_TEST_BLINK; later phases add volume /
// track / web-mode animations per the LED spec in AGENTS.md.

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

// --------------------------- configuration ---------------------------

// Pin comes from include/pins.h. DevKitC-1 has a single on-board WS2812;
// final external ring will have more, update LEDS_COUNT when wired.
#define LEDS_GPIO            PIN_LEDS
#define LEDS_COUNT           1

#define LEDS_QUEUE_DEPTH     8
#define LEDS_TASK_STACK      3072
#define LEDS_TASK_PRIO       4
#define LEDS_TASK_CORE       0

static const char *TAG = "leds";

// --------------------------- state ---------------------------

typedef enum {
    LEDS_STATE_IDLE,
    LEDS_STATE_SHOWING_TEST,
    // Later: LEDS_STATE_VOLUME, LEDS_STATE_TRACK, LEDS_STATE_WEB_MODE
} leds_state_t;

static QueueHandle_t     s_queue;
static led_strip_handle_t s_strip;
static leds_state_t      s_state = LEDS_STATE_IDLE;

static const char *state_name(leds_state_t s) {
    switch (s) {
        case LEDS_STATE_IDLE:         return "IDLE";
        case LEDS_STATE_SHOWING_TEST: return "SHOWING_TEST";
        default:                      return "?";
    }
}

static void set_state(leds_state_t next) {
    if (next != s_state) {
        ESP_LOGI(TAG, "state %s -> %s", state_name(s_state), state_name(next));
        s_state = next;
    }
}

// --------------------------- handlers ---------------------------

static void handle_test_blink(const msg_t *m) {
    (void)m;
    ESP_LOGI(TAG, "MSG_TEST_BLINK received");
    set_state(LEDS_STATE_SHOWING_TEST);
    // Three slow green blinks — visually unambiguous for the Phase 0 smoke test.
    for (int i = 0; i < 3; i++) {
        ESP_ERROR_CHECK(led_strip_set_pixel(s_strip, 0, 0, 48, 0));
        ESP_ERROR_CHECK(led_strip_refresh(s_strip));
        vTaskDelay(pdMS_TO_TICKS(200));
        ESP_ERROR_CHECK(led_strip_clear(s_strip));
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    set_state(LEDS_STATE_IDLE);
}

// --------------------------- task body ---------------------------

static void leds_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, initial state=%s", state_name(s_state));
    msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) continue;
        switch (msg.kind) {
            case MSG_TEST_BLINK:
                handle_test_blink(&msg);
                break;
            // Phase 5 hooks — left unhandled today.
            case MSG_LED_VOLUME_SHOW:
            case MSG_LED_TRACK_SHOW:
            case MSG_LED_WEB_MODE_PULSE:
            case MSG_LED_CLEAR:
                ESP_LOGD(TAG, "msg kind %d queued but handler not implemented yet",
                         (int)msg.kind);
                break;
            default:
                ESP_LOGW(TAG, "unexpected msg kind %d", (int)msg.kind);
                break;
        }
    }
}

// --------------------------- public API ---------------------------

esp_err_t leds_start(void) {
    s_queue = xQueueCreate(LEDS_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) {
        ESP_LOGE(TAG, "queue alloc failed");
        return ESP_ERR_NO_MEM;
    }

    led_strip_config_t strip_cfg = {
        .strip_gpio_num = LEDS_GPIO,
        .max_leds       = LEDS_COUNT,
        .led_model      = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags = { .invert_out = false },
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src       = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,  // 10 MHz
        .flags = { .with_dma = false },
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "led_strip init failed: %s", esp_err_to_name(err));
        return err;
    }
    led_strip_clear(s_strip);

    // Subscribe to messages this actor cares about. Later phases extend.
    bus_subscribe(MSG_TEST_BLINK,         s_queue);
    bus_subscribe(MSG_LED_VOLUME_SHOW,    s_queue);
    bus_subscribe(MSG_LED_TRACK_SHOW,     s_queue);
    bus_subscribe(MSG_LED_WEB_MODE_PULSE, s_queue);
    bus_subscribe(MSG_LED_CLEAR,          s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        leds_task, "leds_task", LEDS_TASK_STACK, NULL,
        LEDS_TASK_PRIO, NULL, LEDS_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
