// main.c — firmware entry. Owns only the startup sequence; every subsystem
// of substance lives in its own actor.

#include "audio.h"
#include "bus.h"
#include "controls.h"
#include "leds.h"
#include "messages.h"
#include "playback.h"
#include "rfid.h"
#include "storage.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "main";

void app_main(void) {
    // Dev-only: USB-CDC (native USB-JTAG-Serial on ESP32-S3) de-enumerates
    // on reset, so PlatformIO's monitor misses ~500ms of early boot logs
    // after `pio run -t upload && pio device monitor`. Give the monitor
    // time to reconnect before we start logging anything we care about.
    // Remove this before shipping.
    vTaskDelay(pdMS_TO_TICKS(3000));

    ESP_LOGI(TAG, "Mito firmware booting");

    // NVS partition — used by playback for volume persistence today; Wi-Fi
    // will join later. First-boot (or corruption / version mismatch) gets
    // an erase-and-retry so the device isn't bricked on fresh flash.
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    // Default event loop is needed by libraries that emit events via
    // esp_event (abobija/rc522 is the current consumer; Wi-Fi will join
    // later). Has to come before any *_start() that touches it.
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    bus_init();

    // leds first: needed for error indication if later startups fail.
    ESP_ERROR_CHECK(leds_start());

    // storage is best-effort at boot — if the SD card is missing or wiring is
    // wrong, we log loudly and continue so the user can at least see LED
    // feedback and diagnose. Audio and playback won't work without it, but
    // that's the right level of degradation (not a boot loop).
    esp_err_t storage_err = storage_start();
    if (storage_err != ESP_OK) {
        ESP_LOGE(TAG, "storage_start failed: %s — continuing without SD",
                 esp_err_to_name(storage_err));
    }

    esp_err_t controls_err = controls_start();
    if (controls_err != ESP_OK) {
        ESP_LOGE(TAG, "controls_start failed: %s", esp_err_to_name(controls_err));
    }

    esp_err_t rfid_err = rfid_start();
    if (rfid_err != ESP_OK) {
        ESP_LOGE(TAG, "rfid_start failed: %s — continuing without RFID",
                 esp_err_to_name(rfid_err));
    }

    esp_err_t audio_err = audio_start();
    if (audio_err != ESP_OK) {
        ESP_LOGE(TAG, "audio_start failed: %s", esp_err_to_name(audio_err));
    }

    // playback orchestrates the others; has to come after storage/audio/rfid/
    // controls so its subscribers find their publishers up and running.
    esp_err_t playback_err = playback_start();
    if (playback_err != ESP_OK) {
        ESP_LOGE(TAG, "playback_start failed: %s", esp_err_to_name(playback_err));
    }

    // Phase 0 smoke test stays in for now: confirms bus + leds are alive.
    vTaskDelay(pdMS_TO_TICKS(500));
    msg_t m = { .kind = MSG_TEST_BLINK };
    bus_publish(&m);

    ESP_LOGI(TAG, "boot complete; main idle");
    // Future phases: power_start(), webui_start_lazy().
}
