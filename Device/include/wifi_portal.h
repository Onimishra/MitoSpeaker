#pragma once

#include "esp_err.h"
#include "storage.h"

esp_err_t wifi_portal_start(void);
esp_err_t wifi_portal_wait_for_submission(provisioning_data_t *out_data, int timeout_ms);
void wifi_portal_stop(void);

esp_err_t wifi_connect_sta(const provisioning_data_t *data, int timeout_ms);
