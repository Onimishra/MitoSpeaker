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

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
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

// Parse a URL path segment immediately after `prefix` up to the next
// '/', end of string, or '?' — used for non-numeric path params like
// /api/cards/:uid/.... Writes to out (NUL-terminated, truncated at
// out_sz-1). Returns the length copied, or 0 if prefix didn't match.
static size_t extract_path_segment(const char *uri, const char *prefix,
                                   char *out, size_t out_sz) {
    size_t plen = strlen(prefix);
    if (strncmp(uri, prefix, plen) != 0) return 0;
    const char *start = uri + plen;
    const char *end = start;
    while (*end && *end != '/' && *end != '?') end++;
    size_t len = (size_t)(end - start);
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, start, len);
    out[len] = '\0';
    return len;
}

// Parse a "AA:BB:CC:DD" style UID into raw bytes. Tolerates lowercase
// and missing separators ("AABBCCDD" also works). Returns the number
// of bytes written, or 0 on parse failure.
static uint8_t parse_colon_hex_uid(const char *str, uint8_t *out, size_t out_sz) {
    uint8_t count = 0;
    const char *p = str;
    while (*p && count < out_sz) {
        while (*p == ':') p++;
        if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1])) {
            return 0;
        }
        char byte_str[3] = { p[0], p[1], 0 };
        out[count++] = (uint8_t)strtol(byte_str, NULL, 16);
        p += 2;
    }
    if (*p != '\0') return 0;   // trailing garbage
    return count;
}

// Read the full request body into a freshly-allocated buffer. Caller
// frees with free(). Returns ESP_OK on success; *out_buf is a
// NUL-terminated string (one past the content-length allocation).
// Caps at `max_len` and returns ESP_ERR_INVALID_SIZE if the body is
// larger — the webui/ doesn't accept arbitrarily large mutation
// payloads. On empty body (content-length 0), *out_buf = strdup("")
// and ESP_OK.
static esp_err_t read_body(httpd_req_t *req, size_t max_len, char **out_buf) {
    *out_buf = NULL;
    int total = req->content_len;
    if (total < 0) return ESP_ERR_INVALID_ARG;
    if ((size_t)total > max_len) return ESP_ERR_INVALID_SIZE;

    char *buf = malloc((size_t)total + 1);
    if (!buf) return ESP_ERR_NO_MEM;

    int off = 0;
    while (off < total) {
        int n = httpd_req_recv(req, buf + off, total - off);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;  // retry per docs
            free(buf);
            return ESP_FAIL;
        }
        off += n;
    }
    buf[total] = '\0';
    *out_buf = buf;
    return ESP_OK;
}

// Parse JSON body + return root. On error, emits the appropriate 4xx
// reply and returns NULL. Caller cJSON_Delete's on success.
#define BODY_MAX_BYTES 4096   // playlists/cards are tiny; 4 KB is generous

static cJSON *read_json_body(httpd_req_t *req) {
    char *raw = NULL;
    esp_err_t err = read_body(req, BODY_MAX_BYTES, &raw);
    if (err == ESP_ERR_INVALID_SIZE) {
        send_json_error(req, "413 Payload Too Large", "body exceeds 4 KB");
        return NULL;
    }
    if (err != ESP_OK || !raw) {
        send_json_error(req, "400 Bad Request", "could not read body");
        return NULL;
    }
    cJSON *root = cJSON_Parse(raw);
    free(raw);
    if (!root) {
        send_json_error(req, "400 Bad Request", "malformed JSON");
        return NULL;
    }
    return root;
}

// Accept the resume_mode value in either string form (for humans) or
// integer form (for round-tripping our own GET output). Writes into
// *out and returns true on success; returns false for unknown values
// (caller should 400).
static bool parse_resume_mode(const cJSON *item, resume_mode_t *out) {
    if (cJSON_IsString(item)) {
        const char *s = item->valuestring;
        if (strcmp(s, "playlist_start") == 0) { *out = RESUME_MODE_PLAYLIST_START; return true; }
        if (strcmp(s, "track_start")    == 0) { *out = RESUME_MODE_TRACK_START;    return true; }
        if (strcmp(s, "position")       == 0) { *out = RESUME_MODE_POSITION;       return true; }
        return false;
    }
    if (cJSON_IsNumber(item)) {
        int v = item->valueint;
        if (v < 0 || v > 2) return false;
        *out = (resume_mode_t)v;
        return true;
    }
    return false;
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

// --------------------------- POST /api/playlists ---------------------------

static esp_err_t handle_post_playlists(httpd_req_t *req) {
    cJSON *body = read_json_body(req);
    if (!body) return ESP_OK;   // error already sent

    cJSON *name_j = cJSON_GetObjectItemCaseSensitive(body, "name");
    if (!cJSON_IsString(name_j) || !name_j->valuestring || !*name_j->valuestring) {
        cJSON_Delete(body);
        return send_json_error(req, "400 Bad Request", "name required");
    }
    // config is optional; create_playlist seeds defaults if absent.
    cJSON *config_j = cJSON_GetObjectItemCaseSensitive(body, "config");

    uint16_t new_id = 0;
    esp_err_t err = content_create_playlist(name_j->valuestring, &new_id);
    if (err != ESP_OK) {
        cJSON_Delete(body);
        return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    // Apply optional config overrides after create.
    if (cJSON_IsObject(config_j)) {
        playlist_config_t cfg = {
            .resume_mode  = RESUME_MODE_POSITION,
            .auto_advance = true,
        };
        content_get_playlist_info(new_id, NULL, 0, NULL, &cfg);
        cJSON *rm_j = cJSON_GetObjectItemCaseSensitive(config_j, "resume_mode");
        if (rm_j && !parse_resume_mode(rm_j, &cfg.resume_mode)) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "invalid resume_mode");
        }
        cJSON *aa_j = cJSON_GetObjectItemCaseSensitive(config_j, "auto_advance");
        if (aa_j) {
            if (!cJSON_IsBool(aa_j)) {
                cJSON_Delete(body);
                return send_json_error(req, "400 Bad Request", "auto_advance must be bool");
            }
            cfg.auto_advance = cJSON_IsTrue(aa_j);
        }
        content_set_playlist_config(new_id, cfg);
    }
    cJSON_Delete(body);

    // Respond 201 Created with the full new playlist. UI can use
    // the returned id to drive its next action without a GET.
    char name[CONTENT_MAX_NAME_LEN];
    uint16_t tcount;
    playlist_config_t cfg;
    content_get_playlist_info(new_id, name, sizeof(name), &tcount, &cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "id",   (double)new_id);
    cJSON_AddStringToObject(root, "name", name);
    cJSON_AddNumberToObject(root, "track_count", 0);
    cJSON_AddArrayToObject(root, "cards");
    cJSON *config = cJSON_AddObjectToObject(root, "config");
    if (config) {
        cJSON_AddStringToObject(config, "resume_mode",  resume_mode_name(cfg.resume_mode));
        cJSON_AddBoolToObject(config,   "auto_advance", cfg.auto_advance);
    }
    httpd_resp_set_status(req, "201 Created");
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) return send_json_error(req, "500 Internal Server Error", "serialize");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    free(out);
    return ESP_OK;
}

// --------------------------- PATCH /api/playlists/:id ---------------------------

static esp_err_t handle_patch_playlist(httpd_req_t *req) {
    uint16_t pid = parse_uint16_after_prefix(req->uri, "/api/playlists/");
    if (pid == 0) return send_json_error(req, "404 Not Found", "invalid playlist id");

    // This handler is also what the /api/playlists/:id/tracks route lands
    // on for PATCH — dispatch internally. The tracks subpath is a distinct
    // PATCH endpoint with different body shape.
    const char *tail = req->uri + strlen("/api/playlists/");
    while (*tail && *tail != '/') tail++;
    bool is_tracks_subpath = (*tail == '/' && strcmp(tail, "/tracks") == 0);

    // Existence check — either way we need the playlist to be real.
    if (content_get_playlist_info(pid, NULL, 0, NULL, NULL) != ESP_OK) {
        return send_json_error(req, "404 Not Found", "no such playlist");
    }

    cJSON *body = read_json_body(req);
    if (!body) return ESP_OK;

    if (is_tracks_subpath) {
        // Expect: {"tracks": ["path/a.mp3", "path/b.mp3"]}
        cJSON *tracks_j = cJSON_GetObjectItemCaseSensitive(body, "tracks");
        if (!cJSON_IsArray(tracks_j)) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "tracks array required");
        }
        size_t n = (size_t)cJSON_GetArraySize(tracks_j);
        const char **paths = NULL;
        if (n > 0) {
            paths = calloc(n, sizeof(const char *));
            if (!paths) { cJSON_Delete(body); return send_json_error(req, "500 Internal Server Error", "oom"); }
            for (size_t i = 0; i < n; i++) {
                cJSON *p = cJSON_GetArrayItem(tracks_j, (int)i);
                if (!cJSON_IsString(p) || !p->valuestring || !*p->valuestring) {
                    free(paths);
                    cJSON_Delete(body);
                    return send_json_error(req, "400 Bad Request", "track paths must be non-empty strings");
                }
                paths[i] = p->valuestring;
            }
        }
        esp_err_t err = content_replace_playlist_tracks(pid, paths, n);
        free(paths);
        cJSON_Delete(body);
        if (err != ESP_OK) return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
        httpd_resp_set_status(req, "204 No Content");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }

    // Plain PATCH /api/playlists/:id — rename and/or config update.
    bool touched = false;

    cJSON *name_j = cJSON_GetObjectItemCaseSensitive(body, "name");
    if (name_j) {
        if (!cJSON_IsString(name_j) || !name_j->valuestring || !*name_j->valuestring) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "name must be a non-empty string");
        }
        esp_err_t err = content_rename_playlist(pid, name_j->valuestring);
        if (err != ESP_OK) {
            cJSON_Delete(body);
            return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
        }
        touched = true;
    }

    cJSON *config_j = cJSON_GetObjectItemCaseSensitive(body, "config");
    if (config_j) {
        if (!cJSON_IsObject(config_j)) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "config must be an object");
        }
        playlist_config_t cfg;
        if (content_get_playlist_info(pid, NULL, 0, NULL, &cfg) != ESP_OK) {
            cJSON_Delete(body);
            return send_json_error(req, "404 Not Found", "playlist disappeared");
        }
        cJSON *rm_j = cJSON_GetObjectItemCaseSensitive(config_j, "resume_mode");
        if (rm_j && !parse_resume_mode(rm_j, &cfg.resume_mode)) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "invalid resume_mode");
        }
        cJSON *aa_j = cJSON_GetObjectItemCaseSensitive(config_j, "auto_advance");
        if (aa_j) {
            if (!cJSON_IsBool(aa_j)) {
                cJSON_Delete(body);
                return send_json_error(req, "400 Bad Request", "auto_advance must be bool");
            }
            cfg.auto_advance = cJSON_IsTrue(aa_j);
        }
        content_set_playlist_config(pid, cfg);
        touched = true;
    }

    cJSON_Delete(body);
    if (!touched) {
        return send_json_error(req, "400 Bad Request", "body must contain name or config");
    }
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// --------------------------- DELETE /api/playlists/:id ---------------------------

static esp_err_t handle_delete_playlist(httpd_req_t *req) {
    uint16_t pid = parse_uint16_after_prefix(req->uri, "/api/playlists/");
    if (pid == 0) return send_json_error(req, "404 Not Found", "invalid playlist id");
    esp_err_t err = content_delete_playlist(pid);
    if (err == ESP_ERR_NOT_FOUND) {
        return send_json_error(req, "404 Not Found", "no such playlist");
    }
    if (err != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// --------------------------- POST/DELETE /api/cards/:uid ---------------------------

// POST /api/cards/:uid/playlist — body: {"playlist_id": N}
// Creates or updates the binding.
static esp_err_t handle_post_card_playlist(httpd_req_t *req) {
    char uid_str[CONTENT_MAX_UID_LEN * 3 + 1];
    size_t n = extract_path_segment(req->uri, "/api/cards/", uid_str, sizeof(uid_str));
    if (n == 0) return send_json_error(req, "404 Not Found", "invalid card uid");

    uint8_t uid[CONTENT_MAX_UID_LEN];
    uint8_t uid_len = parse_colon_hex_uid(uid_str, uid, sizeof(uid));
    if (uid_len == 0) return send_json_error(req, "400 Bad Request", "malformed uid");

    cJSON *body = read_json_body(req);
    if (!body) return ESP_OK;
    cJSON *pid_j = cJSON_GetObjectItemCaseSensitive(body, "playlist_id");
    if (!cJSON_IsNumber(pid_j) || pid_j->valueint <= 0 || pid_j->valueint > 65535) {
        cJSON_Delete(body);
        return send_json_error(req, "400 Bad Request", "playlist_id required (positive int)");
    }
    uint16_t pid = (uint16_t)pid_j->valueint;
    cJSON_Delete(body);

    // Verify the target playlist exists, else the binding would dangle.
    if (content_get_playlist_info(pid, NULL, 0, NULL, NULL) != ESP_OK) {
        return send_json_error(req, "404 Not Found", "no such playlist");
    }
    esp_err_t err = content_bind_card(uid, uid_len, pid);
    if (err != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// DELETE /api/cards/:uid — unbind.
static esp_err_t handle_delete_card(httpd_req_t *req) {
    char uid_str[CONTENT_MAX_UID_LEN * 3 + 1];
    size_t n = extract_path_segment(req->uri, "/api/cards/", uid_str, sizeof(uid_str));
    if (n == 0) return send_json_error(req, "404 Not Found", "invalid card uid");

    uint8_t uid[CONTENT_MAX_UID_LEN];
    uint8_t uid_len = parse_colon_hex_uid(uid_str, uid, sizeof(uid));
    if (uid_len == 0) return send_json_error(req, "400 Bad Request", "malformed uid");

    content_unbind_card(uid, uid_len);  // idempotent — always succeeds
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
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

// GETs
static const httpd_uri_t URI_GET_TRACKS = {
    .uri = "/api/tracks", .method = HTTP_GET, .handler = handle_get_tracks, .user_ctx = NULL };
static const httpd_uri_t URI_GET_PLAYLISTS = {
    .uri = "/api/playlists", .method = HTTP_GET, .handler = handle_get_playlists, .user_ctx = NULL };
static const httpd_uri_t URI_GET_PLAYLIST_DETAIL = {
    .uri = "/api/playlists/*", .method = HTTP_GET, .handler = handle_get_playlist_detail, .user_ctx = NULL };
static const httpd_uri_t URI_GET_CURRENT_CARD = {
    .uri = "/api/current-card", .method = HTTP_GET, .handler = handle_get_current_card, .user_ctx = NULL };

// Mutations
static const httpd_uri_t URI_POST_PLAYLISTS = {
    .uri = "/api/playlists", .method = HTTP_POST, .handler = handle_post_playlists, .user_ctx = NULL };
static const httpd_uri_t URI_PATCH_PLAYLIST = {
    // Wildcard covers both /api/playlists/:id and /api/playlists/:id/tracks
    // — handle_patch_playlist dispatches based on the trailing segment.
    .uri = "/api/playlists/*", .method = HTTP_PATCH, .handler = handle_patch_playlist, .user_ctx = NULL };
static const httpd_uri_t URI_DELETE_PLAYLIST = {
    .uri = "/api/playlists/*", .method = HTTP_DELETE, .handler = handle_delete_playlist, .user_ctx = NULL };
static const httpd_uri_t URI_POST_CARD_PLAYLIST = {
    .uri = "/api/cards/*", .method = HTTP_POST, .handler = handle_post_card_playlist, .user_ctx = NULL };
static const httpd_uri_t URI_DELETE_CARD = {
    .uri = "/api/cards/*", .method = HTTP_DELETE, .handler = handle_delete_card, .user_ctx = NULL };

// Actions
static const httpd_uri_t URI_POST_EXIT = {
    .uri = "/api/exit", .method = HTTP_POST, .handler = handle_post_exit, .user_ctx = NULL };

esp_err_t api_register(httpd_handle_t server) {
    // Registration order matters under wildcard matching — the server
    // walks registrations in order and picks the first match. The
    // general rule: more specific before less specific, for a given
    // HTTP method. Different methods are matched independently, so
    // URI_GET_PLAYLISTS ("/api/playlists", GET) and URI_POST_PLAYLISTS
    // ("/api/playlists", POST) don't collide even though they share a
    // path.
    //
    // Within a method: /api/playlists (exact) must come before
    // /api/playlists/* (wildcard) or the wildcard shadows the exact.
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_PLAYLISTS));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_PLAYLIST_DETAIL));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_TRACKS));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_CURRENT_CARD));

    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_POST_PLAYLISTS));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_PATCH_PLAYLIST));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_DELETE_PLAYLIST));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_POST_CARD_PLAYLIST));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_DELETE_CARD));

    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_POST_EXIT));
    return ESP_OK;
}
