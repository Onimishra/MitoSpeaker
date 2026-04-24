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

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#define SD_MOUNT            "/sdcard"
#define CONTENT_DIR         SD_MOUNT "/mito"
#define MUSIC_DIR           SD_MOUNT "/music"
#define PLAYLISTS_PATH      CONTENT_DIR "/playlists.json"
#define CARDS_PATH          CONTENT_DIR "/cards.json"
#define TRACKS_PATH         CONTENT_DIR "/tracks.json"
#define STATE_PATH          CONTENT_DIR "/state.json"

#define SCHEMA_VERSION      1

// Cap recursion during SD scans so a pathological symlink loop or
// surprisingly deep user structure can't blow the stack or run forever.
#define MUSIC_SCAN_MAX_DEPTH 8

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

// Internal track record. Metadata strings are heap-allocated (NULL =
// unknown) so untagged tracks cost zero bytes of metadata. The public
// snapshot type `track_info_t` (see content.h) uses fixed buffers —
// content_get_track copies between the two. path stays as a fixed
// buffer because it's the primary key and every entry has one.
typedef struct {
    char     path[CONTENT_MAX_PATH_LEN];
    char    *title;            // NULL = unknown
    char    *artist;           // NULL = unknown
    char    *album;            // NULL = unknown
    uint16_t track_number;     // 0 = unknown
    uint16_t year;             // 0 = unknown
    uint32_t duration_ms;
    uint32_t sample_rate;
    uint8_t  channels;
} track_entry_t;

static SemaphoreHandle_t s_mutex;

static playlist_t        *s_playlists;
static size_t             s_playlist_count, s_playlist_capacity;
static uint16_t           s_next_playlist_id = 1;

static card_binding_t    *s_cards;
static size_t             s_card_count, s_card_capacity;

static playback_state_t  *s_states;
static size_t             s_state_count, s_state_capacity;

static track_entry_t     *s_tracks;
static size_t             s_track_count, s_track_capacity;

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

            // resume_mode is a number now; accept legacy booleans too so
            // JSON files written by older firmware keep parsing. true → POSITION
            // (the most aggressive resume, which is what true used to mean),
            // false → PLAYLIST_START.
            if (cJSON_IsNumber(rm)) {
                int v = rm->valueint;
                if (v < 0 || v > RESUME_MODE_POSITION) v = RESUME_MODE_POSITION;
                p->config.resume_mode = (resume_mode_t)v;
            } else if (cJSON_IsBool(rm)) {
                p->config.resume_mode = cJSON_IsTrue(rm)
                    ? RESUME_MODE_POSITION
                    : RESUME_MODE_PLAYLIST_START;
            }
            p->config.auto_advance = cJSON_IsTrue(aa);
        }

        int n = cJSON_GetArraySize(tps);
        for (int i = 0; i < n; i++) {
            cJSON *tp = cJSON_GetArrayItem(tps, i);
            if (!cJSON_IsString(tp)) continue;
            // Bridge variable: track_capacity is uint16_t but grow() takes
            // size_t*. Casting directly would read/write 4 bytes into a
            // 2-byte field (UB + clobbers adjacent struct members).
            size_t cap = p->track_capacity;
            char **new_paths = grow(p->track_paths, sizeof(char *),
                                    p->track_count, &cap);
            if (!new_paths) break;
            p->track_paths    = new_paths;
            p->track_capacity = (uint16_t)cap;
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

// Helper: strdup a cJSON string field if present+non-empty+has content;
// else NULL. Lets the metadata fields round-trip "unknown" as absent in
// the JSON (we don't write empty strings on save).
static char *json_strdup_if_set(const cJSON *parent, const char *key) {
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (!cJSON_IsString(j) || !j->valuestring || !*j->valuestring) return NULL;
    return strdup(j->valuestring);
}

static void load_tracks(void) {
    cJSON *root = read_json_file(TRACKS_PATH);
    if (!root) return;

    cJSON *arr = cJSON_GetObjectItem(root, "tracks");
    if (!cJSON_IsArray(arr)) { cJSON_Delete(root); return; }

    cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        cJSON *path = cJSON_GetObjectItem(item, "path");
        if (!cJSON_IsString(path)) continue;

        s_tracks = grow(s_tracks, sizeof(track_entry_t),
                        s_track_count, &s_track_capacity);
        if (!s_tracks) { cJSON_Delete(root); return; }

        track_entry_t *t = &s_tracks[s_track_count++];
        memset(t, 0, sizeof(*t));
        strncpy(t->path, path->valuestring, sizeof(t->path) - 1);

        t->title  = json_strdup_if_set(item, "title");
        t->artist = json_strdup_if_set(item, "artist");
        t->album  = json_strdup_if_set(item, "album");

        cJSON *tn = cJSON_GetObjectItem(item, "track_number");
        cJSON *y  = cJSON_GetObjectItem(item, "year");
        cJSON *d  = cJSON_GetObjectItem(item, "duration_ms");
        cJSON *r  = cJSON_GetObjectItem(item, "sample_rate");
        cJSON *c  = cJSON_GetObjectItem(item, "channels");
        if (cJSON_IsNumber(tn)) t->track_number = (uint16_t)tn->valueint;
        if (cJSON_IsNumber(y))  t->year         = (uint16_t)y->valueint;
        if (cJSON_IsNumber(d))  t->duration_ms  = (uint32_t)d->valuedouble;
        if (cJSON_IsNumber(r))  t->sample_rate  = (uint32_t)r->valuedouble;
        if (cJSON_IsNumber(c))  t->channels     = (uint8_t)c->valueint;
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
        cJSON_AddNumberToObject(cfg, "resume_mode",  (int)p->config.resume_mode);
        cJSON_AddBoolToObject  (cfg, "auto_advance", p->config.auto_advance);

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

static esp_err_t save_tracks_locked(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddNumberToObject(root, "version", SCHEMA_VERSION);
    cJSON *arr = cJSON_AddArrayToObject(root, "tracks");

    for (size_t i = 0; i < s_track_count; i++) {
        track_entry_t *t = &s_tracks[i];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "path", t->path);
        // Metadata: omit unknown fields entirely rather than writing
        // empty strings / zero values. Keeps tracks.json small and
        // round-trips cleanly via json_strdup_if_set on load.
        if (t->title)        cJSON_AddStringToObject(item, "title",        t->title);
        if (t->artist)       cJSON_AddStringToObject(item, "artist",       t->artist);
        if (t->album)        cJSON_AddStringToObject(item, "album",        t->album);
        if (t->track_number) cJSON_AddNumberToObject(item, "track_number", t->track_number);
        if (t->year)         cJSON_AddNumberToObject(item, "year",         t->year);
        if (t->duration_ms)  cJSON_AddNumberToObject(item, "duration_ms",  t->duration_ms);
        if (t->sample_rate)  cJSON_AddNumberToObject(item, "sample_rate",  t->sample_rate);
        if (t->channels)     cJSON_AddNumberToObject(item, "channels",     t->channels);
        cJSON_AddItemToArray(arr, item);
    }

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return ESP_ERR_NO_MEM;
    esp_err_t err = storage_write_atomic(TRACKS_PATH, text, strlen(text));
    free(text);
    return err;
}

// ---- lifecycle ----

esp_err_t content_init(void) {
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;

    load_playlists();
    load_cards();
    load_tracks();
    load_states();

    // Ensure each file exists on disk with valid empty shape if it didn't
    // parse (so inspecting the SD on a PC shows sane scaffolding even
    // before any mutations happen).
    if (s_playlist_count == 0) save_playlists_locked();
    if (s_card_count     == 0) save_cards_locked();
    if (s_track_count    == 0) save_tracks_locked();
    if (s_state_count    == 0) save_states_locked();

    ESP_LOGI(TAG, "loaded: playlists=%u cards=%u tracks=%u states=%u",
             (unsigned)s_playlist_count, (unsigned)s_card_count,
             (unsigned)s_track_count,    (unsigned)s_state_count);
    return ESP_OK;
}

esp_err_t content_save_collection(content_collection_t c) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    switch (c) {
        case CONTENT_COLL_PLAYLISTS: err = save_playlists_locked(); break;
        case CONTENT_COLL_CARDS:     err = save_cards_locked();     break;
        case CONTENT_COLL_STATE:     err = save_states_locked();    break;
        case CONTENT_COLL_TRACKS:    err = save_tracks_locked();    break;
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

esp_err_t content_get_playlist_id_at(uint16_t index, uint16_t *id_out) {
    if (!id_out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = (index >= s_playlist_count) ? ESP_ERR_NOT_FOUND : ESP_OK;
    if (err == ESP_OK) *id_out = s_playlists[index].id;
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t content_get_card_at(uint16_t index,
                              uint8_t *uid_out, uint8_t *uid_len_out,
                              uint16_t *playlist_id_out) {
    if (!uid_out || !uid_len_out || !playlist_id_out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = (index >= s_card_count) ? ESP_ERR_NOT_FOUND : ESP_OK;
    if (err == ESP_OK) {
        card_binding_t *c = &s_cards[index];
        memcpy(uid_out, c->uid, c->uid_len);
        *uid_len_out = c->uid_len;
        *playlist_id_out = c->playlist_id;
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
    if (tracks)    *tracks    = (uint16_t)s_track_count;
    if (states)    *states    = (uint16_t)s_state_count;
    xSemaphoreGive(s_mutex);
}

// Copy a heap-or-NULL string into a fixed caller buffer; empty string
// if source is NULL. Truncates at dest_sz - 1 if source is longer.
static void copy_or_empty(char *dest, size_t dest_sz, const char *src) {
    if (!src || !*src) { dest[0] = '\0'; return; }
    strncpy(dest, src, dest_sz - 1);
    dest[dest_sz - 1] = '\0';
}

esp_err_t content_get_track(uint16_t index, track_info_t *out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (index >= s_track_count) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        const track_entry_t *t = &s_tracks[index];
        memset(out, 0, sizeof(*out));
        strncpy(out->path, t->path, sizeof(out->path) - 1);
        copy_or_empty(out->title,  sizeof(out->title),  t->title);
        copy_or_empty(out->artist, sizeof(out->artist), t->artist);
        copy_or_empty(out->album,  sizeof(out->album),  t->album);
        out->track_number = t->track_number;
        out->year         = t->year;
        out->duration_ms  = t->duration_ms;
        out->sample_rate  = t->sample_rate;
        out->channels     = t->channels;
    }
    xSemaphoreGive(s_mutex);
    return err;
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
    p->config.resume_mode  = RESUME_MODE_POSITION;  // "pick up where you left off"
    p->config.auto_advance = true;                  // continuous by default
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
    // See load_playlists() — uint16_t capacity can't be the target of a
    // size_t write. Bridge through a local.
    size_t cap = p->track_capacity;
    char **new_paths = grow(p->track_paths, sizeof(char *), p->track_count, &cap);
    if (!new_paths) { xSemaphoreGive(s_mutex); return ESP_ERR_NO_MEM; }
    p->track_paths    = new_paths;
    p->track_capacity = (uint16_t)cap;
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

// Remove *every* binding matching this UID. Returns how many entries
// were removed. Caller holds the mutex. Used by both bind (to enforce
// the one-card-one-playlist invariant before appending) and unbind.
// The "every" matters: if cards.json ever acquires a duplicate (stale
// state, manual edit, past bug), this cleans it up on the next touch.
static size_t remove_card_entries_locked(const uint8_t *uid, uint8_t uid_len) {
    size_t removed = 0;
    for (size_t i = 0; i < s_card_count; /* advance in body */) {
        if (s_cards[i].uid_len == uid_len &&
            memcmp(s_cards[i].uid, uid, uid_len) == 0) {
            memmove(&s_cards[i], &s_cards[i + 1],
                    (s_card_count - i - 1) * sizeof(card_binding_t));
            s_card_count--;
            removed++;
        } else {
            i++;
        }
    }
    return removed;
}

esp_err_t content_bind_card(const uint8_t *uid, uint8_t uid_len, uint16_t playlist_id) {
    if (!uid || uid_len == 0 || uid_len > CONTENT_MAX_UID_LEN) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    // Enforce "one card, one playlist": remove any existing binding(s)
    // for this UID before appending the new one. Handles rebind (old
    // playlist_id) AND the edge case where somehow there were >1 stale
    // entries for this UID (only one survives after this call).
    remove_card_entries_locked(uid, uid_len);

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

esp_err_t content_unbind_card(const uint8_t *uid, uint8_t uid_len) {
    if (!uid || uid_len == 0 || uid_len > CONTENT_MAX_UID_LEN) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t removed = remove_card_entries_locked(uid, uid_len);
    xSemaphoreGive(s_mutex);
    if (removed > 0) request_save(CONTENT_COLL_CARDS);
    return ESP_OK;   // idempotent: missing UID is not an error
}

esp_err_t content_rename_playlist(uint16_t id, const char *new_name) {
    if (!new_name || !*new_name) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    esp_err_t err = p ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (p) {
        strncpy(p->name, new_name, sizeof(p->name) - 1);
        p->name[sizeof(p->name) - 1] = '\0';
    }
    xSemaphoreGive(s_mutex);
    if (err == ESP_OK) request_save(CONTENT_COLL_PLAYLISTS);
    return err;
}

esp_err_t content_delete_playlist(uint16_t id) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    // Locate the playlist.
    size_t idx = SIZE_MAX;
    for (size_t i = 0; i < s_playlist_count; i++) {
        if (s_playlists[i].id == id) { idx = i; break; }
    }
    if (idx == SIZE_MAX) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    // Free track-path strings + the array itself.
    playlist_t *p = &s_playlists[idx];
    for (size_t i = 0; i < p->track_count; i++) free(p->track_paths[i]);
    free(p->track_paths);

    // Shift tail down. Playlist count is small; memmove is fine.
    memmove(&s_playlists[idx], &s_playlists[idx + 1],
            (s_playlist_count - idx - 1) * sizeof(playlist_t));
    s_playlist_count--;

    // Cascade: remove any card bindings that pointed to the deleted
    // playlist so cards.json doesn't carry dangling references.
    bool cards_changed = false;
    for (size_t i = 0; i < s_card_count; /* advance in body */) {
        if (s_cards[i].playlist_id == id) {
            memmove(&s_cards[i], &s_cards[i + 1],
                    (s_card_count - i - 1) * sizeof(card_binding_t));
            s_card_count--;
            cards_changed = true;
            // don't advance i — the slot now holds the next entry
        } else {
            i++;
        }
    }

    // Also drop any persisted playback state for this playlist —
    // no consumer has a use for it and keeping it litters state.json.
    bool state_changed = false;
    for (size_t i = 0; i < s_state_count; /* advance in body */) {
        if (s_states[i].playlist_id == id) {
            memmove(&s_states[i], &s_states[i + 1],
                    (s_state_count - i - 1) * sizeof(playback_state_t));
            s_state_count--;
            state_changed = true;
        } else {
            i++;
        }
    }

    xSemaphoreGive(s_mutex);

    // Save every affected collection. Each call queues a save request
    // that storage/ processes asynchronously.
    request_save(CONTENT_COLL_PLAYLISTS);
    if (cards_changed) request_save(CONTENT_COLL_CARDS);
    if (state_changed) request_save(CONTENT_COLL_STATE);
    return ESP_OK;
}

// Forward declaration — find_track_locked lives below (part of the
// reindexer section) but is needed here for content_set_track_metadata.
static int find_track_locked(const char *path);

// "Update string field": NULL means leave it alone, "" clears it,
// anything else strdup-replaces. Caller holds the mutex.
static esp_err_t update_string_field_locked(char **field, const char *value) {
    if (!value) return ESP_OK;          // leave unchanged
    free(*field);
    *field = NULL;
    if (!*value) return ESP_OK;          // "" = clear
    char *dup = strdup(value);
    if (!dup) return ESP_ERR_NO_MEM;
    *field = dup;
    return ESP_OK;
}

esp_err_t content_set_track_metadata(const char *path,
                                     const char *title,
                                     const char *artist,
                                     const char *album,
                                     uint16_t track_number, bool keep_track_number,
                                     uint16_t year,         bool keep_year) {
    if (!path || !*path) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_track_locked(path);
    if (idx < 0) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    track_entry_t *t = &s_tracks[idx];
    esp_err_t err = ESP_OK;
    if (err == ESP_OK) err = update_string_field_locked(&t->title,  title);
    if (err == ESP_OK) err = update_string_field_locked(&t->artist, artist);
    if (err == ESP_OK) err = update_string_field_locked(&t->album,  album);
    if (!keep_track_number) t->track_number = track_number;
    if (!keep_year)         t->year         = year;
    xSemaphoreGive(s_mutex);
    if (err == ESP_OK) request_save(CONTENT_COLL_TRACKS);
    return err;
}

esp_err_t content_replace_playlist_tracks(uint16_t id,
                                          const char * const *paths,
                                          size_t count) {
    if (count > 0 && !paths) return ESP_ERR_INVALID_ARG;

    // Build the new heap array OUTSIDE the mutex so a long list of
    // strdup()s doesn't block other readers (card lookups run
    // constantly). We swap the pointer under the mutex and free the
    // old strings with the mutex released for the same reason.
    char **new_paths = NULL;
    if (count > 0) {
        new_paths = calloc(count, sizeof(char *));
        if (!new_paths) return ESP_ERR_NO_MEM;
        for (size_t i = 0; i < count; i++) {
            new_paths[i] = strdup(paths[i]);
            if (!new_paths[i]) {
                // Back out allocations made so far.
                for (size_t j = 0; j < i; j++) free(new_paths[j]);
                free(new_paths);
                return ESP_ERR_NO_MEM;
            }
        }
    }

    // Swap under the mutex.
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    if (!p) {
        xSemaphoreGive(s_mutex);
        if (new_paths) {
            for (size_t i = 0; i < count; i++) free(new_paths[i]);
            free(new_paths);
        }
        return ESP_ERR_NOT_FOUND;
    }
    char   **old_paths    = p->track_paths;
    uint16_t old_count    = p->track_count;
    p->track_paths    = new_paths;
    p->track_count    = (uint16_t)count;
    p->track_capacity = (uint16_t)count;  // shrink the arena; next add grows again
    xSemaphoreGive(s_mutex);

    // Free the old strings outside the mutex.
    if (old_paths) {
        for (uint16_t i = 0; i < old_count; i++) free(old_paths[i]);
        free(old_paths);
    }

    request_save(CONTENT_COLL_PLAYLISTS);
    return ESP_OK;
}

// ---- file indexer (Phase 2b) ----

static bool has_mp3_extension(const char *name) {
    size_t n = strlen(name);
    return n >= 4 && strcasecmp(name + n - 4, ".mp3") == 0;
}

// Returns index of `path` in s_tracks, or -1 if not found. Caller holds mutex.
static int find_track_locked(const char *path) {
    for (size_t i = 0; i < s_track_count; i++) {
        if (strcmp(s_tracks[i].path, path) == 0) return (int)i;
    }
    return -1;
}

// Per-path marker array used during reconciliation: 1 = still present on
// disk, 0 = missing. Size matches s_track_count at scan start.
// Free the heap strings owned by this track entry. Doesn't touch the
// fixed-size `path` field.
static void track_entry_free_strings(track_entry_t *t) {
    free(t->title);  t->title = NULL;
    free(t->artist); t->artist = NULL;
    free(t->album);  t->album = NULL;
}

static void track_insert_locked(const char *path) {
    s_tracks = grow(s_tracks, sizeof(track_entry_t),
                    s_track_count, &s_track_capacity);
    if (!s_tracks) return;
    track_entry_t *t = &s_tracks[s_track_count++];
    memset(t, 0, sizeof(*t));
    strncpy(t->path, path, sizeof(t->path) - 1);
}

// Compact s_tracks in place: remove entries whose corresponding `seen[]`
// byte is 0. Caller holds mutex.
static int track_compact_locked(const uint8_t *seen, size_t seen_len) {
    int removed = 0;
    size_t w = 0;
    for (size_t r = 0; r < s_track_count; r++) {
        if (r < seen_len && !seen[r]) {
            // Entry is being dropped — free its heap strings so we
            // don't leak.
            track_entry_free_strings(&s_tracks[r]);
            removed++;
            continue;
        }
        if (w != r) s_tracks[w] = s_tracks[r];   // struct copy moves the heap pointers with the entry
        w++;
    }
    s_track_count = w;
    return removed;
}

// Recursively walk `dir`, adding any .mp3 file encountered to the in-RAM
// track list (skipping already-known paths) and marking survivors in `seen`.
// `seen_len` is the track_count at the start of reindex; indices >= that
// belong to newly-added entries and don't need marking.
//
// Mutex is held throughout by the caller. Depth is bounded to guard against
// pathological symlink loops or surprises in user layout.
static void scan_dir_locked(const char *dir, int depth,
                            uint8_t *seen, size_t seen_len,
                            int *added) {
    if (depth > MUSIC_SCAN_MAX_DEPTH) return;
    DIR *d = opendir(dir);
    if (!d) return;

    struct dirent *entry;
    char full[CONTENT_MAX_PATH_LEN];
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;  // skip . / .. / dotfiles

        int n = snprintf(full, sizeof(full), "%s/%s", dir, entry->d_name);
        if (n < 0 || (size_t)n >= sizeof(full)) continue;  // path too long

        struct stat st;
        if (stat(full, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            scan_dir_locked(full, depth + 1, seen, seen_len, added);
            continue;
        }
        if (!S_ISREG(st.st_mode))       continue;
        if (!has_mp3_extension(full))   continue;

        int existing = find_track_locked(full);
        if (existing >= 0) {
            if ((size_t)existing < seen_len) seen[existing] = 1;
        } else {
            track_insert_locked(full);
            (*added)++;
        }
    }
    closedir(d);
}

esp_err_t content_reindex_tracks(int *out_added, int *out_removed) {
    int added = 0;
    int removed = 0;

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    size_t seen_len = s_track_count;
    uint8_t *seen = seen_len ? calloc(seen_len, 1) : NULL;
    if (seen_len && !seen) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NO_MEM;
    }

    scan_dir_locked(MUSIC_DIR, 0, seen, seen_len, &added);
    removed = track_compact_locked(seen, seen_len);
    free(seen);

    bool changed = (added > 0) || (removed > 0);
    esp_err_t err = ESP_OK;
    if (changed) err = save_tracks_locked();

    xSemaphoreGive(s_mutex);

    if (out_added)   *out_added   = added;
    if (out_removed) *out_removed = removed;
    return err;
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
