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
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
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
    uint16_t          *track_ids;     // heap array of track ids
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
// unknown) so untagged tracks cost zero bytes of metadata. `id` is the
// canonical identifier externally; `path` is the filesystem location
// used only for fopen / indexer bookkeeping. `pending` is set while
// an upload is in progress (entry reserved but file not yet committed
// to disk) so a crashed upload doesn't leave the entry visible in the
// listing between begin_new_track and commit/abort.
typedef struct {
    uint16_t id;
    bool     pending;          // true between begin_new_track and commit/abort
    char     path[CONTENT_MAX_PATH_LEN];
    char    *title;            // NULL = unknown
    char    *artist;
    char    *album;
    uint16_t track_number;     // 0 = unknown
    uint16_t year;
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
static uint16_t           s_next_track_id = 1;   // 0 reserved as CONTENT_INVALID_ID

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
    if (!nbuf) {
        // realloc(NULL on failure) keeps the old buffer intact, but
        // we used to lose this silently and the caller returned
        // ESP_ERR_NO_MEM with no log — surfaced as a mysterious
        // upload rejection in the SPA (one of the 13-track album
        // uploads silently dropped track 9). Log the size so we
        // can correlate with heap-frag events.
        ESP_LOGE(TAG, "grow: realloc(%zu * %zu = %zu bytes) failed; "
                      "free heap=%u, largest block=%u",
                 elem_size, new_cap, elem_size * new_cap,
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return NULL;
    }
    *capacity = new_cap;
    return nbuf;
}

// Async save request — used only for non-user-facing persistence
// (currently just playback state from the playback task). API-driven
// mutations use save_now() instead so save failures propagate back to
// the HTTP handler rather than being silently dropped on the bus.
static void request_save_async(content_collection_t c) {
    msg_t m = { .kind = MSG_STATE_SAVE_REQUEST };
    m.payload.save.collection_id = (uint16_t)c;
    bus_publish(&m);
}

// Synchronous save with a brief retry on transient ESP_ERR_NO_MEM.
// The web-management mode has heavy concurrent traffic (captive
// probes, SPA fetch, image uploads) that can momentarily exhaust
// heap during the cJSON build inside save_*_locked. A short wait +
// retry recovers cleanly far more often than not, and avoids
// surfacing transient pressure as a hard "save failed" to the user.
// The mutex is NOT held across the sleep — we acquire/release inside
// content_save_collection on each attempt.
static esp_err_t save_now(content_collection_t c) {
    esp_err_t err = ESP_OK;
    for (int attempt = 0; attempt < 3; attempt++) {
        err = content_save_collection(c);
        if (err != ESP_ERR_NO_MEM) return err;
        ESP_LOGW(TAG, "save collection %d: NO_MEM on attempt %d/3, backing off",
                 (int)c, attempt + 1);
        vTaskDelay(pdMS_TO_TICKS(60 * (attempt + 1)));
    }
    return err;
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
        // Current schema uses `tracks` holding integer ids. Legacy
        // schema used `track_paths` holding path strings; still
        // accepted here for a one-time migration on first boot.
        cJSON *tracks_j = cJSON_GetObjectItem(item, "tracks");
        cJSON *legacy_paths = cJSON_GetObjectItem(item, "track_paths");
        cJSON *cfg   = cJSON_GetObjectItem(item, "config");
        if (!cJSON_IsNumber(id) || !cJSON_IsString(name)) continue;
        if (!cJSON_IsArray(tracks_j) && !cJSON_IsArray(legacy_paths)) continue;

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

        // Helper: push one id into the playlist's track_ids array.
        // Captures p so we don't have to thread it through.
        #define PUSH_TRACK_ID(tid) do {                                   \
            size_t cap = p->track_capacity;                               \
            uint16_t *new_ids = grow(p->track_ids, sizeof(uint16_t),     \
                                     p->track_count, &cap);               \
            if (!new_ids) break;                                          \
            p->track_ids      = new_ids;                                  \
            p->track_capacity = (uint16_t)cap;                            \
            p->track_ids[p->track_count++] = (tid);                       \
        } while (0)

        if (cJSON_IsArray(tracks_j)) {
            int n = cJSON_GetArraySize(tracks_j);
            for (int i = 0; i < n; i++) {
                cJSON *entry = cJSON_GetArrayItem(tracks_j, i);
                if (!cJSON_IsNumber(entry)) continue;
                uint16_t tid = (uint16_t)entry->valueint;
                if (tid == 0) continue;
                PUSH_TRACK_ID(tid);
            }
        } else {
            // Legacy migration: resolve each path string to a track id.
            // Requires s_tracks to be loaded first (see content_init).
            // Unresolvable paths are dropped — they were already
            // dangling from the user's perspective.
            int n = cJSON_GetArraySize(legacy_paths);
            int migrated = 0, dropped = 0;
            for (int i = 0; i < n; i++) {
                cJSON *tp = cJSON_GetArrayItem(legacy_paths, i);
                if (!cJSON_IsString(tp)) continue;
                uint16_t tid = 0;
                for (size_t k = 0; k < s_track_count; k++) {
                    if (strcmp(s_tracks[k].path, tp->valuestring) == 0) {
                        tid = s_tracks[k].id; break;
                    }
                }
                if (tid) { PUSH_TRACK_ID(tid); migrated++; }
                else     { dropped++; }
            }
            if (migrated || dropped) {
                ESP_LOGI(TAG, "playlist %u: migrated %d / dropped %d legacy track paths",
                         p->id, migrated, dropped);
            }
        }
        #undef PUSH_TRACK_ID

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

    // Two-pass: first pass assigns s_next_track_id as we go, tracking
    // the highest id we see so the counter doesn't collide with
    // existing ids (file may have been written by a previous version).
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

        cJSON *id_j = cJSON_GetObjectItem(item, "id");
        if (cJSON_IsNumber(id_j) && id_j->valueint > 0 && id_j->valueint < 65535) {
            t->id = (uint16_t)id_j->valueint;
            if (t->id >= s_next_track_id) s_next_track_id = t->id + 1;
        }
        // else: id assigned in the post-pass below so we know the high
        // water mark.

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

    // Migration path: any entry without a stored id gets one now,
    // above the high-water mark of entries that did have one. This
    // makes first-boot-after-upgrade idempotent — subsequent saves
    // emit the ids and reloads preserve them.
    bool assigned_any = false;
    for (size_t i = 0; i < s_track_count; i++) {
        if (s_tracks[i].id == 0) {
            s_tracks[i].id = s_next_track_id++;
            assigned_any = true;
        }
    }
    if (assigned_any) {
        ESP_LOGI(TAG, "load_tracks: migrated legacy entries (assigned ids), "
                      "will be saved on next state change");
    }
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
//
// These stream JSON directly to a FILE* on SD rather than building a
// cJSON tree + cJSON_PrintUnformatted'ing it into a malloc'd buffer.
// Why: in web-management mode the heap is tight (Wi-Fi + lwIP + httpd
// + 4 KB upload buf + per-connection TCP buffers), and the dual-
// representation form was peaking around 21 KB during save_tracks at
// ~30 tracks. Observed failure: `save collection: ESP_ERR_NO_MEM`
// retried 3× → uploaded file orphaned because the index commit never
// landed. Streaming drops peak save heap to ~stdio buffer size (~1 KB).
//
// On-wire JSON format is byte-identical to the cJSON version — we
// emit the same fields in the same order with the same number /
// boolean / string spelling cJSON would have, just without the
// intermediate tree.

// JSON-escape and quote a string straight into the FILE*. Handles the
// mandatory escapes (\" \\ \b \f \n \r \t) and any other control char
// via \u00XX. Everything ≥0x20 except " and \ goes through verbatim
// (incl. multi-byte UTF-8). Returns 0 on success, -1 if fwrite fails.
static int fputs_json_escaped(FILE *f, const char *s) {
    if (fputc('"', f) == EOF) return -1;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        const char *esc = NULL;
        switch (c) {
            case '"':  esc = "\\\""; break;
            case '\\': esc = "\\\\"; break;
            case '\b': esc = "\\b";  break;
            case '\f': esc = "\\f";  break;
            case '\n': esc = "\\n";  break;
            case '\r': esc = "\\r";  break;
            case '\t': esc = "\\t";  break;
        }
        if (esc) {
            if (fputs(esc, f) == EOF) return -1;
        } else if (c < 0x20) {
            if (fprintf(f, "\\u%04x", c) < 0) return -1;
        } else {
            if (fputc(c, f) == EOF) return -1;
        }
    }
    if (fputc('"', f) == EOF) return -1;
    return 0;
}

// Open a `.tmp` sibling of `final_path` for streaming write. Caller
// commits with stream_commit() or aborts with stream_abort(). Returns
// ESP_OK with *out_f set on success; *tmp_buf must be sized to hold
// final_path + ".tmp" + NUL.
static esp_err_t stream_open(const char *final_path,
                             char *tmp_buf, size_t tmp_sz, FILE **out_f) {
    int n = snprintf(tmp_buf, tmp_sz, "%s.tmp", final_path);
    if (n <= 0 || (size_t)n >= tmp_sz) return ESP_ERR_INVALID_SIZE;
    FILE *f = fopen(tmp_buf, "wb");
    if (!f) {
        ESP_LOGE(TAG, "fopen %s: errno=%d", tmp_buf, errno);
        return ESP_FAIL;
    }
    *out_f = f;
    return ESP_OK;
}

// Flush + close, then atomic-rename tmp → final. Same dance as
// storage_write_atomic but split so the writer streams between open
// and close.
static esp_err_t stream_commit(FILE *f, const char *tmp_path, const char *final_path) {
    int fflush_rc = fflush(f);
    int fd = fileno(f);
    if (fd >= 0) fsync(fd);
    int close_rc = fclose(f);
    if (fflush_rc != 0 || close_rc != 0) {
        ESP_LOGE(TAG, "stream close %s: fflush=%d fclose=%d errno=%d",
                 tmp_path, fflush_rc, close_rc, errno);
        remove(tmp_path);
        return ESP_FAIL;
    }
    if (remove(final_path) != 0 && errno != ENOENT) {
        ESP_LOGE(TAG, "remove %s before rename: errno=%d", final_path, errno);
        remove(tmp_path);
        return ESP_FAIL;
    }
    if (rename(tmp_path, final_path) != 0) {
        ESP_LOGE(TAG, "rename %s -> %s: errno=%d", tmp_path, final_path, errno);
        remove(tmp_path);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void stream_abort(FILE *f, const char *tmp_path) {
    if (f) fclose(f);
    remove(tmp_path);
}

// Convenience: ferror() on the FILE* covers any fwrite/fputc failure
// that happened earlier — saves us checking every fputc return.
#define STREAM_CHECK(f) do { if (ferror(f)) goto io_fail; } while (0)

static esp_err_t save_playlists_locked(void) {
    char tmp_path[CONTENT_MAX_PATH_LEN + 16];
    FILE *f = NULL;
    esp_err_t err = stream_open(PLAYLISTS_PATH, tmp_path, sizeof(tmp_path), &f);
    if (err != ESP_OK) return err;

    fprintf(f, "{\"version\":%d,\"playlists\":[", SCHEMA_VERSION);
    for (size_t i = 0; i < s_playlist_count; i++) {
        playlist_t *p = &s_playlists[i];
        if (i > 0) fputc(',', f);
        fprintf(f, "{\"id\":%u,\"name\":", (unsigned)p->id);
        if (fputs_json_escaped(f, p->name) < 0) goto io_fail;
        fputs(",\"tracks\":[", f);
        for (uint16_t k = 0; k < p->track_count; k++) {
            if (k > 0) fputc(',', f);
            fprintf(f, "%u", (unsigned)p->track_ids[k]);
        }
        fprintf(f, "],\"config\":{\"resume_mode\":%d,\"auto_advance\":%s}}",
                (int)p->config.resume_mode,
                p->config.auto_advance ? "true" : "false");
        STREAM_CHECK(f);
    }
    fputs("]}", f);
    STREAM_CHECK(f);

    return stream_commit(f, tmp_path, PLAYLISTS_PATH);
io_fail:
    ESP_LOGE(TAG, "save_playlists: write failed errno=%d", errno);
    stream_abort(f, tmp_path);
    return (errno == ENOMEM) ? ESP_ERR_NO_MEM : ESP_FAIL;
}

static esp_err_t save_cards_locked(void) {
    char tmp_path[CONTENT_MAX_PATH_LEN + 16];
    FILE *f = NULL;
    esp_err_t err = stream_open(CARDS_PATH, tmp_path, sizeof(tmp_path), &f);
    if (err != ESP_OK) return err;

    fprintf(f, "{\"version\":%d,\"cards\":[", SCHEMA_VERSION);
    char hex[CONTENT_MAX_UID_LEN * 2 + 1];
    for (size_t i = 0; i < s_card_count; i++) {
        card_binding_t *c = &s_cards[i];
        uid_to_hex(c->uid, c->uid_len, hex, sizeof(hex));
        if (i > 0) fputc(',', f);
        fputs("{\"uid\":", f);
        if (fputs_json_escaped(f, hex) < 0) goto io_fail;
        fprintf(f, ",\"playlist_id\":%u}", (unsigned)c->playlist_id);
        STREAM_CHECK(f);
    }
    fputs("]}", f);
    STREAM_CHECK(f);

    return stream_commit(f, tmp_path, CARDS_PATH);
io_fail:
    ESP_LOGE(TAG, "save_cards: write failed errno=%d", errno);
    stream_abort(f, tmp_path);
    return (errno == ENOMEM) ? ESP_ERR_NO_MEM : ESP_FAIL;
}

static esp_err_t save_states_locked(void) {
    char tmp_path[CONTENT_MAX_PATH_LEN + 16];
    FILE *f = NULL;
    esp_err_t err = stream_open(STATE_PATH, tmp_path, sizeof(tmp_path), &f);
    if (err != ESP_OK) return err;

    fprintf(f, "{\"version\":%d,\"states\":[", SCHEMA_VERSION);
    for (size_t i = 0; i < s_state_count; i++) {
        playback_state_t *s = &s_states[i];
        if (i > 0) fputc(',', f);
        fprintf(f,
                "{\"playlist_id\":%u,\"track_index\":%u,"
                "\"position_ms\":%u,\"updated_at\":%u}",
                (unsigned)s->playlist_id,
                (unsigned)s->track_index,
                (unsigned)s->position_ms,
                (unsigned)s->updated_at_unix);
        STREAM_CHECK(f);
    }
    fputs("]}", f);
    STREAM_CHECK(f);

    return stream_commit(f, tmp_path, STATE_PATH);
io_fail:
    ESP_LOGE(TAG, "save_states: write failed errno=%d", errno);
    stream_abort(f, tmp_path);
    return (errno == ENOMEM) ? ESP_ERR_NO_MEM : ESP_FAIL;
}

static esp_err_t save_tracks_locked(void) {
    char tmp_path[CONTENT_MAX_PATH_LEN + 16];
    FILE *f = NULL;
    esp_err_t err = stream_open(TRACKS_PATH, tmp_path, sizeof(tmp_path), &f);
    if (err != ESP_OK) return err;

    fprintf(f, "{\"version\":%d,\"tracks\":[", SCHEMA_VERSION);
    bool first = true;
    for (size_t i = 0; i < s_track_count; i++) {
        track_entry_t *t = &s_tracks[i];
        if (t->pending) continue;   // skip in-flight uploads
        if (!first) fputc(',', f);
        first = false;
        fprintf(f, "{\"id\":%u,\"path\":", (unsigned)t->id);
        if (fputs_json_escaped(f, t->path) < 0) goto io_fail;
        // Metadata: omit unknown fields entirely rather than writing
        // empty strings / zero values. Keeps tracks.json small and
        // round-trips cleanly via json_strdup_if_set on load.
        if (t->title) {
            fputs(",\"title\":", f);
            if (fputs_json_escaped(f, t->title) < 0) goto io_fail;
        }
        if (t->artist) {
            fputs(",\"artist\":", f);
            if (fputs_json_escaped(f, t->artist) < 0) goto io_fail;
        }
        if (t->album) {
            fputs(",\"album\":", f);
            if (fputs_json_escaped(f, t->album) < 0) goto io_fail;
        }
        if (t->track_number) fprintf(f, ",\"track_number\":%u", (unsigned)t->track_number);
        if (t->year)         fprintf(f, ",\"year\":%u",         (unsigned)t->year);
        if (t->duration_ms)  fprintf(f, ",\"duration_ms\":%u",  (unsigned)t->duration_ms);
        if (t->sample_rate)  fprintf(f, ",\"sample_rate\":%u",  (unsigned)t->sample_rate);
        if (t->channels)     fprintf(f, ",\"channels\":%u",     (unsigned)t->channels);
        fputc('}', f);
        STREAM_CHECK(f);
    }
    fputs("]}", f);
    STREAM_CHECK(f);

    return stream_commit(f, tmp_path, TRACKS_PATH);
io_fail:
    ESP_LOGE(TAG, "save_tracks: write failed errno=%d", errno);
    stream_abort(f, tmp_path);
    return (errno == ENOMEM) ? ESP_ERR_NO_MEM : ESP_FAIL;
}

// ---- lifecycle ----

// Forward decl: audit_locked is defined in the consistency-audit
// section further down, but content_init's boot-time sweep needs to
// call it under the mutex right after load_*.
static void audit_locked(void);

esp_err_t content_init(void) {
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;

    // Order matters: tracks first, so the (legacy) path-based
    // playlist loader can resolve path strings to ids by scanning
    // the track index. Post-migration playlists store ids directly
    // and the order no longer matters, but we leave it this way
    // since it's also natural (tracks are the leaves).
    load_tracks();
    load_playlists();
    load_cards();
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

    // Boot-time consistency sweep. Doesn't modify anything — just
    // records what's inconsistent so the SPA can surface it and the
    // user can choose to repair. See content_run_audit / content_-
    // repair_orphans + GET/POST /api/audit.
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    audit_locked();
    xSemaphoreGive(s_mutex);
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

// ---- consistency audit ----

static content_audit_t s_audit;
static bool            s_audit_valid = false;

// Forward decls for helpers defined further down the file (track
// id lookup, mp3-ext check, dir-scan, string-array free).
static int  find_track_by_id_locked(uint16_t track_id);
static int  find_track_locked(const char *path);
static bool has_mp3_extension(const char *name);
static void track_entry_free_strings(track_entry_t *t);
#define MUSIC_SCAN_MAX_DEPTH_AUDIT  3   // matches reindex helper's depth cap
static void scan_orphan_files_locked(const char *dir, int depth);

// Mark an entry as "unknown" if title/artist/album are all empty.
// We can't tell from in-memory state alone whether metadata was
// never set vs. cleared — but the broken-session pattern always
// left ALL three blank simultaneously, so this is a reliable
// signal. Track number / year being zero is normal and isn't
// counted.
static bool track_metadata_missing(const track_entry_t *t) {
    return (!t->title  || !*t->title) &&
           (!t->artist || !*t->artist) &&
           (!t->album  || !*t->album);
}

static void audit_locked(void) {
    memset(&s_audit, 0, sizeof(s_audit));

    // Pass 1: find tracks with no metadata. Cap at AUDIT_MAX_UNKNOWN
    // so we never blow the audit buffer on a totally-blank library —
    // truncated flag tells the SPA there's more.
    for (size_t i = 0; i < s_track_count; i++) {
        track_entry_t *t = &s_tracks[i];
        if (t->pending) continue;
        if (!track_metadata_missing(t)) continue;

        if (s_audit.unknown_count >= CONTENT_AUDIT_MAX_UNKNOWN) {
            s_audit.truncated = true;
            break;
        }
        audit_unknown_track_t *u = &s_audit.unknown[s_audit.unknown_count++];
        u->id = t->id;
        strncpy(u->path, t->path, sizeof(u->path) - 1);
        u->path[sizeof(u->path) - 1] = '\0';
        struct stat st;
        u->file_exists = (stat(t->path, &st) == 0 && S_ISREG(st.st_mode));
    }

    // Pass 2: walk every playlist's track_ids[] and flag any that
    // don't resolve to a live track entry. find_track_by_id_locked
    // already skips pending entries (which is what we want — a
    // pending upload is in flight, not dangling).
    for (size_t i = 0; i < s_playlist_count; i++) {
        playlist_t *p = &s_playlists[i];
        for (uint16_t k = 0; k < p->track_count; k++) {
            uint16_t tid = p->track_ids[k];
            if (find_track_by_id_locked(tid) >= 0) continue;

            if (s_audit.dangling_count >= CONTENT_AUDIT_MAX_DANGLING) {
                s_audit.truncated = true;
                break;
            }
            audit_dangling_ref_t *d = &s_audit.dangling[s_audit.dangling_count++];
            d->playlist_id = p->id;
            d->track_id    = tid;
        }
    }

    // Pass 3: walk /sdcard/music looking for .mp3 files that don't
    // have a corresponding track row. Inverse of the dangling-ref
    // check: file exists, no entry in the index.
    scan_orphan_files_locked(MUSIC_DIR, 0);

    s_audit.run_at_unix = (uint32_t)time(NULL);
    s_audit_valid = true;

    ESP_LOGI(TAG, "audit: unknown=%u dangling=%u orphan_sd=%u%s",
             (unsigned)s_audit.unknown_count,
             (unsigned)s_audit.dangling_count,
             (unsigned)s_audit.orphan_sd_count,
             s_audit.truncated ? " (truncated)" : "");
}

// Walk a directory recursively, recording any .mp3 file whose path
// is NOT present as a track row in s_tracks. Cheap O(files × tracks)
// but library sizes are bounded.
static void scan_orphan_files_locked(const char *dir, int depth) {
    if (depth > MUSIC_SCAN_MAX_DEPTH_AUDIT) return;
    DIR *d = opendir(dir);
    if (!d) return;

    struct dirent *entry;
    char full[CONTENT_MAX_PATH_LEN];
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        int n = snprintf(full, sizeof(full), "%s/%s", dir, entry->d_name);
        if (n < 0 || (size_t)n >= sizeof(full)) continue;

        struct stat st;
        if (stat(full, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            scan_orphan_files_locked(full, depth + 1);
            continue;
        }
        if (!S_ISREG(st.st_mode))     continue;
        if (!has_mp3_extension(full)) continue;
        if (find_track_locked(full) >= 0) continue;   // file IS in index

        if (s_audit.orphan_sd_count >= CONTENT_AUDIT_MAX_ORPHAN_SD) {
            s_audit.truncated = true;
            break;
        }
        char *slot = s_audit.orphan_sd[s_audit.orphan_sd_count++];
        strncpy(slot, full, CONTENT_MAX_PATH_LEN - 1);
        slot[CONTENT_MAX_PATH_LEN - 1] = '\0';
    }
    closedir(d);
}

esp_err_t content_run_audit(void) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    audit_locked();
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

void content_get_audit_summary(content_audit_summary_t *out) {
    if (!out) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    out->valid           = s_audit_valid;
    out->unknown_count   = s_audit.unknown_count;
    out->dangling_count  = s_audit.dangling_count;
    out->orphan_sd_count = s_audit.orphan_sd_count;
    out->truncated       = s_audit.truncated;
    out->run_at_unix     = s_audit.run_at_unix;
    xSemaphoreGive(s_mutex);
}

esp_err_t content_get_audit_unknown_at(uint16_t i, audit_unknown_track_t *out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_audit_valid || i >= s_audit.unknown_count) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_audit.unknown[i];
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t content_get_audit_dangling_at(uint16_t i, audit_dangling_ref_t *out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_audit_valid || i >= s_audit.dangling_count) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_audit.dangling[i];
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t content_get_audit_orphan_at(uint16_t i, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_audit_valid || i >= s_audit.orphan_sd_count) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    strncpy(out, s_audit.orphan_sd[i], out_sz - 1);
    out[out_sz - 1] = '\0';
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

// Strip dangling track_ids from each playlist. In-place compaction:
// shifts down the rest of track_ids[] when we drop one. Returns the
// number of entries removed across all playlists.
static uint16_t prune_dangling_refs_locked(void) {
    uint16_t removed = 0;
    for (size_t i = 0; i < s_playlist_count; i++) {
        playlist_t *p = &s_playlists[i];
        uint16_t w = 0;
        for (uint16_t r = 0; r < p->track_count; r++) {
            uint16_t tid = p->track_ids[r];
            if (find_track_by_id_locked(tid) < 0) {
                removed++;
                continue;   // drop
            }
            if (w != r) p->track_ids[w] = p->track_ids[r];
            w++;
        }
        p->track_count = w;
    }
    return removed;
}

// Drop "unknown" track rows whose path doesn't resolve on SD. The
// row is purely orphaned at that point — file gone, metadata gone,
// nothing to recover. Tracks with a file still present are left
// alone (user can choose to delete or re-tag via the normal flow).
static uint16_t drop_ghost_tracks_locked(void) {
    uint16_t dropped = 0;
    size_t w = 0;
    for (size_t r = 0; r < s_track_count; r++) {
        track_entry_t *t = &s_tracks[r];
        bool is_ghost = !t->pending
                        && track_metadata_missing(t)
                        && access(t->path, F_OK) != 0;
        if (is_ghost) {
            track_entry_free_strings(t);
            dropped++;
            continue;
        }
        if (w != r) s_tracks[w] = s_tracks[r];
        w++;
    }
    s_track_count = w;
    return dropped;
}

esp_err_t content_repair_orphans(uint16_t *out_pruned_refs,
                                 uint16_t *out_dropped_tracks) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint16_t pruned = prune_dangling_refs_locked();
    uint16_t dropped = drop_ghost_tracks_locked();
    // Run a second prune pass: dropping ghost tracks may have created
    // new dangling refs in playlists that pointed at them.
    if (dropped > 0) {
        pruned += prune_dangling_refs_locked();
    }
    xSemaphoreGive(s_mutex);

    if (out_pruned_refs)    *out_pruned_refs    = pruned;
    if (out_dropped_tracks) *out_dropped_tracks = dropped;

    if (pruned == 0 && dropped == 0) {
        ESP_LOGI(TAG, "audit repair: nothing to do");
    } else {
        ESP_LOGI(TAG, "audit repair: pruned %u playlist refs, dropped %u ghost tracks",
                 (unsigned)pruned, (unsigned)dropped);
    }

    // Persist whichever collections actually changed.
    esp_err_t err = ESP_OK;
    if (pruned > 0)  err = content_save_collection(CONTENT_COLL_PLAYLISTS);
    if (err == ESP_OK && dropped > 0) {
        err = content_save_collection(CONTENT_COLL_TRACKS);
    }
    // Re-audit so callers see fresh counts. Even on save failure —
    // the in-memory state has already changed.
    content_run_audit();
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

esp_err_t content_get_playlist_track_id(uint16_t id, uint16_t index,
                                        uint16_t *track_id_out) {
    if (!track_id_out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    esp_err_t err = ESP_OK;
    if (!p || index >= p->track_count) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        *track_id_out = p->track_ids[index];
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

// Fill a public-facing snapshot from an internal entry. Caller holds
// the mutex. Shared between content_get_track_at and
// content_get_track_by_id.
static void track_entry_to_info_locked(const track_entry_t *t, track_info_t *out) {
    memset(out, 0, sizeof(*out));
    out->id           = t->id;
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

esp_err_t content_get_track_at(uint16_t index, track_info_t *out) {
    if (!out) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    // Skip pending (in-flight upload) entries so listings don't show
    // files that don't exist on disk yet. Counts that include them
    // (for diagnostics) go through content_get_counts.
    size_t visible = 0;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (size_t i = 0; i < s_track_count; i++) {
        if (s_tracks[i].pending) continue;
        if (visible == index) {
            track_entry_to_info_locked(&s_tracks[i], out);
            err = ESP_OK;
            break;
        }
        visible++;
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t content_get_track_by_id(uint16_t track_id, track_info_t *out) {
    if (!out || track_id == 0) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    for (size_t i = 0; i < s_track_count; i++) {
        if (s_tracks[i].pending)        continue;
        if (s_tracks[i].id != track_id) continue;
        track_entry_to_info_locked(&s_tracks[i], out);
        err = ESP_OK;
        break;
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
    return save_now(CONTENT_COLL_PLAYLISTS);
}

esp_err_t content_add_track_to_playlist(uint16_t id, uint16_t track_id) {
    if (track_id == 0) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    if (!p) { xSemaphoreGive(s_mutex); return ESP_ERR_NOT_FOUND; }
    // Skip if already in the playlist — one-track-one-playlist-slot
    // invariant. Mirrors the dedup in content_replace_playlist_tracks.
    for (uint16_t i = 0; i < p->track_count; i++) {
        if (p->track_ids[i] == track_id) {
            xSemaphoreGive(s_mutex);
            return ESP_OK;
        }
    }
    // See load_playlists() — uint16_t capacity can't be the target of a
    // size_t write. Bridge through a local.
    size_t cap = p->track_capacity;
    uint16_t *new_ids = grow(p->track_ids, sizeof(uint16_t), p->track_count, &cap);
    if (!new_ids) { xSemaphoreGive(s_mutex); return ESP_ERR_NO_MEM; }
    p->track_ids      = new_ids;
    p->track_capacity = (uint16_t)cap;
    p->track_ids[p->track_count++] = track_id;
    xSemaphoreGive(s_mutex);

    return save_now(CONTENT_COLL_PLAYLISTS);
}

esp_err_t content_set_playlist_config(uint16_t id, playlist_config_t cfg) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    esp_err_t err = p ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (p) p->config = cfg;
    xSemaphoreGive(s_mutex);
    if (err != ESP_OK) return err;
    return save_now(CONTENT_COLL_PLAYLISTS);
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

    return save_now(CONTENT_COLL_CARDS);
}

esp_err_t content_unbind_card(const uint8_t *uid, uint8_t uid_len) {
    if (!uid || uid_len == 0 || uid_len > CONTENT_MAX_UID_LEN) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t removed = remove_card_entries_locked(uid, uid_len);
    xSemaphoreGive(s_mutex);
    if (removed == 0) return ESP_OK;   // idempotent: missing UID is not an error
    return save_now(CONTENT_COLL_CARDS);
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
    if (err != ESP_OK) return err;
    return save_now(CONTENT_COLL_PLAYLISTS);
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

    // Free the track-id array (ids themselves are just integers, no
    // per-element heap to chase).
    playlist_t *p = &s_playlists[idx];
    free(p->track_ids);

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

    // Save every affected collection synchronously. Best-effort: we
    // run all three saves even if an earlier one fails, so the on-disk
    // state stays as consistent as possible — but return the first
    // error to the caller so the API can surface it. Re-issuing the
    // DELETE is safe (in-memory playlist is already gone → ESP_ERR_NOT_FOUND)
    // but the cascaded cards/state writes can still be retried by
    // editing/replaying those endpoints if needed.
    esp_err_t err = save_now(CONTENT_COLL_PLAYLISTS);
    if (cards_changed) {
        esp_err_t e2 = save_now(CONTENT_COLL_CARDS);
        if (err == ESP_OK) err = e2;
    }
    if (state_changed) {
        esp_err_t e3 = save_now(CONTENT_COLL_STATE);
        if (err == ESP_OK) err = e3;
    }
    return err;
}

// (forward decls for find_track_locked / track_entry_free_strings
// moved up next to the audit forwards near content_save_collection
// so the audit machinery defined above can resolve them).

static int find_track_by_id_locked(uint16_t track_id) {
    if (track_id == 0) return -1;
    for (size_t i = 0; i < s_track_count; i++) {
        if (s_tracks[i].id == track_id) return (int)i;
    }
    return -1;
}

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

esp_err_t content_set_track_metadata(uint16_t track_id,
                                     const char *title,
                                     const char *artist,
                                     const char *album,
                                     uint16_t track_number, bool keep_track_number,
                                     uint16_t year,         bool keep_year) {
    if (track_id == 0) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_track_by_id_locked(track_id);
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
    if (err != ESP_OK) return err;
    return save_now(CONTENT_COLL_TRACKS);
}

// --- new-track reservation (upload flow) ------------------------------

// Sanitize a user-supplied filename for use on FatFs:
//  - strip any directory components (no "/", no "..")
//  - allow letters, digits, hyphen, underscore, dot, space
//  - replace anything else with underscore
//  - enforce .mp3 extension (case-insensitive match; output always ".mp3")
//  - truncate base at SANITIZED_BASE_MAX so we have room for "-N" suffix
//    + ".mp3" + the parent dir path + NUL terminator.
static void sanitize_filename(const char *in, char *out, size_t out_sz) {
    // Find the last '/' if any — strip directory components.
    const char *base = strrchr(in, '/');
    base = base ? base + 1 : in;

    // Copy up to (outsz - 5) bytes of the "<stem>" part; we'll append
    // ".mp3" afterward. Also leave 4 bytes for an optional "-NN" suffix
    // inserted at upload time in find_unique_filename.
    size_t stem_max = (out_sz > 10) ? out_sz - 9 : 1;
    size_t w = 0;

    // Detect and strip a trailing .mp3/.MP3 etc. so we control the extension.
    size_t in_len = strlen(base);
    size_t stem_len = in_len;
    if (in_len >= 4) {
        const char *tail = base + in_len - 4;
        if (strcasecmp(tail, ".mp3") == 0) stem_len = in_len - 4;
    }

    for (size_t i = 0; i < stem_len && w < stem_max; i++) {
        unsigned char c = (unsigned char)base[i];
        bool ok = isalnum(c) || c == '-' || c == '_' || c == '.' || c == ' ';
        out[w++] = ok ? (char)c : '_';
    }
    if (w == 0) {
        // fully-empty or fully-bad input → sensible fallback
        strncpy(out, "upload", out_sz - 5);
        w = strlen(out);
    }
    // Append the extension.
    snprintf(out + w, out_sz - w, ".mp3");
}

// Given a desired filename (e.g. "song.mp3"), return the first
// available variant under /sdcard/music/: "song.mp3", else
// "song-1.mp3", "song-2.mp3", ... up to 999. Writes the chosen
// *full* path into full_path_out. Returns false if no slot is
// available in that range.
#define MUSIC_FULL_DIR  "/sdcard/music"

static bool find_unique_filename(const char *desired, char *full_path_out, size_t out_sz) {
    // Try the desired name first.
    int n = snprintf(full_path_out, out_sz, "%s/%s", MUSIC_FULL_DIR, desired);
    if (n <= 0 || (size_t)n >= out_sz) return false;
    struct stat st;
    if (stat(full_path_out, &st) != 0 && errno == ENOENT) return true;

    // Collision — strip ".mp3", try "<stem>-N.mp3" for N = 1..999.
    size_t dlen = strlen(desired);
    if (dlen < 4) return false;
    size_t stem_len = dlen - 4;   // assume ".mp3" suffix (sanitize_filename guarantees it)
    char stem[CONTENT_MAX_PATH_LEN];
    if (stem_len >= sizeof(stem)) return false;
    memcpy(stem, desired, stem_len);
    stem[stem_len] = '\0';

    for (int i = 1; i < 1000; i++) {
        n = snprintf(full_path_out, out_sz, "%s/%s-%d.mp3", MUSIC_FULL_DIR, stem, i);
        if (n <= 0 || (size_t)n >= out_sz) continue;
        if (stat(full_path_out, &st) != 0 && errno == ENOENT) return true;
    }
    return false;
}

esp_err_t content_begin_new_track(const char *original_name,
                                  char *full_path_out, size_t full_path_sz,
                                  uint16_t *id_out) {
    if (!original_name || !full_path_out || !id_out) return ESP_ERR_INVALID_ARG;

    // Sanitize + resolve outside the mutex — stat() is IO, we don't
    // want readers blocked on it.
    char sanitized[CONTENT_MAX_NAME_LEN];
    sanitize_filename(original_name, sanitized, sizeof(sanitized));

    if (!find_unique_filename(sanitized, full_path_out, full_path_sz)) {
        ESP_LOGE(TAG, "no free filename slot for '%s'", original_name);
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_tracks = grow(s_tracks, sizeof(track_entry_t),
                    s_track_count, &s_track_capacity);
    if (!s_tracks) { xSemaphoreGive(s_mutex); return ESP_ERR_NO_MEM; }
    track_entry_t *t = &s_tracks[s_track_count++];
    memset(t, 0, sizeof(*t));
    t->id = s_next_track_id++;
    t->pending = true;
    strncpy(t->path, full_path_out, sizeof(t->path) - 1);
    *id_out = t->id;
    xSemaphoreGive(s_mutex);
    // NOT saved to tracks.json yet — only committed after the file is
    // actually on disk.
    return ESP_OK;
}

esp_err_t content_commit_new_track(uint16_t track_id) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_track_by_id_locked(track_id);
    esp_err_t err = (idx >= 0) ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (err == ESP_OK) s_tracks[idx].pending = false;
    xSemaphoreGive(s_mutex);
    if (err != ESP_OK) return err;
    return save_now(CONTENT_COLL_TRACKS);
}

esp_err_t content_abort_new_track(uint16_t track_id) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_track_by_id_locked(track_id);
    if (idx < 0) { xSemaphoreGive(s_mutex); return ESP_ERR_NOT_FOUND; }
    // Pending entries have no metadata strings allocated but call the
    // free helper anyway in case commit-then-abort was misused.
    track_entry_free_strings(&s_tracks[idx]);
    memmove(&s_tracks[idx], &s_tracks[idx + 1],
            (s_track_count - idx - 1) * sizeof(track_entry_t));
    s_track_count--;
    xSemaphoreGive(s_mutex);
    // No request_save — pending entries aren't in tracks.json.
    return ESP_OK;
}

esp_err_t content_delete_track(uint16_t track_id) {
    if (track_id == 0) return ESP_ERR_INVALID_ARG;
    char path_copy[CONTENT_MAX_PATH_LEN];
    path_copy[0] = '\0';

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_track_by_id_locked(track_id);
    if (idx < 0) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    // Grab the path for unlink after we release the mutex.
    strncpy(path_copy, s_tracks[idx].path, sizeof(path_copy) - 1);
    // Free heap metadata, shift tail down.
    track_entry_free_strings(&s_tracks[idx]);
    memmove(&s_tracks[idx], &s_tracks[idx + 1],
            (s_track_count - idx - 1) * sizeof(track_entry_t));
    s_track_count--;
    xSemaphoreGive(s_mutex);

    // unlink outside the mutex — FatFs may block on flash I/O.
    // Missing file is not an error: the index entry is gone either way.
    if (*path_copy && unlink(path_copy) != 0 && errno != ENOENT) {
        ESP_LOGW(TAG, "unlink(%s) errno=%d", path_copy, errno);
    }

    return save_now(CONTENT_COLL_TRACKS);
}

esp_err_t content_replace_playlist_tracks(uint16_t id,
                                          const uint16_t *track_ids,
                                          size_t count) {
    if (count > 0 && !track_ids) return ESP_ERR_INVALID_ARG;

    // Allocate + copy OUTSIDE the mutex so readers aren't blocked.
    // Also dedup while copying: a playlist should never have the
    // same track listed twice. If it did in a legacy playlists.json
    // (e.g. from a dev seed that re-appended an existing path), we
    // collapse the duplicates on the next write. O(n²) but n is tiny.
    uint16_t *new_ids = NULL;
    size_t actual = 0;
    if (count > 0) {
        new_ids = malloc(count * sizeof(uint16_t));
        if (!new_ids) return ESP_ERR_NO_MEM;
        for (size_t i = 0; i < count; i++) {
            uint16_t v = track_ids[i];
            if (v == 0) continue;
            bool dup = false;
            for (size_t k = 0; k < actual; k++) if (new_ids[k] == v) { dup = true; break; }
            if (!dup) new_ids[actual++] = v;
        }
    }

    // Swap under the mutex.
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    playlist_t *p = find_playlist_locked(id);
    if (!p) {
        xSemaphoreGive(s_mutex);
        free(new_ids);
        return ESP_ERR_NOT_FOUND;
    }
    uint16_t *old_ids  = p->track_ids;
    p->track_ids      = new_ids;
    p->track_count    = (uint16_t)actual;
    p->track_capacity = (uint16_t)actual;  // shrink the arena; next add grows again
    xSemaphoreGive(s_mutex);

    free(old_ids);

    return save_now(CONTENT_COLL_PLAYLISTS);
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

    // Async: this is called from the playback task on track advance —
    // blocking on FatFs would risk audio glitches. Persistence is
    // best-effort here (worst case: next boot resumes from start of
    // the playlist instead of last position).
    request_save_async(CONTENT_COLL_STATE);
    return ESP_OK;
}
