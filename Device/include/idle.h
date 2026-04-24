// idle.h — idle-timeout actor.
//
// Watches for any sign of user activity (playback ticks, button
// presses, knob turns, card events). If nothing happens for
// IDLE_THRESHOLD_SEC (NVS-backed, default 300), publishes
// MSG_SHUTDOWN_PRIMING 2 s before and MSG_IDLE_TIMEOUT at the
// threshold itself. power/ subscribes to MSG_IDLE_TIMEOUT and
// enters the same graceful-shutdown + deep-sleep path as the 5 s
// encoder hold.
//
// Disabled entirely while web-management mode is active — no one
// wants the device to shut off while they're setting up a playlist
// from their phone.
#pragma once

#include "esp_err.h"

// Spawn the actor task + subscribe to the bus. Reads the current
// threshold from NVS; falls back to 300 s if unset.
esp_err_t idle_start(void);

// Current idle-shutdown threshold in seconds. 0 means disabled.
// Safe to call from any task — reads a single u32 snapshot of the
// module's threshold value.
uint32_t idle_get_threshold_sec(void);
