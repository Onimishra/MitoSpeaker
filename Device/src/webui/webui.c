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

#include "api.h"
#include "bus.h"
#include "dns_server.h"
#include "logger.h"
#include "messages.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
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

// Management SPA — built from Device/webui-src/ via `npm run build`.
// Falls back to a stub page (manage-stub.html in that same dir) at
// CMake configure time if the build artifact doesn't exist yet; the
// symbol is always present.
extern const uint8_t captive_html_start[] asm("_binary_captive_html_start");
extern const uint8_t captive_html_end[]   asm("_binary_captive_html_end");
extern const uint8_t manage_html_start[] asm("_binary_manage_html_start");
extern const uint8_t manage_html_end[]   asm("_binary_manage_html_end");

// --------------------------- state ---------------------------

typedef enum {
    WEBUI_INACTIVE,   // Wi-Fi off, HTTP server off; default idle state
    WEBUI_ACTIVE,     // AP up + HTTP server up
} webui_state_t;

static QueueHandle_t              s_queue;
static webui_state_t              s_state = WEBUI_INACTIVE;
static esp_netif_t               *s_ap_netif;
static httpd_handle_t             s_server;
static char                       s_ap_suffix[AP_SSID_SUFFIX_LEN + 1];   // 4 chars + NUL
static esp_event_handler_instance_t s_ap_evt_handler;

// Log when the driver has actually started beaconing — distinct from
// "we called esp_wifi_start() and it returned OK". The gap is usually
// tens of ms (well under phone scan cadence), but treating the event
// as the real "ready" moment is the semantically correct hook and
// gives us a clean seam for future work (e.g. withholding
// MSG_WEB_MODE_ENTERED until beacons are live).
static void on_wifi_ap_event(void *arg, esp_event_base_t base,
                             int32_t event_id, void *data) {
    (void)arg; (void)base; (void)data;
    if (event_id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "AP broadcasting (WIFI_EVENT_AP_START)");
    } else if (event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = data;
        ESP_LOGI(TAG, "station joined AID=%d mac=%02x:%02x:%02x:%02x:%02x:%02x",
                 e->aid, e->mac[0], e->mac[1], e->mac[2],
                 e->mac[3], e->mac[4], e->mac[5]);
    } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = data;
        ESP_LOGI(TAG, "station left AID=%d reason=%d", e->aid, e->reason);
    }
}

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

// Static asset table. Order doesn't matter; longest-prefix isn't
// needed since we match the full path verbatim. Add new files here
// (and extend the EMBED rules in src/CMakeLists.txt), no new handler
// wiring required.
typedef struct {
    const char    *path;           // request path, exact match
    const char    *content_type;   // Content-Type header
    const uint8_t *start;
    const uint8_t *end;
} static_asset_t;

// Routing here is by *Host header*, not just path:
//   - Host: mito.setup           → SPA at /         (clean URL the user types)
//   - Host: 192.168.4.1 + /manage → SPA              (Android Private DNS fallback)
//   - anything else              → captive landing  (CNA / probe / IP at "/")
//
// The captive landing is a tiny standalone HTML page that nudges the
// user into their default browser at http://mito.setup/. The full
// SPA can't run reliably in the iOS CNA / Android CaptivePortalLogin
// sandbox (file inputs, native <select>, alert/confirm don't work),
// so we keep the captive page deliberately minimal.

static esp_err_t serve_embedded(httpd_req_t *req, const static_asset_t *a) {
    httpd_resp_set_type(req, a->content_type);
    // Short cache — owners re-enter setup mode rarely enough that we
    // don't need aggressive caching, and a fresh page on each visit
    // avoids confusion when we push a new UI version with the next
    // flash.
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)a->start, a->end - a->start);
}

// Single wildcard handler. `httpd_config_t.uri_match_fn` is set to
// httpd_uri_match_wildcard below, so one `/*` entry catches every GET.
//
// Unknown paths serve the index page with 200 OK rather than a 302
// redirect. Reasons:
//   - iOS's captive probe (/hotspot-detect.html) considers *anything
//     but the literal "Success" body* as captive. Serving index.html
//     directly trips the detection AND fills the modal with the UI in
//     a single round-trip, no redirect chain to race / cache.
//   - Android (/generate_204) expects HTTP 204; any 200+body response
//     also flips captive mode.
//   - Windows (/connecttest.txt) expects specific plain text; any
//     divergent content triggers captive.
//   - 302s to the same origin can get cached or rejected by OS-level
//     captive-portal engines that try to avoid redirect loops, which
//     caused "first time shows content, second time black, third time
//     doesn't open" flakiness during 7b bring-up.
// The practical downside (a genuine typo to /foo shows the home page
// silently instead of a 404) is fine for this phase.
// Returns true if the request's Host header looks like our friendly
// hostname (mito.setup, manage.mito.setup, etc.) — i.e. the user came
// via the DNS hijack rather than typing the IP.
static bool host_is_friendly_name(httpd_req_t *req) {
    char host[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    // Strip ":port" if present.
    char *colon = strchr(host, ':');
    if (colon) *colon = '\0';
    // Anything that isn't a literal IPv4 we treat as the friendly path.
    // Captive probes use real domains (captive.apple.com, etc.) and we
    // serve those the captive landing — but those probes don't request
    // /manage, so they never reach the SPA branch below either way.
    return strstr(host, "mito.setup") != NULL;
}

static esp_err_t handle_any(httpd_req_t *req) {
    // Compare only the path portion of req->uri (drop query string).
    const char *path = req->uri;
    const char *q = strchr(path, '?');
    size_t path_len = q ? (size_t)(q - path) : strlen(path);

    bool is_root   = (path_len == 1 && path[0] == '/');
    bool is_manage = (path_len == 7 && strncmp(path, "/manage", 7) == 0);

    // One line per request so we can correlate URIs with downstream
    // httpd_sock_err lines. Without this, SPA-branch serves are silent
    // and a hung /manage looks identical in the log to no request at all.
    char host_dbg[64] = {0};
    httpd_req_get_hdr_value_str(req, "Host", host_dbg, sizeof(host_dbg));
    ESP_LOGI(TAG, "req '%s' host='%s'", req->uri, host_dbg);

    // SPA: explicit /manage path, or root on the friendly hostname.
    if (is_manage || (is_root && host_is_friendly_name(req))) {
        static const static_asset_t spa = {
            "/manage", "text/html; charset=utf-8", manage_html_start, manage_html_end
        };
        size_t spa_len = (size_t)(manage_html_end - manage_html_start);
        ESP_LOGI(TAG, "  -> SPA bundle (%u bytes)", (unsigned)spa_len);
        esp_err_t rc = serve_embedded(req, &spa);
        ESP_LOGI(TAG, "  <- SPA serve rc=%s", esp_err_to_name(rc));
        return rc;
    }

    // Anything else → captive landing. Includes the literal "/"
    // request from inside the iOS CNA (Host: 192.168.4.1) and every
    // captive-detection probe URL on every OS.
    static const static_asset_t cap = {
        "/", "text/html; charset=utf-8", captive_html_start, captive_html_end
    };
    ESP_LOGI(TAG, "serving captive landing for '%s'", req->uri);
    return serve_embedded(req, &cap);
}

static const httpd_uri_t URI_ANY = {
    .uri      = "/*",
    .method   = HTTP_GET,
    .handler  = handle_any,
    .user_ctx = NULL,
};

// Explicit "/" route. ESP-IDF's httpd_uri_match_wildcard handles `/*`
// matching `/` correctly per its implementation, but registering the
// root separately is defensive: it also ensures the root can be served
// even if uri_match_fn ever reverts to exact-strncmp, and guards
// against future firmware picking up a different matcher default.
static const httpd_uri_t URI_ROOT = {
    .uri      = "/",
    .method   = HTTP_GET,
    .handler  = handle_any,
    .user_ctx = NULL,
};

// --------------------------- AP + server lifecycle ---------------------------

static esp_err_t bring_up_ap(void) {
    // Fresh suffix per bring-up so phones see this as a new network and
    // re-surface the captive-portal prompt.
    generate_random_suffix(s_ap_suffix);

    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif) return ESP_FAIL;

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    WEBUI_RETURN_ON_ERR(esp_wifi_init(&cfg));

    // Listen for AP lifecycle events. Mainly gives us a clean "AP is
    // now broadcasting" log line (distinct from "esp_wifi_start()
    // returned"), plus visibility into station join/leave during
    // captive debugging. Registered per bring-up so teardown can undo
    // it symmetrically via esp_event_handler_instance_unregister.
    WEBUI_RETURN_ON_ERR(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_ap_event, NULL, &s_ap_evt_handler));

    wifi_config_t wc = {0};
    int n = snprintf((char *)wc.ap.ssid, sizeof(wc.ap.ssid),
                     "%s%s", AP_SSID_PREFIX, s_ap_suffix);
    wc.ap.ssid_len       = (n > 0) ? (uint8_t)n : 0;
    wc.ap.authmode       = WIFI_AUTH_OPEN;
    wc.ap.max_connection = AP_MAX_CONN;
    wc.ap.channel        = AP_CHANNEL;

    WEBUI_RETURN_ON_ERR(esp_wifi_set_mode(WIFI_MODE_AP));
    WEBUI_RETURN_ON_ERR(esp_wifi_set_config(WIFI_IF_AP, &wc));

    // Advertise the captive-portal URI via DHCP option 114 (RFC 8910).
    // Modern iOS (14+) and Android (11+) pop the captive-portal modal
    // based on this alone. Older phones / Windows fall back to the
    // DNS hijack + HTTP probe redirect (see dns_server.c and
    // redirect_to_portal() below).
    //
    // Must be set BEFORE esp_wifi_start(): the netif already exists at
    // this point (esp_netif_create_default_wifi_ap above), but the
    // DHCP server hasn't started yet, so dhcps_option() can install the
    // advertised value cleanly. Setting it after wifi_start races the
    // DHCP-server auto-start and lost reliably enough that one session
    // would succeed and the next would return
    // ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED.
    static const char CAPTIVE_URI[] = "http://192.168.4.1/";
    esp_err_t cap_err = esp_netif_dhcps_option(
        s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
        (void *)CAPTIVE_URI, sizeof(CAPTIVE_URI) - 1);
    if (cap_err != ESP_OK) {
        ESP_LOGW(TAG, "captive-portal DHCP option not set: %s "
                      "(DNS hijack will still flip phones into captive mode)",
                 esp_err_to_name(cap_err));
    }

    WEBUI_RETURN_ON_ERR(esp_wifi_start());

    // Cap TX power. Default is +20 dBm (78 in 0.25 dBm units) which
    // peaks the rail at ~500 mA on TX bursts — enough to brown the
    // device out on battery during AP bring-up. The phone we serve
    // is right next to the speaker, so +11 dBm (44 units) is
    // plenty of margin and meaningfully lowers the peak draw.
    // Must be called AFTER esp_wifi_start() per the IDF API.
    esp_err_t txp_err = esp_wifi_set_max_tx_power(44);
    if (txp_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_max_tx_power(+11dBm): %s — running at default",
                 esp_err_to_name(txp_err));
    }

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
    // Required so the `/*` URI in URI_ANY matches every path (default
    // match_fn does exact-string compare).
    config.uri_match_fn      = httpd_uri_match_wildcard;
    // Captive-portal clients (iOS especially) pummel the server with
    // parallel probe connections as they run their detection cycle,
    // and the httpd default of 7 open sockets gets exhausted quickly
    // enough to produce `accept: errno 23` (ENFILE) after a few
    // reconnects. LRU purge lets us drop the oldest idle connection
    // when a new one arrives instead of refusing it.
    config.lru_purge_enable  = true;
    config.max_open_sockets  = 13;   // httpd hard-caps at LWIP_MAX_SOCKETS - 3
    // Default is 8 handlers; we're now well past that: static routes
    // (/, /*, /manage) + 15 API routes (read, mutate, upload, settings,
    // exit). Set with room for Phase 10 additions. Exceeding this
    // cap causes silent registration failures — the last-registered
    // URIs drop off, which in our case is the wildcard `/*` fallback
    // and the captive-portal catch-all stops working. Bit me once
    // (Apr 2026) when Settings endpoints pushed us over 16.
    config.max_uri_handlers  = 24;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) return err;

    // Order matters with wildcard URI match: specific paths first so
    // the generic catch-all doesn't shadow them.
    //   1. /api/* handlers (registered by api_register) — real JSON API
    //   2. /                                             — index page
    //   3. /*                                            — catch-all fallback
    esp_err_t api_err = api_register(s_server);
    if (api_err != ESP_OK) {
        ESP_LOGE(TAG, "api_register: %s", esp_err_to_name(api_err));
        httpd_stop(s_server);
        s_server = NULL;
        return api_err;
    }
    esp_err_t r1 = httpd_register_uri_handler(s_server, &URI_ROOT);
    esp_err_t r2 = httpd_register_uri_handler(s_server, &URI_ANY);
    if (r1 != ESP_OK || r2 != ESP_OK) {
        ESP_LOGE(TAG, "static-route register failed (root=%s any=%s) — bump max_uri_handlers",
                 esp_err_to_name(r1), esp_err_to_name(r2));
        httpd_stop(s_server);
        s_server = NULL;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "HTTP server up on port 80 (wildcard handler, captive + SPA routes)");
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
    // DNS server first — it holds a UDP socket bound to the netif; close
    // it before esp_netif_destroy_default_wifi() pulls lwIP out from
    // under it.
    dns_server_stop();
    if (s_ap_evt_handler) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              s_ap_evt_handler);
        s_ap_evt_handler = NULL;
    }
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
    // DNS hijack is best-effort: if it fails to bind (EADDRINUSE etc.)
    // we still have a usable AP + server — the owner just won't get
    // the captive modal on older phones, same UX as RFC-8910-only.
    if (dns_server_start() != ESP_OK) {
        ESP_LOGW(TAG, "DNS hijack failed to start — continuing without it "
                      "(captive modal will rely on DHCP option 114 only)");
    }
    s_state = WEBUI_ACTIVE;
    // Announce mode change so controls/playback/leds can react.
    msg_t entered = { .kind = MSG_WEB_MODE_ENTERED };
    bus_publish(&entered);
    msg_t leds_pulse = { .kind = MSG_LED_WEB_MODE_PULSE };
    bus_publish(&leds_pulse);
    // Release the SD logging sink to free ~10 KB for the AP / HTTP
    // server. Done LAST so the entry sequence (AP up, server up,
    // ENTERED handlers) is captured to SD. From here on only SPIFFS
    // captures, and the gap is recovered to SD on the next boot.
    logger_disable_sd_sink();
}

static void exit_active(void) {
    if (s_state == WEBUI_INACTIVE) return;
    ESP_LOGI(TAG, "exiting web-management mode");
    // Bring the SD sink back BEFORE we tear down so the tear-down
    // sequence (server stop, AP stop, EXITED handlers) is captured
    // to SD as well as SPIFFS. The wifi/HTTP side is finishing, so
    // the RAM is becoming available again.
    logger_enable_sd_sink();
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
        // Block on the queue but wake periodically while ACTIVE so we
        // can log heap drift. Used to chase a heap leak observed during
        // upload sessions — printing free heap on a fixed cadence lets
        // us tell whether the loss correlates with captive probes
        // alone, uploads, deletes, or something else. While INACTIVE
        // the timeout is portMAX_DELAY so we stay fully event-driven.
        TickType_t wait = (s_state == WEBUI_ACTIVE)
            ? pdMS_TO_TICKS(5000) : portMAX_DELAY;
        if (xQueueReceive(s_queue, &msg, wait) != pdTRUE) {
            if (s_state == WEBUI_ACTIVE) {
                ESP_LOGI(TAG, "heap: free=%u (internal=%u, dma=%u, min_ever=%u)",
                         (unsigned)esp_get_free_heap_size(),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
                         (unsigned)esp_get_minimum_free_heap_size());
            }
            continue;
        }
        switch (msg.kind) {
            case MSG_CHORD_HELD_5S:
                // Chord toggles the mode. Each chord publish fires only
                // once per hold (controls' s_chord_emitted flag), so we
                // don't need our own debouncing here.
                if (s_state == WEBUI_INACTIVE) enter_active();
                else                           exit_active();
                break;

            case MSG_WEB_MODE_EXIT_REQUEST:
                // POST /api/exit from the web UI. One-way — ignore while
                // inactive (can't happen since httpd is down, but defensive).
                if (s_state == WEBUI_ACTIVE) exit_active();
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

    bus_subscribe(MSG_CHORD_HELD_5S,         s_queue);
    bus_subscribe(MSG_WEB_MODE_EXIT_REQUEST, s_queue);
    bus_subscribe(MSG_SHUTDOWN_GRACEFUL,     s_queue);

    BaseType_t ok = xTaskCreatePinnedToCore(
        webui_task, "webui_task", WEBUI_TASK_STACK, NULL,
        WEBUI_TASK_PRIO, NULL, WEBUI_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
