// pins.h — centralized GPIO assignments for the whole firmware.
//
// Change pins here, not inside individual modules. Keeps conflicts visible at
// a glance and makes the final hardware wiring a single file to review.
//
// ESP32-S3-DevKitC-1 constraints already accounted for:
//   - strapping pins (0, 3, 45, 46) avoided for digital I/O
//   - USB-JTAG (19, 20) reserved
//   - flash/PSRAM (26–32 / 33–37 on octal) reserved
//   - UART0 console (43, 44) reserved
#pragma once

// -------- LEDs (WS2812, RMT-driven) --------
// Two separate WS2812 strands, each on its own RMT channel.
//   - PIN_LEDS_DEBUG: DevKitC-1's on-board single WS2812. Used as a dev
//     heartbeat / error mirror; not user-facing.
//   - PIN_LEDS_RING: external 12-LED ring behind a diffuser, user-facing
//     (volume, track identity, web pulse, errors, boot preview).
#define PIN_LEDS_DEBUG           48
#define LEDS_DEBUG_COUNT          1
#define PIN_LEDS_RING            38
#define LEDS_RING_COUNT          12

// -------- SD card (SPI2 / HSPI) --------
#define PIN_SD_CS                10
#define PIN_SD_MOSI              11
#define PIN_SD_SCLK              12
#define PIN_SD_MISO              13

// -------- I2S audio (validated Apr 2026 during the speaker bring-up) --------
#define PIN_I2S_BCLK              5
#define PIN_I2S_LRC               6
#define PIN_I2S_DIN               7

// -------- Controls --------
// Momentary pushbuttons active-low with internal pull-up; wire pin to button
// to GND. Rotary encoder (EC11-style) uses two channels A/B plus its own
// integrated pushbutton.
#define PIN_BTN_NEXT              4
#define PIN_BTN_PREV             14
#define PIN_ENC_A                15
#define PIN_ENC_B                16
#define PIN_ENC_BTN              17

// -------- RFID reader (RC522, SPI3) --------
// Separate SPI bus from SD (SPI2) so they don't need runtime contention.
// RST is wired so firmware can do a hard reset of the RC522 at boot;
// soft-reset-only deployments can tie RST to 3V3 and set this to -1.
#define PIN_RFID_MISO            18
#define PIN_RFID_MOSI             8
#define PIN_RFID_SCLK            21
#define PIN_RFID_CS               9
#define PIN_RFID_RST              2

// -------- Pins to be claimed by later phases --------
// Power (Phase 6): KEY line to DFR1026.
