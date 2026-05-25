// api.c — JSON API handlers for the setup web UI (Phase 7c).
//
// Endpoints (registered in api_register at the bottom):
//
//   GET    /api/tracks               list all tracks (id-keyed)
//   POST   /api/tracks               upload raw .mp3 bytes; X-Filename header
//   PATCH  /api/tracks/:id           set metadata
//   DELETE /api/tracks/:id           remove file + index entry
//   GET    /api/playlists            list, each with track_count + cards[]
//   POST   /api/playlists            create
//   GET    /api/playlists/:id        full detail (track ids, cards, config)
//   PATCH  /api/playlists/:id        rename and/or update config
//   PATCH  /api/playlists/:id/tracks replace track list ({"track_ids":[...]})
//   DELETE /api/playlists/:id        delete (cascades bindings + state)
//   GET    /api/current-card         currently-inserted card UID + binding
//   POST   /api/cards/:uid/playlist  bind/rebind
//   DELETE /api/cards/:uid           unbind
//   POST   /api/exit                 leave web-management mode
//
// Tracks are referenced by server-assigned integer id everywhere in
// the API. Filesystem paths are an implementation detail — the
// indexer stores them for fopen, but they never cross the API
// boundary in either direction.
//
// JSON shape rules:
//   - snake_case keys
//   - arrays over dict-of-objects when order matters
//   - primitives over nested objects when the nesting wouldn't add info
//   - resume_mode encoded as the string form ("playlist_start" |
//     "track_start" | "position") for human readability; mutation
//     endpoints tolerate the numeric form for round-trip convenience
//
// Memory / size: cJSON builds in heap. For "everything we own" payloads
// (tracks list on a library of 500 files) this can reach ~100 KB of
// JSON text. Works on ESP32-S3's ~250 KB heap today; if we ever push
// past it, the fix is to stream with httpd_resp_send_chunk rather than
// building a single string. Flagged here so it's not a mystery later.
//
// Uploads stream raw body bytes straight to SD via httpd_req_recv —
// esp_http_server has no multipart/form-data parser, and we don't
// need one: the web UI client uses fetch() with body=file to send
// raw bytes. Writes go to a .tmp sibling and are renamed on
// successful close, matching the atomic-write pattern used for the
// JSON state files. Upload cap: UPLOAD_MAX_BYTES (50 MB) — songs
// are rarely that large and the cap is a DoS backstop.

#include "api.h"

#include "bus.h"
#include "content.h"
#include "idle.h"
#include "leds.h"
#include "messages.h"
#include "playback.h"

#include "cJSON.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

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

// Read a request header value into `out`, URL-decode in place, and
// report whether the header was present. The header must be URL-
// encoded by the client (encodeURIComponent on the SPA side) because
// raw UTF-8 / spaces / commas are illegal in HTTP header values per
// RFC 7230. `out` is always NUL-terminated; on absence it's an empty
// string. Returns true if the header existed and was readable.
//
// Used by the atomic POST /api/tracks path to carry track metadata
// (title/artist/album/etc) in the same request as the file body,
// avoiding a follow-up PATCH that could fail independently under
// heap pressure during big-album uploads.
static size_t url_decode_inplace(char *s);   // fwd ref
static bool read_header_decoded(httpd_req_t *req, const char *name,
                                char *out, size_t out_sz) {
    out[0] = '\0';
    size_t n = httpd_req_get_hdr_value_len(req, name);
    if (n == 0 || n >= out_sz) return false;
    if (httpd_req_get_hdr_value_str(req, name, out, out_sz) != ESP_OK) {
        out[0] = '\0';
        return false;
    }
    url_decode_inplace(out);
    return true;
}

// Percent-decode in place (%XX → byte). Leaves unrecognized %
// sequences as literal — defensive, same convention as most URI
// parsers. Returns the new length (which is always ≤ original).
static size_t url_decode_inplace(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hex[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(hex, NULL, 16);
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
    return (size_t)(w - s);
}

// Parse a URL path segment immediately after `prefix` up to the next
// '/', end of string, or '?' — used for non-numeric path params like
// /api/cards/:uid/.... URL-decodes %-escapes (browsers encode ':' in
// UIDs as %3A, so the raw path would read "27%3AE2%3A86%3A31" — we
// hand callers "27:E2:86:31"). Writes to out NUL-terminated.
// Returns the decoded length, or 0 if the prefix didn't match.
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
    return url_decode_inplace(out);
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

// Add either a string (if non-empty) or a JSON null for the given key.
// Keeps the client from having to distinguish "" vs unset.
static void add_str_or_null(cJSON *obj, const char *key, const char *val) {
    if (val && *val) cJSON_AddStringToObject(obj, key, val);
    else             cJSON_AddNullToObject(obj, key);
}

// Same idea for ints where 0 sentinels "unknown".
static void add_num_or_null(cJSON *obj, const char *key, uint32_t val) {
    if (val) cJSON_AddNumberToObject(obj, key, (double)val);
    else     cJSON_AddNullToObject(obj, key);
}

// Shared helper: populate a cJSON object with the public fields of
// a track (no path — that's internal). Used by GET /api/tracks and
// the 201 response from POST /api/tracks.
static void track_to_json(cJSON *obj, const track_info_t *t) {
    cJSON_AddNumberToObject(obj, "id", (double)t->id);
    add_str_or_null(obj, "title",        t->title);
    add_str_or_null(obj, "artist",       t->artist);
    add_str_or_null(obj, "album",        t->album);
    add_num_or_null(obj, "track_number", t->track_number);
    add_num_or_null(obj, "year",         t->year);
    add_num_or_null(obj, "duration_ms",  t->duration_ms);
    add_num_or_null(obj, "sample_rate",  t->sample_rate);
    add_num_or_null(obj, "channels",     t->channels);
}

// Stream the response as chunks instead of building the full cJSON
// tree and stringifying it as one allocation. The tree-and-stringify
// approach was failing intermittently under Wi-Fi heap pressure with
// "serialize failed" on the last cJSON_PrintUnformatted, which the
// SPA had no way to recover from (it locked into the error screen).
// Streaming caps peak memory at one track's worth of JSON (~200 B)
// regardless of library size, so a fragmented heap can't take the
// whole endpoint down.
static esp_err_t handle_get_tracks(httpd_req_t *req) {
    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    if (httpd_resp_send_chunk(req, "[", 1) != ESP_OK) return ESP_FAIL;

    bool first = true;
    for (uint16_t i = 0; ; i++) {
        track_info_t t;
        if (content_get_track_at(i, &t) != ESP_OK) break;
        cJSON *obj = cJSON_CreateObject();
        if (!obj) {
            // OOM mid-array: best-effort terminate so the client gets
            // a partial-but-valid JSON list (separator already sent
            // before the previous item was emitted). The SPA's retry
            // will catch a subsequent successful pass.
            ESP_LOGW(TAG, "tracks: cJSON_CreateObject failed at index %u; truncating", i);
            break;
        }
        track_to_json(obj, &t);
        char *out = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (!out) {
            ESP_LOGW(TAG, "tracks: stringify failed at index %u; truncating", i);
            break;
        }
        if (!first) {
            if (httpd_resp_send_chunk(req, ",", 1) != ESP_OK) {
                free(out);
                return ESP_FAIL;
            }
        }
        first = false;
        esp_err_t err = httpd_resp_send_chunk(req, out, HTTPD_RESP_USE_STRLEN);
        free(out);
        if (err != ESP_OK) return err;
    }

    if (httpd_resp_send_chunk(req, "]", 1) != ESP_OK) return ESP_FAIL;
    // Empty chunk terminates the chunked transfer.
    return httpd_resp_send_chunk(req, NULL, 0);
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
            uint16_t track_id = 0;
            if (content_get_playlist_track_id(pid, i, &track_id) == ESP_OK) {
                cJSON_AddItemToArray(tracks, cJSON_CreateNumber((double)track_id));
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
        esp_err_t cerr = content_set_playlist_config(new_id, cfg);
        if (cerr != ESP_OK) {
            cJSON_Delete(body);
            return send_json_error(req, "500 Internal Server Error", esp_err_to_name(cerr));
        }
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
        // Expect: {"track_ids": [1, 3, 7]}
        cJSON *tids_j = cJSON_GetObjectItemCaseSensitive(body, "track_ids");
        if (!cJSON_IsArray(tids_j)) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "track_ids array required");
        }
        size_t n = (size_t)cJSON_GetArraySize(tids_j);
        uint16_t *ids = NULL;
        size_t nout = 0;
        if (n > 0) {
            ids = malloc(n * sizeof(uint16_t));
            if (!ids) { cJSON_Delete(body); return send_json_error(req, "500 Internal Server Error", "oom"); }
            // Dedup while copying: one track appears at most once in
            // a playlist. If the client sends the same id twice, we
            // silently collapse — the UI can't render a dup cleanly
            // anyway (React keys), and "same track twice in a row"
            // isn't a sensible playback model.
            for (size_t i = 0; i < n; i++) {
                cJSON *e = cJSON_GetArrayItem(tids_j, (int)i);
                if (!cJSON_IsNumber(e) || e->valueint <= 0 || e->valueint > 65535) {
                    free(ids); cJSON_Delete(body);
                    return send_json_error(req, "400 Bad Request", "track_ids must be positive ints");
                }
                uint16_t v = (uint16_t)e->valueint;
                bool dup = false;
                for (size_t k = 0; k < nout; k++) if (ids[k] == v) { dup = true; break; }
                if (!dup) ids[nout++] = v;
            }
        }
        esp_err_t err = content_replace_playlist_tracks(pid, ids, nout);
        free(ids);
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
        esp_err_t cerr = content_set_playlist_config(pid, cfg);
        if (cerr != ESP_OK) {
            cJSON_Delete(body);
            return send_json_error(req, "500 Internal Server Error", esp_err_to_name(cerr));
        }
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

    // Idempotent in the "missing UID is OK" sense, but the cards.json
    // write can still fail (heap pressure during web mode). Surface
    // that as 500 so the SPA shows an error rather than the user
    // thinking the unbind landed when it didn't.
    esp_err_t err = content_unbind_card(uid, uid_len);
    if (err != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// --------------------------- PUT/DELETE /api/tracks/<path> ---------------------------

#define UPLOAD_MAX_BYTES     (50 * 1024 * 1024)   // 50 MB — DoS backstop
#define UPLOAD_CHUNK_BYTES   4096                  // 4 KB recv/write buffer

// Stream request body to /sdcard path via a .tmp sibling + atomic
// rename. Returns ESP_OK only after the final path holds the full
// content. Any failure path unlinks the .tmp so we don't litter.
static esp_err_t stream_body_to_file(httpd_req_t *req, const char *final_path) {
    char tmp_path[CONTENT_MAX_PATH_LEN + 16];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
    if (n <= 0 || n >= (int)sizeof(tmp_path)) return ESP_ERR_INVALID_SIZE;

    // Heap pre-flight. SD writes need DMA-capable INTERNAL memory; if
    // it's already low we're going to fail mid-stream with a confusing
    // "fwrite failed" log when the real cause is heap pressure (the SD
    // driver returns ESP_ERR_NO_MEM → fwrite returns short + sets
    // errno=EIO, not ENOSPC).
    ESP_LOGI(TAG, "upload start: heap free=%u (internal=%u, dma=%u)",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));

    // Long-lived 4 KB upload buffer, allocated once on first upload
    // and reused for every subsequent one. Why not malloc per upload:
    // the SD driver allocates DMA-capable sector buffers, lwIP
    // allocates pbufs, Wi-Fi allocates TX buffers, all at different
    // sizes interleaved with our 4 KB. After ~15 tracks of churn the
    // heap is fragmented enough that no 4 KB contiguous block remains
    // and malloc(4096) starts failing — even though total free is
    // 17 KB. That cascades: a mid-stream fwrite failure leaves TCP
    // state poisoned, subsequent uploads slow to a crawl (observed
    // 280 KB/s → 21 KB/s drift), then begin failing outright.
    // Allocating once removes our contribution to that fragmentation
    // entirely. Mutex prevents two concurrent uploads from racing on
    // the shared buffer (the SPA already serializes, but defense in
    // depth — a misbehaving client mustn't be able to corrupt files).
    static char *s_upload_buf = NULL;
    static SemaphoreHandle_t s_upload_mutex = NULL;
    if (!s_upload_mutex) {
        // Lazy init. Web mode is single-threaded entry from chord,
        // and httpd handlers run one-at-a-time on the httpd task, so
        // there's no race on the first-init itself.
        s_upload_mutex = xSemaphoreCreateMutex();
        if (!s_upload_mutex) {
            ESP_LOGE(TAG, "upload mutex create failed");
            return ESP_ERR_NO_MEM;
        }
    }
    if (xSemaphoreTake(s_upload_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "upload buffer busy — another upload in flight");
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_upload_buf) {
        s_upload_buf = heap_caps_malloc(UPLOAD_CHUNK_BYTES,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_upload_buf) {
            xSemaphoreGive(s_upload_mutex);
            ESP_LOGE(TAG, "first-time alloc of upload buffer failed");
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGI(TAG, "upload buffer allocated (%d bytes, internal, sticky)",
                 UPLOAD_CHUNK_BYTES);
    }
    char *buf = s_upload_buf;

    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "fopen(%s, wb) errno=%d", tmp_path, errno);
        xSemaphoreGive(s_upload_mutex);
        return ESP_FAIL;
    }

    int remaining = req->content_len;
    size_t total_written = 0;
    while (remaining > 0) {
        int to_read = remaining > UPLOAD_CHUNK_BYTES ? UPLOAD_CHUNK_BYTES : remaining;
        int got = httpd_req_recv(req, buf, to_read);
        if (got < 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;   // transient, retry per docs
            ESP_LOGE(TAG, "httpd_req_recv error=%d after %u bytes", got, (unsigned)total_written);
            fclose(f);
            unlink(tmp_path);
            xSemaphoreGive(s_upload_mutex);
            return ESP_FAIL;
        }
        if (got == 0) break;   // peer closed
        if (fwrite(buf, 1, got, f) != (size_t)got) {
            // errno=EIO from the SD driver usually means
            // ESP_ERR_NO_MEM bubbled up from sdmmc_write_sectors —
            // heap was too low to allocate a DMA-capable transfer
            // buffer. ENOSPC is the real SD-full case. Log heap so
            // we can confirm which it was.
            ESP_LOGE(TAG, "fwrite failed errno=%d after %u bytes; heap free=%u (internal=%u, dma=%u)",
                     errno, (unsigned)total_written,
                     (unsigned)esp_get_free_heap_size(),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            fclose(f);
            unlink(tmp_path);
            xSemaphoreGive(s_upload_mutex);
            return (errno == ENOSPC) ? ESP_ERR_NO_MEM : ESP_FAIL;
        }
        total_written += got;
        remaining -= got;
    }

    // Flush + close before rename so the SD controller has actually
    // committed the data. FatFs doesn't require fsync() for this; the
    // fclose's internal flush is enough.
    if (fclose(f) != 0) {
        ESP_LOGE(TAG, "fclose errno=%d", errno);
        unlink(tmp_path);
        xSemaphoreGive(s_upload_mutex);
        return ESP_FAIL;
    }

    // FatFs rename refuses to replace an existing target — same gotcha
    // as storage_write_atomic uses for the JSON files. Remove first.
    unlink(final_path);
    if (rename(tmp_path, final_path) != 0) {
        ESP_LOGE(TAG, "rename(%s -> %s) errno=%d", tmp_path, final_path, errno);
        unlink(tmp_path);
        xSemaphoreGive(s_upload_mutex);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "uploaded %u bytes to %s", (unsigned)total_written, final_path);
    xSemaphoreGive(s_upload_mutex);
    return ESP_OK;
}

// POST /api/tracks — upload raw .mp3 bytes. Filename comes from the
// `X-Filename` header (server sanitizes + resolves collisions). The
// client can optionally include metadata in URL-encoded `X-Title`,
// `X-Artist`, `X-Album`, `X-Track-Number`, `X-Year` headers — applied
// in the same handler as the file commit, so a successful 201 means
// the track is fully indexed with metadata in one atomic step. (The
// older flow of POST upload + PATCH metadata still works, but each
// extra request was an opportunity for transient heap pressure to
// strand a track with empty tags after a big-album upload.) On
// success returns 201 with the assigned id and the resulting
// metadata.
static esp_err_t handle_post_track(httpd_req_t *req) {
    if (req->content_len <= 0) {
        return send_json_error(req, "400 Bad Request", "Content-Length required");
    }
    if (req->content_len > UPLOAD_MAX_BYTES) {
        return send_json_error(req, "413 Payload Too Large", "file exceeds 50 MB");
    }

    // Pull the filename from X-Filename. The buffer here is larger than
    // CONTENT_MAX_NAME_LEN on purpose — client-supplied names can be long
    // (e.g. iTunes "<title> (Remastered <year>).mp3"), and sanitize_filename()
    // in content.c truncates the stem to fit the on-disk name. Reject only
    // headers truly missing or pathologically large.
    char fname[256];
    size_t fname_len = httpd_req_get_hdr_value_len(req, "X-Filename");
    if (fname_len == 0) {
        return send_json_error(req, "400 Bad Request", "X-Filename header required");
    }
    if (fname_len >= sizeof(fname)) {
        return send_json_error(req, "400 Bad Request",
                               "X-Filename header too long (max 255 bytes)");
    }
    if (httpd_req_get_hdr_value_str(req, "X-Filename", fname, sizeof(fname)) != ESP_OK) {
        return send_json_error(req, "400 Bad Request", "X-Filename header unreadable");
    }

    // Reserve an id + final filesystem path; content.c handles
    // sanitization + collision avoidance.
    char sd_path[CONTENT_MAX_PATH_LEN];
    uint16_t new_id = 0;
    esp_err_t err = content_begin_new_track(fname, sd_path, sizeof(sd_path), &new_id);
    if (err != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "POST /api/tracks (X-Filename=\"%s\") → id=%u, %s, %d bytes",
             fname, new_id, sd_path, req->content_len);

    err = stream_body_to_file(req, sd_path);
    if (err != ESP_OK) {
        content_abort_new_track(new_id);   // drop the reservation
        if (err == ESP_ERR_NO_MEM) return send_json_error(req, "507 Insufficient Storage", "SD full");
        return send_json_error(req, "500 Internal Server Error", "upload failed");
    }
    // Commit persists tracks.json. If that write fails, the file is on
    // SD and the in-memory entry is committed (pending=false), but
    // tracks.json doesn't reflect it. We leave the in-memory entry as
    // is rather than aborting — the indexer will rediscover the file
    // on next boot, and any later successful save (metadata edit, or
    // a retry of this exact request once heap recovers) will persist
    // it. Surface the error so the SPA doesn't silently lose the track.
    esp_err_t commit_err = content_commit_new_track(new_id);
    if (commit_err != ESP_OK) {
        ESP_LOGE(TAG, "commit new track id=%u: %s — file on SD, index not persisted",
                 new_id, esp_err_to_name(commit_err));
        return send_json_error(req, "500 Internal Server Error", esp_err_to_name(commit_err));
    }

    // Atomic metadata: read URL-decoded X-* headers if the client sent
    // any. Buffers sized at 3x the stored length so a fully escaped
    // UTF-8 value (each non-ASCII byte → "%XX") still fits before
    // decoding. Post-decode we validate length the same way PATCH
    // does — overflow gets clamped to the field cap silently rather
    // than rejecting the whole upload, since the file is already
    // committed to SD and reverting it is messier than truncating a
    // title.
    char title_buf [CONTENT_MAX_TITLE_LEN  * 3];
    char artist_buf[CONTENT_MAX_ARTIST_LEN * 3];
    char album_buf [CONTENT_MAX_ALBUM_LEN  * 3];
    char tn_buf[16];
    char yr_buf[16];
    bool have_title  = read_header_decoded(req, "X-Title",        title_buf,  sizeof(title_buf));
    bool have_artist = read_header_decoded(req, "X-Artist",       artist_buf, sizeof(artist_buf));
    bool have_album  = read_header_decoded(req, "X-Album",        album_buf,  sizeof(album_buf));
    bool have_tn     = read_header_decoded(req, "X-Track-Number", tn_buf,     sizeof(tn_buf));
    bool have_yr     = read_header_decoded(req, "X-Year",         yr_buf,     sizeof(yr_buf));

    // Silently truncate any oversize string to the storage cap. Bytes
    // sit on a UTF-8 boundary only by luck — but content.c's setter
    // strncpy's into the fixed buffer anyway, so the worst case is a
    // mojibake last char, never a buffer overrun.
    if (have_title  && strlen(title_buf)  >= CONTENT_MAX_TITLE_LEN)  title_buf [CONTENT_MAX_TITLE_LEN  - 1] = '\0';
    if (have_artist && strlen(artist_buf) >= CONTENT_MAX_ARTIST_LEN) artist_buf[CONTENT_MAX_ARTIST_LEN - 1] = '\0';
    if (have_album  && strlen(album_buf)  >= CONTENT_MAX_ALBUM_LEN)  album_buf [CONTENT_MAX_ALBUM_LEN  - 1] = '\0';

    if (have_title || have_artist || have_album || have_tn || have_yr) {
        uint16_t track_number = 0;
        bool     keep_tn = !have_tn;
        if (have_tn) {
            int v = atoi(tn_buf);
            if (v > 0 && v < 65535) track_number = (uint16_t)v;
        }
        uint16_t year = 0;
        bool     keep_yr = !have_yr;
        if (have_yr) {
            int v = atoi(yr_buf);
            if (v > 0 && v < 65535) year = (uint16_t)v;
        }
        esp_err_t merr = content_set_track_metadata(
            new_id,
            have_title  ? title_buf  : NULL,
            have_artist ? artist_buf : NULL,
            have_album  ? album_buf  : NULL,
            track_number, keep_tn,
            year,         keep_yr);
        if (merr != ESP_OK) {
            // Soft-fail: file is committed, just log. Response below
            // still reflects whatever did stick (which may be partial
            // or empty). SPA falls back to PATCH for the missing
            // fields if it sees empty values in the response.
            ESP_LOGW(TAG, "metadata apply failed for id=%u: %s",
                     new_id, esp_err_to_name(merr));
        }
    }

    // Return the new track's metadata snapshot. With atomic metadata
    // this should match what the client sent in the X-* headers. If
    // metadata wasn't included or the apply soft-failed above, the
    // null/empty fields tell the SPA to retry via PATCH.
    track_info_t info;
    if (content_get_track_by_id(new_id, &info) != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", "lookup after commit");
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) return send_json_error(req, "500 Internal Server Error", "oom");
    track_to_json(root, &info);
    cJSON_AddNumberToObject(root, "bytes", (double)req->content_len);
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

// Extract a positive uint16 id from a URL like "/api/tracks/42".
// Returns 0 on parse failure.
static uint16_t parse_track_id_from_uri(const char *uri) {
    return parse_uint16_after_prefix(uri, "/api/tracks/");
}

// PATCH /api/tracks/:id — metadata update. Body fields are all
// optional and nullable:
//   {"title":"...", "artist":"...", "album":"...", "track_number":5, "year":2020}
// Field omitted → leave unchanged. String "" → clear. Numeric 0/null →
// clear. Value → replace.
static esp_err_t handle_patch_track(httpd_req_t *req) {
    uint16_t track_id = parse_track_id_from_uri(req->uri);
    if (track_id == 0) return send_json_error(req, "404 Not Found", "invalid track id");

    cJSON *body = read_json_body(req);
    if (!body) return ESP_OK;

    const char *title  = NULL, *artist = NULL, *album = NULL;
    uint16_t track_number = 0;    bool keep_tn = true;
    uint16_t year         = 0;    bool keep_yr = true;

    cJSON *j;
    j = cJSON_GetObjectItemCaseSensitive(body, "title");
    if (j) title  = cJSON_IsString(j) ? j->valuestring : "";
    j = cJSON_GetObjectItemCaseSensitive(body, "artist");
    if (j) artist = cJSON_IsString(j) ? j->valuestring : "";
    j = cJSON_GetObjectItemCaseSensitive(body, "album");
    if (j) album  = cJSON_IsString(j) ? j->valuestring : "";
    j = cJSON_GetObjectItemCaseSensitive(body, "track_number");
    if (j) {
        keep_tn = false;
        if (cJSON_IsNumber(j) && j->valueint > 0 && j->valueint < 65535) {
            track_number = (uint16_t)j->valueint;
        }
    }
    j = cJSON_GetObjectItemCaseSensitive(body, "year");
    if (j) {
        keep_yr = false;
        if (cJSON_IsNumber(j) && j->valueint > 0 && j->valueint < 65535) {
            year = (uint16_t)j->valueint;
        }
    }

    if (title  && strlen(title)  >= CONTENT_MAX_TITLE_LEN)  { cJSON_Delete(body); return send_json_error(req, "400 Bad Request", "title too long"); }
    if (artist && strlen(artist) >= CONTENT_MAX_ARTIST_LEN) { cJSON_Delete(body); return send_json_error(req, "400 Bad Request", "artist too long"); }
    if (album  && strlen(album)  >= CONTENT_MAX_ALBUM_LEN)  { cJSON_Delete(body); return send_json_error(req, "400 Bad Request", "album too long"); }

    esp_err_t err = content_set_track_metadata(track_id, title, artist, album,
                                               track_number, keep_tn,
                                               year,         keep_yr);
    cJSON_Delete(body);
    if (err == ESP_ERR_NOT_FOUND) return send_json_error(req, "404 Not Found", "no such track");
    if (err != ESP_OK)            return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));

    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handle_delete_track(httpd_req_t *req) {
    uint16_t track_id = parse_track_id_from_uri(req->uri);
    if (track_id == 0) return send_json_error(req, "404 Not Found", "invalid track id");

    esp_err_t err = content_delete_track(track_id);
    if (err == ESP_ERR_NOT_FOUND) return send_json_error(req, "404 Not Found", "no such track");
    if (err != ESP_OK)            return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));

    ESP_LOGI(TAG, "DELETE /api/tracks/%u → removed", track_id);

    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// --------------------------- GET/PATCH /api/settings ---------------------------

// Shape:
//   GET  /api/settings   → { led_brightness_pct: 0..100, idle_timeout_sec: 0..N, max_volume_pct: 0..100 }
//   PATCH /api/settings  body: { led_brightness_pct?, idle_timeout_sec?, max_volume_pct? }
//                        → 204 No Content
// `idle_timeout_sec: 0` disables the idle watchdog entirely.
// `max_volume_pct` caps how high the encoder can push playback volume;
// current volume snaps down immediately if above the new cap.
// Missing fields on PATCH leave the current value alone.

static esp_err_t handle_get_settings(httpd_req_t *req) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return send_json_error(req, "500 Internal Server Error", "oom");
    cJSON_AddNumberToObject(root, "led_brightness_pct", (double)leds_get_max_brightness_percent());
    cJSON_AddNumberToObject(root, "idle_timeout_sec",   (double)idle_get_threshold_sec());
    cJSON_AddNumberToObject(root, "max_volume_pct",     (double)playback_get_max_volume_percent());
    return send_json_tree(req, root);
}

static esp_err_t handle_patch_settings(httpd_req_t *req) {
    cJSON *body = read_json_body(req);
    if (!body) return ESP_OK;

    cJSON *led = cJSON_GetObjectItemCaseSensitive(body, "led_brightness_pct");
    if (cJSON_IsNumber(led)) {
        int v = led->valueint;
        if (v < 0 || v > 100) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "led_brightness_pct must be 0..100");
        }
        msg_t m = { .kind = MSG_LED_SET_MAX_BRIGHTNESS };
        m.payload.volume.level = (uint8_t)v;
        bus_publish(&m);
    } else if (led && !cJSON_IsNull(led)) {
        cJSON_Delete(body);
        return send_json_error(req, "400 Bad Request", "led_brightness_pct must be a number");
    }

    cJSON *idle = cJSON_GetObjectItemCaseSensitive(body, "idle_timeout_sec");
    if (cJSON_IsNumber(idle)) {
        int v = idle->valueint;
        if (v < 0 || v > 65535) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "idle_timeout_sec must be 0..65535");
        }
        msg_t m = { .kind = MSG_IDLE_SET_THRESHOLD };
        m.payload.setting.value = (uint16_t)v;
        bus_publish(&m);
    } else if (idle && !cJSON_IsNull(idle)) {
        cJSON_Delete(body);
        return send_json_error(req, "400 Bad Request", "idle_timeout_sec must be a number");
    }

    cJSON *vmax = cJSON_GetObjectItemCaseSensitive(body, "max_volume_pct");
    if (cJSON_IsNumber(vmax)) {
        int v = vmax->valueint;
        if (v < 0 || v > 100) {
            cJSON_Delete(body);
            return send_json_error(req, "400 Bad Request", "max_volume_pct must be 0..100");
        }
        msg_t m = { .kind = MSG_PLAYBACK_SET_MAX_VOLUME };
        m.payload.setting.value = (uint16_t)v;
        bus_publish(&m);
    } else if (vmax && !cJSON_IsNull(vmax)) {
        cJSON_Delete(body);
        return send_json_error(req, "400 Bad Request", "max_volume_pct must be a number");
    }

    cJSON_Delete(body);
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// --------------------------- GET/POST /api/audit ---------------------------

// Surfaces persistence inconsistencies the boot-time sweep recorded
// (see content.c content_run_audit). Three categories:
//   - unknown[]    : track rows with no title/artist/album. file_exists
//                    tells the user whether the audio is still on SD
//                    (recoverable) or fully orphaned (safe to drop).
//   - dangling[]   : playlist refs to track_ids that aren't in the
//                    index. Always safe to prune.
//   - orphan_sd[]  : .mp3 files on SD with no track row. Pre-existing
//                    files that the indexer can adopt via reindex.
// `truncated` means we hit one of the per-category caps — the SPA
// should advise the user to repair, then re-fetch.
//
// Streams the response via httpd_resp_send_chunk rather than
// building one cJSON tree + cJSON_PrintUnformatted. Why: a worst-
// case audit (32 unknown + 64 dangling + 16 orphans) has ~110
// nested cJSON nodes; the recursive printer walks them deeply and
// blew through httpd's 8 KB task stack the first time this endpoint
// ran on a card with 32 unknown tracks. Same fix as GET /api/tracks
// uses — caps peak stack + heap at one entry's worth of formatting.

// Helper: write a JSON-escaped string in quotes via chunked send.
// Mirrors content.c's fputs_json_escaped but emits to httpd chunks.
// Returns ESP_OK on success; non-OK if any chunk send failed.
static esp_err_t send_chunk_json_escaped(httpd_req_t *req, const char *s) {
    if (httpd_resp_send_chunk(req, "\"", 1) != ESP_OK) return ESP_FAIL;
    const unsigned char *seg_start = (const unsigned char *)s;
    const unsigned char *p = seg_start;
    char esc[8];
    for (; *p; p++) {
        unsigned char c = *p;
        const char *replacement = NULL;
        int rep_len = 0;
        switch (c) {
            case '"':  replacement = "\\\""; rep_len = 2; break;
            case '\\': replacement = "\\\\"; rep_len = 2; break;
            case '\b': replacement = "\\b";  rep_len = 2; break;
            case '\f': replacement = "\\f";  rep_len = 2; break;
            case '\n': replacement = "\\n";  rep_len = 2; break;
            case '\r': replacement = "\\r";  rep_len = 2; break;
            case '\t': replacement = "\\t";  rep_len = 2; break;
            default:
                if (c < 0x20) {
                    rep_len = snprintf(esc, sizeof(esc), "\\u%04x", c);
                    replacement = esc;
                }
                break;
        }
        if (!replacement) continue;
        // Flush any verbatim run before the escaped byte, then the escape.
        if (p > seg_start) {
            if (httpd_resp_send_chunk(req, (const char *)seg_start,
                                      (ssize_t)(p - seg_start)) != ESP_OK) return ESP_FAIL;
        }
        if (httpd_resp_send_chunk(req, replacement, rep_len) != ESP_OK) return ESP_FAIL;
        seg_start = p + 1;
    }
    if (p > seg_start) {
        if (httpd_resp_send_chunk(req, (const char *)seg_start,
                                  (ssize_t)(p - seg_start)) != ESP_OK) return ESP_FAIL;
    }
    if (httpd_resp_send_chunk(req, "\"", 1) != ESP_OK) return ESP_FAIL;
    return ESP_OK;
}

// Helper: format an int via sprintf and send as one chunk.
static esp_err_t send_chunk_uint(httpd_req_t *req, unsigned v) {
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%u", v);
    return httpd_resp_send_chunk(req, buf, n);
}

static esp_err_t handle_get_audit(httpd_req_t *req) {
    // Use per-element accessors rather than copying the full
    // content_audit_t onto our stack — the struct is ~6.5 KB
    // (32 unknown × 132 + 64 dangling × 4 + 16 × 128 path slots),
    // and the httpd task stack is 8 KB. The first version of this
    // handler stack-allocated it and reliably crashed on the SPA's
    // initial /api/audit fetch. Each accessor takes the content
    // mutex briefly — fine because the audit is only mutated by
    // boot-time run_audit + the repair endpoint (which serialises
    // on the same httpd task as this handler).
    content_audit_summary_t s;
    content_get_audit_summary(&s);
    if (!s.valid) {
        content_run_audit();
        content_get_audit_summary(&s);
        if (!s.valid) {
            return send_json_error(req, "500 Internal Server Error", "audit unavailable");
        }
    }

    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    #define CHK(call) do { if ((call) != ESP_OK) return ESP_FAIL; } while (0)

    // Preamble + scalars.
    CHK(httpd_resp_send_chunk(req, "{\"run_at_unix\":", 15));
    CHK(send_chunk_uint(req, (unsigned)s.run_at_unix));
    CHK(httpd_resp_send_chunk(req, ",\"truncated\":", 13));
    CHK(httpd_resp_send_chunk(req, s.truncated ? "true" : "false",
                              s.truncated ? 4 : 5));

    // unknown_tracks[]
    CHK(httpd_resp_send_chunk(req, ",\"unknown_tracks\":[", 19));
    for (uint16_t i = 0; i < s.unknown_count; i++) {
        audit_unknown_track_t u;
        if (content_get_audit_unknown_at(i, &u) != ESP_OK) break;
        if (i > 0) CHK(httpd_resp_send_chunk(req, ",", 1));
        CHK(httpd_resp_send_chunk(req, "{\"id\":", 6));
        CHK(send_chunk_uint(req, (unsigned)u.id));
        CHK(httpd_resp_send_chunk(req, ",\"path\":", 8));
        CHK(send_chunk_json_escaped(req, u.path));
        CHK(httpd_resp_send_chunk(req,
            u.file_exists ? ",\"file_exists\":true}"
                          : ",\"file_exists\":false}",
            u.file_exists ? 20 : 21));
    }
    CHK(httpd_resp_send_chunk(req, "]", 1));

    // dangling_refs[]
    CHK(httpd_resp_send_chunk(req, ",\"dangling_refs\":[", 18));
    for (uint16_t i = 0; i < s.dangling_count; i++) {
        audit_dangling_ref_t d;
        if (content_get_audit_dangling_at(i, &d) != ESP_OK) break;
        if (i > 0) CHK(httpd_resp_send_chunk(req, ",", 1));
        CHK(httpd_resp_send_chunk(req, "{\"playlist_id\":", 15));
        CHK(send_chunk_uint(req, (unsigned)d.playlist_id));
        CHK(httpd_resp_send_chunk(req, ",\"track_id\":", 12));
        CHK(send_chunk_uint(req, (unsigned)d.track_id));
        CHK(httpd_resp_send_chunk(req, "}", 1));
    }
    CHK(httpd_resp_send_chunk(req, "]", 1));

    // orphan_sd_files[]
    CHK(httpd_resp_send_chunk(req, ",\"orphan_sd_files\":[", 20));
    for (uint16_t i = 0; i < s.orphan_sd_count; i++) {
        char path[CONTENT_MAX_PATH_LEN];
        if (content_get_audit_orphan_at(i, path, sizeof(path)) != ESP_OK) break;
        if (i > 0) CHK(httpd_resp_send_chunk(req, ",", 1));
        CHK(send_chunk_json_escaped(req, path));
    }
    CHK(httpd_resp_send_chunk(req, "]}", 2));
    CHK(httpd_resp_send_chunk(req, NULL, 0));   // terminate
    #undef CHK
    return ESP_OK;
}

// POST /api/audit/repair — applies the safe subset of the audit's
// findings: prune dangling playlist refs and drop unknown-metadata
// tracks whose audio file is also gone. Returns counts of what
// changed, plus the refreshed audit so the SPA can re-render in
// one round-trip.
static esp_err_t handle_post_audit_repair(httpd_req_t *req) {
    uint16_t pruned = 0, dropped = 0;
    esp_err_t err = content_repair_orphans(&pruned, &dropped);
    if (err != ESP_OK) {
        return send_json_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    // Pull just the counts (no per-entry arrays) — content_repair
    // re-ran the audit internally, so the summary is fresh.
    content_audit_summary_t s;
    content_get_audit_summary(&s);

    cJSON *root = cJSON_CreateObject();
    if (!root) return send_json_error(req, "500 Internal Server Error", "oom");
    cJSON_AddNumberToObject(root, "pruned_refs",    (double)pruned);
    cJSON_AddNumberToObject(root, "dropped_tracks", (double)dropped);
    cJSON_AddNumberToObject(root, "remaining_unknown",  (double)s.unknown_count);
    cJSON_AddNumberToObject(root, "remaining_dangling", (double)s.dangling_count);
    cJSON_AddNumberToObject(root, "remaining_orphan_sd", (double)s.orphan_sd_count);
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

// GETs
static const httpd_uri_t URI_GET_TRACKS = {
    .uri = "/api/tracks", .method = HTTP_GET, .handler = handle_get_tracks, .user_ctx = NULL };
static const httpd_uri_t URI_GET_PLAYLISTS = {
    .uri = "/api/playlists", .method = HTTP_GET, .handler = handle_get_playlists, .user_ctx = NULL };
static const httpd_uri_t URI_GET_PLAYLIST_DETAIL = {
    .uri = "/api/playlists/*", .method = HTTP_GET, .handler = handle_get_playlist_detail, .user_ctx = NULL };
static const httpd_uri_t URI_GET_CURRENT_CARD = {
    .uri = "/api/current-card", .method = HTTP_GET, .handler = handle_get_current_card, .user_ctx = NULL };

static const httpd_uri_t URI_POST_TRACK = {
    .uri = "/api/tracks",    .method = HTTP_POST,   .handler = handle_post_track,   .user_ctx = NULL };
static const httpd_uri_t URI_PATCH_TRACK = {
    .uri = "/api/tracks/*",  .method = HTTP_PATCH,  .handler = handle_patch_track,  .user_ctx = NULL };
static const httpd_uri_t URI_DELETE_TRACK = {
    .uri = "/api/tracks/*",  .method = HTTP_DELETE, .handler = handle_delete_track, .user_ctx = NULL };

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

// Settings
static const httpd_uri_t URI_GET_SETTINGS = {
    .uri = "/api/settings", .method = HTTP_GET,   .handler = handle_get_settings,   .user_ctx = NULL };
static const httpd_uri_t URI_PATCH_SETTINGS = {
    .uri = "/api/settings", .method = HTTP_PATCH, .handler = handle_patch_settings, .user_ctx = NULL };

// Audit
static const httpd_uri_t URI_GET_AUDIT = {
    .uri = "/api/audit",        .method = HTTP_GET,  .handler = handle_get_audit,         .user_ctx = NULL };
static const httpd_uri_t URI_POST_AUDIT_REPAIR = {
    .uri = "/api/audit/repair", .method = HTTP_POST, .handler = handle_post_audit_repair, .user_ctx = NULL };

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

    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_POST_TRACK));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_PATCH_TRACK));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_DELETE_TRACK));

    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_SETTINGS));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_PATCH_SETTINGS));

    // /api/audit (exact) must come before /api/audit/repair (also exact)
    // — order within the same method doesn't actually matter here since
    // both URIs are exact-match, but listing the GET first matches the
    // pattern used above.
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_GET_AUDIT));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_POST_AUDIT_REPAIR));

    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &URI_POST_EXIT));
    return ESP_OK;
}
