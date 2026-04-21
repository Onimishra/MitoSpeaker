#include "status_led.h"

#include "app_config.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "status_led";

static rmt_channel_handle_t s_rmt_channel = NULL;
static rmt_encoder_handle_t s_rmt_encoder = NULL;

esp_err_t status_led_init(void) {
  rmt_tx_channel_config_t tx_chan_config = {
      .clk_src = RMT_CLK_SRC_DEFAULT,
      .gpio_num = MITO_STATUS_LED_GPIO,
      .mem_block_symbols = 64,
      .resolution_hz = 10 * 1000 * 1000, // 0.1us tick
      .trans_queue_depth = 4,
      .flags = {.invert_out = false, .with_dma = false, .io_loop_back = false, .io_od_mode = false},
  };

  esp_err_t err = rmt_new_tx_channel(&tx_chan_config, &s_rmt_channel);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Status LED tx channel unavailable on GPIO %d: %s", MITO_STATUS_LED_GPIO,
             esp_err_to_name(err));
    s_rmt_channel = NULL;
    return err;
  }

  rmt_bytes_encoder_config_t bytes_encoder_config = {
      .bit0 = {.level0 = 1, .duration0 = 4, .level1 = 0, .duration1 = 8}, // T0H=0.4us, T0L=0.8us
      .bit1 = {.level0 = 1, .duration0 = 8, .level1 = 0, .duration1 = 4}, // T1H=0.8us, T1L=0.4us
      .flags = {.msb_first = 1},
  };

  err = rmt_new_bytes_encoder(&bytes_encoder_config, &s_rmt_encoder);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Status LED encoder init failed: %s", esp_err_to_name(err));
    s_rmt_encoder = NULL;
    return err;
  }

  err = rmt_enable(s_rmt_channel);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Status LED channel enable failed: %s", esp_err_to_name(err));
    return err;
  }

  status_led_set_rgb(0, 0, 0);
  return ESP_OK;
}

void status_led_set_rgb(uint8_t red, uint8_t green, uint8_t blue) {
  if (!s_rmt_channel || !s_rmt_encoder) {
    return;
  }
  // WS2812 uses GRB byte order.
  uint8_t grb[3] = {green, red, blue};
  rmt_transmit_config_t tx_config = {.loop_count = 0};
  if (rmt_transmit(s_rmt_channel, s_rmt_encoder, grb, sizeof(grb), &tx_config) == ESP_OK) {
    rmt_tx_wait_all_done(s_rmt_channel, 100);
  }
  // Ensure reset/latch pulse.
  vTaskDelay(pdMS_TO_TICKS(1));
}

void status_led_connecting(void) {
  // Yellow
  status_led_set_rgb(120, 100, 0);
}

void status_led_connected(void) {
  // Green
  status_led_set_rgb(0, 110, 0);
}

void status_led_portal_mode(void) {
  // Blue-ish
  status_led_set_rgb(0, 20, 120);
}

void status_led_wifi_failed_pattern(void) {
  for (int i = 0; i < 2; i++) {
    status_led_set_rgb(120, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(220));
    status_led_set_rgb(0, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(180));
  }
}

void status_led_claim_failed_pattern(void) {
  for (int i = 0; i < 4; i++) {
    status_led_set_rgb(120, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(180));
    status_led_set_rgb(0, 0, 0);
    vTaskDelay(pdMS_TO_TICKS(140));
  }
}
