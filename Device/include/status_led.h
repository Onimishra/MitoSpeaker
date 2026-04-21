#pragma once

#include <stdint.h>

#include "esp_err.h"

esp_err_t status_led_init(void);
void status_led_set_rgb(uint8_t red, uint8_t green, uint8_t blue);
void status_led_connecting(void);
void status_led_connected(void);
void status_led_portal_mode(void);
void status_led_wifi_failed_pattern(void);
void status_led_claim_failed_pattern(void);
