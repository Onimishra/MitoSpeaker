// audio.h — public API for the audio actor.
//
// Owns the I2S peripheral and the MP3 decoder. Other modules drive it by
// publishing MSG_AUDIO_PLAY / PAUSE / RESUME / STOP / SET_VOLUME on the bus.
// The actor publishes MSG_AUDIO_TRACK_ENDED on natural end-of-file and
// MSG_AUDIO_POSITION_TICK periodically for state persistence.
//
// Phase 3 temporary: also subscribes to MSG_ENC_SHORT_PRESS and
// MSG_ENC_ROTATED so we have a local test loop before the playback actor
// exists in Phase 4. Those subscriptions are clearly marked and will be
// removed when playback/ takes over.
#pragma once

#include "esp_err.h"

// Initialize decoder, I2S, subscribe to bus messages, and start the actor
// task. Call once at boot, after storage has mounted the SD (audio reads
// files through FatFs via fopen).
esp_err_t audio_start(void);
