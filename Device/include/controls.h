// controls.h — physical input actor: buttons + rotary encoder.
//
// Owns the three buttons (next, prev, encoder) and the EC11-style rotary
// encoder. Publishes semantic events on the bus (MSG_BTN_NEXT_PRESSED,
// MSG_ENC_ROTATED, MSG_CHORD_HELD_5S, etc.) and toggles between NORMAL and
// LOCKED substates in response to MSG_WEB_MODE_ENTERED / MSG_WEB_MODE_EXITED.
//
// In LOCKED mode, every control is gated except:
//   - the prev+next 5s chord (the exit from web mode),
//   - the 10s encoder hold (emergency hard-shutdown — always works).
#pragma once

#include "esp_err.h"

esp_err_t controls_start(void);
