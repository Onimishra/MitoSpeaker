// dns_server.h — tiny DNS redirector used only while web-management
// mode is active. Answers every A query with the AP's own IP
// (192.168.4.1) so a phone that tries to resolve its captive-portal
// probe host (captive.apple.com, connectivitycheck.gstatic.com, ...)
// lands on our HTTP server. Non-A queries get an empty response so
// IPv6-first OSes fall through to A quickly.
//
// Lifecycle is tied to web-mode entry/exit — webui.c calls start on
// enter_active() and stop on exit_active() / shutdown.
#pragma once

#include "esp_err.h"

// Bring up the server: bind UDP on 0.0.0.0:53 and spawn the responder
// task. The task exits cleanly on dns_server_stop(). Returns ESP_OK on
// success, or an ESP_ERR_* if socket / task creation failed — in which
// case nothing is running and a later stop() is a no-op.
esp_err_t dns_server_start(void);

// Ask the responder task to exit and wait for it to do so. Safe to
// call if start() was never called (or failed). Idempotent.
void dns_server_stop(void);
