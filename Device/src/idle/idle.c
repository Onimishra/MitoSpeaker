// idle.c — see idle.h for scope.
//
// Design:
//   - Single actor task, queue depth big enough to absorb bursty
//     activity events without dropping (position ticks fire every
//     ~100 ms during playback).
//   - Task does `xQueueReceive` with a short timeout so it can
//     both react to bus messages AND poll the activity timer
//     independently.
//   - Activity = any of: audio progress ticks, button presses,
//     encoder rotation / click, card insert / remove. Lenient per
//     product spec — a kid flipping through cards without playing
//     one is "engaged", not idle.
//   - Web mode disables the watchdog: MSG_WEB_MODE_ENTERED freezes
//     the timer; MSG_WEB_MODE_EXITED resumes with a fresh window.
//   - When the user hits the priming window (threshold - 2 s), we
//     publish MSG_SHUTDOWN_PRIMING so the ring fills as a warning.
//     Any activity during those 2 s cancels via
//     MSG_SHUTDOWN_PRIMING_CANCELLED and restarts the countdown.
//     If no activity, MSG_IDLE_TIMEOUT is published at the threshold
//     and power/ takes over from there.

#include "idle.h"

#include "bus.h"
#include "messages.h"

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"

#include <stdint.h>

#define IDLE_QUEUE_DEPTH          16     // position ticks can burst
#define IDLE_TASK_STACK         3072
#define IDLE_TASK_PRIO             3
#define IDLE_TASK_CORE             1

#define IDLE_POLL_MS             500
#define IDLE_PRIMING_WINDOW_MS  2000
#define IDLE_DEFAULT_SEC         300    // 5 minutes

#define NVS_NAMESPACE       "mito"
#define NVS_KEY_IDLE_SEC    "idle_sec"

static const char *TAG = "idle";

typedef enum {
    IDLE_ENABLED,    // normal countdown
    IDLE_PRIMING,    // inside the final 2 s window; ring is filling
    IDLE_TRIGGERED,  // MSG_IDLE_TIMEOUT published; wait for shutdown
    IDLE_SUSPENDED,  // web mode active; no countdown
} idle_state_t;

static QueueHandle_t s_queue;
static idle_state_t  s_state = IDLE_ENABLED;
static TickType_t    s_last_activity;
static uint32_t      s_threshold_ms = IDLE_DEFAULT_SEC * 1000;

// --------------------------- NVS ---------------------------

static void load_threshold_from_nvs(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    uint32_t secs = 0;
    if (nvs_get_u32(h, NVS_KEY_IDLE_SEC, &secs) == ESP_OK && secs > 0) {
        s_threshold_ms = secs * 1000;
        ESP_LOGI(TAG, "idle threshold loaded from NVS: %u s", (unsigned)secs);
    } else {
        ESP_LOGI(TAG, "idle threshold using default: %u s", (unsigned)IDLE_DEFAULT_SEC);
    }
    nvs_close(h);
}

// --------------------------- activity tracking ---------------------------

static void mark_activity(void) {
    s_last_activity = xTaskGetTickCount();
    if (s_state == IDLE_PRIMING) {
        // User woke up during the priming window — cancel the ring
        // warning and go back to normal countdown from now.
        msg_t m = { .kind = MSG_SHUTDOWN_PRIMING_CANCELLED };
        bus_publish(&m);
        s_state = IDLE_ENABLED;
        ESP_LOGI(TAG, "priming cancelled by activity");
    }
}

// --------------------------- state transitions ---------------------------

static void enter_priming(void) {
    if (s_state != IDLE_ENABLED) return;
    s_state = IDLE_PRIMING;
    msg_t m = { .kind = MSG_SHUTDOWN_PRIMING };
    bus_publish(&m);
    ESP_LOGI(TAG, "idle %u s elapsed — priming shutdown (2 s warning)",
             (unsigned)(s_threshold_ms / 1000) - 2);
}

static void trigger_timeout(void) {
    if (s_state == IDLE_TRIGGERED) return;
    s_state = IDLE_TRIGGERED;
    msg_t m = { .kind = MSG_IDLE_TIMEOUT };
    bus_publish(&m);
    ESP_LOGI(TAG, "idle timeout — publishing MSG_IDLE_TIMEOUT");
}

static void suspend_for_web(void) {
    s_state = IDLE_SUSPENDED;
    ESP_LOGI(TAG, "web mode entered — idle watchdog suspended");
}

static void resume_after_web(void) {
    if (s_state != IDLE_SUSPENDED) return;
    s_state = IDLE_ENABLED;
    s_last_activity = xTaskGetTickCount();
    ESP_LOGI(TAG, "web mode exited — idle watchdog resumed, %u s window",
             (unsigned)(s_threshold_ms / 1000));
}

// --------------------------- poll check ---------------------------

// Called every IDLE_POLL_MS. Advances state based on elapsed time.
static void check_idle(void) {
    if (s_state == IDLE_SUSPENDED || s_state == IDLE_TRIGGERED) return;
    if (s_threshold_ms == 0) return;   // disabled — never auto-shutdown

    TickType_t now = xTaskGetTickCount();
    uint32_t elapsed_ms = (uint32_t)((now - s_last_activity) * portTICK_PERIOD_MS);

    if (elapsed_ms >= s_threshold_ms) {
        trigger_timeout();
    } else if (elapsed_ms >= s_threshold_ms - IDLE_PRIMING_WINDOW_MS) {
        enter_priming();
    }
}

// --------------------------- task ---------------------------

static void idle_task(void *arg) {
    (void)arg;
    s_last_activity = xTaskGetTickCount();
    ESP_LOGI(TAG, "task started, threshold=%u s", (unsigned)(s_threshold_ms / 1000));

    msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, pdMS_TO_TICKS(IDLE_POLL_MS)) == pdTRUE) {
            switch (msg.kind) {
                // activity events
                case MSG_AUDIO_POSITION_TICK:
                case MSG_AUDIO_PLAY:
                case MSG_AUDIO_RESUME:
                case MSG_BTN_NEXT_PRESSED:
                case MSG_BTN_PREV_PRESSED:
                case MSG_ENC_SHORT_PRESS:
                case MSG_ENC_ROTATED:
                case MSG_RFID_CARD_INSERTED:
                case MSG_RFID_CARD_REMOVED:
                    mark_activity();
                    break;

                case MSG_WEB_MODE_ENTERED:
                    suspend_for_web();
                    break;
                case MSG_WEB_MODE_EXITED:
                    resume_after_web();
                    break;

                case MSG_IDLE_SET_THRESHOLD: {
                    // Clamp: 0 disables the watchdog entirely, else
                    // at least 10 s (shorter than that is almost
                    // certainly a mistake — the user would never get
                    // anything done before it fired). Persist to NVS
                    // + log so the change survives reboot.
                    uint32_t secs = msg.payload.setting.value;
                    if (secs != 0 && secs < 10) secs = 10;
                    s_threshold_ms = secs * 1000;
                    s_last_activity = xTaskGetTickCount();
                    if (s_state == IDLE_TRIGGERED || s_state == IDLE_PRIMING) {
                        s_state = IDLE_ENABLED;
                    }
                    nvs_handle_t h;
                    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
                        nvs_set_u32(h, NVS_KEY_IDLE_SEC, secs);
                        nvs_commit(h);
                        nvs_close(h);
                    }
                    ESP_LOGI(TAG, "idle threshold updated: %u s%s",
                             (unsigned)secs, secs == 0 ? " (disabled)" : "");
                    break;
                }

                default:
                    break;
            }
        }
        check_idle();
    }
}

// --------------------------- public queries ---------------------------

uint32_t idle_get_threshold_sec(void) {
    // s_threshold_ms is mutated only from the idle task; a plain read
    // here races a u32 store on another core. The read/write pattern
    // for u32 on the ESP32-S3 is atomic at the instruction level (the
    // bus is 32-bit), so we get either the old or new value, never a
    // torn one. Good enough for a settings readback.
    return s_threshold_ms / 1000;
}

// --------------------------- public start ---------------------------

esp_err_t idle_start(void) {
    s_queue = xQueueCreate(IDLE_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    load_threshold_from_nvs();

    // Subscribe to the same set the task switches on. Note:
    // MSG_AUDIO_POSITION_TICK fires every ~100 ms during playback;
    // queue depth must absorb the burst without dropping. 16 slots at
    // 500 ms poll covers 1.6 s of position ticks — plenty.
    bus_subscribe(MSG_AUDIO_POSITION_TICK,  s_queue);
    bus_subscribe(MSG_AUDIO_PLAY,           s_queue);
    bus_subscribe(MSG_AUDIO_RESUME,         s_queue);
    bus_subscribe(MSG_BTN_NEXT_PRESSED,     s_queue);
    bus_subscribe(MSG_BTN_PREV_PRESSED,     s_queue);
    bus_subscribe(MSG_ENC_SHORT_PRESS,      s_queue);
    bus_subscribe(MSG_ENC_ROTATED,          s_queue);
    bus_subscribe(MSG_RFID_CARD_INSERTED,   s_queue);
    bus_subscribe(MSG_RFID_CARD_REMOVED,    s_queue);
    bus_subscribe(MSG_WEB_MODE_ENTERED,     s_queue);
    bus_subscribe(MSG_WEB_MODE_EXITED,      s_queue);
    bus_subscribe(MSG_IDLE_SET_THRESHOLD,   s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        idle_task, "idle_task", IDLE_TASK_STACK, NULL,
        IDLE_TASK_PRIO, NULL, IDLE_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
