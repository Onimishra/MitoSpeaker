// power.h — public API for the power actor.
//
// Handles the graceful-shutdown sequence triggered by a 5 s encoder hold.
// The 10 s hard-shutdown path is entirely in hardware on the DFR1026
// (long-press of its own KEY button), so there's no firmware counterpart
// for it — this module only covers the graceful path.
//
// Sequence on MSG_ENC_HELD_5S:
//   1. Publish MSG_SHUTDOWN_GRACEFUL so actors flush durable state
//      (playback saves playback_state + forces its volume NVS write).
//   2. Publish MSG_AUDIO_STOP to quiet the amp.
//   3. Short settling delay so SD writes complete.
//   4. Drive PIN_POWER_KEY low for ~10 s, which emulates a long-press on
//      the DFR1026 KEY pin and makes the DFR cut the 5 V output.
//
// Battery monitoring is deferred until we have the DFR + a voltage
// divider from battery+ to PIN_BATTERY_ADC wired.
#pragma once

#include "esp_err.h"

// Initialize PIN_POWER_KEY (output, released high by default), subscribe
// to MSG_ENC_HELD_5S, and start the actor task.
esp_err_t power_start(void);
