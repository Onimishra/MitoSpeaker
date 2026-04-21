#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "server_client.h"
#include "status_led.h"
#include "storage.h"
#include "wifi_portal.h"

static const char *TAG = "mito_main";

static void get_device_id(char *out, size_t out_len) {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(out, out_len, "dev_%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4],
           mac[5]);
}

static esp_err_t init_platform(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);

  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  return ESP_OK;
}

void app_main(void) {
  ESP_ERROR_CHECK(init_platform());
  status_led_init();

  char device_id[32] = {0};
  get_device_id(device_id, sizeof(device_id));
  ESP_LOGI(TAG, "Device ID: %s", device_id);

  while (true) {
    provisioning_data_t data = {0};
    bool has_saved_config = storage_load(&data) == ESP_OK && data.is_set;
    if (has_saved_config && !data.is_claimed) {
      ESP_LOGW(TAG, "Provisioning exists but device is not claimed. Resetting setup state.");
      storage_clear();
      has_saved_config = false;
    }

    if (!has_saved_config) {
      ESP_LOGI(TAG, "No saved provisioning data. Starting SoftAP setup portal.");
      status_led_portal_mode();
      ESP_ERROR_CHECK(wifi_portal_start());

      provisioning_data_t submitted = {0};
      esp_err_t wait_err = wifi_portal_wait_for_submission(&submitted, -1);
      if (wait_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed waiting for setup submission: %s", esp_err_to_name(wait_err));
        vTaskDelay(pdMS_TO_TICKS(1000));
        continue;
      }
      ESP_ERROR_CHECK(storage_save(&submitted));
      data = submitted;
      wifi_portal_stop();
    }

    status_led_connecting();
    esp_err_t connect_err = wifi_connect_sta(&data, MITO_WIFI_CONNECT_TIMEOUT_MS);
    if (connect_err != ESP_OK) {
      ESP_LOGE(TAG, "Wi-Fi connect failed: %s", esp_err_to_name(connect_err));
      status_led_wifi_failed_pattern();
      // Credential was likely wrong; clear and restart portal flow.
      storage_clear();
      vTaskDelay(pdMS_TO_TICKS(800));
      continue;
    }

    status_led_connected();

    if (!data.is_claimed) {
      esp_err_t claim_err = server_finalize_claim(MITO_SERVER_URL, device_id, data.claim_code);
      if (claim_err != ESP_OK) {
        ESP_LOGW(TAG, "Initial claimed check-in failed: %s", esp_err_to_name(claim_err));
        status_led_claim_failed_pattern();
        storage_clear();
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(800));
        continue;
      }
      ESP_ERROR_CHECK(storage_mark_claimed());
    }

    // Runtime loop baseline: keep checking in without claim code.
    while (true) {
      esp_err_t checkin_err = server_check_in(MITO_SERVER_URL, device_id);
      if (checkin_err != ESP_OK) {
        ESP_LOGW(TAG, "Runtime check-in failed: %s", esp_err_to_name(checkin_err));
      }
      vTaskDelay(pdMS_TO_TICKS(30000));
    }
  }
}
