// logger.h — mirror every ESP_LOG line to a rotating file on the SD card.
//
// One log file per power-on session under /sdcard/mito/logs/. A new file
// is created on each cold boot (wake cause == UNDEFINED); deep-sleep
// wakes append to the existing session's file because, from the user's
// perspective, suspend-resume is the same usage session. Keeps the most
// recent 5 files; older ones are deleted on cold boot before the new
// file is opened.
//
// Implementation notes:
//   - Hooks esp_log_set_vprintf so all ESP_LOGI/W/E/D output is mirrored.
//   - Calling tasks never block on SD: a bounded queue absorbs log lines
//     and a dedicated low-priority task drains it to the file. If the
//     queue is full (or SD is wedged), lines are dropped — console
//     output is unaffected because the upstream vprintf still runs.
//   - The boot counter for filename rotation lives in NVS (4 bytes); no
//     RTC is required.
//
// Must be called AFTER storage_start() succeeds. If storage isn't up
// there is nowhere to log to and the call is a no-op (returns ESP_OK so
// callers don't have to special-case it).
#pragma once

#include "esp_err.h"

esp_err_t logger_start(void);

// Force any buffered log lines to flash on both sinks (libc buffer →
// VFS cache → actual storage). Call this before any path that may
// reset/restart the device before the periodic flush task has a
// chance to run, otherwise the lines leading up to the event will be
// lost. Safe to call from any task. On a wedged SD the SD-side
// fsync can take up to the FatFs timeout (~5 s); SPIFFS is fast.
void logger_flush(void);

// Tear down the SD log sink, releasing its queue (~6.4 KB), task
// stack (~4 KB) and FILE* state. Intended for web-management mode
// where Wi-Fi + HTTP server need the RAM. The SPIFFS sink is
// untouched and keeps capturing every log line, so on the next
// boot the recovered_*.log file will contain anything logged while
// SD was off.
//
// Idempotent: a no-op if the SD sink is already disabled or was
// never started (SD not mounted at boot).
void logger_disable_sd_sink(void);

// Restart the SD sink, reopening the current session's boot_*.log
// for append. Writes a small "SD resumed" marker so the gap in the
// SD log file is visible in post-mortem reading. Idempotent.
void logger_enable_sd_sink(void);
