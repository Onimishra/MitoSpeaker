#include "storage.h"

#include <string.h>

#include "nvs.h"
#include "nvs_flash.h"

static const char *NVS_NAMESPACE = "mito";

esp_err_t storage_load(provisioning_data_t *out_data) {
  if (!out_data) {
    return ESP_ERR_INVALID_ARG;
  }

  memset(out_data, 0, sizeof(*out_data));
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
  if (err != ESP_OK) {
    return err;
  }

  size_t ssid_len = sizeof(out_data->ssid);
  size_t password_len = sizeof(out_data->password);
  size_t claim_len = sizeof(out_data->claim_code);

  err = nvs_get_str(nvs, "ssid", out_data->ssid, &ssid_len);
  if (err == ESP_OK) {
    err = nvs_get_str(nvs, "password", out_data->password, &password_len);
  }
  if (err == ESP_OK) {
    err = nvs_get_str(nvs, "claim_code", out_data->claim_code, &claim_len);
  }
  if (err == ESP_OK) {
    uint8_t claimed = 0;
    esp_err_t claimed_err = nvs_get_u8(nvs, "claimed", &claimed);
    if (claimed_err == ESP_OK) {
      out_data->is_claimed = claimed == 1;
    } else if (claimed_err == ESP_ERR_NVS_NOT_FOUND) {
      out_data->is_claimed = false;
    } else {
      err = claimed_err;
    }
  }

  if (err == ESP_OK) {
    out_data->is_set = true;
  }

  nvs_close(nvs);
  return err;
}

esp_err_t storage_save(const provisioning_data_t *data) {
  if (!data || !data->ssid[0] || !data->claim_code[0]) {
    return ESP_ERR_INVALID_ARG;
  }

  nvs_handle_t nvs;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (err != ESP_OK) {
    return err;
  }

  err = nvs_set_str(nvs, "ssid", data->ssid);
  if (err == ESP_OK) {
    err = nvs_set_str(nvs, "password", data->password);
  }
  if (err == ESP_OK) {
    err = nvs_set_str(nvs, "claim_code", data->claim_code);
  }
  if (err == ESP_OK) {
    err = nvs_set_u8(nvs, "claimed", 0);
  }
  if (err == ESP_OK) {
    err = nvs_commit(nvs);
  }

  nvs_close(nvs);
  return err;
}

esp_err_t storage_mark_claimed(void) {
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (err != ESP_OK) {
    return err;
  }

  err = nvs_set_u8(nvs, "claimed", 1);
  if (err == ESP_OK) {
    err = nvs_commit(nvs);
  }
  nvs_close(nvs);
  return err;
}

esp_err_t storage_clear(void) {
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (err != ESP_OK) {
    return err;
  }

  err = nvs_erase_all(nvs);
  if (err == ESP_OK) {
    err = nvs_commit(nvs);
  }
  nvs_close(nvs);
  return err;
}
