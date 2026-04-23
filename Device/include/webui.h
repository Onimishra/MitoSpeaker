// webui.h — public API for the web-management mode actor.
//
// Brings up a Wi-Fi SoftAP + HTTP server on demand so the owner can
// configure the device from a phone over a local, passwordless connection.
// Activated by the prev+next chord held 5 s; deactivated by the same chord
// again (or a POST /api/exit once 7c lands).
//
// Phase 7a: AP and HTTP server up/down with a single placeholder page.
// Phases 7b–7d extend with captive-portal DNS, JSON API, and real UI.
#pragma once

#include "esp_err.h"

// Initialize internal state + subscribe to MSG_CHORD_HELD_5S and
// MSG_SHUTDOWN_GRACEFUL. Does NOT bring up Wi-Fi/HTTP until the first chord.
esp_err_t webui_start(void);
