// playback.h — public API for the playback actor.
//
// The playback actor is the orchestration layer between inputs and the
// audio pipeline. It owns the current session state (playlist, track
// index, position), consumes RFID + button + encoder + audio-feedback
// events, and drives the audio actor through MSG_AUDIO_* messages.
//
// It also owns the current volume (persisted to NVS on a debounce) and
// is responsible for publishing state-save requests on all the trigger
// events listed in AGENTS.md (play, pause, track change, card removal).
#pragma once

#include "esp_err.h"

// Start the playback actor. Call after storage, audio, rfid, and
// controls are up — playback subscribes to messages produced by all of
// those. NVS must be initialized before this (done in main.c).
esp_err_t playback_start(void);

// Current max-volume cap (percent, 0..100). Set via
// MSG_PLAYBACK_SET_MAX_VOLUME and persisted in NVS. The encoder
// can't raise `current volume` above this value. Default is 100
// (no effective cap).
uint8_t playback_get_max_volume_percent(void);

// Read the persisted volume from NVS and return it as a 0..100 percent
// of the per-device max-volume cap (same scale as MSG_LED_VOLUME_SHOW /
// MSG_LED_BOOT_PREVIEW payloads). Safe to call before playback_start —
// it opens NVS read-only and does not touch any actor state. Returns
// the default (50 %) if NVS isn't open, the key is missing, or any
// other error — never panics. Intended for early-boot UI feedback (the
// ring's boot preview) before the playback actor is up.
uint8_t playback_peek_persisted_volume_pct(void);

// Copy the UID of the currently-inserted RFID card into `uid_out`.
// Writes the UID length to `*len_out`. Returns ESP_OK if a card is
// present, ESP_ERR_NOT_FOUND if no card. `uid_out` must have room for
// at least CONTENT_MAX_UID_LEN bytes. Safe to call from any task —
// the read is guarded by a lightweight copy of the cached state.
esp_err_t playback_get_current_card_uid(uint8_t *uid_out, uint8_t *len_out);
