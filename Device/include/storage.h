// storage.h — public API for the storage actor (SD mount + content state).
//
// The actor owns the SD card mount and every JSON file under /mito/.
// Other modules read state through accessors (added in Phase 2) and request
// writes by publishing MSG_STATE_SAVE_REQUEST; they never open files directly.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Start the storage actor:
//   - initialize SPI2 bus, mount the SD card at /sdcard
//   - ensure /sdcard/mito/ exists
//   - run a boot-time JSON round-trip self-test (smoke.json)
//   - create the actor queue and task, subscribe to MSG_STATE_SAVE_REQUEST
//
// Returns ESP_OK on success. On any failure the actor enters its ERROR state,
// logs loudly, and does not start the task; main.c is expected to log and
// continue (LED-only mode) rather than halt.
esp_err_t storage_start(void);

// Durable write with crash-safe semantics:
//   1. write bytes to "<path>.tmp"
//   2. fsync(3)
//   3. rename(2) atomically replaces <path> with <path>.tmp
// A power cut before step 3 leaves <path> unchanged; after step 3 the new
// content is durable. No intermediate half-written state is observable.
//
// Safe to call from any task once storage_start() has returned ESP_OK.
esp_err_t storage_write_atomic(const char *path, const void *data, size_t len);

// Read an entire file into a heap-allocated buffer. On success, *out_data is
// owned by the caller (must free()) and is null-terminated as a convenience
// for text/JSON data (the terminator is not counted in *out_len).
//
// Returns ESP_ERR_NOT_FOUND if the file does not exist.
esp_err_t storage_read_all(const char *path, uint8_t **out_data, size_t *out_len);
