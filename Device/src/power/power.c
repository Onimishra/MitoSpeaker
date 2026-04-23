// power.c — owns the graceful-shutdown sequence.
//
// Wakes up on MSG_ENC_HELD_5S, orchestrates the tear-down so durable
// state reaches SD / NVS, then drives PIN_POWER_KEY low for ~10 s which
// emulates a long-press of the DFR1026's KEY input and causes the DFR
// to cut its 5 V output.
//
// No battery monitoring yet — the DFR1026 doesn't expose battery voltage
// to the MCU, and the production build will add an external voltage
// divider from battery+ into PIN_BATTERY_ADC. When that hardware exists,
// extend this actor to periodically sample the ADC and publish a
// battery-level message so the UI / playback logic can react to low
// battery (dim the ring, etc.).
//
// Coded blind (no DFR board in hand yet) and will be verified via log
// trace on the bench. The KEY signalling is assumed active-low (pulling
// the pin low = button press on the DFR). If the real board polarity is
// inverted, flip PIN_POWER_KEY_ACTIVE_LEVEL below.

#include "power.h"

#include "bus.h"
#include "messages.h"
#include "pins.h"

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

// --------------------------- configuration ---------------------------

#define POWER_QUEUE_DEPTH          4
#define POWER_TASK_STACK        3072
#define POWER_TASK_PRIO            3   // low — the actor is mostly idle
#define POWER_TASK_CORE            1

// Give actors a moment to handle MSG_SHUTDOWN_GRACEFUL + MSG_AUDIO_STOP
// and hit SD / NVS before we start pulling KEY. Storage / playback both
// run writes asynchronously so this is a settling window, not a sync.
#define SHUTDOWN_SETTLE_MS       1500

// How long to assert KEY. The DFR spec says ≥10 s long-press → power off.
// We overshoot slightly so we're safely past the threshold even with
// board-to-board timing variation.
#define KEY_ASSERT_MS           11000

// DFR1026's KEY pin emulates a physical button to ground. Drive low to
// "press", release to high. If a production board turns out to be wired
// differently, flip this constant rather than rewriting the logic.
#define PIN_POWER_KEY_ACTIVE_LEVEL    0
#define PIN_POWER_KEY_RELEASED_LEVEL  1

static const char *TAG = "power";

// --------------------------- state ---------------------------

typedef enum {
    POWER_IDLE,
    POWER_SHUTTING_DOWN,   // tear-down is running; a second 5s trigger is a no-op
} power_state_t;

static QueueHandle_t s_queue;
static power_state_t s_state = POWER_IDLE;

// --------------------------- shutdown sequence ---------------------------

static void publish_simple(msg_kind_t k) {
    msg_t m = { .kind = k };
    bus_publish(&m);
}

static void do_graceful_shutdown(void) {
    if (s_state == POWER_SHUTTING_DOWN) {
        ESP_LOGI(TAG, "shutdown already in progress; ignoring duplicate trigger");
        return;
    }
    s_state = POWER_SHUTTING_DOWN;
    ESP_LOGI(TAG, "graceful shutdown initiated");

    // Tell the rest of the system to flush durable state. Playback will
    // save playback_state and force its volume-debounce save; anyone else
    // who cares about this trigger subscribes to it.
    publish_simple(MSG_SHUTDOWN_GRACEFUL);

    // Stop audio so the amp quiets at the same time the ring starts its
    // fade-to-black (leds/ independently reacts to MSG_ENC_HELD_5S, which
    // was published just before this actor ran).
    publish_simple(MSG_AUDIO_STOP);

    // Settle — storage task drains its save queue, audio's flush-to-silence
    // runs, NVS commit lands. ~1.5 s is comfortable without being annoying.
    vTaskDelay(pdMS_TO_TICKS(SHUTDOWN_SETTLE_MS));

    // Assert KEY. Emulates a user holding the DFR's power button.
    ESP_LOGI(TAG, "asserting KEY (GPIO %d active=%d) for %d ms",
             PIN_POWER_KEY, PIN_POWER_KEY_ACTIVE_LEVEL, KEY_ASSERT_MS);
    gpio_set_level(PIN_POWER_KEY, PIN_POWER_KEY_ACTIVE_LEVEL);

    vTaskDelay(pdMS_TO_TICKS(KEY_ASSERT_MS));

    // If we reach here, the DFR didn't cut power — the KEY assertion
    // didn't take. Release and log loudly. In production this should be
    // nearly unreachable; useful only during bring-up without the DFR.
    gpio_set_level(PIN_POWER_KEY, PIN_POWER_KEY_RELEASED_LEVEL);
    ESP_LOGW(TAG, "still alive %d ms after KEY asserted — power board didn't cut",
             KEY_ASSERT_MS);
    // Leave s_state = POWER_SHUTTING_DOWN; we don't re-enable normal ops
    // because the state on SD is already finalized as "we were shutting
    // down". A power-cycle is the cleanest recovery.
}

// --------------------------- task body ---------------------------

static void power_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, PIN_POWER_KEY=GPIO %d (released high)", PIN_POWER_KEY);
    msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) continue;
        switch (msg.kind) {
            case MSG_ENC_HELD_5S:
                do_graceful_shutdown();
                break;
            default:
                ESP_LOGD(TAG, "unexpected msg kind %d", (int)msg.kind);
                break;
        }
    }
}

// --------------------------- public start ---------------------------

esp_err_t power_start(void) {
    s_queue = xQueueCreate(POWER_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    // Configure KEY as a standard push-pull output, released high by
    // default so we aren't accidentally asserting "power off" at boot.
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_POWER_KEY,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config KEY: %s", esp_err_to_name(err));
        return err;
    }
    gpio_set_level(PIN_POWER_KEY, PIN_POWER_KEY_RELEASED_LEVEL);

    bus_subscribe(MSG_ENC_HELD_5S, s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        power_task, "power_task", POWER_TASK_STACK, NULL,
        POWER_TASK_PRIO, NULL, POWER_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
