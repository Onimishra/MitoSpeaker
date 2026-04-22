// content.c — in-RAM content model for the storage actor.
//
// State shape:
//   s_playlists[]  — dynamic array of playlist_t (track_paths is itself
//                    a heap array of heap strings, grown independently)
//   s_cards[]      — dynamic array of card→playlist bindings
//   s_states[]     — dynamic array of per-playlist playback_state_t
//   s_tracks[]     — reserved for Phase 2b (file indexer)
//
// Concurrency: one mutex covers all of the above. Accessors and mutators
// take it briefly. Serializers also take it while reading, release before
// doing file IO. File IO only ever happens on the storage task (scheduled
// via MSG_STATE_SAVE_REQUEST).

#include "content.h"

#include "bus.h"
#include "messages.h"
#include "storage.h"

#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SD_MOUNT            "/sdcard"
#define CONTENT_DIR         SD_MOUNT "/mito"
#define PLAYLISTS_PATH      CONTENT_DIR "/playlists.json"
#define CARDS_PATH          CONTENT_DIR "/cards.json"
#define TRACKS_PATH         CONTENT_DIR "/tracks.json"
#define STATE_PATH          CONTENT_DIR "/state.json"

#define SCHEMA_VERSION      1

static const char *TAG = "content";

// ---- in-RAM model ----

typedef struct {
    uint16_t           id;
    char               name[CONTENT_MAX_NAME_LEN];
    char             **track_paths;   // heap array of heap strings
    uint16_t           track_count;
    uint16_t           track_capacity;
    playlist_config_t  config;
} playlist_t;

typedef struct {
    uint8_t  uid[CONTENT_MAX_UID_LEN];
    uint8_t  uid_len;
    uint16_t playlist_id;
} card_binding_t;

static SemaphoreHandle_t s_mutex;

static playlist_t        *s_playlists;
static size_t             s_playlist_count, s_playlist_capacity;
static uint16_t           s_next_playlist_id = 1;

static card_binding_t    *s_cards;
static size_t             s_card_count, s_card_capacity;

static playback_state_t  *s_states;
static size_t             s_state_count, s_state_capacity;

// ---- helpers ----

static void uid_to_hex(const uint8_t *uid, uint8_t len, char *out, size_t out_sz) {
    size_t off = 0;
    for (uint8_t i = 0; i < len && off + 2 < out_sz; i++) {
        off += snprintf(out + off, out_sz - off, "%02X", uid[i]);
    }
}

static bool hex_to_uid(const char *hex, uint8_t *uid_out, uint8_t *len_out) {
    size_t h_len = strlen(hex);
    if (h_len == 0 || (h_len & 1) || h_len > CONTENT_MAX_UID_LEN * 2) return false;
    uint8_t bytes = h_len / 2;
    for (uint8_t i = 0; i < bytes; i++) {
        unsigned v;
        if (sscanf(hex + i * 2, "%2x", &v) != 1) return false;
        uid_out[i] = (uint8_t)v;
    }
    *len_out = bytes;
    return true;
}

static void *grow(void *buf, size_t elem_size, size_t count, size_t *capacity) {
    if (count < *capacity) return buf;
    size_t new_cap = (*capacity == 0) ? 4 : (*capacity * 2);
    void *nbuf = realloc(buf, elem_size * new_cap);
    if (!nbuf) return NULL;
    *capacity = new_cap;
    return nbuf;
}

static void request_save(content_collection_t c) {
    msg_t m = { .kind = MSG_STATE_SAVE_REQUEST };
    m.payload.save.collection_id = (uint16_t)c;
    bus_publish(&m);
}

// ---- JSON readers ----

// Returns NULL (and logs) on parse failure. Treat as "empty collection"
// in the caller — we don't overwrite a possibly-recoverable corrupt file
// on boot; next mutation will atomically replace it.
static cJSON *read_json_file(const char *path) {
    uint8_t *buf = NULL;
    size_t len = 0;
    esp_err_t err = storage_read_all(path, &buf, &len);
    if (err == ESP_ERR_NOT_FOUND) return NULL;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "read %s: %s", path, esp_err_to_name(err));
        return NULL;
    }
    cJSON *root = cJSON_Parse((const char *)buf);
    free(buf);
    if (!root) {
        ESP_LOGW(TAG, "parse %s failed, treating as empty", path);
    }
    return root;
}

static void load_playlists(void) {
    cJSON *root = read_json_file(PLAYLISTS_PATH);
    if (!root) return;

    cJSON *arr = cJSON_GetObjectItem(root, "playlists");
    if (!cJSON_IsArray(arr)) { cJSON_Delete(root); return; }

    cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        cJSON *id    = cJSON_GetObjectItem(item, "id");
        cJSON *name  = cJSON_GetObjectItem(item, "name");
        cJSON *tps   = cJSON_GetObjectItem(item, "track_paths");
        cJSON *cfg   = cJSON_GetObjectItem(item, "config");
        if (!cJSON_IsNumber(id) || !cJSON_IsString(name) || !cJSON_IsArray(tps)) continue;

        s_playlists = grow(s_playlists, sizeof(playlist_t),
                           s_playlist_count, &s_playlist_capacity);
        if (!s_playlists) { cJSON_Delete(root); return; }

        playlist_t *p = &s_playlists[s_playlist_count++];
        memset(p, 0, sizeof(*p));
        p->id = (uint16_t)id->valueint;
        strncpy(p->name, name->valuestring, sizeof(p->name) - 1);

        if (cJSON_IsObject(cfg)) {
            cJSON *rm = cJSON_GetObjectItem(cfg, "resume_mode");
            cJSON *aa = cJSON_GetObjectItem(cfg, "auto_advance");
            p->config.resume_mode  = cJSON_IsTrue(rm);
            p->config.auto_advance = cJSON_IsTrue(aa);
        }

        int n = cJSON_GetArraySize(tps);
        for (int i = 0; i < n; i++) {
            cJSON *tp = cJSON_GetArrayItem(tps, i);
            if (!cJSON_IsString(tp)) continue;
            p->track_paths = grow(p->track_paths, sizeof(char *),
                                  p->track_count, (size_t *)&p->track_capacity);
            if (!p->track_paths) break;
            p->track_paths[p->track_count++] = strdup(tp->valuestring);
        }

        if (p->id >= s_next_playlist_id) s_next_playlist_id = p->id + 1;
    }
    cJSON_Delete(root);
}

static void load_cards(void) {
    cJSON *root = read_json_file(CARDS_PATH);
    if (!root) return;

    cJSON *arr = cJSON_GetObjectItem(root, "cards");
    if (!cJSON_IsArray(arr)) { cJSON_Delete(root); return; }

    cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        cJSON *uid_hex = cJSON_GetObjectItem(item, "uid");
        cJSON *pid     = cJSON_GetObjectItem(item, "playlist_id");
        if (!cJSON_IsString(uid_hex) || !cJSON_IsNumber(pid)) continue;

        uint8_t uid[CONTENT_MAX_UID_LEN];
        uint8_t uid_len;
        if (!hex_to_uid(uid_hex->valuestring, uid, &uid_len)) continue;

        s_cards = grow(s_cards, sizeof(card_binding_t),
                       s_card_count, &s_card_capacity);
        if (!s_cards) { cJSON_Delete(root); return; }

        card_binding_t *c = &s_cards[s_card_count++];
        memcpy(c->uid, uid, uid_len);
        c->uid_len     = uid_len;
        c->playlist_id = (uint16_t)pid->valueint;
    }
    cJSON_Delete(root);
}

static void load_states(void) {
    cJSON *root = read_json_file(STATE_PATH);
    if (!root) return;

    cJSON *arr = cJSON_GetObjectItem(root, "states");
    if (!cJSON_IsArray(arr)) { cJSON_Delete(root); return; }

    cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        cJSON *pid = cJSON_GetObjectItem(item, "playlist_id");
        cJSON *ti  = cJSON_GetObjectItem(item, "track_index");
        cJSON *pos = cJSON_GetObjectItem(item, "position_ms");
        cJSON *ts  = cJSON_GetObjectItem(item, "updated_at");
        if (!cJSON_IsNumber(pid) || !cJSON_IsNumber(ti) || !cJSON_IsNumber(pos)) continue;

        s_states = grow(s_states, sizeof(playback_state_t),
                        s_state_count, &s_state_capacity);
        if (!s_states) { cJSON_Delete(root); return; }

        playback_state_t *st = &s_states[s_state_count++];
        st->playlist_id     = (uint16_t)pid->valueint;
        st->track_index     = (uint16_t)ti->valueint;
        st->position_ms     = (uint32_t)pos->valuedouble;
        st->updated_at_unix = cJSON_IsNumber(ts) ? (uint32_t)ts->valuedouble : 0;
    }
    cJSON_Delete(root);
}

// ---- JSON writers (called from storage task; caller holds no mutex) ----

static esp_err_t save_playlists_locked(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddNumberToObject(root, "version", SCHEMA_VERSION);
    cJSON *arr = cJSON_AddArrayToObject(root, "playlists");

    for (size_t i = 0; i < s_playlist_count; i++) {
        playlist_t *p = &s_playlists[i];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", p->id);
        cJSON_AddStringToObject(item, "name", p->name);

        cJSON *tps = cJSON_AddArrayToObject(item, "track_paths");
        for (uint16_t k = 0; k < p->track_count; k++) {
            cJSON_AddItemToArray(tps, cJSON_CreateString(p->track_paths[k]));
        }

        cJSON *cfg = cJSON_AddObjectToObject(item, "config");
        cJSON_AddBoolToObject(cfg, "resume_mode",  p->config.resume_mode);
        cJSON_AddBoolToObject(cfg, "auto_advance", p->config.auto_advance);

        cJSON_AddItemToArray(arr, item);
    }

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return ESP_ERR_NO_MEM;
    esp_err_t err = storage_write_atomic(PLAYLISTS_PATH, text, strlen(text));
    free(text);
    return err;
}

static esp_err_t save_cards_locked(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddNumberToObject(root, "version", SCHEMA_VERSION);
    cJSON *arr = cJSON_AddArrayToObject(root, "cards");

    char hex[CONTENT_MAX_UID_LEN * 2 + 1];
    for (size_t i = 0; i < s_card_count; i++) {
        card_binding_t *c = &s_cards[i];
        uid_to_hex(c->uid, c->uid_len, hex, sizeof(hex));
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "uid", hex);
        cJSON_AddNumberToObject(item, "playlist_id", c->playlist_id);
        cJSON_AddItemToArray(arr, item);
    }

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return ESP_ERR_NO_MEM;
    esp_err_t err = storage_write_atomic(CARDS_PATH, text, strlen(text));
    free(text);
    return err;
}

static esp_err_t save_states_locked(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddNumberToObject(root, "version", SCHEMA_VERSION);
    cJSON *arr = cJSON_AddArrayToObject(root, "states");

    for (size_t i = 0; i < s_state_count; i++) {
        playback_state_t *s = &s_states[i];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "playlist_id", s->playlist_id);
        cJSON_AddNumberToObject(item, "track_index", s->track_index);
        cJSON_AddNumberToObject(item, "position_ms", s->position_ms);
        cJSON_AddNumberToObject(item, "updated_at",  s->updated_at_unix);
        cJSON_AddItemToArray(arr, item);
    }

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return ESP_ERR_NO_MEM;
    esp_err_t err = storage_write_atomic(STATE_PATH, text, strlen(text));
    free(text);
    return err;
}

static esp_err_t save_tracks_empty(void) {
    // Phase 2b will populate this via the file indexer. For now, write an
    // empty-but-valid file so the shape is established from boot 1.
    const char *empty = "{\"version\":1,\"tracks\":[]}";
    return storage_write_atomic(TRACKS_PATH, empty, strlen(empty));
}

// ---- lifecycle ----

esp_err_t content_init(void) {
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;

    load_playlists();
    load_cards();
    load_states();
    // tracks.json load deferred to Phase 2b.

    // Ensure each file exists on disk with valid empty shape if it didn't
    // parse (so inspecting the SD on a PC shows sane scaffolding even
    // before any mutations happen).
    if (s_playlist_count == 0) save_playlists_locked();
    if (s_card_count     == 0) save_cards_locked();
    if (s_state_count    == 0) save_states_locked();
    save_tracks_empty();

    ESP_LOGI(TAG, "loaded: playlists=%u cards=%u states=%u",
             (unsigned)s_playlist_count, (unsigned)s_card_count,
             (unsigned)s_state_count);
    return ESP_OK;
}

esp_err_t content_save_collection(content_collection_t c) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    switch (c) {
        case CONTENT_COLL_PLAYLISTS: err = save_playlists_locked(); break;
        case CONTENT_COLL_CARDS:     err = save_cards_locked();     break;
        case CONTENT_COLL_STATE:     err = save_states_locked();    break;
        case CONTENT_COLL_TRACKS:    err = save_tracks_empty();     break;
        default: err = ESP_ERR_INVALID_ARG; break;
    }
    xSemaphoreGive(s_mutex);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save collection %d: %s", (int)c, esp_err_to_name(err));
    }
    return err;
}

// ---- accessors ----

uint16_t content_playlist_for_card(const uint8_t *uid, uint8_t uid_len) {
    if (!uid || uid_len == 0 || uid_len > CONTENT_MAX_UID_LEN) return CONTENT_INVALID_ID;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint16_t found = CONTENT_INVALID_ID;
    for (size_t i = 0; i < s_card_count; i++) {
        if (s_cards[i].uid_len == uid_len &&
            memcmp(s_cards[i].uid, uid, uid_len) == 0) {
            found = s_cards[i].playlist_id;
            break;
        }
    }
    xSemaphoreGive(s_mutex);
    return found;
}

static playlist_t *find_playlist_locked(uint16_t id) {
    for (size_t i = 0; i < s_playlist_count; i++) {
        if (s_playlists[i].id == id) return &s_playlists[i];
    }
    return NULL;
}

esp_err_t content_get_playlist_info(uint16_t id,
                                    char *name_out, size_t name_sz,
                                    uint16_t *track_count_out,
                                    playlist_config_t *config_out) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    esp_err_t err = ESP_OK;
    if (!p) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        if (name_out && name_sz > 0) {
            strncpy(name_out, p->name, name_sz - 1);
            name_out[name_sz - 1] = '\0';
        }
        if (track_count_out) *track_count_out = p->track_count;
        if (config_out)      *config_out      = p->config;
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t content_get_playlist_track(uint16_t id, uint16_t index,
                                     char *path_out, size_t path_sz) {
    if (!path_out || path_sz == 0) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    esp_err_t err = ESP_OK;
    if (!p || index >= p->track_count) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        strncpy(path_out, p->track_paths[index], path_sz - 1);
        path_out[path_sz - 1] = '\0';
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t content_get_playback_state(uint16_t id, playback_state_t *out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (size_t i = 0; i < s_state_count; i++) {
        if (s_states[i].playlist_id == id) {
            *out = s_states[i];
            err = ESP_OK;
            break;
        }
    }
    xSemaphoreGive(s_mutex);
    return err;
}

void content_get_counts(uint16_t *playlists, uint16_t *cards,
                        uint16_t *tracks,    uint16_t *states) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (playlists) *playlists = (uint16_t)s_playlist_count;
    if (cards)     *cards     = (uint16_t)s_card_count;
    if (tracks)    *tracks    = 0;  // Phase 2b
    if (states)    *states    = (uint16_t)s_state_count;
    xSemaphoreGive(s_mutex);
}

// ---- mutators ----

esp_err_t content_create_playlist(const char *name, uint16_t *id_out) {
    if (!name || !*name) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_playlists = grow(s_playlists, sizeof(playlist_t),
                       s_playlist_count, &s_playlist_capacity);
    if (!s_playlists) { xSemaphoreGive(s_mutex); return ESP_ERR_NO_MEM; }
    playlist_t *p = &s_playlists[s_playlist_count++];
    memset(p, 0, sizeof(*p));
    p->id = s_next_playlist_id++;
    strncpy(p->name, name, sizeof(p->name) - 1);
    p->config.resume_mode  = true;   // sensible default: resume
    p->config.auto_advance = true;   // sensible default: continuous
    uint16_t new_id = p->id;
    xSemaphoreGive(s_mutex);

    if (id_out) *id_out = new_id;
    request_save(CONTENT_COLL_PLAYLISTS);
    return ESP_OK;
}

esp_err_t content_add_track_to_playlist(uint16_t id, const char *path) {
    if (!path || !*path) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    if (!p) { xSemaphoreGive(s_mutex); return ESP_ERR_NOT_FOUND; }
    p->track_paths = grow(p->track_paths, sizeof(char *),
                          p->track_count, (size_t *)&p->track_capacity);
    if (!p->track_paths) { xSemaphoreGive(s_mutex); return ESP_ERR_NO_MEM; }
    p->track_paths[p->track_count++] = strdup(path);
    xSemaphoreGive(s_mutex);

    request_save(CONTENT_COLL_PLAYLISTS);
    return ESP_OK;
}

esp_err_t content_set_playlist_config(uint16_t id, playlist_config_t cfg) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    esp_err_t err = p ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (p) p->config = cfg;
    xSemaphoreGive(s_mutex);
    if (err == ESP_OK) request_save(CONTENT_COLL_PLAYLISTS);
    return err;
}

esp_err_t content_bind_card(const uint8_t *uid, uint8_t uid_len, uint16_t playlist_id) {
    if (!uid || uid_len == 0 || uid_len > CONTENT_MAX_UID_LEN) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    // Replace existing binding if the UID already exists.
    for (size_t i = 0; i < s_card_count; i++) {
        if (s_cards[i].uid_len == uid_len &&
            memcmp(s_cards[i].uid, uid, uid_len) == 0) {
            s_cards[i].playlist_id = playlist_id;
            xSemaphoreGive(s_mutex);
            request_save(CONTENT_COLL_CARDS);
            return ESP_OK;
        }
    }
    s_cards = grow(s_cards, sizeof(card_binding_t),
                   s_card_count, &s_card_capacity);
    if (!s_cards) { xSemaphoreGive(s_mutex); return ESP_ERR_NO_MEM; }
    card_binding_t *c = &s_cards[s_card_count++];
    memcpy(c->uid, uid, uid_len);
    c->uid_len     = uid_len;
    c->playlist_id = playlist_id;
    xSemaphoreGive(s_mutex);

    request_save(CONTENT_COLL_CARDS);
    return ESP_OK;
}

esp_err_t content_set_playback_state(uint16_t id, uint16_t track_index,
                                     uint32_t position_ms) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playback_state_t *found = NULL;
    for (size_t i = 0; i < s_state_count; i++) {
        if (s_states[i].playlist_id == id) { found = &s_states[i]; break; }
    }
    if (!found) {
        s_states = grow(s_states, sizeof(playback_state_t),
                        s_state_count, &s_state_capacity);
        if (!s_states) { xSemaphoreGive(s_mutex); return ESP_ERR_NO_MEM; }
        found = &s_states[s_state_count++];
        found->playlist_id = id;
    }
    found->track_index     = track_index;
    found->position_ms     = position_ms;
    found->updated_at_unix = (uint32_t)time(NULL);
    xSemaphoreGive(s_mutex);

    request_save(CONTENT_COLL_STATE);
    return ESP_OK;
}
