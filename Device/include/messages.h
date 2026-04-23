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
    MSG_ENC_HOLD_3S,         // encoder held past 3 s — leds start the shutdown-priming fill
    MSG_ENC_HOLD_CANCELLED,  // encoder released between 3 s and 5 s — priming aborts
    MSG_ENC_HELD_5S,         // encoder held past 5 s — graceful shutdown trigger
    MSG_ENC_HELD_10S,        // kept for enum stability; firmware doesn't subscribe (DFR handles 10 s hardware-side)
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
    MSG_AUDIO_TRACK_ENDED,
    MSG_AUDIO_POSITION_TICK,

    // ---- web mode / lifecycle ----
    MSG_WEB_MODE_ENTERED,
    MSG_WEB_MODE_EXITED,
    MSG_SHUTDOWN_GRACEFUL,
    MSG_SYSTEM_READY,        // published by main.c after every actor has started; triggers the debug-LED green burst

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
    } payload;
} msg_t;
