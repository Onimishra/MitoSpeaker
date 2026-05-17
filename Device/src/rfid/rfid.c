// rfid.c — minimal MFRC522 driver, tuned for low-power "is a card present?"
// polling.
//
// Replaces the abobija/rc522 dependency we used to pull in. That library is
// shaped for access-control readers — it spins a permanent FreeRTOS task that
// REQAs every 50 ms with the RF field nailed on. For our toy, card changes
// happen maybe a few times per minute at most and a 1–2 s latency is fine.
// So we poll at 1 Hz with the chip in soft-power-down (oscillator off, ~10 µA)
// between polls and the antenna fully disabled. Net average current on the
// RFID line drops from ~25 mA to ~0.3 mA — a ~100× reduction.
//
// Per-poll flow:
//   wake (clear PowerDown) → antenna on → REQA + anticollision/SELECT cascade
//   → antenna off → soft power-down
//
// The MFRC522 holds its register state across soft-power-down (only the
// oscillator stops), so we configure timer/CRC/Tx mode once at boot and don't
// re-init on every wake. Hard reset is done once via the RST pin to get out
// of any prior bad state.
//
// We assume one card on the reader at a time — true for a kids' toy. The
// anticollision implementation is the single-card-shortcut: we send NVB=0x70
// (all-bits-known) immediately, which avoids the bit-by-bit collision walk
// the standard requires for multi-card. If the user ever puts two cards on
// at once the response will be garbled and the poll returns "no card", which
// is fine — they take one off and the next poll picks up the survivor.
//
// Bus interface unchanged: MSG_RFID_CARD_INSERTED with UID + len,
// MSG_RFID_CARD_REMOVED on absence-debounce. Playback / web UI consumers
// don't need any changes.

#include "rfid.h"

#include "bus.h"
#include "messages.h"
#include "pins.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>

static const char *TAG = "rfid";

// --------------------------- MFRC522 registers ---------------------------
// 6-bit addresses, datasheet § 9. Only the ones we actually use are named.
#define REG_COMMAND        0x01
#define REG_COM_IRQ        0x04
#define REG_DIV_IRQ        0x05
#define REG_ERROR          0x06
#define REG_FIFO_DATA      0x09
#define REG_FIFO_LEVEL     0x0A
#define REG_CONTROL        0x0C
#define REG_BIT_FRAMING    0x0D
#define REG_COLL           0x0E
#define REG_MODE           0x11
#define REG_TX_CONTROL     0x14
#define REG_TX_ASK         0x15
#define REG_CRC_RESULT_L   0x22
#define REG_CRC_RESULT_H   0x21
#define REG_T_MODE         0x2A
#define REG_T_PRESCALER    0x2B
#define REG_T_RELOAD_H     0x2C
#define REG_T_RELOAD_L     0x2D
#define REG_VERSION        0x37

// Chip commands (low 4 bits of CommandReg).
#define CMD_IDLE           0x00
#define CMD_CALC_CRC       0x03
#define CMD_TRANSCEIVE     0x0C
#define CMD_SOFT_RESET     0x0F
#define BIT_POWER_DOWN     0x10   // CommandReg bit 4 (SoftPowerDown)

// PICC commands (sent over RF to the card).
#define PICC_REQA          0x26
#define PICC_SEL_CL1       0x93
#define PICC_SEL_CL2       0x95
#define PICC_SEL_CL3       0x97
#define PICC_CASCADE_TAG   0x88   // First UID byte of partial UID

// Antenna bits in TxControlReg.
#define ANTENNA_BITS       0x03   // Tx1RFEn | Tx2RFEn

// IRQ masks.
#define COM_IRQ_RX_IDLE    0x30   // RxIRq | IdleIRq — "transceive done"
#define COM_IRQ_TIMER      0x01   // TimerIRq — auto-timeout fired
#define DIV_IRQ_CRC        0x04   // CRCIRq — CRC calc finished

// --------------------------- tuning ---------------------------

// Poll cadence and absence debounce. At 1 Hz with MISS_THRESHOLD=2, worst
// case "removed" latency is ~2 s — well inside our 1-2 s comfort window.
// Bumping MISS_THRESHOLD to 1 would halve the latency but cause spurious
// removes when a kid wobbles a card near the edge of the field.
#define POLL_INTERVAL_MS    1000
#define MISS_THRESHOLD      2

// RF activation delay: ISO 14443-3 requires ~5 ms between field-on and the
// first command for the PICC to power up + sync.
#define ANTENNA_WARMUP_MS   5

#define TASK_STACK          4096
#define TASK_PRIO           4
#define TASK_CORE           1
#define SPI_CLOCK_HZ        5000000

// --------------------------- state ---------------------------

static spi_device_handle_t s_spi;
static bool                s_present;
static uint8_t             s_uid[10];
static uint8_t             s_uid_len;
static uint8_t             s_miss_count;

// --------------------------- SPI register access ---------------------------

// MFRC522 SPI address byte (datasheet § 8.1.2.3):
//   bit 7  = R/W   (1 = read, 0 = write)
//   bits 6-1 = 6-bit register address
//   bit 0  = 0 (reserved)
static inline uint8_t addr_byte(uint8_t reg, bool read) {
    return (read ? 0x80 : 0x00) | ((reg & 0x3F) << 1);
}

static void reg_write(uint8_t reg, uint8_t val) {
    uint8_t tx[2] = { addr_byte(reg, false), val };
    spi_transaction_t t = { .length = 16, .tx_buffer = tx };
    spi_device_transmit(s_spi, &t);
}

static uint8_t reg_read(uint8_t reg) {
    uint8_t tx[2] = { addr_byte(reg, true), 0x00 };
    uint8_t rx[2] = { 0, 0 };
    spi_transaction_t t = {
        .length    = 16,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    spi_device_transmit(s_spi, &t);
    return rx[1];
}

// Read N bytes from a register that auto-increments on repeated address
// clocks (FIFO_DATA). Per datasheet: send addr N times, then 0x00 to
// terminate; response starts on the second received byte.
static void reg_read_n(uint8_t reg, uint8_t *out, size_t n) {
    if (n == 0) return;
    uint8_t tx[17], rx[17];   // FIFO is 64 bytes; we never need more than 16
    if (n > sizeof(tx) - 1) n = sizeof(tx) - 1;
    uint8_t a = addr_byte(reg, true);
    for (size_t i = 0; i < n; i++) tx[i] = a;
    tx[n] = 0x00;
    spi_transaction_t t = {
        .length    = (n + 1) * 8,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    spi_device_transmit(s_spi, &t);
    memcpy(out, &rx[1], n);
}

static void reg_set_bits(uint8_t reg, uint8_t mask) {
    reg_write(reg, reg_read(reg) | mask);
}
static void reg_clear_bits(uint8_t reg, uint8_t mask) {
    reg_write(reg, reg_read(reg) & ~mask);
}

// --------------------------- chip control ---------------------------

static void hard_reset(void) {
    gpio_set_level(PIN_RFID_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(PIN_RFID_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));   // oscillator startup + chip ready
}

static esp_err_t soft_reset(void) {
    reg_write(REG_COMMAND, CMD_SOFT_RESET);
    // CommandReg auto-clears the SoftReset command (back to Idle) when done.
    // Datasheet § 8.6.2: "approximately 37.74 µs". Generous 50 ms ceiling.
    for (int i = 0; i < 50; i++) {
        vTaskDelay(pdMS_TO_TICKS(1));
        if ((reg_read(REG_COMMAND) & 0x0F) == CMD_IDLE) return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}

// One-time register setup that we expect to persist across all subsequent
// soft-power-down cycles (registers survive; only the oscillator stops).
static void chip_init_after_reset(void) {
    // Timer: prescaler 169 → ~25 kHz tick, reload 1000 → ~40 ms auto-timeout.
    // Drives the TimerIRq we poll in transceive() so a card-absent REQA
    // doesn't hang the loop. TAuto=1 → timer starts on Transceive cmd.
    reg_write(REG_T_MODE,      0x80);
    reg_write(REG_T_PRESCALER, 0xA9);
    reg_write(REG_T_RELOAD_H,  0x03);
    reg_write(REG_T_RELOAD_L,  0xE8);

    reg_write(REG_TX_ASK, 0x40);   // Force100ASK — required for Mifare
    reg_write(REG_MODE,   0x3D);   // CRC preset 0x6363 (ISO 14443-3 default)
}

static void antenna_on(void) {
    uint8_t v = reg_read(REG_TX_CONTROL);
    if ((v & ANTENNA_BITS) != ANTENNA_BITS) {
        reg_write(REG_TX_CONTROL, v | ANTENNA_BITS);
    }
}
static void antenna_off(void) {
    reg_clear_bits(REG_TX_CONTROL, ANTENNA_BITS);
}

// Setting PowerDown halts the internal oscillator. Critical: this is a
// read-modify-write, not a raw write of 0x10 — many MFRC522 clones (and
// the canonical miguelbalboa Arduino driver agrees) need the other bits
// in CommandReg (RcvOff in particular) preserved. Writing 0x10 directly
// puts the chip in an undefined state where SPI reg writes get silently
// dropped, and the chip never wakes back up. Lost an evening of soft_
// wakeup-timeout logs to this.
static void soft_power_down(void) {
    reg_set_bits(REG_COMMAND, BIT_POWER_DOWN);
}

// Wake by clearing the PowerDown bit, then poll CommandReg until the chip
// reports the bit cleared — that's our signal the oscillator is stable
// and ready to run commands. Datasheet quotes ~1024 oscillator cycles
// (~38 µs at 27.12 MHz) for crystal startup; we poll for up to 50 ms,
// way more than needed but generous for slow / cheap clones.
static esp_err_t soft_wakeup(void) {
    reg_clear_bits(REG_COMMAND, BIT_POWER_DOWN);
    for (int i = 0; i < 50; i++) {
        uint8_t cmd = reg_read(REG_COMMAND);
        if (!(cmd & BIT_POWER_DOWN)) return ESP_OK;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    // Diagnostic dump — distinguishes "SPI dead" from "wake never settles".
    ESP_LOGW(TAG, "wake timeout; CommandReg=0x%02X VersionReg=0x%02X",
             reg_read(REG_COMMAND), reg_read(REG_VERSION));
    return ESP_ERR_TIMEOUT;
}

// --------------------------- transceive ---------------------------

// Send PICC frame, wait for response or auto-timeout, copy FIFO into rx.
// Returns total received bits on success, or a negative error code:
//   -1 = timer fired (no card / no response)
//   -2 = chip-level error (parity, protocol, FIFO overflow)
//
// `tx_last_bits` (0..7) is the bit-count in the last tx byte — 7 for the
// short REQA frame, 0 (= "all 8 bits") for everything else.
static int transceive(const uint8_t *tx, size_t tx_len, uint8_t tx_last_bits,
                      uint8_t *rx, size_t rx_max) {
    reg_write(REG_COMMAND, CMD_IDLE);
    // ComIrqReg bit 7 = Set1: when 0, written 1-bits are CLEARED. So 0x7F
    // wipes all seven IRQ flag bits in one write.
    reg_write(REG_COM_IRQ,    0x7F);
    reg_write(REG_FIFO_LEVEL, 0x80);          // FlushBuffer

    for (size_t i = 0; i < tx_len; i++) reg_write(REG_FIFO_DATA, tx[i]);
    reg_write(REG_BIT_FRAMING, tx_last_bits & 0x07);

    reg_write(REG_COMMAND, CMD_TRANSCEIVE);
    reg_set_bits(REG_BIT_FRAMING, 0x80);      // StartSend = 1

    // Poll ComIrqReg for RxIRq/IdleIRq (success) or TimerIRq (timeout).
    // Hardware auto-timeout is ~40 ms; loop ceiling slightly above.
    uint8_t com_irq = 0;
    for (int i = 0; i < 60; i++) {
        com_irq = reg_read(REG_COM_IRQ);
        if (com_irq & COM_IRQ_RX_IDLE) break;
        if (com_irq & COM_IRQ_TIMER)   return -1;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    reg_clear_bits(REG_BIT_FRAMING, 0x80);    // StartSend = 0

    if (!(com_irq & COM_IRQ_RX_IDLE)) return -1;

    // ErrorReg: 0x01 ProtocolErr, 0x02 ParityErr, 0x10 BufferOvfl. CollErr
    // (0x08) we tolerate — for single-card sessions it shouldn't happen,
    // and if it does the partial UID is still useful.
    uint8_t err = reg_read(REG_ERROR);
    if (err & 0x13) return -2;

    uint8_t fifo_level = reg_read(REG_FIFO_LEVEL);
    if (fifo_level > rx_max) fifo_level = rx_max;
    if (fifo_level) reg_read_n(REG_FIFO_DATA, rx, fifo_level);

    uint8_t last_bits = reg_read(REG_CONTROL) & 0x07;
    return last_bits ? ((fifo_level - 1) * 8 + last_bits)
                     : (fifo_level * 8);
}

// --------------------------- CRC helper ---------------------------

static esp_err_t calc_crc(const uint8_t *data, size_t len, uint8_t *crc_out) {
    reg_write(REG_COMMAND,    CMD_IDLE);
    reg_write(REG_DIV_IRQ,    DIV_IRQ_CRC);   // clear CRCIRq
    reg_write(REG_FIFO_LEVEL, 0x80);
    for (size_t i = 0; i < len; i++) reg_write(REG_FIFO_DATA, data[i]);
    reg_write(REG_COMMAND, CMD_CALC_CRC);
    // CRC over ≤8 bytes finishes in <100 µs; budget 5 ms is safe.
    for (int i = 0; i < 5; i++) {
        if (reg_read(REG_DIV_IRQ) & DIV_IRQ_CRC) {
            crc_out[0] = reg_read(REG_CRC_RESULT_L);
            crc_out[1] = reg_read(REG_CRC_RESULT_H);
            reg_write(REG_COMMAND, CMD_IDLE);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return ESP_ERR_TIMEOUT;
}

// --------------------------- PICC operations ---------------------------

static esp_err_t picc_reqa(uint8_t *atqa) {
    reg_clear_bits(REG_COLL, 0x80);   // ValuesAfterColl = 0
    uint8_t cmd = PICC_REQA;
    int got = transceive(&cmd, 1, 7, atqa, 2);
    return (got == 16) ? ESP_OK : ESP_FAIL;   // ATQA is exactly 2 bytes
}

// Single-card anticollision + select for one cascade level. On success
// writes the 4 UID bytes for this level into uid_out and the SAK into
// sak_out. Caller stitches cascades together via the cascade-tag rule.
static esp_err_t picc_anticoll_select(uint8_t sel_cmd,
                                      uint8_t *uid_out, uint8_t *sak_out) {
    // Phase 1 — anticollision request returns UID bytes + BCC.
    uint8_t tx[9] = { sel_cmd, 0x20 };
    uint8_t rx[5];
    int got = transceive(tx, 2, 0, rx, sizeof(rx));
    if (got != 40) return ESP_FAIL;
    if ((rx[0] ^ rx[1] ^ rx[2] ^ rx[3]) != rx[4]) return ESP_FAIL;
    memcpy(uid_out, rx, 4);

    // Phase 2 — SELECT with the full UID and a CRC_A, response is SAK + CRC.
    tx[0] = sel_cmd;
    tx[1] = 0x70;                       // NVB: 7 bytes valid (incl. SEL/NVB)
    memcpy(&tx[2], rx, 5);              // UID + BCC
    if (calc_crc(tx, 7, &tx[7]) != ESP_OK) return ESP_FAIL;
    uint8_t resp[3];                    // SAK + 2 bytes CRC
    got = transceive(tx, 9, 0, resp, sizeof(resp));
    if (got != 24) return ESP_FAIL;
    *sak_out = resp[0];
    return ESP_OK;
}

// Walk the UID cascade levels (1..3) until the SAK has the cascade bit
// clear. UIDs come in 4, 7, or 10 bytes — covers Classic 1K, Ultralight,
// DESFire, etc.
static esp_err_t picc_read_uid(uint8_t *uid_out, uint8_t *uid_len_out) {
    uint8_t atqa[2];
    if (picc_reqa(atqa) != ESP_OK) return ESP_FAIL;

    static const uint8_t SEL_CMDS[3] = { PICC_SEL_CL1, PICC_SEL_CL2, PICC_SEL_CL3 };
    uint8_t uid[10];
    uint8_t len = 0;

    for (int level = 0; level < 3; level++) {
        uint8_t cl_uid[4], sak;
        if (picc_anticoll_select(SEL_CMDS[level], cl_uid, &sak) != ESP_OK) {
            return ESP_FAIL;
        }
        // Cascade tag (0x88) at uid[0] means this level's UID is a partial,
        // strip the tag and keep the remaining 3 bytes.
        if (cl_uid[0] == PICC_CASCADE_TAG) {
            if (len + 3 > sizeof(uid)) return ESP_FAIL;
            memcpy(&uid[len], &cl_uid[1], 3);
            len += 3;
        } else {
            if (len + 4 > sizeof(uid)) return ESP_FAIL;
            memcpy(&uid[len], cl_uid, 4);
            len += 4;
        }
        // SAK bit 2 = "UID complete" inverted: clear means complete.
        if (!(sak & 0x04)) {
            memcpy(uid_out, uid, len);
            *uid_len_out = len;
            return ESP_OK;
        }
    }
    return ESP_FAIL;   // unreachable for compliant cards
}

// --------------------------- poll cycle ---------------------------

// One full wake → read → power-down cycle. On success writes uid/uid_len.
// On any failure the chip is still returned to power-down.
static esp_err_t do_one_poll(uint8_t *uid, uint8_t *uid_len) {
    esp_err_t r = soft_wakeup();
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "soft_wakeup timeout");
        // Try to leave the chip in a sane state regardless.
        soft_power_down();
        return r;
    }
    antenna_on();
    vTaskDelay(pdMS_TO_TICKS(ANTENNA_WARMUP_MS));

    r = picc_read_uid(uid, uid_len);

    antenna_off();
    soft_power_down();
    return r;
}

// --------------------------- event emission ---------------------------

static void emit_inserted(const uint8_t *uid, uint8_t len) {
    char buf[10 * 3 + 1] = {0};
    size_t off = 0;
    for (uint8_t i = 0; i < len && off + 3 < sizeof(buf); i++) {
        off += snprintf(buf + off, sizeof(buf) - off,
                        i == 0 ? "%02X" : ":%02X", uid[i]);
    }
    ESP_LOGI(TAG, "card inserted uid=%s len=%u", buf, len);
    msg_t m = { .kind = MSG_RFID_CARD_INSERTED };
    m.payload.card.len = len;
    memcpy(m.payload.card.uid, uid, len);
    bus_publish(&m);
}

static void emit_removed(void) {
    ESP_LOGI(TAG, "card removed");
    msg_t m = { .kind = MSG_RFID_CARD_REMOVED };
    bus_publish(&m);
}

// --------------------------- task body ---------------------------

static void rfid_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "task started; polling every %d ms", POLL_INTERVAL_MS);
    for (;;) {
        uint8_t uid[10];
        uint8_t uid_len = 0;

        if (do_one_poll(uid, &uid_len) == ESP_OK) {
            s_miss_count = 0;
            bool changed = !s_present
                        || s_uid_len != uid_len
                        || memcmp(s_uid, uid, uid_len) != 0;
            if (changed) {
                // Mid-window swap (one card whipped off and another placed
                // before the next poll) → fire REMOVED then INSERTED. Rare
                // but plausible with a fast-handed kid.
                if (s_present) emit_removed();
                memcpy(s_uid, uid, uid_len);
                s_uid_len = uid_len;
                s_present = true;
                emit_inserted(uid, uid_len);
            }
        } else if (s_present) {
            if (++s_miss_count >= MISS_THRESHOLD) {
                emit_removed();
                s_present    = false;
                s_uid_len    = 0;
                s_miss_count = 0;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));
    }
}

// --------------------------- public start ---------------------------

esp_err_t rfid_start(void) {
    // RST pin as a plain GPIO output. Held high during normal operation;
    // pulsed low once at boot for a clean hard reset (handles the case
    // where the chip was in some weird state after a brownout).
    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << PIN_RFID_RST,
        .mode         = GPIO_MODE_OUTPUT,
    };
    esp_err_t err = gpio_config(&rst_cfg);
    if (err != ESP_OK) return err;
    gpio_set_level(PIN_RFID_RST, 1);

    spi_bus_config_t bus_cfg = {
        .mosi_io_num     = PIN_RFID_MOSI,
        .miso_io_num     = PIN_RFID_MISO,
        .sclk_io_num     = PIN_RFID_SCLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 32,
    };
    err = spi_bus_initialize(SPI3_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = SPI_CLOCK_HZ,
        .mode           = 0,
        .spics_io_num   = PIN_RFID_CS,
        .queue_size     = 4,
    };
    err = spi_bus_add_device(SPI3_HOST, &dev_cfg, &s_spi);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device: %s", esp_err_to_name(err));
        return err;
    }

    hard_reset();
    if (soft_reset() != ESP_OK) {
        ESP_LOGE(TAG, "soft_reset timeout — wiring? chip absent?");
        return ESP_FAIL;
    }
    uint8_t ver = reg_read(REG_VERSION);
    if (ver == 0x00 || ver == 0xFF) {
        ESP_LOGE(TAG, "VersionReg=0x%02X — chip not responding", ver);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "MFRC522 detected, VersionReg=0x%02X", ver);

    chip_init_after_reset();
    antenna_off();
    soft_power_down();

    BaseType_t ok = xTaskCreatePinnedToCore(
        rfid_task, "rfid_task", TASK_STACK, NULL, TASK_PRIO, NULL, TASK_CORE);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
