// webui.c — web-management mode actor.
//
// Brings a Wi-Fi SoftAP + HTTP server up and down on the prev+next chord.
// Lazy init: everything stays de-initialized during normal playback so
// Wi-Fi's ~50 KB of RAM is only paid when the owner is actually managing
// the device.
//
// Phase 7a scope: AP up, HTTP server up with handlers that serve the
// embedded index.html / style.css / app.js. Everything else 404s. No
// captive-portal DNS yet (7b), no JSON API yet (7c).
//
// AP SSID is "Mito-Setup-XXXX" where XXXX is a 4-letter random suffix
// REGENERATED every bring-up. Phones only show the captive-portal prompt
// automatically when the SSID is new to them — reusing the same suffix
// across reboots made the prompt stop appearing for returning phones, so
// we burn a fresh one each time instead. Auth is OPEN by design — the AP
// is short-lived, proximity-gated, and has no user data risk worth
// guarding with a shared password.

#include "webui.h"

#include "bus.h"
#include "messages.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include <string.h>

// --------------------------- configuration ---------------------------

#define WEBUI_QUEUE_DEPTH        4
#define WEBUI_TASK_STACK      4096
#define WEBUI_TASK_PRIO          3
#define WEBUI_TASK_CORE          0

#define AP_SSID_PREFIX           "Mito-Setup-"
#define AP_SSID_SUFFIX_LEN       4
#define AP_CHANNEL               1
#define AP_MAX_CONN              4

// Upload handling (for Phase 7c) wants a generous socket timeout so a
// slow phone upload doesn't drop mid-transfer. ~30 s each way covers
// most real-world conditions; the actual upload size limit is enforced
// at the upload handler, not here.
#define HTTPD_RECV_TIMEOUT_S    30
#define HTTPD_SEND_TIMEOUT_S    30
#define HTTPD_STACK_SIZE      8192

static const char *TAG = "webui";

// Log-and-return helper for Wi-Fi bring-up calls. Defined up here so it's
// visible to bring_up_ap() below (the old definition at end-of-file was
// a latent compile bug).
#define WEBUI_RETURN_ON_ERR(expr) do {                                  \
    esp_err_t __e = (expr);                                             \
    if (__e != ESP_OK) {                                                \
        ESP_LOGE(TAG, #expr ": %s", esp_err_to_name(__e));              \
        return __e;                                                     \
    }                                                                   \
} while (0)

// --------------------------- embedded assets ---------------------------

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");
extern const uint8_t style_css_start[]  asm("_binary_style_css_start");
extern const uint8_t style_css_end[]    asm("_binary_style_css_end");
extern const uint8_t app_js_start[]     asm("_binary_app_js_start");
extern const uint8_t app_js_end[]       asm("_binary_app_js_end");

// --------------------------- state ---------------------------

typedef enum {
    WEBUI_INACTIVE,   // Wi-Fi off, HTTP server off; default idle state
    WEBUI_ACTIVE,     // AP up + HTTP server up
} webui_state_t;

static QueueHandle_t   s_queue;
static webui_state_t   s_state = WEBUI_INACTIVE;
static esp_netif_t    *s_ap_netif;
static httpd_handle_t  s_server;
static char            s_ap_suffix[AP_SSID_SUFFIX_LEN + 1];   // 4 chars + NUL

// --------------------------- AP SSID suffix ---------------------------

// Fresh suffix on every bring-up — a new SSID string is what triggers
// phones to auto-open the captive portal. See the file header.
static void generate_random_suffix(char out[AP_SSID_SUFFIX_LEN + 1]) {
    // Uppercase A..Z, 4 chars. esp_random() is seeded from the hardware
    // RNG which is available well before Wi-Fi starts, so this is safe
    // to call pre-bring-up.
    for (int i = 0; i < AP_SSID_SUFFIX_LEN; i++) {
        out[i] = 'A' + (esp_random() % 26);
    }
    out[AP_SSID_SUFFIX_LEN] = '\0';
}

// --------------------------- HTTP handlers ---------------------------

static esp_err_t serve_embedded(httpd_req_t *req,
                                const char *content_type,
                                const uint8_t *start,
                                const uint8_t *end) {
    httpd_resp_set_type(req, content_type);
    // Short cache — owners re-enter setup mode rarely enough that we don't
    // need aggressive caching, and a fresh page on each visit avoids
    // confusion when we push a new UI version with the next flash.
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)start, end - start);
}

static esp_err_t handle_index(httpd_req_t *req) {
    return serve_embedded(req, "text/html; charset=utf-8",
                          index_html_start, index_html_end);
}

static esp_err_t handle_style(httpd_req_t *req) {
    return serve_embedded(req, "text/css; charset=utf-8",
                          style_css_start, style_css_end);
}

static esp_err_t handle_app_js(httpd_req_t *req) {
    return serve_embedded(req, "application/javascript; charset=utf-8",
                          app_js_start, app_js_end);
}

static const httpd_uri_t URI_INDEX = {
    .uri = "/", .method = HTTP_GET, .handler = handle_index, .user_ctx = NULL };
static const httpd_uri_t URI_STYLE = {
    .uri = "/style.css", .method = HTTP_GET, .handler = handle_style, .user_ctx = NULL };
static const httpd_uri_t URI_APP_JS = {
    .uri = "/app.js", .method = HTTP_GET, .handler = handle_app_js, .user_ctx = NULL };

// --------------------------- AP + server lifecycle ---------------------------

static esp_err_t bring_up_ap(void) {
    // Fresh suffix per bring-up so phones see this as a new network and
    // re-surface the captive-portal prompt.
    generate_random_suffix(s_ap_suffix);

    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif) return ESP_FAIL;

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    WEBUI_RETURN_ON_ERR(esp_wifi_init(&cfg));

    wifi_config_t wc = {0};
    int n = snprintf((char *)wc.ap.ssid, sizeof(wc.ap.ssid),
                     "%s%s", AP_SSID_PREFIX, s_ap_suffix);
    wc.ap.ssid_len       = (n > 0) ? (uint8_t)n : 0;
    wc.ap.authmode       = WIFI_AUTH_OPEN;
    wc.ap.max_connection = AP_MAX_CONN;
    wc.ap.channel        = AP_CHANNEL;

    WEBUI_RETURN_ON_ERR(esp_wifi_set_mode(WIFI_MODE_AP));
    WEBUI_RETURN_ON_ERR(esp_wifi_set_config(WIFI_IF_AP, &wc));
    WEBUI_RETURN_ON_ERR(esp_wifi_start());

    // Advertise the captive-portal URI via DHCP option 114 (RFC 8910).
    // Modern iOS (14+) and Android (11+) pop the captive-portal modal
    // based on this alone; older phones or Windows may need the DNS +
    // probe-URL redirect that's scoped to Phase 7b.
    //
    // The esp_netif DHCP server must be stopped before changing options
    // and restarted after — that's the documented contract. We tolerate
    // failures here: a missing captive modal is a UX papercut, not a
    // reason to tear down the whole AP.
    static const char CAPTIVE_URI[] = "http://192.168.4.1/";
    esp_netif_dhcp_status_t dhcp_status;
    if (esp_netif_dhcps_get_status(s_ap_netif, &dhcp_status) == ESP_OK &&
        dhcp_status == ESP_NETIF_DHCP_STARTED) {
        esp_netif_dhcps_stop(s_ap_netif);
    }
    esp_err_t cap_err = esp_netif_dhcps_option(
        s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
        (void *)CAPTIVE_URI, sizeof(CAPTIVE_URI) - 1);
    if (cap_err != ESP_OK) {
        ESP_LOGW(TAG, "captive-portal DHCP option not set: %s",
                 esp_err_to_name(cap_err));
    }
    esp_netif_dhcps_start(s_ap_netif);

    ESP_LOGI(TAG, "AP up: SSID=\"%s%s\" open (no password), channel %d, captive=%s",
             AP_SSID_PREFIX, s_ap_suffix, AP_CHANNEL, CAPTIVE_URI);
    return ESP_OK;
}

static esp_err_t bring_up_server(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size        = HTTPD_STACK_SIZE;
    config.recv_wait_timeout = HTTPD_RECV_TIMEOUT_S;
    config.send_wait_timeout = HTTPD_SEND_TIMEOUT_S;
    config.core_id           = 0;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) return err;

    httpd_register_uri_handler(s_server, &URI_INDEX);
    httpd_register_uri_handler(s_server, &URI_STYLE);
    httpd_register_uri_handler(s_server, &URI_APP_JS);

    ESP_LOGI(TAG, "HTTP server up on port 80");
    return ESP_OK;
}

static void tear_down_server(void) {
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
        ESP_LOGI(TAG, "HTTP server stopped");
    }
}

static void tear_down_ap(void) {
    esp_wifi_stop();
    esp_wifi_deinit();
    if (s_ap_netif) {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }
    ESP_LOGI(TAG, "AP down");
}

// --------------------------- state transitions ---------------------------

static void enter_active(void) {
    if (s_state == WEBUI_ACTIVE) return;
    ESP_LOGI(TAG, "entering web-management mode");
    if (bring_up_ap() != ESP_OK || bring_up_server() != ESP_OK) {
        ESP_LOGE(TAG, "web-mode bring-up failed — tearing down and signalling error");
        tear_down_server();
        tear_down_ap();
        msg_t m = { .kind = MSG_LED_ERROR };
        m.payload.error.code = 6;   // ERR_CODE_WIFI_AP per AGENTS.md
        bus_publish(&m);
        return;
    }
    s_state = WEBUI_ACTIVE;
    // Announce mode change so controls/playback/leds can react.
    msg_t entered = { .kind = MSG_WEB_MODE_ENTERED };
    bus_publish(&entered);
    msg_t leds_pulse = { .kind = MSG_LED_WEB_MODE_PULSE };
    bus_publish(&leds_pulse);
}

static void exit_active(void) {
    if (s_state == WEBUI_INACTIVE) return;
    ESP_LOGI(TAG, "exiting web-management mode");
    tear_down_server();
    tear_down_ap();
    s_state = WEBUI_INACTIVE;
    msg_t exited = { .kind = MSG_WEB_MODE_EXITED };
    bus_publish(&exited);
    msg_t leds_clear = { .kind = MSG_LED_CLEAR };
    bus_publish(&leds_clear);
}

// --------------------------- task body ---------------------------

static void webui_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, state=INACTIVE");
    msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) continue;
        switch (msg.kind) {
            case MSG_CHORD_HELD_5S:
                // Chord toggles the mode. Each chord publish fires only
                // once per hold (controls' s_chord_emitted flag), so we
                // don't need our own debouncing here.
                if (s_state == WEBUI_INACTIVE) enter_active();
                else                           exit_active();
                break;

            case MSG_SHUTDOWN_GRACEFUL:
                // Tear down the AP so Wi-Fi is quiet before the DFR cuts
                // the rail. No MSG_WEB_MODE_EXITED follow-up — the device
                // is about to die, no one else needs to react.
                if (s_state == WEBUI_ACTIVE) {
                    ESP_LOGI(TAG, "shutdown during web mode — tearing down AP");
                    tear_down_server();
                    tear_down_ap();
                    s_state = WEBUI_INACTIVE;
                }
                break;

            default:
                ESP_LOGD(TAG, "unexpected msg kind %d", (int)msg.kind);
                break;
        }
    }
}

// --------------------------- public start ---------------------------

esp_err_t webui_start(void) {
    s_queue = xQueueCreate(WEBUI_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    bus_subscribe(MSG_CHORD_HELD_5S,     s_queue);
    bus_subscribe(MSG_SHUTDOWN_GRACEFUL, s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        webui_task, "webui_task", WEBUI_TASK_STACK, NULL,
        WEBUI_TASK_PRIO, NULL, WEBUI_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
