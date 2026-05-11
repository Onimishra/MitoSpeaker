// storage.c — owns the SD mount and every file under /sdcard/mito/.
// Built on the actor template in src/leds/leds.c; see ARCHITECTURE.md for
// the patterns this file follows.
//
// Phase 1 scope: mount the SD, ensure /mito/ exists, expose the atomic-write
// + read helpers, run a JSON round-trip self-test at boot. Real RAM-
// authoritative state (playlists, cards, tracks, playback state) lands in
// Phase 2 on top of this plumbing.

#include "storage.h"

#include "bus.h"
#include "content.h"
#include "messages.h"
#include "pins.h"

#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// --------------------------- configuration ---------------------------

#define STORAGE_MOUNT_POINT     "/sdcard"
#define STORAGE_DIR             STORAGE_MOUNT_POINT "/mito"

#define STORAGE_QUEUE_DEPTH     8
#define STORAGE_TASK_STACK      6144
#define STORAGE_TASK_PRIO       5
#define STORAGE_TASK_CORE       0
#define STORAGE_SPI_HOST        SPI2_HOST

static const char *TAG = "storage";

// --------------------------- state ---------------------------

typedef enum {
    STORAGE_STATE_UNMOUNTED,
    STORAGE_STATE_READY,
    STORAGE_STATE_ERROR,
} storage_state_t;

static QueueHandle_t   s_queue;
static sdmmc_card_t   *s_card;
static storage_state_t s_state = STORAGE_STATE_UNMOUNTED;

static const char *state_name(storage_state_t s) {
    switch (s) {
        case STORAGE_STATE_UNMOUNTED: return "UNMOUNTED";
        case STORAGE_STATE_READY:     return "READY";
        case STORAGE_STATE_ERROR:     return "ERROR";
        default:                      return "?";
    }
}

static void set_state(storage_state_t next) {
    if (next != s_state) {
        ESP_LOGI(TAG, "state %s -> %s", state_name(s_state), state_name(next));
        s_state = next;
    }
}

// --------------------------- mount / filesystem ---------------------------

// Single mount attempt. Caller wraps this in a retry loop (see
// mount_sd_with_retry) so a transient failure — e.g. SD still
// recovering from an under-voltage event after a Wi-Fi-induced
// brownout — doesn't latch a hard error.
static esp_err_t mount_sd_once(void) {
    spi_bus_config_t bus_cfg = {
        .mosi_io_num     = PIN_SD_MOSI,
        .miso_io_num     = PIN_SD_MISO,
        .sclk_io_num     = PIN_SD_SCLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 4000,
    };
    esp_err_t err = spi_bus_initialize(STORAGE_SPI_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.gpio_cs = PIN_SD_CS;
    slot_cfg.host_id = STORAGE_SPI_HOST;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = STORAGE_SPI_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files              = 8,
        .allocation_unit_size   = 16 * 1024,
    };

    err = esp_vfs_fat_sdspi_mount(STORAGE_MOUNT_POINT, &host, &slot_cfg,
                                  &mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_vfs_fat_sdspi_mount: %s", esp_err_to_name(err));
        spi_bus_free(STORAGE_SPI_HOST);
        return err;
    }

    sdmmc_card_print_info(stdout, s_card);
    return ESP_OK;
}

// Retry mount up to MAX attempts with increasing backoff. Targets the
// "post-brownout reboot, SD card still settling" case observed when
// Wi-Fi AP brings up on battery and the rail momentarily sags. After
// MAX attempts we surface the failure to main.c which latches error
// code 1 on the LED ring as before — so a truly missing / corrupt
// card still shows the same red signal as before, just delayed by
// ~3 seconds of retries.
#define SD_MOUNT_MAX_ATTEMPTS  5

static esp_err_t mount_sd(void) {
    static const uint32_t backoff_ms[SD_MOUNT_MAX_ATTEMPTS - 1] = { 100, 250, 500, 1000 };
    esp_err_t err = ESP_OK;
    for (int attempt = 1; attempt <= SD_MOUNT_MAX_ATTEMPTS; attempt++) {
        err = mount_sd_once();
        if (err == ESP_OK) {
            if (attempt > 1) {
                ESP_LOGI(TAG, "SD mounted on attempt %d/%d", attempt, SD_MOUNT_MAX_ATTEMPTS);
            }
            return ESP_OK;
        }
        if (attempt < SD_MOUNT_MAX_ATTEMPTS) {
            uint32_t delay = backoff_ms[attempt - 1];
            ESP_LOGW(TAG, "SD mount attempt %d/%d failed (%s); retrying in %u ms",
                     attempt, SD_MOUNT_MAX_ATTEMPTS, esp_err_to_name(err), (unsigned)delay);
            vTaskDelay(pdMS_TO_TICKS(delay));
        }
    }
    ESP_LOGE(TAG, "SD mount failed after %d attempts: %s",
             SD_MOUNT_MAX_ATTEMPTS, esp_err_to_name(err));
    return err;
}

static esp_err_t ensure_dir(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) return ESP_OK;
        ESP_LOGE(TAG, "%s exists but is not a directory", path);
        return ESP_FAIL;
    }
    if (mkdir(path, 0775) != 0) {
        ESP_LOGE(TAG, "mkdir %s failed: errno=%d", path, errno);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "created %s", path);
    return ESP_OK;
}

// --------------------------- atomic write ---------------------------

esp_err_t storage_write_atomic(const char *path, const void *data, size_t len) {
    if (!path || !data) return ESP_ERR_INVALID_ARG;

    char tmp_path[256];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) return ESP_ERR_INVALID_ARG;

    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "fopen %s: errno=%d", tmp_path, errno);
        return ESP_FAIL;
    }

    size_t written = fwrite(data, 1, len, f);
    bool write_ok = (written == len);
    int fflush_rc = fflush(f);
    int fd = fileno(f);
    if (fd >= 0) fsync(fd);
    fclose(f);

    if (!write_ok || fflush_rc != 0) {
        ESP_LOGE(TAG, "write %s: wrote %zu/%zu fflush=%d",
                 tmp_path, written, len, fflush_rc);
        remove(tmp_path);
        return ESP_FAIL;
    }

    // FatFs's f_rename does NOT replace an existing target (unlike POSIX
    // rename on a real OS) — it returns FR_EXIST / errno=EEXIST. So we have
    // to unlink the target first. This opens a brief window where neither
    // <path> nor <path> exists; to recover from a power cut inside that
    // window, boot-time code (added when we have real state files in Phase 2)
    // should promote orphan <path>.tmp to <path> for any expected file.
    if (remove(path) != 0 && errno != ENOENT) {
        ESP_LOGE(TAG, "remove %s before rename: errno=%d", path, errno);
        remove(tmp_path);
        return ESP_FAIL;
    }
    if (rename(tmp_path, path) != 0) {
        ESP_LOGE(TAG, "rename %s -> %s: errno=%d", tmp_path, path, errno);
        remove(tmp_path);
        return ESP_FAIL;
    }
    return ESP_OK;
}

// --------------------------- read ---------------------------

esp_err_t storage_read_all(const char *path, uint8_t **out_data, size_t *out_len) {
    if (!path || !out_data || !out_len) return ESP_ERR_INVALID_ARG;
    *out_data = NULL;
    *out_len  = 0;

    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) return ESP_ERR_NOT_FOUND;
        ESP_LOGE(TAG, "fopen %s: errno=%d", path, errno);
        return ESP_FAIL;
    }

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return ESP_FAIL; }
    long size = ftell(f);
    if (size < 0) { fclose(f); return ESP_FAIL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return ESP_FAIL; }

    uint8_t *buf = malloc((size_t)size + 1);
    if (!buf) { fclose(f); return ESP_ERR_NO_MEM; }

    size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);

    if (n != (size_t)size) {
        free(buf);
        return ESP_FAIL;
    }
    buf[size] = '\0';  // convenience null terminator for text data
    *out_data = buf;
    *out_len  = (size_t)size;
    return ESP_OK;
}

// --------------------------- task body ---------------------------

static void storage_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started, state=%s", state_name(s_state));
    msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) continue;
        switch (msg.kind) {
            case MSG_STATE_SAVE_REQUEST: {
                content_collection_t c =
                    (content_collection_t)msg.payload.save.collection_id;
                ESP_LOGI(TAG, "save collection %d", (int)c);
                esp_err_t err = content_save_collection(c);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "save collection %d failed: %s",
                             (int)c, esp_err_to_name(err));
                }
                break;
            }
            default:
                ESP_LOGW(TAG, "unexpected msg kind %d", (int)msg.kind);
                break;
        }
    }
}

// --------------------------- public start ---------------------------

esp_err_t storage_start(void) {
    s_queue = xQueueCreate(STORAGE_QUEUE_DEPTH, sizeof(msg_t));
    if (!s_queue) {
        ESP_LOGE(TAG, "queue alloc failed");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = mount_sd();
    if (err != ESP_OK) {
        set_state(STORAGE_STATE_ERROR);
        return err;
    }

    err = ensure_dir(STORAGE_DIR);
    if (err != ESP_OK) {
        set_state(STORAGE_STATE_ERROR);
        return err;
    }
    // Music dir is where user-uploaded audio files live. Ensure it exists
    // so owners have an obvious place to drop files when the SD is
    // mounted on a PC, and so the indexer's opendir doesn't fail on boot.
    (void)ensure_dir(STORAGE_MOUNT_POINT "/music");

    // Subscribe BEFORE any mutator runs so seed-time save requests land
    // in our queue — the task we start at the end of this function will
    // drain them. content_init writes defaults directly, not via the bus,
    // so it's safe either way, but reindex + self_test below use mutators.
    bus_subscribe(MSG_STATE_SAVE_REQUEST, s_queue);

    // Load all JSON collections into RAM (creates empty defaults if missing).
    err = content_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "content_init: %s", esp_err_to_name(err));
        set_state(STORAGE_STATE_ERROR);
        return err;
    }

    // Reconcile tracks.json with whatever .mp3 files actually live under
    // /sdcard/music/.
    int added = 0, removed = 0;
    err = content_reindex_tracks(&added, &removed);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "reindex tracks: %s", esp_err_to_name(err));
    } else if (added || removed) {
        ESP_LOGI(TAG, "reindex: +%d -%d tracks", added, removed);
    } else {
        ESP_LOGI(TAG, "reindex: no changes");
    }

    set_state(STORAGE_STATE_READY);

    BaseType_t ok = xTaskCreatePinnedToCore(
        storage_task, "storage_task", STORAGE_TASK_STACK, NULL,
        STORAGE_TASK_PRIO, NULL, STORAGE_TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
