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
