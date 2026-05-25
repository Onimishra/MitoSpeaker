// logger.c — see logger.h.
//
// Dual-sink design with explicit decoupling between the two sinks so a
// wedged SD card cannot starve the durable (SPIFFS) sink:
//
//   vprintf hook (any task)
//     ├── push to s_sd_queue   (non-blocking, 0 timeout)
//     ├── push to s_spiffs_queue (non-blocking, 0 timeout)
//     └── forward to UART via the prior vprintf
//
//   sd_task     ──▶ /sdcard/mito/logs/boot_NNN.log     (lossy on SD trouble)
//   spiffs_task ──▶ /spiffs/session_NNN.log            (durable failover)
//
// Each task has its own queue. If the SD bus hangs in fputs, only the
// SD task's queue fills up and drops lines; the SPIFFS task keeps
// writing. SPIFFS is on internal flash and cannot hang on an external
// bus, so its writes always make forward progress.
//
// Recovery on the next boot: scan /spiffs/session_*.log, copy each to
// /sdcard/mito/logs/recovered_NNN.log (if SD is mounted), then delete
// the SPIFFS file regardless — that way the partition can't slowly
// fill if SD never works.
//
// Boundary between "new session" and "resume" uses esp_reset_reason()
// (POWERON / BROWNOUT / PWR_GLITCH → new boot file; anything else,
// including esp_restart() / panic / deep-sleep wake → append). The
// SPIFFS session file is keyed by the boot counter the same way SD
// is, so a single session's logs always carry the same number across
// both sinks.

#include "logger.h"

#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// --------------------------- paths / constants ---------------------------

#define SD_LOGS_DIR          "/sdcard/mito/logs"
#define SPIFFS_BASE          "/spiffs"
#define SPIFFS_LABEL         "storage"   // matches partitions.csv
#define LOG_PATH_MAX         96
#define MAX_LOG_FILES        5

#define NVS_NAMESPACE        "mito"
#define NVS_KEY_BOOT_COUNTER "log_boot"

#define LOG_LINE_MAX         200
#define LOG_QUEUE_DEPTH      32
#define LOG_TASK_STACK       4096
#define LOG_TASK_PRIO        2
#define LOG_TASK_CORE        0
#define LOG_FLUSH_PERIOD_MS  2000

// Cap the SPIFFS session file so a never-rebooting device can't fill
// the 4.9 MB partition. After the cap we stop appending to SPIFFS for
// this session; SD logging continues unaffected. Sized so an
// hours-long session captures everything important — a typical boot
// sequence + ~10 lines/s for half an hour is ~250 KB, leaves
// headroom.
#define SPIFFS_FILE_MAX_BYTES   (1024 * 1024)

// Buffer for the boot-time SPIFFS-to-SD copy. 1 KB strikes a
// reasonable balance between stack usage and syscall count.
#define COPY_BUFFER_BYTES       1024

static const char *TAG = "logger";

typedef struct {
    char line[LOG_LINE_MAX];
} log_msg_t;

// --------------------------- state ---------------------------

// SD sink
static QueueHandle_t      s_sd_queue;
static FILE             *s_sd_file;
static char               s_sd_path[LOG_PATH_MAX];
static SemaphoreHandle_t  s_sd_mutex;
// Task handle stored so logger_disable_sd_sink() can vTaskDelete it
// when web mode tears down the sink. NULL when no task is running.
static TaskHandle_t       s_sd_task;

// SPIFFS sink
static QueueHandle_t      s_spiffs_queue;
static FILE             *s_spiffs_file;
static char               s_spiffs_path[LOG_PATH_MAX];
static bool               s_spiffs_full;   // size cap reached; stop writing
static SemaphoreHandle_t  s_spiffs_mutex;

// Console pass-through
static vprintf_like_t  s_prev_vprintf;

// --------------------------- vprintf hook ---------------------------

// Called by ESP-IDF for every ESP_LOGx invocation. Three duties:
//   1. forward to the previous vprintf so UART console behavior is
//      unchanged
//   2. snapshot the line into both sink queues
//
// va_list is single-use after vprintf consumes it, so we va_copy for
// the console path and the original goes to vsnprintf for the queues.
static int log_vprintf(const char *fmt, va_list ap) {
    va_list ap_console;
    va_copy(ap_console, ap);
    int n = (s_prev_vprintf ? s_prev_vprintf : vprintf)(fmt, ap_console);
    va_end(ap_console);

    if (s_sd_queue || s_spiffs_queue) {
        log_msg_t m;
        vsnprintf(m.line, sizeof(m.line), fmt, ap);
        // 0 timeout on both: drop the line locally if the queue is
        // full. UART copy above is unaffected. We push to SPIFFS
        // first so a half-full main RAM doesn't bias toward losing
        // the durable copy.
        if (s_spiffs_queue) (void)xQueueSend(s_spiffs_queue, &m, 0);
        if (s_sd_queue)     (void)xQueueSend(s_sd_queue, &m, 0);
    }
    return n;
}

// --------------------------- NVS counter ---------------------------

// Increment and return the new boot counter. On NVS failure returns 1
// and continues — a broken NVS shouldn't take logging down too.
static uint32_t bump_boot_counter(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return 1;
    uint32_t c = 0;
    nvs_get_u32(h, NVS_KEY_BOOT_COUNTER, &c);
    c++;
    if (nvs_set_u32(h, NVS_KEY_BOOT_COUNTER, c) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
    return c;
}

static uint32_t read_boot_counter(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    uint32_t c = 0;
    nvs_get_u32(h, NVS_KEY_BOOT_COUNTER, &c);
    nvs_close(h);
    return c;
}

// --------------------------- SD-side helpers ---------------------------

// Best-effort mkdir. Existing directory is fine.
static void ensure_sd_logs_dir(void) {
    struct stat st;
    if (stat(SD_LOGS_DIR, &st) == 0 && S_ISDIR(st.st_mode)) return;
    if (mkdir(SD_LOGS_DIR, 0775) != 0 && errno != EEXIST) {
        printf("[logger] mkdir %s failed: errno=%d\n", SD_LOGS_DIR, errno);
    }
}

// Trim the SD logs directory so we keep at most `keep` of each kind
// (boot_*.log AND recovered_*.log) — the latter only appears when a
// crash recovery happened, but if it does we don't want it to grow
// unbounded across many crashes. Both kinds share the same NNN
// counter so the chronology lines up.
static void prune_log_kind(const char *prefix, int keep) {
    DIR *d = opendir(SD_LOGS_DIR);
    if (!d) return;
    struct entry { uint32_t counter; char name[32]; };
    struct entry entries[16];
    int n = 0;
    size_t prefix_len = strlen(prefix);
    char fmt[40];
    snprintf(fmt, sizeof(fmt), "%s%%lu.log", prefix);
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < (int)(sizeof(entries) / sizeof(entries[0]))) {
        if (strncmp(de->d_name, prefix, prefix_len) != 0) continue;
        uint32_t c;
        if (sscanf(de->d_name, fmt, (unsigned long *)&c) != 1) continue;
        entries[n].counter = c;
        strncpy(entries[n].name, de->d_name, sizeof(entries[n].name) - 1);
        entries[n].name[sizeof(entries[n].name) - 1] = '\0';
        n++;
    }
    closedir(d);
    while (n > keep) {
        int oldest = 0;
        for (int i = 1; i < n; i++) {
            if (entries[i].counter < entries[oldest].counter) oldest = i;
        }
        char path[LOG_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", SD_LOGS_DIR, entries[oldest].name);
        if (remove(path) != 0) {
            printf("[logger] remove %s failed: errno=%d\n", path, errno);
        }
        entries[oldest] = entries[n - 1];
        n--;
    }
}

static void prune_old_sd_logs(int keep) {
    prune_log_kind("boot_",      keep);
    prune_log_kind("recovered_", keep);
}

// --------------------------- SPIFFS-side helpers ---------------------------

static bool sd_is_mounted(void) {
    struct stat st;
    return (stat("/sdcard", &st) == 0 && S_ISDIR(st.st_mode));
}

// Copy /spiffs/session_NNN.log → /sdcard/mito/logs/recovered_NNN.log,
// then unlink the source. If SD isn't mounted, only the unlink runs —
// we still free the partition rather than letting orphan files
// accumulate across many SD-less boots. (Without unlinking, a
// chronically broken SD would slowly fill SPIFFS and break logging
// for everyone.)
static void recover_one_spiffs_log(const char *spiffs_name) {
    uint32_t counter = 0;
    if (sscanf(spiffs_name, "session_%lu.log", (unsigned long *)&counter) != 1) return;

    char src_path[LOG_PATH_MAX];
    snprintf(src_path, sizeof(src_path), "%s/%s", SPIFFS_BASE, spiffs_name);

    if (sd_is_mounted()) {
        char dst_path[LOG_PATH_MAX];
        snprintf(dst_path, sizeof(dst_path), "%s/recovered_%08lu.log",
                 SD_LOGS_DIR, (unsigned long)counter);

        FILE *src = fopen(src_path, "rb");
        if (src) {
            FILE *dst = fopen(dst_path, "wb");
            if (dst) {
                uint8_t *buf = malloc(COPY_BUFFER_BYTES);
                if (buf) {
                    size_t n;
                    while ((n = fread(buf, 1, COPY_BUFFER_BYTES, src)) > 0) {
                        if (fwrite(buf, 1, n, dst) != n) {
                            printf("[logger] recovered_%08lu.log fwrite "
                                   "short: errno=%d\n",
                                   (unsigned long)counter, errno);
                            break;
                        }
                    }
                    free(buf);
                }
                fclose(dst);
                printf("[logger] recovered SPIFFS session %lu → %s\n",
                       (unsigned long)counter, dst_path);
            } else {
                printf("[logger] open recovered dst %s: errno=%d\n",
                       dst_path, errno);
            }
            fclose(src);
        } else {
            printf("[logger] open recovered src %s: errno=%d\n",
                   src_path, errno);
        }
    }

    if (remove(src_path) != 0) {
        printf("[logger] unlink %s: errno=%d\n", src_path, errno);
    }
}

// Walk SPIFFS for session_*.log files. For each, copy to SD if SD is
// mounted, then delete from SPIFFS. Now runs in a deferred background
// task (see spiffs_recovery_task) AFTER the new session file is opened,
// so it must skip that file by name — otherwise it would "recover" an
// empty session that's actively being written to. The caller passes the
// current session's boot counter so we can build the skip name here.
static void sync_pending_spiffs_logs(uint32_t skip_counter) {
    char skip_name[40];
    snprintf(skip_name, sizeof(skip_name),
             "session_%08lu.log", (unsigned long)skip_counter);

    DIR *d = opendir(SPIFFS_BASE);
    if (!d) return;
    // Two-pass because remove() inside the readdir loop is iffy on
    // SPIFFS. First collect names, then act on each.
    struct {
        char name[40];
    } names[16];
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < (int)(sizeof(names) / sizeof(names[0]))) {
        if (strncmp(de->d_name, "session_", 8) != 0) continue;
        if (strcmp(de->d_name, skip_name) == 0) continue;
        strncpy(names[n].name, de->d_name, sizeof(names[n].name) - 1);
        names[n].name[sizeof(names[n].name) - 1] = '\0';
        n++;
    }
    closedir(d);
    for (int i = 0; i < n; i++) recover_one_spiffs_log(names[i].name);
}

// Background task body. Runs once, drains pending SPIFFS sessions to SD,
// and exits. Spawned from logger_start at low priority so it doesn't
// contend with the audio / control / RFID tasks that come up right after.
// Previously this work ran inline in logger_start and held up the rest
// of boot by ~1.4 s on devices with a non-empty SPIFFS.
static void spiffs_recovery_task(void *arg) {
    uint32_t skip_counter = (uint32_t)(uintptr_t)arg;
    sync_pending_spiffs_logs(skip_counter);
    vTaskDelete(NULL);
}

// --------------------------- durable flush helper ---------------------------

// fflush(libc buffer → VFS) followed by fsync(VFS cache → storage).
// Without the fsync, data sits in FatFs's RAM cache and is lost on a
// power cut or an SD-yank — which was the cause of the 0-byte log
// files seen in the field. SPIFFS persists faster on its own but
// fsync makes its log-structure commit deterministic too.
//
// Caller must hold the matching mutex (s_sd_mutex / s_spiffs_mutex).
static void flush_and_sync(FILE *f) {
    if (!f) return;
    fflush(f);
    int fd = fileno(f);
    if (fd >= 0) fsync(fd);
}

// --------------------------- task bodies ---------------------------

static void sd_logger_task(void *arg) {
    (void)arg;
    TickType_t last_flush = xTaskGetTickCount();
    log_msg_t m;
    for (;;) {
        if (xQueueReceive(s_sd_queue, &m, pdMS_TO_TICKS(LOG_FLUSH_PERIOD_MS))
            == pdTRUE) {
            // Mutex serializes against logger_flush() callers so a
            // forced flush can't interleave with a partial fputs.
            if (xSemaphoreTake(s_sd_mutex, portMAX_DELAY) == pdTRUE) {
                if (s_sd_file) fputs(m.line, s_sd_file);
                xSemaphoreGive(s_sd_mutex);
            }
        }
        if (s_sd_file &&
            (xTaskGetTickCount() - last_flush)
                >= pdMS_TO_TICKS(LOG_FLUSH_PERIOD_MS)) {
            if (xSemaphoreTake(s_sd_mutex, portMAX_DELAY) == pdTRUE) {
                flush_and_sync(s_sd_file);
                xSemaphoreGive(s_sd_mutex);
            }
            last_flush = xTaskGetTickCount();
        }
    }
}

static void spiffs_logger_task(void *arg) {
    (void)arg;
    TickType_t last_flush = xTaskGetTickCount();
    log_msg_t m;
    for (;;) {
        if (xQueueReceive(s_spiffs_queue, &m,
                          pdMS_TO_TICKS(LOG_FLUSH_PERIOD_MS)) == pdTRUE) {
            if (xSemaphoreTake(s_spiffs_mutex, portMAX_DELAY) == pdTRUE) {
                if (s_spiffs_file && !s_spiffs_full) {
                    fputs(m.line, s_spiffs_file);
                    // Cheap size check — only every few lines; ftell
                    // on SPIFFS is just an in-memory pos lookup.
                    // Once over the cap we stop writing for the
                    // remainder of the session.
                    long pos = ftell(s_spiffs_file);
                    if (pos >= 0 && (size_t)pos >= SPIFFS_FILE_MAX_BYTES) {
                        flush_and_sync(s_spiffs_file);
                        fclose(s_spiffs_file);
                        s_spiffs_file = NULL;
                        s_spiffs_full = true;
                        printf("[logger] SPIFFS session file hit %u-byte cap; "
                               "stopping SPIFFS writes for this session\n",
                               (unsigned)SPIFFS_FILE_MAX_BYTES);
                    }
                }
                xSemaphoreGive(s_spiffs_mutex);
            }
        }
        if (s_spiffs_file && !s_spiffs_full &&
            (xTaskGetTickCount() - last_flush)
                >= pdMS_TO_TICKS(LOG_FLUSH_PERIOD_MS)) {
            if (xSemaphoreTake(s_spiffs_mutex, portMAX_DELAY) == pdTRUE) {
                flush_and_sync(s_spiffs_file);
                xSemaphoreGive(s_spiffs_mutex);
            }
            last_flush = xTaskGetTickCount();
        }
    }
}

// --------------------------- dynamic SD sink ---------------------------

// Tear the SD sink down — free queue, task, file — while the SPIFFS
// sink keeps running. Called from webui.c at MSG_WEB_MODE_ENTERED so
// the ~10 KB the sink holds is available for the AP / HTTP server.
//
// Race safety with the vprintf hook:
//   - Under the SD mutex we NULL s_sd_queue first. Any vprintf hook
//     call that started AFTER that point sees NULL and skips.
//   - A hook call that already read the old s_sd_queue value and is
//     about to xQueueSend could still race. We delete the task
//     (which only blocks on the queue, never holds the mutex while
//     we hold it) and close the file under the mutex, then release,
//     wait one tick for any in-flight vprintf to retire, and only
//     then vQueueDelete.
void logger_disable_sd_sink(void) {
    if (!s_sd_mutex || !s_sd_queue) return;   // already off or never started

    if (xSemaphoreTake(s_sd_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        printf("[logger] disable_sd_sink: mutex take timed out\n");
        return;
    }

    QueueHandle_t old_queue = s_sd_queue;
    FILE         *old_file  = s_sd_file;
    TaskHandle_t  old_task  = s_sd_task;

    // Block further pushes from the vprintf hook BEFORE we tear
    // anything else down.
    s_sd_queue = NULL;
    s_sd_file  = NULL;
    s_sd_task  = NULL;

    // The task can only be blocked on xQueueReceive (its only other
    // resource access is fputs/flush under the mutex, which we
    // hold). Safe to delete from outside.
    if (old_task) vTaskDelete(old_task);

    if (old_file) {
        flush_and_sync(old_file);
        fclose(old_file);
    }

    xSemaphoreGive(s_sd_mutex);

    // Settle window: an in-flight vprintf call may have read
    // s_sd_queue as non-NULL just before our store and be about to
    // xQueueSend. 50 ms is many orders of magnitude longer than any
    // realistic vprintf execution time.
    vTaskDelay(pdMS_TO_TICKS(50));

    if (old_queue) vQueueDelete(old_queue);

    printf("[logger] SD sink disabled (web mode)\n");
}

// Bring the SD sink back up after web mode. Re-opens the same
// boot_NNN.log for append so the session continuity is preserved
// in the file naming. Writes a resume marker so the gap during web
// mode is obvious to a human reading the log post-mortem.
void logger_enable_sd_sink(void) {
    if (!s_sd_mutex) return;       // SD never came up at boot
    if (s_sd_queue) return;        // already on

    // Best-effort re-open. If SD has been removed since boot the
    // fopen will fail; we leave the sink off and the SPIFFS sink
    // continues solo.
    FILE *f = fopen(s_sd_path, "a");
    if (!f) {
        printf("[logger] enable_sd_sink: fopen %s failed: errno=%d\n",
               s_sd_path, errno);
        return;
    }
    setvbuf(f, NULL, _IONBF, 0);

    QueueHandle_t q = xQueueCreate(LOG_QUEUE_DEPTH, sizeof(log_msg_t));
    if (!q) {
        fclose(f);
        printf("[logger] enable_sd_sink: queue alloc failed\n");
        return;
    }

    // Publish s_sd_file before the task starts so the task always
    // sees a valid file handle when it processes its first message.
    // Take the mutex briefly to publish atomically against the
    // vprintf hook's queue test.
    xSemaphoreTake(s_sd_mutex, portMAX_DELAY);
    s_sd_file = f;
    fprintf(s_sd_file, "\n========== SD sink resumed (session continues) ==========\n");
    flush_and_sync(s_sd_file);
    xSemaphoreGive(s_sd_mutex);

    BaseType_t ok = xTaskCreatePinnedToCore(
        sd_logger_task, "log_sd", LOG_TASK_STACK, NULL,
        LOG_TASK_PRIO, &s_sd_task, LOG_TASK_CORE);
    if (ok != pdPASS) {
        xSemaphoreTake(s_sd_mutex, portMAX_DELAY);
        flush_and_sync(s_sd_file);
        fclose(s_sd_file);
        s_sd_file = NULL;
        xSemaphoreGive(s_sd_mutex);
        vQueueDelete(q);
        s_sd_task = NULL;
        printf("[logger] enable_sd_sink: task create failed\n");
        return;
    }

    // Publish queue LAST so the vprintf hook only starts pushing
    // once the task is alive to drain. (Otherwise short bursts of
    // log lines between queue-publish and task-start could fill
    // the queue.)
    s_sd_queue = q;

    printf("[logger] SD sink enabled\n");
}

// --------------------------- public flush ---------------------------

void logger_flush(void) {
    if (s_spiffs_mutex &&
        xSemaphoreTake(s_spiffs_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
        flush_and_sync(s_spiffs_file);
        xSemaphoreGive(s_spiffs_mutex);
    }
    // SD second because it's the slow / can-hang one. SPIFFS is
    // guaranteed-durable by the time we reach this line, so even if
    // the SD flush below blocks until the FatFs timeout, the
    // failure context is already safe on internal flash.
    if (s_sd_mutex &&
        xSemaphoreTake(s_sd_mutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        flush_and_sync(s_sd_file);
        xSemaphoreGive(s_sd_mutex);
    }
}

// --------------------------- public start ---------------------------

esp_err_t logger_start(void) {
    // SPIFFS mount: best-effort. If it fails we keep SD-only logging,
    // which still covers the common cases.
    esp_vfs_spiffs_conf_t spiffs_conf = {
        .base_path              = SPIFFS_BASE,
        .partition_label        = SPIFFS_LABEL,
        .max_files              = 4,
        // First flash of new firmware finds the partition unformatted
        // (we don't ship a SPIFFS image). Format on first mount so
        // there's no manual step.
        .format_if_mount_failed = true,
    };
    esp_err_t spiffs_err = esp_vfs_spiffs_register(&spiffs_conf);
    bool spiffs_ok = (spiffs_err == ESP_OK);
    if (!spiffs_ok) {
        printf("[logger] SPIFFS mount failed (%d): no durable failover\n",
               (int)spiffs_err);
    }

    // Decide "new boot" vs "resume" the same way the single-sink
    // version did — see logger.h for the rationale.
    esp_reset_reason_t reason = esp_reset_reason();
    bool new_session = (reason == ESP_RST_POWERON  ||
                        reason == ESP_RST_BROWNOUT ||
                        reason == ESP_RST_PWR_GLITCH);

    uint32_t counter;
    bool prune_sd = false;
    if (new_session) {
        counter = bump_boot_counter();
        prune_sd = true;
    } else {
        counter = read_boot_counter();
        if (counter == 0) {
            counter = bump_boot_counter();
            prune_sd = true;
        }
    }

    bool sd_ok = sd_is_mounted();

    // SPIFFS recovery (copy prior sessions to SD, delete from SPIFFS) used
    // to run inline here. It's been moved to a deferred background task
    // spawned at the end of logger_start — the inline version blocked boot
    // by ~1.4 s on devices with pending sessions. The deferred task takes
    // the boot counter so it can skip the current session file that we
    // open below.

    if (sd_ok) {
        ensure_sd_logs_dir();
        if (prune_sd) prune_old_sd_logs(MAX_LOG_FILES - 1);
        snprintf(s_sd_path, sizeof(s_sd_path),
                 "%s/boot_%08lu.log", SD_LOGS_DIR, (unsigned long)counter);
        s_sd_file = fopen(s_sd_path, "a");
        if (!s_sd_file) {
            printf("[logger] fopen %s failed: errno=%d\n",
                   s_sd_path, errno);
        } else {
            // _IONBF: every fputs goes straight to VFS, no libc
            // buffer to lose on a yank. Sector-level batching still
            // happens inside FatFs; we drain that with periodic
            // fsync in flush_and_sync.
            setvbuf(s_sd_file, NULL, _IONBF, 0);
        }
    } else {
        printf("[logger] /sdcard not mounted — SPIFFS-only logging\n");
    }

    if (spiffs_ok) {
        snprintf(s_spiffs_path, sizeof(s_spiffs_path),
                 "%s/session_%08lu.log", SPIFFS_BASE, (unsigned long)counter);
        s_spiffs_file = fopen(s_spiffs_path, "a");
        if (!s_spiffs_file) {
            printf("[logger] open SPIFFS %s failed: errno=%d\n",
                   s_spiffs_path, errno);
        } else {
            // _IONBF on SPIFFS too — same reasoning as SD. SPIFFS
            // itself is log-structured and pages out fast; the libc
            // buffer was the layer that ate the trailing 30s of
            // session-7's log in the field.
            setvbuf(s_spiffs_file, NULL, _IONBF, 0);
        }
    }

    // No sinks available — bail without installing the hook so we
    // don't waste CPU formatting lines that go nowhere.
    if (!s_sd_file && !s_spiffs_file) {
        printf("[logger] no sinks available; SD logging disabled\n");
        return ESP_OK;
    }

    // Mutexes serialize file writes between the per-sink task and any
    // logger_flush() caller. Created BEFORE tasks start so the task
    // body never sees a NULL handle. If mutex alloc fails we tear
    // the sink down rather than running without serialization.
    if (s_sd_file) {
        s_sd_mutex = xSemaphoreCreateMutex();
        if (!s_sd_mutex) {
            fclose(s_sd_file);
            s_sd_file = NULL;
            printf("[logger] sd mutex alloc failed\n");
        }
    }
    if (s_spiffs_file) {
        s_spiffs_mutex = xSemaphoreCreateMutex();
        if (!s_spiffs_mutex) {
            fclose(s_spiffs_file);
            s_spiffs_file = NULL;
            printf("[logger] spiffs mutex alloc failed\n");
        }
    }

    // Queues + tasks. Each sink is independent so an SD hang doesn't
    // block SPIFFS writes (and vice versa, though SPIFFS isn't
    // expected to hang).
    if (s_sd_file) {
        s_sd_queue = xQueueCreate(LOG_QUEUE_DEPTH, sizeof(log_msg_t));
        if (s_sd_queue) {
            BaseType_t ok = xTaskCreatePinnedToCore(
                sd_logger_task, "log_sd", LOG_TASK_STACK, NULL,
                LOG_TASK_PRIO, &s_sd_task, LOG_TASK_CORE);
            if (ok != pdPASS) {
                vQueueDelete(s_sd_queue);
                s_sd_queue = NULL;
                fclose(s_sd_file);
                s_sd_file = NULL;
                s_sd_task = NULL;
                printf("[logger] sd task create failed\n");
            }
        } else {
            fclose(s_sd_file);
            s_sd_file = NULL;
        }
    }

    if (s_spiffs_file) {
        s_spiffs_queue = xQueueCreate(LOG_QUEUE_DEPTH, sizeof(log_msg_t));
        if (s_spiffs_queue) {
            BaseType_t ok = xTaskCreatePinnedToCore(
                spiffs_logger_task, "log_spiffs", LOG_TASK_STACK, NULL,
                LOG_TASK_PRIO, NULL, LOG_TASK_CORE);
            if (ok != pdPASS) {
                vQueueDelete(s_spiffs_queue);
                s_spiffs_queue = NULL;
                fclose(s_spiffs_file);
                s_spiffs_file = NULL;
                printf("[logger] spiffs task create failed\n");
            }
        } else {
            fclose(s_spiffs_file);
            s_spiffs_file = NULL;
        }
    }

    // Session boundary markers — written directly so they precede the
    // queued log lines that follow once the hook is installed.
    // flush_and_sync (not just fflush) so the marker is durable even
    // if the user yanks the SD a few seconds into the session —
    // otherwise the file shows up as 0 bytes (the cause of the
    // empty-log report from session 8).
    const char *kind = new_session ? "NEW BOOT" : "RESUME";
    if (s_sd_file) {
        fprintf(s_sd_file,
                "\n========== %s session %lu (reset_reason=%d, sd) ==========\n",
                kind, (unsigned long)counter, (int)reason);
        flush_and_sync(s_sd_file);
    }
    if (s_spiffs_file) {
        fprintf(s_spiffs_file,
                "\n========== %s session %lu (reset_reason=%d, spiffs) ==========\n",
                kind, (unsigned long)counter, (int)reason);
        flush_and_sync(s_spiffs_file);
    }

    s_prev_vprintf = esp_log_set_vprintf(log_vprintf);
    ESP_LOGI(TAG, "logger active: sd=%s spiffs=%s",
             s_sd_file ? s_sd_path : "(off)",
             s_spiffs_file ? s_spiffs_path : "(off)");

    // Defer SPIFFS-to-SD recovery to a low-priority background task so
    // it doesn't gate the rest of the boot sequence (was the single
    // biggest cold-boot cost — ~1.4 s on devices with pending sessions).
    // Skip-name is the current session file we just opened above; the
    // task takes the boot counter as its argument so it can rebuild that
    // name itself. Failure to spawn the task is non-fatal: we just lose
    // this boot's recovery, which the next boot will pick up.
    if (spiffs_ok) {
        BaseType_t ok = xTaskCreatePinnedToCore(
            spiffs_recovery_task, "log_recover", LOG_TASK_STACK,
            (void *)(uintptr_t)counter, LOG_TASK_PRIO, NULL, LOG_TASK_CORE);
        if (ok != pdPASS) {
            printf("[logger] recovery task create failed; "
                   "pending SPIFFS sessions deferred to next boot\n");
        }
    }
    return ESP_OK;
}
