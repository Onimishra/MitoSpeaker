// content.h — in-RAM content model + accessors/mutators.
//
// The storage actor owns this state. Other modules read it through the
// accessors below (which take a mutex internally and copy values out) and
// ask for mutations through the mutator API (which updates in-RAM state
// and then persists to JSON).
//
// Persistence is SYNCHRONOUS for user-facing mutations (everything called
// from /api handlers): the mutator returns the JSON-write error so the
// HTTP layer can surface a real status code. The mutator's contract is
// "if I return ESP_OK, both RAM and disk are updated". Playback state
// (content_set_playback_state) is the lone exception — it's called from
// the audio task and posts MSG_STATE_SAVE_REQUEST to the storage actor
// asynchronously to avoid blocking on FatFs during audio playback.
//
// Never hand out bare pointers from this module — lifetimes aren't safe
// against concurrent mutation. Accessors take out-parameters.
//
// File layout on SD (all under /sdcard/mito/, format in AGENTS.md):
//   playlists.json   cards.json   tracks.json   state.json
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

// --- sizing ---
#define CONTENT_MAX_PATH_LEN        128
#define CONTENT_MAX_NAME_LEN         64
#define CONTENT_MAX_UID_LEN          10
#define CONTENT_INVALID_ID            0   // 0 reserved as "none"

// Track metadata field size caps. Cover ~all real-world ID3 tags;
// longer values truncate on the way out. Internal storage is
// heap-allocated (so untagged tracks cost zero bytes of metadata) —
// these caps only apply to the fixed-size public snapshot struct.
#define CONTENT_MAX_TITLE_LEN        96
#define CONTENT_MAX_ARTIST_LEN       64
#define CONTENT_MAX_ALBUM_LEN        64

// --- value types ---

// How the device picks a starting point when a card is inserted that has
// existing saved state. Encoded as int in JSON for forward compatibility
// (legacy boolean values still parse: false → PLAYLIST_START, true →
// POSITION, preserving the "most aggressive resume" semantics true had
// before the tri-state was introduced).
typedef enum {
    RESUME_MODE_PLAYLIST_START = 0,  // track 0, position 0 every time
    RESUME_MODE_TRACK_START    = 1,  // saved track, always from its start
    RESUME_MODE_POSITION       = 2,  // saved track + saved position (full resume)
} resume_mode_t;

typedef struct {
    resume_mode_t resume_mode;   // see enum
    bool          auto_advance;  // false = pause between tracks (bedtime mode), true = continuous
} playlist_config_t;

typedef struct {
    uint16_t          playlist_id;
    uint16_t          track_index;
    uint32_t          position_ms;
    uint32_t          updated_at_unix;  // epoch seconds (best-effort)
} playback_state_t;

// Cached metadata for one audio file on the SD. A server-assigned
// `id` is the canonical identifier outside storage — the API, the
// web UI, and playlists all reference tracks by id. `path` is an
// implementation detail used by playback (fopen) and the indexer;
// it's included in this snapshot for callers like playback that need
// the filesystem location, but the web UI never sees it.
//
// This struct is a *snapshot* the accessors fill into caller-owned
// memory — internal storage uses heap pointers for variable-length
// metadata strings so untagged tracks cost zero bytes, but the API
// boundary copies into fixed buffers so callers don't have to manage
// lifetimes or take the content mutex while reading.
//
// Fields that may be unknown:
//   - title/artist/album: empty string ("") means unknown (e.g., the
//     indexer saw the file but no PATCH /api/tracks has set metadata yet)
//   - track_number / year: 0 means unknown
//   - duration_ms / sample_rate / channels: 0 until a consumer (playback,
//     decoder probe) populates them
typedef struct {
    uint16_t id;                               // server-assigned, stable
    char     path  [CONTENT_MAX_PATH_LEN];     // filesystem (internal use)
    char     title [CONTENT_MAX_TITLE_LEN];
    char     artist[CONTENT_MAX_ARTIST_LEN];
    char     album [CONTENT_MAX_ALBUM_LEN];
    uint16_t track_number;
    uint16_t year;
    uint32_t duration_ms;
    uint32_t sample_rate;
    uint8_t  channels;
} track_info_t;

// --- consistency audit ---
//
// The persistence model has weak referential integrity by design:
// playlists hold track_ids by value and the server only logs +
// skips dangling refs at playback time. Pre-fix, when uploads hit
// heap-frag and save_now() returned NO_MEM after retries, we'd
// leave tracks.json half-updated:
//   - some uploads committed file-to-SD but failed to persist their
//     index entry → file orphans on SD with no track row
//   - some entries persisted as `id+path` but lost their pending
//     metadata save → "unknown" rows the SPA renders as orphaned
//   - playlist track_ids ended up referencing track ids that either
//     never persisted or persisted without metadata
// The streaming save in content.c eliminates the NO_MEM failure
// mode going forward, but a card written to during the broken
// sessions can still boot into the inconsistent state.
//
// content_run_audit() walks the loaded model and records what
// it finds. The API exposes the result via GET /api/audit, and
// content_repair_orphans() applies the safe subset (strip
// dangling playlist refs + drop "unknown" track rows whose path
// no longer exists on SD) and re-runs the audit.

#define CONTENT_AUDIT_MAX_UNKNOWN    32   // unknown-metadata track rows
#define CONTENT_AUDIT_MAX_DANGLING   64   // playlist refs to nonexistent ids
#define CONTENT_AUDIT_MAX_ORPHAN_SD  16   // SD files with no track row

typedef struct {
    uint16_t id;
    char     path[CONTENT_MAX_PATH_LEN];
    bool     file_exists;     // path resolves on SD?
} audit_unknown_track_t;

typedef struct {
    uint16_t playlist_id;
    uint16_t track_id;
} audit_dangling_ref_t;

typedef struct {
    audit_unknown_track_t unknown   [CONTENT_AUDIT_MAX_UNKNOWN];
    audit_dangling_ref_t  dangling  [CONTENT_AUDIT_MAX_DANGLING];
    char                  orphan_sd [CONTENT_AUDIT_MAX_ORPHAN_SD][CONTENT_MAX_PATH_LEN];
    uint16_t              unknown_count;
    uint16_t              dangling_count;
    uint16_t              orphan_sd_count;
    bool                  truncated;   // any *_count hit its cap?
    uint32_t              run_at_unix; // last scan time (0 if never)
} content_audit_t;

// Scan + fill the in-memory audit record. Safe to call at any time;
// pulls a fresh snapshot of state under the mutex.
esp_err_t content_run_audit(void);

// Summary numbers + validity flag. Cheap, doesn't copy the entry
// arrays — the API handler streams entries via the indexed
// accessors below so the full content_audit_t never sits on a
// caller's stack (its ~6.5 KB size would blow esp_http_server's
// 8 KB task stack on the first request).
typedef struct {
    uint16_t unknown_count;
    uint16_t dangling_count;
    uint16_t orphan_sd_count;
    bool     truncated;
    uint32_t run_at_unix;
    bool     valid;          // false if audit has not been run yet
} content_audit_summary_t;

void      content_get_audit_summary(content_audit_summary_t *out);
esp_err_t content_get_audit_unknown_at  (uint16_t i, audit_unknown_track_t *out);
esp_err_t content_get_audit_dangling_at (uint16_t i, audit_dangling_ref_t  *out);
esp_err_t content_get_audit_orphan_at   (uint16_t i, char *out, size_t out_sz);

// Apply the safe repairs surfaced by the latest audit: prune
// dangling playlist refs, drop unknown-metadata tracks whose path
// no longer exists on SD. Re-runs audit afterward so the caller
// can fetch updated counts. Does NOT delete files from SD nor
// drop unknown tracks whose file still exists — those need user
// confirmation via the regular delete flow.
esp_err_t content_repair_orphans(uint16_t *out_pruned_refs,
                                 uint16_t *out_dropped_tracks);

// --- collection identifiers (for MSG_STATE_SAVE_REQUEST dispatch) ---

typedef enum {
    CONTENT_COLL_NONE      = 0,
    CONTENT_COLL_PLAYLISTS = 1,
    CONTENT_COLL_CARDS     = 2,
    CONTENT_COLL_TRACKS    = 3,
    CONTENT_COLL_STATE     = 4,
} content_collection_t;

// --- lifecycle (called by the storage actor) ---

// Initialize in-RAM state, create the mutex, load each JSON file from
// /sdcard/mito/ (creating empty defaults if missing). Must be called
// exactly once, after storage_start() has mounted the SD.
esp_err_t content_init(void);

// Serialize `collection` back to its JSON file on SD via
// storage_write_atomic(). Called by the storage task in response to
// MSG_STATE_SAVE_REQUEST.
esp_err_t content_save_collection(content_collection_t collection);

// --- read accessors (safe from any task) ---

// Look up which playlist (if any) is bound to this card UID.
// Returns CONTENT_INVALID_ID when no binding exists.
uint16_t content_playlist_for_card(const uint8_t *uid, uint8_t uid_len);

// Fill summary info about a playlist. Any out-param may be NULL if not needed.
// Returns ESP_ERR_NOT_FOUND if the id is unknown.
esp_err_t content_get_playlist_info(uint16_t playlist_id,
                                    char *name_out, size_t name_sz,
                                    uint16_t *track_count_out,
                                    playlist_config_t *config_out);

// Get the track id at a specific position in a playlist. Playlists
// store track references as ids (not paths) so metadata / filename
// changes don't break the reference.
esp_err_t content_get_playlist_track_id(uint16_t playlist_id, uint16_t track_index,
                                        uint16_t *track_id_out);

// Get last-known playback state for a playlist; returns ESP_ERR_NOT_FOUND if none.
esp_err_t content_get_playback_state(uint16_t playlist_id, playback_state_t *out);

// Stats for diagnostic logging / self-tests.
void content_get_counts(uint16_t *playlists, uint16_t *cards,
                        uint16_t *tracks,    uint16_t *states);

// Iterate the track index by position. Returns ESP_ERR_NOT_FOUND
// when `index` is past the end. Intended for the web UI track
// listing.
esp_err_t content_get_track_at(uint16_t index, track_info_t *out);

// Look up a track by id. Returns ESP_ERR_NOT_FOUND if the id doesn't
// correspond to any known track (e.g., file was deleted). Used by
// playback to resolve playlist entries → filesystem path, and by the
// web UI to fetch a specific track's metadata.
esp_err_t content_get_track_by_id(uint16_t track_id, track_info_t *out);

// Iterate playlist IDs by position. Returns ESP_ERR_NOT_FOUND when past
// the end. Used by the web UI to build a list of all playlists — caller
// then calls content_get_playlist_info / ..._track for each ID.
esp_err_t content_get_playlist_id_at(uint16_t index, uint16_t *id_out);

// Iterate card bindings by position. Returns ESP_ERR_NOT_FOUND when past
// the end. Fills the UID bytes + length + which playlist the card is
// bound to. Used by the web UI to render "cards for playlist X" views
// (caller filters by playlist_id_out).
esp_err_t content_get_card_at(uint16_t index,
                              uint8_t *uid_out, uint8_t *uid_len_out,
                              uint16_t *playlist_id_out);

// Scan the SD music directory for .mp3 files and reconcile tracks.json:
// add new paths that weren't there before, remove entries whose files no
// longer exist. Writes tracks.json atomically if anything changed and
// returns the number of added+removed entries via *out_changed.
//
// Called at boot from the storage actor; also called later from the web
// UI (Phase 7) and USB-MSC (Phase 8) when the SD contents may have changed
// under us.
esp_err_t content_reindex_tracks(int *out_added, int *out_removed);

// --- mutators ---
//
// Each updates in-RAM state under the mutex, then publishes
// MSG_STATE_SAVE_REQUEST on the bus with the affected collection so the
// storage task persists the change.

esp_err_t content_create_playlist(const char *name, uint16_t *id_out);
esp_err_t content_add_track_to_playlist(uint16_t playlist_id, uint16_t track_id);
esp_err_t content_set_playlist_config(uint16_t playlist_id, playlist_config_t cfg);

// Add a freshly-uploaded file to the track index. The server picks
// a unique filename under /sdcard/music/ based on `original_name`
// (sanitized; collisions resolved by auto-suffix "-1", "-2", ...).
// On success writes the chosen full path into `full_path_out` (for
// the caller to fopen + stream bytes into) and the assigned id into
// `id_out`. The caller MUST call content_commit_new_track(id) after
// successfully writing the file, OR content_abort_new_track(id) if
// the write failed — the track entry is "pending" until committed.
// Two-phase so a failed upload doesn't leave a dangling entry.
esp_err_t content_begin_new_track(const char *original_name,
                                  char *full_path_out, size_t full_path_sz,
                                  uint16_t *id_out);
esp_err_t content_commit_new_track(uint16_t track_id);   // file written OK
esp_err_t content_abort_new_track(uint16_t track_id);    // write failed

// Update metadata for the track identified by `track_id`. Any string
// argument may be NULL to leave that field unchanged; pass an empty
// string "" to clear a field. `track_number`/`year` follow the same
// unchanged-vs-clear rule via the keep_* flags (true = ignore the
// value, false = overwrite, including to 0 = unknown).
// Returns ESP_ERR_NOT_FOUND if the id isn't in the track index.
esp_err_t content_set_track_metadata(uint16_t track_id,
                                     const char *title,
                                     const char *artist,
                                     const char *album,
                                     uint16_t track_number, bool keep_track_number,
                                     uint16_t year,         bool keep_year);

// Delete a track by id: unlinks the file from SD and removes the
// entry from the index. Playlists that reference this id are left
// alone — playback skips dangling ids the way it already does for
// missing files; the web UI cross-references /api/tracks to flag
// orphaned playlist rows. Returns ESP_ERR_NOT_FOUND if the id is
// unknown.
esp_err_t content_delete_track(uint16_t track_id);

// Rename in place. Returns ESP_ERR_NOT_FOUND if the id is unknown.
esp_err_t content_rename_playlist(uint16_t playlist_id, const char *new_name);

// Delete the playlist. Also removes every card binding that pointed
// to it (so cards.json never has dangling references). The deleted
// playlist's id is not reused (s_next_playlist_id only grows).
// Returns ESP_ERR_NOT_FOUND if the id is unknown.
esp_err_t content_delete_playlist(uint16_t playlist_id);

// Replace the playlist's track list with the given array of track
// ids. Atomic: on failure the old list is retained intact. Zero-
// length array is allowed (results in an empty playlist). Unknown
// ids are stored verbatim (dangling ids are treated as missing
// tracks at playback time — same as a track whose file was deleted).
// Returns ESP_ERR_NOT_FOUND if the playlist id is unknown,
// ESP_ERR_NO_MEM if the new list couldn't be allocated.
esp_err_t content_replace_playlist_tracks(uint16_t playlist_id,
                                          const uint16_t *track_ids,
                                          size_t count);

esp_err_t content_bind_card(const uint8_t *uid, uint8_t uid_len, uint16_t playlist_id);

// Remove a card binding. No-op (returns ESP_OK) if the UID isn't
// currently bound — the POST-with-no-body idempotent-DELETE semantic.
esp_err_t content_unbind_card(const uint8_t *uid, uint8_t uid_len);

esp_err_t content_set_playback_state(uint16_t playlist_id,
                                     uint16_t track_index,
                                     uint32_t position_ms);
