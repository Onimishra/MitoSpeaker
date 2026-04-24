// leds.h — public API for the LEDs actor.
//
// The actor owns the WS2812 ring. Other modules never touch the strip;
// they publish messages and leds/ renders.
#pragma once

#include "esp_err.h"

#include <stdint.h>

// Create the task, queue, strip; subscribe to relevant message kinds on the bus.
// Call once at boot, after bus_init().
esp_err_t leds_start(void);

// Current max-brightness cap, 0..100 %. Matches what
// MSG_LED_SET_MAX_BRIGHTNESS last installed (or the boot default if
// no runtime change yet).
uint8_t leds_get_max_brightness_percent(void);
