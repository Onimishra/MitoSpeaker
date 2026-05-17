// main.c — firmware entry. Owns only the startup sequence; every subsystem
// of substance lives in its own actor.

#include "audio.h"
#include "bus.h"
#include "controls.h"
#include "idle.h"
#include "leds.h"
#include "messages.h"
#include "playback.h"
#include "power.h"
#include "rfid.h"
#include "storage.h"
#include "webui.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "main";

// Error codes displayed on the LED ring. See the table in Device/AGENTS.md
// (N red LEDs lit = error code N; latched until power-cycle).
enum {
    ERR_CODE_SD_MOUNT   = 1,
    ERR_CODE_SD_FS      = 2,  // filesystem errors at runtime (not startup)
    ERR_CODE_AUDIO_INIT = 3,
    ERR_CODE_RFID_INIT  = 4,
    ERR_CODE_CONTENT    = 5,  // JSON parse / state load failure
    ERR_CODE_WIFI_AP    = 6,  // reserved for Phase 7
    ERR_CODE_NVS        = 7,
};

// Publish the error to the bus so leds/ latches it on the ring. Safe to
// call before leds_start completes — messages queue and leds picks them up
// on start. If leds_start itself failed, there's no ring to show on and
// we just rely on the log. ESP_ERROR_CHECK handles that case.
static void publish_led_error(uint8_t code) {
    msg_t m = { .kind = MSG_LED_ERROR };
    m.payload.error.code = code;
    bus_publish(&m);
}

void app_main(void) {
    // Note: there used to be a 3 s vTaskDelay here as a dev workaround
    // for USB-CDC re-enumeration eating early boot logs after upload.
    // It blocked LEDs / audio init by the same 3 s, which was very
    // noticeable on battery cold-starts where nothing on the device
    // lit up until well after the power button was released. The
    // monitor-reconnect trick is still useful in development; if you
    // need it, run `pio device monitor` *before* `pio run -t upload`,
    // or insert `vTaskDelay(pdMS_TO_TICKS(2000));` locally and don't
    // commit it.
    ESP_LOGI(TAG, "Mito firmware booting");

    // NVS partition — used by playback for volume persistence today; Wi-Fi
    // will join later. First-boot (or corruption / version mismatch) gets
    // an erase-and-retry so the device isn't bricked on fresh flash. If
    // NVS still can't come up after the erase retry, ESP_ERROR_CHECK
    // panics — there's nothing reasonable we can do beyond logging, and
    // leds/ isn't up yet so we can't signal on the ring either.
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init: %s", esp_err_to_name(nvs_err));
        // If leds comes up later, publish the error so the ring shows it.
        // bus_init hasn't run yet though, so stash until after.
    }

    // Default event loop is needed by libraries that emit events via
    // esp_event (abobija/rc522 is the current consumer; Wi-Fi will join
    // later). Has to come before any *_start() that touches it.
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // esp_netif starts the lwIP TCP/IP task and initializes the netif
    // mboxes. Must run before anything that opens a socket. webui/'s
    // httpd_start() was crashing with "Invalid mbox" at socket() during
    // Phase 7a bring-up because this was missing — the AP came up (you
    // could see SSID + DHCP) but the first real TCP call asserted in
    // tcpip_send_msg_wait_sem.
    //
    // Init-once here (not inside webui_start) so a future second
    // consumer — station-mode NTP, mDNS, anything — doesn't double-init.
    ESP_ERROR_CHECK(esp_netif_init());

    bus_init();

    // Now that the bus exists, surface any earlier errors that we couldn't
    // publish while it was absent.
    if (nvs_err != ESP_OK) publish_led_error(ERR_CODE_NVS);

    // leds first: needed for error indication if later startups fail.
    // If leds itself fails, there's no ring to show on, panic is the only
    // signal left.
    ESP_ERROR_CHECK(leds_start());

    // storage is best-effort at boot — if the SD card is missing or wiring is
    // wrong, we log loudly and show error code 1 on the ring, but continue
    // the boot so the user can see LED feedback instead of a boot loop.
    // Audio and playback won't work without storage.
    esp_err_t storage_err = storage_start();
    if (storage_err != ESP_OK) {
        ESP_LOGE(TAG, "storage_start failed: %s — continuing without SD",
                 esp_err_to_name(storage_err));
        publish_led_error(ERR_CODE_SD_MOUNT);
    }

    esp_err_t controls_err = controls_start();
    if (controls_err != ESP_OK) {
        // Controls is mostly recoverable — user can insert a card without
        // buttons. Log but no dedicated error code assigned yet.
        ESP_LOGE(TAG, "controls_start failed: %s", esp_err_to_name(controls_err));
    }

    esp_err_t rfid_err = rfid_start();
    if (rfid_err != ESP_OK) {
        ESP_LOGE(TAG, "rfid_start failed: %s — continuing without RFID",
                 esp_err_to_name(rfid_err));
        publish_led_error(ERR_CODE_RFID_INIT);
    }

    esp_err_t audio_err = audio_start();
    if (audio_err != ESP_OK) {
        ESP_LOGE(TAG, "audio_start failed: %s", esp_err_to_name(audio_err));
        publish_led_error(ERR_CODE_AUDIO_INIT);
    }

    // playback orchestrates the others; has to come after storage/audio/rfid/
    // controls so its subscribers find their publishers up and running.
    esp_err_t playback_err = playback_start();
    if (playback_err != ESP_OK) {
        ESP_LOGE(TAG, "playback_start failed: %s", esp_err_to_name(playback_err));
    }

    // power handles graceful shutdown (5 s encoder hold). Bringing it up
    // last means playback is already subscribed to MSG_SHUTDOWN_GRACEFUL
    // by the time any shutdown could happen.
    esp_err_t power_err = power_start();
    if (power_err != ESP_OK) {
        ESP_LOGE(TAG, "power_start failed: %s", esp_err_to_name(power_err));
    }

    // webui is lazy: webui_start() just spins up the actor task and
    // subscribes to the prev+next chord. Wi-Fi + HTTP server stay
    // de-initialized until the chord first fires, so the ~50 KB of
    // SoftAP RAM is only paid by owners who actually enter setup mode.
    esp_err_t webui_err = webui_start();
    if (webui_err != ESP_OK) {
        ESP_LOGE(TAG, "webui_start failed: %s", esp_err_to_name(webui_err));
    }

    // idle watchdog last so every activity publisher is already live
    // by the time it subscribes.
    esp_err_t idle_err = idle_start();
    if (idle_err != ESP_OK) {
        ESP_LOGE(TAG, "idle_start failed: %s", esp_err_to_name(idle_err));
    }

    // Announce that every actor has been kicked off. The leds actor uses
    // this to fire the on-board debug LED's one-shot green burst (and only
    // if no earlier startup latched the ring into error). Future actors
    // can listen too if they need "everything's up" semantics.
    {
        msg_t m = { .kind = MSG_SYSTEM_READY };
        bus_publish(&m);
    }

    ESP_LOGI(TAG, "boot complete; main idle");
}
