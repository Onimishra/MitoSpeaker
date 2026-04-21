// leds.h — public API for the LEDs actor.
//
// The actor owns the WS2812 ring. Other modules never touch the strip;
// they publish messages and leds/ renders.
#pragma once

#include "esp_err.h"

// Create the task, queue, strip; subscribe to relevant message kinds on the bus.
// Call once at boot, after bus_init().
esp_err_t leds_start(void);
