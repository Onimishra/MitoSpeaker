// bus.c — see bus.h for contract.
#include "bus.h"

#include "esp_log.h"

#define BUS_MAX_SUBS_PER_KIND 4

static const char *TAG = "bus";

typedef struct {
    QueueHandle_t subs[BUS_MAX_SUBS_PER_KIND];
    uint8_t       count;
} bus_entry_t;

static bus_entry_t s_table[MSG_KIND_COUNT];

void bus_init(void) {
    for (size_t i = 0; i < MSG_KIND_COUNT; i++) {
        s_table[i].count = 0;
        for (size_t j = 0; j < BUS_MAX_SUBS_PER_KIND; j++) {
            s_table[i].subs[j] = NULL;
        }
    }
    ESP_LOGI(TAG, "bus initialized, %d message kinds", (int)MSG_KIND_COUNT);
}

bool bus_subscribe(msg_kind_t kind, QueueHandle_t queue) {
    if ((int)kind < 0 || kind >= MSG_KIND_COUNT || queue == NULL) {
        ESP_LOGE(TAG, "bad subscribe: kind=%d queue=%p", (int)kind, queue);
        return false;
    }
    bus_entry_t *e = &s_table[kind];
    if (e->count >= BUS_MAX_SUBS_PER_KIND) {
        ESP_LOGE(TAG, "sub table full for kind=%d", (int)kind);
        return false;
    }
    e->subs[e->count++] = queue;
    return true;
}

bool bus_publish(const msg_t *msg) {
    if (!msg || msg->kind >= MSG_KIND_COUNT) return false;
    bus_entry_t *e = &s_table[msg->kind];
    bool all_ok = true;
    for (uint8_t i = 0; i < e->count; i++) {
        if (xQueueSend(e->subs[i], msg, 0) != pdTRUE) {
            ESP_LOGW(TAG, "drop: queue full, kind=%d sub=%u", (int)msg->kind, (unsigned)i);
            all_ok = false;
        }
    }
    return all_ok;
}

bool bus_publish_from_isr(const msg_t *msg, BaseType_t *hpw) {
    if (!msg || msg->kind >= MSG_KIND_COUNT) return false;
    bus_entry_t *e = &s_table[msg->kind];
    bool all_ok = true;
    for (uint8_t i = 0; i < e->count; i++) {
        if (xQueueSendFromISR(e->subs[i], msg, hpw) != pdTRUE) {
            all_ok = false;
        }
    }
    return all_ok;
}
