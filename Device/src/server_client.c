#include "server_client.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_log.h"

static const char *TAG = "server_client";

static esp_err_t server_post_json(const char *url, const char *body, const char *log_label) {
  if (!url || !body) {
    return ESP_ERR_INVALID_ARG;
  }

  esp_http_client_config_t config = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 10000,
  };
  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    return ESP_FAIL;
  }

  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_post_field(client, body, (int)strlen(body));

  esp_err_t err = esp_http_client_perform(client);
  int status = err == ESP_OK ? esp_http_client_get_status_code(client) : -1;
  ESP_LOGI(TAG, "%s response: err=%s status=%d", log_label, esp_err_to_name(err), status);

  esp_http_client_cleanup(client);

  if (err != ESP_OK) {
    return err;
  }
  if (status < 200 || status >= 300) {
    return ESP_FAIL;
  }
  return ESP_OK;
}

esp_err_t server_check_in(const char *base_url, const char *device_id) {
  if (!base_url || !device_id) {
    return ESP_ERR_INVALID_ARG;
  }

  char url[256];
  snprintf(url, sizeof(url), "%s/api/devices/check-in", base_url);

  cJSON *payload = cJSON_CreateObject();
  if (!payload) {
    return ESP_ERR_NO_MEM;
  }
  cJSON_AddStringToObject(payload, "deviceId", device_id);
  char *body = cJSON_PrintUnformatted(payload);
  cJSON_Delete(payload);
  if (!body) {
    return ESP_ERR_NO_MEM;
  }

  esp_err_t err = server_post_json(url, body, "Check-in");
  cJSON_free(body);
  return err;
}

esp_err_t server_finalize_claim(const char *base_url, const char *device_id, const char *claim_code) {
  if (!base_url || !device_id || !claim_code || claim_code[0] == '\0') {
    return ESP_ERR_INVALID_ARG;
  }

  char url[256];
  snprintf(url, sizeof(url), "%s/api/devices/finalize-claim", base_url);

  cJSON *payload = cJSON_CreateObject();
  if (!payload) {
    return ESP_ERR_NO_MEM;
  }
  cJSON_AddStringToObject(payload, "deviceId", device_id);
  cJSON_AddStringToObject(payload, "claimCode", claim_code);
  char *body = cJSON_PrintUnformatted(payload);
  cJSON_Delete(payload);
  if (!body) {
    return ESP_ERR_NO_MEM;
  }

  esp_err_t err = server_post_json(url, body, "Finalize claim");
  cJSON_free(body);
  return err;
}
