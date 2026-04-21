#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef struct {
  char ssid[33];
  char password[65];
  char claim_code[17];
  bool is_claimed;
  bool is_set;
} provisioning_data_t;

esp_err_t storage_load(provisioning_data_t *out_data);
esp_err_t storage_save(const provisioning_data_t *data);
esp_err_t storage_mark_claimed(void);
esp_err_t storage_clear(void);
