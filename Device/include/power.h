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

#include <stdbool.h>
#include "esp_err.h"

// Initialize PIN_POWER_KEY (output, released high by default), subscribe
// to MSG_ENC_HELD_5S, and start the actor task.
esp_err_t power_start(void);

// True while the keep-alive pulse is asserting KEY low (and for a
// short tail afterwards to capture the iot_button CLICK that lands a
// few ms after the GPIO releases). The encoder's SW pin is wired in
// parallel to KEY, so without diode decoupling the keep-alive pulse
// is electrically indistinguishable from a real button press —
// controls/ checks this flag and drops the phantom click.
//
// Safe to call from any task. Single-byte volatile read; the only
// writer is the keep-alive task in power.c.
bool power_keepalive_pulse_active(void);
