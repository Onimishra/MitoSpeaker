// api.c — JSON API handlers for the setup web UI (Phase 7c).
//
// Phase 7c-a scope (this file): read-only endpoints plus the exit
// action. Mutation (7c-b) and upload (7c-c) extend the file later.
//
//   GET  /api/tracks           -> [ { path, duration_ms, ... }, ... ]
//   GET  /api/playlists        -> [ { id, name, track_count, cards } ]
//   GET  /api/playlists/:id    -> { id, name, tracks, cards, config }
//   GET  /api/current-card     -> { uid } or { uid: null }
//   POST /api/exit             -> 204, publishes MSG_WEB_MODE_EXIT_REQUEST
//
// JSON shape rules:
//   - snake_case keys
//   - arrays over dict-of-objects when order matters
//   - primitives over nested objects when the nesting wouldn't add info
//   - resume_mode encoded as the string form ("playlist_start" |
//     "track_start" | "position") for human readability; server
//     tolerates the numeric form on mutation (Phase 7c-b) for
//     round-trip convenience
//
// Memory / size: cJSON builds in heap. For "everything we own" payloads
// (tracks list on a library of 500 files) this can reach ~100 KB of
// JSON text. Works on ESP32-S3's ~250 KB heap today; if we ever push
// past it, the fix is to stream with httpd_resp_send_chunk rather than
// building a single string. Flagged here so it's not a mystery later.

#include "api.h"

#include "bus.h"
#include "content.h"
#include "messages.h"
#include "playback.h"

#include "cJSON.h"
#include "esp_err.h"
#include "esp_log.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

static const char *TAG = "api";

// --------------------------- helpers ---------------------------

static void send_json_status(httpd_req_t *req, const char *status, const char *body) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *message) {
    char body[160];
    snprintf(body, sizeof(body), "{\"error\":\"%s\"}", message);
    send_json_status(req, status, body);
    return ESP_OK;
}

// cJSON_Print allocates — caller must free. We wrap to also set the
// correct Content-Type + cache headers and handle the null case.
static esp_err_t send_json_tree(httpd_req_t *req, cJSON *root) {
    if (!root) return send_json_error(req, "500 Internal Server Error", "out of memory");
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) return send_json_error(req, "500 Internal Server Error", "serialize failed");
    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    free(out);
    return err;
}

static void uid_to_colon_hex(const uint8_t *uid, uint8_t len, char *out, size_t sz) {
    // Format: "AA:BB:CC:DD" — matches cards.json storage format + AGENTS.md.
    size_t off = 0;
    for (uint8_t i = 0; i < len && off + 3 < sz; i++) {
        off += snprintf(out + off, sz - off, "%s%02X", (i == 0 ? "" : ":"), uid[i]);
    }
    out[off] = '\0';
}

static const char *resume_mode_name(resume_mode_t m) {
    switch (m) {
        case RESUME_MODE_PLAYLIST_START: return "playlist_start";
        case RESUME_MODE_TRACK_START:    return "track_start";
        case RESUME_MODE_POSITION:       return "position";
    }
    return "unknown";
}

// Extract path params from wildcard URIs. req->uri example:
// "/api/playlists/12" → returns 12. Returns 0 on parse failure, which
// all callers treat as "invalid id" and reject with 404.
static uint16_t parse_uint16_after_prefix(const char *uri, const char *prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(uri, prefix, plen) != 0) return 0;
    const char *tail = uri + plen;
    char *endp = NULL;
    long v = strtol(tail, &endp, 10);
    if (endp == tail || v <= 0 || v > 65535) return 0;
    return (uint16_t)v;
}

// --------------------------- GET /api/tracks ---------------------------

static esp_err_t handle_get_tracks(httpd_req_t *req) {
    cJSON *root = cJSON_CreateArray();
    if (!root) return send_json_error(req, "500 Internal Server Error", "oom");
    for (uint16_t i = 0; ; i++) {
        track_info_t t;
        if (content_get_track(i, &t) != ESP_OK) break;
        cJSON *obj = cJSON_CreateObject();
        if (!obj) break;
        cJSON_AddStringToObject(obj, "path", t.path);
        cJSON_AddNumberToObject(obj, "duration_ms", (double)t.duration_ms);
        cJSON_AddNumberToObject(obj, "sample_rate", (double)t.sample_rate);
        cJSON_AddNumberToObject(obj, "channels",    (double)t.channels);
        cJSON_AddItemToArray(root, obj);
    }
    return send_json_tree(req, root);
}

// --------------------------- GET /api/playlists ---------------------------

// Fills `cards_arr` with UIDs bound to the given playlist. Iterates
// all cards once; O(cards) per call. For the "list all playlists"
// endpoint this is O(playlists * cards), which for realistic sizes
// (<50 playlists, <20 cards) is trivial.
static void append_cards_for_playlist(cJSON *cards_arr, uint16_t pid) {
    for (uint16_t i = 0; ; i++) {
        uint8_t uid[CONTENT_MAX_UID_LEN];
        uint8_t uid_len;
        uint16_t card_pid;
        if (content_get_card_at(i, uid, &uid_len, &card_pid) != ESP_OK) break;
        if (card_pid != pid) continue;
        char uid_str[CONTENT_MAX_UID_LEN * 3 + 1];
        uid_to_colon_hex(uid, uid_len, uid_str, sizeof(uid_str));
        cJSON_AddItemToArray(cards_arr, cJSON_CreateString(uid_str));
    }
}

static esp_err_t handle_get_playlists(httpd_req_t *req) {
    cJSON *root = cJSON_CreateArray();
    if (!root) return send_json_error(req, "500 Internal Server Error", "oom");
    for (uint16_t i = 0; ; i++) {
        uint16_t pid;
        if (content_get_playlist_id_at(i, &pid) != ESP_OK) break;
        char name[CONTENT_MAX_NAME_LEN];
        uint16_t tcount;
        playlist_config_t cfg;
        if (content_get_playlist_info(pid, name, sizeof(name), &tcount, &cfg) != ESP_OK) continue;
        cJSON *obj = cJSON_CreateObject();
        if (!obj) break;
        cJSON_AddNumberToObject(obj, "id",          (double)pid);
        cJSON_AddStringToObject(obj, "name",        name);
        cJSON_AddNumberToObject(obj, "track_count", (double)tcount);
        cJSON *cards = cJSON_AddArrayToObject(obj, "cards");
        if (cards) append_cards_for_playlist(cards, pid);
        cJSON_AddItemToArray(root, obj);
    }
    return send_json_tree(req, root);
}

// --------------------------- GET /api/playlists/:id ---------------------------

static esp_err_t handle_get_playlist_detail(httpd_req_t *req) {
    uint16_t pid = parse_uint16_after_prefix(req->uri, "/api/playlists/");
    if (pid == 0) return send_json_error(req, "404 Not Found", "invalid playlist id");

    char name[CONTENT_MAX_NAME_LEN];
    uint16_t tcount;
    playlist_config_t cfg;
    if (content_get_playlist_info(pid, name, sizeof(name), &tcount, &cfg) != ESP_OK) {
        return send_json_error(req, "404 Not Found", "no such playlist");
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) return send_json_error(req, "500 Internal Server Error", "oom");
    cJSON_AddNumberToObject(root, "id",   (double)pid);
    cJSON_AddStringToObject(root, "name", name);

    cJSON *tracks = cJSON_AddArrayToObject(root, "tracks");
    if (tracks) {
        for (uint16_t i = 0; i < tcount; i++) {
            char path[CONTENT_MAX_PATH_LEN];
            if (content_get_playlist_track(pid, i, path, sizeof(path)) == ESP_OK) {
                cJSON_AddItemToArray(tracks, cJSON_CreateString(path));
            }
        }
    }

    cJSON *cards = cJSON_AddArrayToObject(root, "cards");
    if (cards) append_cards_for_playlist(cards, pid);

    cJSON *config = cJSON_AddObjectToObject(root, "config");
    if (config) {
        cJSON_AddStringToObject(config, "resume_mode",  resume_mode_name(cfg.resume_mode));
        cJSON_AddBoolToObject(config,   "auto_advance", cfg.auto_advance);
    }

    return send_json_tree(req, root);
}

// --------------------------- GET /api/current-card ---------------------------

static esp_err_t handle_get_current_card(httpd_req_t *req) {
    uint8_t uid[CONTENT_MAX_UID_LEN];
    uint8_t len;
    cJSON *root = cJSON_CreateObject();
    if (!root) return send_json_error(req, "500 Internal Server Error", "oom");
    if (playback_get_current_card_uid(uid, &len) == ESP_OK) {
        char uid_str[CONTENT_MAX_UID_LEN * 3 + 1];
        uid_to_colon_hex(uid, len, uid_str, sizeof(uid_str));
        cJSON_AddStringToObject(root, "uid", uid_str);
        // Include the bound playlist so the UI can light up the "already
        // bound to …" row in one request instead of two. Null when
        // unbound (unknown card).
        uint16_t pid = content_playlist_for_card(uid, len);
        if (pid != CONTENT_INVALID_ID) {
            cJSON_AddNumberToObject(root, "playlist_id", (double)pid);
        } else {
            cJSON_AddNullToObject(root, "playlist_id");
        }
    } else {
        cJSON_AddNullToObject(root, "uid");
        cJSON_AddNullToObject(root, "playlist_id");
    }
    return send_json_tree(req, root);
}

// --------------------------- POST /api/exit ---------------------------

static esp_err_t handle_post_exit(httpd_req_t *req) {
    ESP_LOGI(TAG, "POST /api/exit — publishing MSG_WEB_MODE_EXIT_REQUEST");
    // Respond first so the client gets its 204 before webui/ tears the
    // HTTP server down. The actor handles the request off the bus.
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, NULL, 0);
    msg_t m = { .kind = MSG_WEB_MODE_EXIT_REQUEST };
    bus_publish(&m);
    return ESP_OK;
}

// --------------------------- registration ---------------------------

static const httpd_uri_t URI_GET_TRACKS = {
    .uri = "/api/tracks", .method = HTTP_GET, .handler = handle_get_tracks, .user_ctx = NULL };
static const httpd_uri_t URI_GET_PLAYLISTS = {
    .uri = "/api/playlists", .method = HTTP_GET, .handler = handle_get_playlists, .user_ctx = NULL };
static const httpd_uri_t URI_GET_PLAYLIST_DETAIL = {
    // Wildcard: matches /api/playlists/<id>. The wildcard matcher was
    // enabled in webui.c.
    .uri = "/api/playlists/*", .method = HTTP_GET, .handler = handle_get_playlist_detail, .user_ctx = NULL };
static const httpd_uri_t URI_GET_CURRENT_CARD = {
    .uri = "/api/current-card", .method = HTTP_GET, .handler = handle_get_current_card, .user_ctx = NULL };
static const httpd_uri_t URI_POST_EXIT = {
    .uri = "/api/exit", .method = HTTP_POST, .handler = handle_post_exit, .user_ctx = NULL };

esp_err_t api_register(httpd_handle_t server) {
    // Registration order matters when uri_match_fn is wildcard — the
    // server walks registrations in order and picks the first match.
    // More specific routes before less specific:
    //   /api/playlists           (exact, comes before /api/playlists/* so
    //                             the wildcard doesn't shadow it)
    //   /api/playlists/*         (wildcard detail)
    //   /api/tracks, etc.        (exact, order doesn't matter amongst these)
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_PLAYLISTS));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_PLAYLIST_DETAIL));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_TRACKS));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_CURRENT_CARD));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_POST_EXIT));
    return ESP_OK;
}
