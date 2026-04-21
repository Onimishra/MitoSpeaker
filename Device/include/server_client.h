#pragma once

#include "esp_err.h"

esp_err_t server_check_in(const char *base_url, const char *device_id);
esp_err_t server_finalize_claim(const char *base_url, const char *device_id,
                                const char *claim_code);
