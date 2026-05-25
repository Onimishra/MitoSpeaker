// messages.h — central message-kind enum and payload struct for the bus.
//
// Every inter-module communication in the firmware passes through a `msg_t`
// value published to the bus. Keep payloads value-typed (no heap pointers that
// outlive the send call) so queues can copy safely.
//
// Adding a new message:
//   1. Add a new `MSG_*` entry to `msg_kind_t` (do NOT move existing entries —
//      subscribers store kinds by ordinal and ordering matters).
//   2. If it carries data, add a named struct inside the payload union.
//   3. Subscribe from the consuming actor's `*_start()`.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    // ---- diagnostic / test ----
    MSG_TEST_BLINK = 0,

    // ---- leds (consumes) ----
    MSG_LED_VOLUME_SHOW,
    MSG_LED_TRACK_SHOW,
    MSG_LED_WEB_MODE_PULSE,
    MSG_LED_CLEAR,
    MSG_LED_BOOT_PREVIEW,          // volume display with fade-in; sent once at startup
    MSG_LED_ERROR,                 // red pattern; latches until power-cycle
    MSG_LED_SET_MAX_BRIGHTNESS,    // 0..100 cap applied to all user-facing animations; NVS-persisted

    // ---- controls (produces) ----
    MSG_BTN_NEXT_PRESSED,
    MSG_BTN_PREV_PRESSED,
    MSG_ENC_ROTATED,
    MSG_ENC_SHORT_PRESS,
    MSG_SHUTDOWN_PRIMING,           // "a shutdown is about to happen" — leds fill the ring as a warning
    MSG_SHUTDOWN_PRIMING_CANCELLED, // priming aborted (e.g. encoder released before the 5 s commit)
    MSG_ENC_HELD_5S,                // encoder held past 5 s — graceful shutdown trigger
    MSG_ENC_HELD_10S,               // encoder held past 10 s — panic reset (power/ calls esp_restart)
    MSG_CHORD_HELD_5S,

    // ---- rfid (produces) ----
    MSG_RFID_CARD_INSERTED,
    MSG_RFID_CARD_REMOVED,

    // ---- audio (consumes top four, produces bottom two) ----
    MSG_AUDIO_PLAY,
    MSG_AUDIO_PAUSE,
    MSG_AUDIO_RESUME,
    MSG_AUDIO_STOP,
    MSG_AUDIO_SET_VOLUME,
    MSG_AUDIO_PREFETCH_NEXT,   // audio: pre-open this path as the "next" track
                               // so EOF of the current track can swap into it
                               // gaplessly (auto-advance only). Payload uses
                               // the audio_play variant; start_ms is ignored.
    MSG_AUDIO_TRACK_ENDED,
    MSG_AUDIO_TRACK_ADVANCED,  // audio: gapless swap from prefetched-next →
                               // current completed. playback updates index +
                               // schedules the next prefetch.
    MSG_AUDIO_POSITION_TICK,
    MSG_AUDIO_READ_ERROR,      // audio: SD read failed mid-stream. Distinct
                               // from TRACK_ENDED — never treat as a normal
                               // end-of-track. Payload carries errno and the
                               // last byte offset that read successfully.

    // ---- web mode / lifecycle ----
    MSG_WEB_MODE_ENTERED,
    MSG_WEB_MODE_EXITED,
    MSG_WEB_MODE_EXIT_REQUEST,  // POST /api/exit publishes this — webui/ tears down the AP
    MSG_SHUTDOWN_GRACEFUL,
    MSG_SYSTEM_READY,        // published by main.c after every actor has started; triggers the debug-LED green burst
    MSG_IDLE_TIMEOUT,        // published by idle/ at N-sec-no-activity — triggers graceful shutdown (equivalent to MSG_ENC_HELD_5S)
    MSG_IDLE_SET_THRESHOLD,  // request to change idle-shutdown threshold at runtime; payload.setting.value = seconds (0 = disable)
    MSG_PLAYBACK_SET_MAX_VOLUME, // request to change the per-device volume cap; payload.setting.value = percent 0..100

    // ---- storage ----
    MSG_STATE_SAVE_REQUEST,

    MSG_KIND_COUNT  // sentinel, keep last
} msg_kind_t;

// Payload structs. Keep each variant small; the whole msg_t is copied by the
// bus on publish. If a variant grows beyond ~128 bytes, reconsider the design.
typedef struct {
    msg_kind_t kind;
    union {
        // rfid
        struct { uint8_t uid[10]; uint8_t len; }            card;

        // controls
        struct { int8_t delta; }                            rotation;  // +/- clicks

        // audio control
        struct { char path[128]; uint32_t start_ms; }       audio_play;
        struct { uint8_t level; /* 0..100 */ }              volume;

        // audio notifications
        struct { uint32_t position_ms; }                    position;
        struct { uint16_t track_index; }                    track;

        // storage
        struct { uint16_t collection_id; }                  save;

        // leds (error code 1..12, displayed as N red LEDs on the ring)
        struct { uint8_t code; }                            error;

        // audio: SD read failure mid-stream.
        struct { int err_no; uint32_t last_good_offset; }   read_error;

        // runtime settings: generic u16 parameter (idle threshold seconds etc.)
        struct { uint16_t value; }                          setting;
    } payload;
} msg_t;
