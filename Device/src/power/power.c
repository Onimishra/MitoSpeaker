// power.c — DFR1026 KEY line + ESP32 deep-sleep as "off" state + panic reset.
//
// Three responsibilities:
//
//  1. Graceful shutdown. Wakes on MSG_ENC_HELD_5S or MSG_IDLE_TIMEOUT,
//     orchestrates the tear-down so durable state reaches SD / NVS,
//     then enters ESP32 deep sleep with the encoder button as the
//     wake source. Deep sleep IS our "off" state:
//       - On battery, system draw drops below the DFR's idle
//         threshold, the DFR auto-cuts the rail ~35 s later → true
//         hard off. Pressing the encoder button (which is also wired
//         to KEY) short-presses the DFR and powers the ESP32 back up
//         via a cold boot.
//       - On line power, the DFR stays up because charging-mode
//         output is always enabled. Pressing the encoder wakes the
//         ESP32 via EXT0. Still a cold boot (deep sleep wake is a
//         reset on ESP32-S3), but the rail never drops, so resume
//         is faster.
//     Either way, from the user's perspective the device was "off"
//     and is now "on", so main.c runs the normal boot sequence — no
//     warm-boot special case.
//
//  2. Keep-alive. DFR1026 has an idle-detection auto-off: if load
//     drops below its threshold (observed: normal quiescent load is
//     below threshold), the DFR cuts at ~35 s. A short KEY press
//     resets that timer by ~30 s. Background task pulses KEY low for
//     100 ms every 20 s. The pulse is short enough (≪ 10 s) not to
//     register as a long-press. The task skips its pulse once
//     shutdown begins so KEY behaviour before deep-sleep entry is
//     stable.
//
//  3. Panic reset. A dedicated high-priority task polls PIN_ENC_BTN
//     directly (not via the controls actor / bus) and calls
//     esp_restart() if the button is held low for ≥10 s. Bypassing
//     the message bus means a hung controls actor or a stalled
//     normal-priority task can't prevent the reset. Only a genuinely
//     wedged scheduler (ISR crash, deadlock in critical section, …)
//     escapes this path — true hardware-watchdog territory.
//
// KEY electrical config: PIN_POWER_KEY is OPEN-DRAIN, because the
// encoder button is also wired to KEY (so pressing the encoder turns
// the device on from a full-off battery state). If GPIO 47 drove
// push-pull HIGH, pressing the button while we drive HIGH would
// short-circuit the output pin through the button to GND. Open-drain
// means GPIO 47 can only pull LOW or release (high-Z); the DFR has
// its own pull-up on KEY.

#include "power.h"

#include "bus.h"
#include "messages.h"
#include "pins.h"

#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

// --------------------------- configuration ---------------------------

#define POWER_QUEUE_DEPTH          4
#define POWER_TASK_STACK        3072
#define POWER_TASK_PRIO            3   // low — the actor is mostly idle
#define POWER_TASK_CORE            1

// Give actors a moment to flush SD / NVS and to let the LED ring
// complete its fade-to-black animation before we go to sleep. LEDs
// fade is ~1 s; state flushes are <500 ms; round to 3 s for headroom.
#define SHUTDOWN_SETTLE_MS        3000

// Max wait for the encoder to be released before entering deep sleep.
// EXT0 wake is level-triggered — if the button is still held low when
// we sleep, we'd wake up instantly. Cap the wait so a stuck button
// can't trap us awake forever.
#define ENC_RELEASE_WAIT_MS      10000
#define ENC_RELEASE_POLL_MS         50

// Keep-alive pulse. Short KEY presses reset the DFR's idle auto-off
// timer by ~30 s (bench-measured). We pulse every 20 s with 10 s of
// margin, and the pulse itself is 100 ms — long enough to register as
// a button press but nowhere near the ≥10 s long-press threshold.
#define KEEPALIVE_INTERVAL_MS   20000
#define KEEPALIVE_PULSE_MS        100
// Tail window after the pulse goes high again, during which the
// iot_button library's CLICK event for the phantom press lands.
// Library waits for its single-click verification timeout (~150-200
// ms default) after the release before declaring a click — earlier
// 80 ms tail was too short and the phantom click slipped through.
// 300 ms covers it with margin. Total suppressed window per pulse =
// 100 ms (pulse) + 300 ms (tail) = 400 ms per 20 s cycle = 2 %.
// Worst case: a real human click whose CLICK event lands inside the
// window is also dropped — recoverable by tapping again.
#define KEEPALIVE_SUPPRESS_TAIL_MS 300

static volatile bool s_keepalive_active = false;
// 4 KB rather than the 2 KB the body alone needs: the global vprintf
// hook installed by logger/ adds ~256 bytes of stack to every ESP_LOG
// call (200-byte line buffer + va_copy + vsnprintf), and at this
// priority an ISR can also land on the task's stack at any time.
// 2 KB was tight enough to overflow on the first ESP_LOGI; 4 KB
// leaves comfortable headroom for the hook + worst-case ISR frame.
#define KEEPALIVE_TASK_STACK    4096
#define KEEPALIVE_TASK_PRIO        2

// Panic watchdog. Polls the encoder button directly (bypassing the
// bus) so a wedged controls/ actor can't block a user-initiated
// reset. Runs at configMAX_PRIORITIES-1 so it preempts every other
// task, including the Wi-Fi driver (prio 23). 50 ms poll window
// gives sub-human reaction time; 10 s hold threshold matches the
// 10 s encoder hold that controls/ also publishes via MSG_ENC_HELD_10S.
#define PANIC_POLL_MS              50
#define PANIC_HOLD_MS           10000
// 4 KB for the same reason as KEEPALIVE_TASK_STACK — the vprintf
// hook expanded every ESP_LOG into a much larger stack frame than
// the previous direct-to-UART path, and 2 KB no longer covers the
// first ESP_LOGI at the top of panic_task.
#define PANIC_TASK_STACK        4096

// KEY is active-low. Open-drain: we pull LOW or release (high-Z).
#define PIN_POWER_KEY_ACTIVE_LEVEL    0
#define PIN_POWER_KEY_RELEASED_LEVEL  1

static const char *TAG = "power";

// --------------------------- state ---------------------------

typedef enum {
    POWER_IDLE,
    POWER_SHUTTING_DOWN,
} power_state_t;

static QueueHandle_t s_queue;
static volatile power_state_t s_state = POWER_IDLE;

// --------------------------- keep-alive ---------------------------

static void keepalive_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "keep-alive task started: %d ms pulse every %d ms",
             KEEPALIVE_PULSE_MS, KEEPALIVE_INTERVAL_MS);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(KEEPALIVE_INTERVAL_MS));
        if (s_state == POWER_SHUTTING_DOWN) continue;
        // Raise the suppression flag BEFORE driving the pulse so the
        // controls/ task can never see a phantom click without seeing
        // the flag first.
        s_keepalive_active = true;
        gpio_set_level(PIN_POWER_KEY, PIN_POWER_KEY_ACTIVE_LEVEL);
        vTaskDelay(pdMS_TO_TICKS(KEEPALIVE_PULSE_MS));
        gpio_set_level(PIN_POWER_KEY, PIN_POWER_KEY_RELEASED_LEVEL);
        // Keep the flag up across the iot_button release-debounce
        // window so the CLICK event lands while we're still
        // suppressing.
        vTaskDelay(pdMS_TO_TICKS(KEEPALIVE_SUPPRESS_TAIL_MS));
        s_keepalive_active = false;
    }
}

bool power_keepalive_pulse_active(void) {
    return s_keepalive_active;
}

// --------------------------- panic watchdog ---------------------------

// Directly polls the encoder button (GPIO 17 = active-low to ground,
// internal pull-up via controls/). No message passing, no shared
// state beyond the GPIO read. Runs at the highest practical priority
// so starvation from a CPU-bound task is very unlikely.
static void panic_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "panic watchdog: poll GPIO %d every %d ms, reset on %d ms hold",
             PIN_ENC_BTN, PANIC_POLL_MS, PANIC_HOLD_MS);
    TickType_t held_since = 0;  // 0 = not currently held
    const TickType_t hold_ticks = pdMS_TO_TICKS(PANIC_HOLD_MS);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(PANIC_POLL_MS));
        int lvl = gpio_get_level(PIN_ENC_BTN);   // 0 = pressed
        if (lvl == 0) {
            if (held_since == 0) {
                held_since = xTaskGetTickCount();
            } else if ((xTaskGetTickCount() - held_since) >= hold_ticks) {
                ESP_LOGE(TAG, "panic watchdog: encoder held %d ms — calling esp_restart()",
                         PANIC_HOLD_MS);
                esp_restart();   // does not return
            }
        } else {
            held_since = 0;
        }
    }
}

// --------------------------- shutdown + deep sleep ---------------------------

static void publish_simple(msg_kind_t k) {
    msg_t m = { .kind = k };
    bus_publish(&m);
}

static void wait_for_encoder_release(void) {
    // EXT0 wake on PIN_ENC_BTN=LOW will fire instantly if the button is
    // still pressed when we call esp_deep_sleep_start(). Poll until
    // released (or timeout — better to sleep eventually than to hang).
    int waited = 0;
    while (gpio_get_level(PIN_ENC_BTN) == 0 && waited < ENC_RELEASE_WAIT_MS) {
        vTaskDelay(pdMS_TO_TICKS(ENC_RELEASE_POLL_MS));
        waited += ENC_RELEASE_POLL_MS;
    }
    if (waited >= ENC_RELEASE_WAIT_MS) {
        ESP_LOGW(TAG, "encoder still held after %d ms wait — sleeping anyway "
                      "(wake will fire immediately on release)", ENC_RELEASE_WAIT_MS);
    }
}

static void enter_deep_sleep_with_encoder_wake(void) {
    // Release KEY (high-Z via open-drain) so we're not sitting in a
    // permanent short-press state during sleep.
    gpio_set_level(PIN_POWER_KEY, PIN_POWER_KEY_RELEASED_LEVEL);

    wait_for_encoder_release();

    // Configure EXT0: wake when encoder goes low. PIN_ENC_BTN must be
    // an RTC-capable GPIO (GPIO 0..21 on ESP32-S3); GPIO 17 qualifies.
    // Enable the RTC-domain pull-up so the pin is reliably high while
    // released (the peripheral-domain pull-up configured by controls/
    // is gone once peripherals power down).
    rtc_gpio_pullup_en(PIN_ENC_BTN);
    rtc_gpio_pulldown_dis(PIN_ENC_BTN);
    esp_err_t err = esp_sleep_enable_ext0_wakeup(PIN_ENC_BTN, 0);  // wake on LOW
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_sleep_enable_ext0_wakeup: %s — aborting sleep "
                      "(firmware will keep running; user must cycle DFR to reset)",
                 esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "entering deep sleep (EXT0 wake on GPIO %d low)", PIN_ENC_BTN);
    esp_deep_sleep_start();   // does not return
}

static void do_graceful_shutdown(void) {
    if (s_state == POWER_SHUTTING_DOWN) {
        ESP_LOGI(TAG, "shutdown already in progress; ignoring duplicate trigger");
        return;
    }
    s_state = POWER_SHUTTING_DOWN;
    ESP_LOGI(TAG, "graceful shutdown initiated");

    // Broadcast to let other actors flush durable state. Playback
    // persists playback_state, forces its volume debounce save; audio
    // flushes I2S to silence; webui/ collapses the AP if it's up.
    publish_simple(MSG_SHUTDOWN_GRACEFUL);
    publish_simple(MSG_AUDIO_STOP);

    // Settle — gives everyone room to finish writes + complete the
    // LED fade-to-black animation before peripherals power down.
    vTaskDelay(pdMS_TO_TICKS(SHUTDOWN_SETTLE_MS));

    enter_deep_sleep_with_encoder_wake();
}

// --------------------------- task body ---------------------------

static void power_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, PIN_POWER_KEY=GPIO %d (open-drain, released high-Z)",
             PIN_POWER_KEY);
    msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) continue;
        switch (msg.kind) {
            case MSG_ENC_HELD_5S:
            case MSG_IDLE_TIMEOUT:
                do_graceful_shutdown();
                break;
            case MSG_ENC_HELD_10S:
                // Secondary path to the panic reset — if the message bus
                // is alive, we'll land here before the panic watchdog's
                // 10 s threshold expires. Either way, esp_restart() is
                // the result.
                ESP_LOGE(TAG, "MSG_ENC_HELD_10S received — calling esp_restart()");
                esp_restart();   // does not return
                break;
            default:
                ESP_LOGD(TAG, "unexpected msg kind %d", (int)msg.kind);
                break;
        }
    }
}

// --------------------------- public start ---------------------------

esp_err_t power_start(void) {
    // Log wake cause early so the boot log shows cold vs. sleep-wake.
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    if (cause != ESP_SLEEP_WAKEUP_UNDEFINED) {
        ESP_LOGI(TAG, "wake cause: %d (%s)", (int)cause,
                 cause == ESP_SLEEP_WAKEUP_EXT0 ? "encoder (EXT0)" :
                 cause == ESP_SLEEP_WAKEUP_EXT1 ? "EXT1" :
                 cause == ESP_SLEEP_WAKEUP_TIMER ? "timer" :
                 cause == ESP_SLEEP_WAKEUP_UART ? "UART" :
                 "other");
    } else {
        ESP_LOGI(TAG, "wake cause: cold boot");
    }

    s_queue = xQueueCreate(POWER_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    // KEY as OPEN-DRAIN output. The encoder button is wired in
    // parallel with our GPIO to the same KEY pad (so pressing the
    // encoder on a fully-off device grounds KEY → DFR enables). Push-
    // pull would short-circuit the output driver to GND on button
    // press while we drive HIGH. Open-drain lets both the button and
    // our GPIO pull LOW independently; the DFR's internal pull-up
    // sets the released/HIGH level.
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_POWER_KEY,
        .mode         = GPIO_MODE_OUTPUT_OD,
        .pull_up_en   = GPIO_PULLUP_DISABLE,     // DFR has its own
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config KEY: %s", esp_err_to_name(err));
        return err;
    }
    gpio_set_level(PIN_POWER_KEY, PIN_POWER_KEY_RELEASED_LEVEL);

    bus_subscribe(MSG_ENC_HELD_5S,  s_queue);
    bus_subscribe(MSG_ENC_HELD_10S, s_queue);
    bus_subscribe(MSG_IDLE_TIMEOUT, s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        power_task, "power_task", POWER_TASK_STACK, NULL,
        POWER_TASK_PRIO, NULL, POWER_TASK_CORE);
    if (ok != pdPASS) return ESP_ERR_NO_MEM;

    // Keep-alive pulser.
    ok = xTaskCreatePinnedToCore(
        keepalive_task, "power_keepalive", KEEPALIVE_TASK_STACK, NULL,
        KEEPALIVE_TASK_PRIO, NULL, POWER_TASK_CORE);
    if (ok != pdPASS) return ESP_ERR_NO_MEM;

    // Panic watchdog at max priority. No core pin — either core is
    // fine; scheduler picks whichever is less loaded at any moment.
    ok = xTaskCreate(
        panic_task, "power_panic", PANIC_TASK_STACK, NULL,
        configMAX_PRIORITIES - 1, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
