// main.c — firmware entry. Owns only the startup sequence; every subsystem
// of substance lives in its own actor.
//
// Phase 0 boot: bring up the bus, start the LEDs actor, fire a test message
// so we can visually confirm the architecture round-trips end-to-end.

#include "bus.h"
#include "leds.h"
#include "messages.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "main";

void app_main(void) {
    ESP_LOGI(TAG, "Mito firmware booting");

    bus_init();
    ESP_ERROR_CHECK(leds_start());

    // Smoke test: publish MSG_TEST_BLINK; the leds actor should flash the
    // on-board WS2812 green three times. This proves bus + actor + task are
    // wired correctly.
    vTaskDelay(pdMS_TO_TICKS(500));
    msg_t m = { .kind = MSG_TEST_BLINK };
    bus_publish(&m);

    ESP_LOGI(TAG, "Phase 0 boot complete; main idle");
    // Future phases: add storage_start(), rfid_start(), controls_start(), etc.
}
