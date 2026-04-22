// rfid.c — owns the RC522 reader on SPI3; publishes card insert/remove events.
//
// Architecture notes:
//   - The library (abobija/rc522) creates the SPI bus on SPI3 itself from the
//     config we pass, so no bus_initialize from our side for RFID.
//   - Library events arrive on the default esp_event loop (registered with
//     rc522_register_events). We forward them through our own queue so the
//     translation + logging happens on a task we own, keeping the rest of
//     the actor pattern consistent.
//   - No LOCKED gating here: even while web-mode is active, the UI needs to
//     see the currently-inserted card to associate it with a playlist.
//     Playback gating against web-mode lives in playback/ and webui/, not here.
//   - No internal state beyond "running" — the library's PICC state machine
//     provides the insert/remove semantics for us.

#include "rfid.h"

#include "bus.h"
#include "messages.h"
#include "pins.h"

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "rc522.h"
#include "rc522_picc.h"
#include "driver/rc522_spi.h"

#include <string.h>

// --------------------------- configuration ---------------------------

#define RFID_QUEUE_DEPTH   8
#define RFID_TASK_STACK    4096
#define RFID_TASK_PRIO     4
#define RFID_TASK_CORE     1

static const char *TAG = "rfid";

// --------------------------- internal event ---------------------------

typedef struct {
    enum { RFID_EV_INSERTED, RFID_EV_REMOVED } kind;
    uint8_t uid[RC522_PICC_UID_SIZE_MAX];
    uint8_t uid_len;
} rfid_event_t;

// --------------------------- state ---------------------------

static QueueHandle_t        s_queue;
static rc522_driver_handle_t s_driver;
static rc522_handle_t        s_scanner;

static rc522_spi_config_t s_driver_cfg = {
    .host_id = SPI3_HOST,
    .bus_config = &(spi_bus_config_t) {
        .miso_io_num = PIN_RFID_MISO,
        .mosi_io_num = PIN_RFID_MOSI,
        .sclk_io_num = PIN_RFID_SCLK,
    },
    .dev_config = {
        .spics_io_num = PIN_RFID_CS,
    },
    .rst_io_num = PIN_RFID_RST,
};

// --------------------------- library-event bridge ---------------------------

static void format_uid(const uint8_t *uid, uint8_t len, char *out, size_t out_sz) {
    size_t off = 0;
    for (uint8_t i = 0; i < len && off + 3 < out_sz; i++) {
        off += snprintf(out + off, out_sz - off, "%02X%s",
                        uid[i], (i + 1 < len) ? ":" : "");
    }
}

// Called on the default esp_event loop task; must be fast and non-blocking.
static void on_picc_state_changed(void *arg, esp_event_base_t base,
                                  int32_t event_id, void *data) {
    (void)arg; (void)base; (void)event_id;
    rc522_picc_state_changed_event_t *e = (rc522_picc_state_changed_event_t *)data;
    rc522_picc_t *p = e->picc;

    rfid_event_t ev = {0};
    bool forward = false;

    if (p->state == RC522_PICC_STATE_ACTIVE && e->old_state < RC522_PICC_STATE_ACTIVE) {
        // Card has just been selected and its UID resolved.
        ev.kind = RFID_EV_INSERTED;
        ev.uid_len = p->uid.length;
        memcpy(ev.uid, p->uid.value, p->uid.length);
        forward = true;
    } else if (e->old_state >= RC522_PICC_STATE_ACTIVE &&
               p->state == RC522_PICC_STATE_IDLE) {
        // Card left the field (or explicitly halted).
        ev.kind = RFID_EV_REMOVED;
        forward = true;
    }

    if (forward) {
        xQueueSend(s_queue, &ev, 0);
    }
}

// --------------------------- task body ---------------------------

static void rfid_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started");
    rfid_event_t ev;
    char uid_str[RC522_PICC_UID_STR_BUFFER_SIZE_MAX];
    for (;;) {
        if (xQueueReceive(s_queue, &ev, portMAX_DELAY) != pdTRUE) continue;

        if (ev.kind == RFID_EV_INSERTED) {
            format_uid(ev.uid, ev.uid_len, uid_str, sizeof(uid_str));
            ESP_LOGI(TAG, "card inserted uid=%s len=%u", uid_str, (unsigned)ev.uid_len);

            msg_t m = { .kind = MSG_RFID_CARD_INSERTED };
            m.payload.card.len = ev.uid_len;
            memcpy(m.payload.card.uid, ev.uid, ev.uid_len);
            bus_publish(&m);
        } else {
            ESP_LOGI(TAG, "card removed");
            msg_t m = { .kind = MSG_RFID_CARD_REMOVED };
            bus_publish(&m);
        }
    }
}

// --------------------------- public start ---------------------------

esp_err_t rfid_start(void) {
    s_queue = xQueueCreate(RFID_QUEUE_DEPTH, sizeof(rfid_event_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    ESP_RETURN_ON_ERROR(rc522_spi_create(&s_driver_cfg, &s_driver), TAG, "spi_create");
    ESP_RETURN_ON_ERROR(rc522_driver_install(s_driver),             TAG, "driver_install");

    rc522_config_t scanner_cfg = { .driver = s_driver };
    ESP_RETURN_ON_ERROR(rc522_create(&scanner_cfg, &s_scanner),     TAG, "rc522_create");
    ESP_RETURN_ON_ERROR(rc522_register_events(
        s_scanner, RC522_EVENT_PICC_STATE_CHANGED,
        on_picc_state_changed, NULL), TAG, "register_events");
    ESP_RETURN_ON_ERROR(rc522_start(s_scanner), TAG, "rc522_start");

    BaseType_t ok = xTaskCreatePinnedToCore(
        rfid_task, "rfid_task", RFID_TASK_STACK, NULL,
        RFID_TASK_PRIO, NULL, RFID_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
