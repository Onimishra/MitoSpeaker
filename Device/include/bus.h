// bus.h — tiny typed event bus for inter-actor communication.
//
// Contract:
//   - Call bus_init() once at boot, before any actor subscribes.
//   - Each actor creates its queue, then calls bus_subscribe(kind, queue) for
//     every message kind it wants to receive.
//   - Publishers call bus_publish(&msg); the bus copies the message by value
//     into every subscribed queue.
//   - Non-blocking: if a subscriber's queue is full, the message is dropped
//     and a warning is logged. Tune queue depths in the subscribing actor if
//     you see drops.
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "messages.h"

void bus_init(void);

// Register `queue` to receive messages of the given `kind`. Multiple actors
// may subscribe to the same kind (fan-out), up to a compile-time cap
// (BUS_MAX_SUBS_PER_KIND inside bus.c). Returns false if the cap is exceeded.
bool bus_subscribe(msg_kind_t kind, QueueHandle_t queue);

// Publish from task context. Returns true iff every subscriber accepted the
// message; false if any queue was full (check logs for which subscriber).
bool bus_publish(const msg_t *msg);

// Publish from ISR context. `higher_priority_task_woken` is passed through to
// xQueueSendFromISR on each subscriber.
bool bus_publish_from_isr(const msg_t *msg, BaseType_t *higher_priority_task_woken);
