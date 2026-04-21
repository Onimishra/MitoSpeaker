#include "wifi_portal.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "app_config.h"
#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "wifi_portal";

static EventGroupHandle_t s_portal_events;
static EventGroupHandle_t s_sta_events;
static httpd_handle_t s_httpd = NULL;
static provisioning_data_t s_submitted_data;
static TaskHandle_t s_dns_task = NULL;
static int s_dns_sock = -1;
static bool s_dns_running = false;
static esp_netif_t *s_ap_netif = NULL;
static esp_netif_t *s_sta_netif = NULL;

static const int PORTAL_SUBMITTED_BIT = BIT0;
static const int WIFI_CONNECTED_BIT = BIT0;
static const int WIFI_FAILED_BIT = BIT1;
static int s_retry_count = 0;
static const int MAX_RETRY_COUNT = 8;
static const uint8_t AP_IP_BYTES[4] = {192, 168, 4, 1};
static char s_ap_ssid[33] = {0};

static esp_err_t ensure_sta_netif(void) {
  if (s_sta_netif) {
    return ESP_OK;
  }
  s_sta_netif = esp_netif_create_default_wifi_sta();
  if (!s_sta_netif) {
    return ESP_FAIL;
  }
  return ESP_OK;
}

static esp_err_t ensure_ap_sta_netifs(void) {
  if (!s_ap_netif) {
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif) {
      return ESP_FAIL;
    }
  }
  return ensure_sta_netif();
}

static const char *SETUP_HTML =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Mito setup</title><style>body{font-family:sans-serif;max-width:480px;margin:2rem auto;padding:0 1rem}"
    "button,input,select{font-size:16px;padding:.6rem;margin:.3rem 0;width:100%}</style></head><body>"
    "<h1>Mito setup</h1><p>Select Wi-Fi, enter password and claim code.</p>"
    "<button onclick='scan()'>Scan Wi-Fi</button><select id='ssid'></select>"
    "<input id='password' type='password' placeholder='Wi-Fi password' "
    "autocomplete='new-password' autocorrect='off' autocapitalize='none' spellcheck='false' "
    "name='wifi-pass' data-lpignore='true' data-1p-ignore='true' />"
    "<input id='claim' placeholder='Claim code' />"
    "<button onclick='save()'>Save and connect</button><pre id='status'></pre>"
    "<script>"
    "async function scan(){const r=await fetch('/api/scan');const d=await r.json();const s=document.getElementById('ssid');s.innerHTML='';"
    "d.networks.forEach(n=>{const o=document.createElement('option');o.value=n;o.textContent=n;s.appendChild(o);});}"
    "async function save(){const payload={ssid:document.getElementById('ssid').value,password:document.getElementById('password').value,claimCode:document.getElementById('claim').value};"
    "const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(payload)});"
    "const d=await r.json();document.getElementById('status').textContent=JSON.stringify(d,null,2);}"
    "scan();</script></body></html>";

static void wifi_sta_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id,
                                   void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
    return;
  }
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
    if (s_retry_count < MAX_RETRY_COUNT) {
      s_retry_count++;
      esp_wifi_connect();
    } else {
      xEventGroupSetBits(s_sta_events, WIFI_FAILED_BIT);
    }
    return;
  }
  if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;
    if (event) {
      ESP_LOGI(TAG, "STA got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    }
    xEventGroupSetBits(s_sta_events, WIFI_CONNECTED_BIT);
  }
}

static esp_err_t setup_page_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, SETUP_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t redirect_to_root_handler(httpd_req_t *req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  return httpd_resp_send(req, NULL, 0);
}

static esp_err_t captive_probe_handler(httpd_req_t *req) {
  return redirect_to_root_handler(req);
}

static esp_err_t scan_handler(httpd_req_t *req) {
  wifi_scan_config_t scan_cfg = {.show_hidden = false};
  esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
  if (err != ESP_OK) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, "{\"error\":\"scan_failed\"}");
  }

  uint16_t ap_count = 0;
  esp_wifi_scan_get_ap_num(&ap_count);
  if (ap_count > 20) {
    ap_count = 20;
  }
  wifi_ap_record_t records[20] = {0};
  esp_wifi_scan_get_ap_records(&ap_count, records);

  cJSON *root = cJSON_CreateObject();
  cJSON *arr = cJSON_AddArrayToObject(root, "networks");
  for (int i = 0; i < ap_count; i++) {
    if (records[i].ssid[0] != '\0') {
      cJSON_AddItemToArray(arr, cJSON_CreateString((const char *)records[i].ssid));
    }
  }
  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, "{\"error\":\"json_failed\"}");
  }

  httpd_resp_set_type(req, "application/json");
  esp_err_t send_err = httpd_resp_sendstr(req, json);
  cJSON_free(json);
  return send_err;
}

static esp_err_t config_handler(httpd_req_t *req) {
  if (req->content_len <= 0 || req->content_len > 512) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "{\"error\":\"invalid_length\"}");
  }

  char body[513] = {0};
  int received = httpd_req_recv(req, body, req->content_len);
  if (received <= 0) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "{\"error\":\"read_failed\"}");
  }
  body[received] = '\0';

  cJSON *json = cJSON_Parse(body);
  if (!json) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "{\"error\":\"invalid_json\"}");
  }

  const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(json, "ssid");
  const cJSON *password = cJSON_GetObjectItemCaseSensitive(json, "password");
  const cJSON *claim_code = cJSON_GetObjectItemCaseSensitive(json, "claimCode");

  if (!cJSON_IsString(ssid) || !ssid->valuestring || !cJSON_IsString(password) ||
      !password->valuestring || !cJSON_IsString(claim_code) || !claim_code->valuestring) {
    cJSON_Delete(json);
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "{\"error\":\"missing_fields\"}");
  }

  memset(&s_submitted_data, 0, sizeof(s_submitted_data));
  strncpy(s_submitted_data.ssid, ssid->valuestring, sizeof(s_submitted_data.ssid) - 1);
  strncpy(s_submitted_data.password, password->valuestring,
          sizeof(s_submitted_data.password) - 1);
  strncpy(s_submitted_data.claim_code, claim_code->valuestring,
          sizeof(s_submitted_data.claim_code) - 1);
  s_submitted_data.is_set = true;
  cJSON_Delete(json);

  xEventGroupSetBits(s_portal_events, PORTAL_SUBMITTED_BIT);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static int find_dns_question_end(const uint8_t *buf, int len) {
  int i = 12;
  while (i < len) {
    uint8_t part_len = buf[i];
    if (part_len == 0) {
      i += 1;
      break;
    }
    i += part_len + 1;
  }
  if (i + 4 > len) {
    return -1;
  }
  return i + 4;
}

static void dns_server_task(void *arg) {
  struct sockaddr_in server_addr = {0};
  server_addr.sin_family = AF_INET;
  server_addr.sin_port = htons(53);
  server_addr.sin_addr.s_addr = htonl(INADDR_ANY);

  s_dns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s_dns_sock < 0) {
    ESP_LOGE(TAG, "DNS socket create failed");
    s_dns_running = false;
    vTaskDelete(NULL);
    return;
  }

  if (bind(s_dns_sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
    ESP_LOGE(TAG, "DNS bind failed");
    close(s_dns_sock);
    s_dns_sock = -1;
    s_dns_running = false;
    vTaskDelete(NULL);
    return;
  }

  ESP_LOGI(TAG, "DNS captive server started on UDP 53");

  while (s_dns_running) {
    uint8_t req[512] = {0};
    struct sockaddr_in client = {0};
    socklen_t client_len = sizeof(client);
    int rlen = recvfrom(s_dns_sock, req, sizeof(req), 0, (struct sockaddr *)&client, &client_len);
    if (rlen <= 0) {
      continue;
    }
    if (rlen < 12) {
      continue;
    }

    int question_end = find_dns_question_end(req, rlen);
    if (question_end < 0) {
      continue;
    }

    uint8_t resp[512] = {0};
    memcpy(resp, req, question_end);
    resp[2] = 0x81;
    resp[3] = 0x80;
    resp[6] = 0x00;
    resp[7] = 0x01;
    resp[8] = 0x00;
    resp[9] = 0x00;
    resp[10] = 0x00;
    resp[11] = 0x00;

    int idx = question_end;
    resp[idx++] = 0xC0;
    resp[idx++] = 0x0C;
    resp[idx++] = 0x00;
    resp[idx++] = 0x01;
    resp[idx++] = 0x00;
    resp[idx++] = 0x01;
    resp[idx++] = 0x00;
    resp[idx++] = 0x00;
    resp[idx++] = 0x00;
    resp[idx++] = 0x3C;
    resp[idx++] = 0x00;
    resp[idx++] = 0x04;
    resp[idx++] = AP_IP_BYTES[0];
    resp[idx++] = AP_IP_BYTES[1];
    resp[idx++] = AP_IP_BYTES[2];
    resp[idx++] = AP_IP_BYTES[3];

    sendto(s_dns_sock, resp, idx, 0, (struct sockaddr *)&client, client_len);
  }

  if (s_dns_sock >= 0) {
    close(s_dns_sock);
    s_dns_sock = -1;
  }
  ESP_LOGI(TAG, "DNS captive server stopped");
  vTaskDelete(NULL);
}

static void generate_ap_ssid(char *out, size_t out_len) {
  const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  char suffix[5] = {0};
  for (int i = 0; i < 4; i++) {
    suffix[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
  }
  snprintf(out, out_len, "%s-%s", MITO_AP_SSID, suffix);
}

esp_err_t wifi_portal_start(void) {
  if (!s_portal_events) {
    s_portal_events = xEventGroupCreate();
  }
  if (!s_portal_events) {
    return ESP_ERR_NO_MEM;
  }
  xEventGroupClearBits(s_portal_events, PORTAL_SUBMITTED_BIT);
  memset(&s_submitted_data, 0, sizeof(s_submitted_data));

  esp_err_t netif_err = ensure_ap_sta_netifs();
  if (netif_err != ESP_OK) {
    return netif_err;
  }

  generate_ap_ssid(s_ap_ssid, sizeof(s_ap_ssid));

  wifi_config_t ap_config = {0};
  strncpy((char *)ap_config.ap.ssid, s_ap_ssid, sizeof(ap_config.ap.ssid) - 1);
  ap_config.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
  ap_config.ap.channel = 1;
  strncpy((char *)ap_config.ap.password, MITO_AP_PASSWORD, sizeof(ap_config.ap.password) - 1);
  ap_config.ap.max_connection = 4;
  ap_config.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
  if (strlen(MITO_AP_PASSWORD) < 8) {
    ap_config.ap.authmode = WIFI_AUTH_OPEN;
  }

  esp_wifi_stop();
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
  ESP_ERROR_CHECK(esp_wifi_start());

  if (s_httpd) {
    return ESP_OK;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.max_uri_handlers = 16;
  config.uri_match_fn = httpd_uri_match_wildcard;

  esp_err_t err = httpd_start(&s_httpd, &config);
  if (err != ESP_OK) {
    return err;
  }

  httpd_uri_t page_uri = {.uri = "/", .method = HTTP_GET, .handler = setup_page_handler};
  httpd_uri_t scan_uri = {.uri = "/api/scan", .method = HTTP_GET, .handler = scan_handler};
  httpd_uri_t config_uri = {.uri = "/api/config", .method = HTTP_POST, .handler = config_handler};
  httpd_uri_t probe_android = {
      .uri = "/generate_204", .method = HTTP_GET, .handler = captive_probe_handler};
  httpd_uri_t probe_android_alt = {
      .uri = "/gen_204", .method = HTTP_GET, .handler = captive_probe_handler};
  httpd_uri_t probe_apple = {
      .uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = captive_probe_handler};
  httpd_uri_t probe_windows = {
      .uri = "/connecttest.txt", .method = HTTP_GET, .handler = captive_probe_handler};
  httpd_uri_t probe_generic = {
      .uri = "/redirect", .method = HTTP_GET, .handler = captive_probe_handler};
  httpd_uri_t wildcard = {.uri = "/*", .method = HTTP_GET, .handler = redirect_to_root_handler};

  httpd_register_uri_handler(s_httpd, &page_uri);
  httpd_register_uri_handler(s_httpd, &scan_uri);
  httpd_register_uri_handler(s_httpd, &config_uri);
  httpd_register_uri_handler(s_httpd, &probe_android);
  httpd_register_uri_handler(s_httpd, &probe_android_alt);
  httpd_register_uri_handler(s_httpd, &probe_apple);
  httpd_register_uri_handler(s_httpd, &probe_windows);
  httpd_register_uri_handler(s_httpd, &probe_generic);
  httpd_register_uri_handler(s_httpd, &wildcard);

  if (!s_dns_task) {
    s_dns_running = true;
    xTaskCreate(dns_server_task, "dns_server_task", 4096, NULL, 5, &s_dns_task);
  }

  ESP_LOGI(TAG, "SoftAP portal started on SSID: %s", s_ap_ssid);
  return ESP_OK;
}

esp_err_t wifi_portal_wait_for_submission(provisioning_data_t *out_data, int timeout_ms) {
  if (!s_portal_events || !out_data) {
    return ESP_ERR_INVALID_STATE;
  }
  TickType_t ticks = timeout_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
  EventBits_t bits =
      xEventGroupWaitBits(s_portal_events, PORTAL_SUBMITTED_BIT, pdFALSE, pdTRUE, ticks);
  if ((bits & PORTAL_SUBMITTED_BIT) == 0) {
    return ESP_ERR_TIMEOUT;
  }
  *out_data = s_submitted_data;
  return ESP_OK;
}

void wifi_portal_stop(void) {
  if (s_dns_task) {
    s_dns_running = false;
    if (s_dns_sock >= 0) {
      close(s_dns_sock);
      s_dns_sock = -1;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    s_dns_task = NULL;
  }
  if (s_httpd) {
    httpd_stop(s_httpd);
    s_httpd = NULL;
  }
}

esp_err_t wifi_connect_sta(const provisioning_data_t *data, int timeout_ms) {
  if (!data || !data->ssid[0]) {
    return ESP_ERR_INVALID_ARG;
  }

  esp_err_t netif_err = ensure_sta_netif();
  if (netif_err != ESP_OK) {
    return netif_err;
  }

  if (!s_sta_events) {
    s_sta_events = xEventGroupCreate();
  }
  if (!s_sta_events) {
    return ESP_ERR_NO_MEM;
  }
  xEventGroupClearBits(s_sta_events, WIFI_CONNECTED_BIT | WIFI_FAILED_BIT);
  s_retry_count = 0;

  esp_event_handler_instance_t wifi_handler = NULL;
  esp_event_handler_instance_t ip_handler = NULL;
  esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_sta_event_handler, NULL,
                                      &wifi_handler);
  esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_sta_event_handler, NULL,
                                      &ip_handler);

  wifi_config_t sta_config = {0};
  strncpy((char *)sta_config.sta.ssid, data->ssid, sizeof(sta_config.sta.ssid) - 1);
  strncpy((char *)sta_config.sta.password, data->password, sizeof(sta_config.sta.password) - 1);
  sta_config.sta.pmf_cfg.capable = true;
  sta_config.sta.pmf_cfg.required = false;

  esp_wifi_stop();
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
  ESP_ERROR_CHECK(esp_wifi_start());

  EventBits_t bits = xEventGroupWaitBits(s_sta_events, WIFI_CONNECTED_BIT | WIFI_FAILED_BIT,
                                         pdTRUE, pdFALSE, pdMS_TO_TICKS(timeout_ms));

  esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_handler);
  esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler);

  if (bits & WIFI_CONNECTED_BIT) {
    ESP_LOGI(TAG, "Connected to Wi-Fi: %s", data->ssid);
    return ESP_OK;
  }
  ESP_LOGW(TAG, "Failed to connect to Wi-Fi: %s", data->ssid);
  return ESP_FAIL;
}
