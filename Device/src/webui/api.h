// api.h — JSON API registration for the setup web UI.
//
// Exposes a small handful of read endpoints for Phase 7c-a; later
// sub-phases layer on playlist / card mutation (7c-b) and track
// upload (7c-c).
//
// Registered per-httpd-instance from webui.c during bring_up_server.
// URIs must be registered BEFORE the `/*` wildcard handler so they
// match first; api_register takes care of its own ordering internally.
#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

// Register all /api/* URI handlers on the given httpd instance.
// Returns ESP_OK on success; on failure some handlers may already
// be registered — caller should tear the server down.
esp_err_t api_register(httpd_handle_t server);
