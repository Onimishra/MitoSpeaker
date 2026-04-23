# Device — firmware + wiring

Local-first, DIY audio player for kids. Inspired by Yoto, but no cloud,
no app, no external service. Hardware is hobbyist-reprintable; firmware
follows an actor-per-subsystem pattern on FreeRTOS — see
[`ARCHITECTURE.md`](ARCHITECTURE.md) and the product spec in
[`AGENTS.md`](AGENTS.md).

## Target

- Board: `esp32-s3-devkitc-1` (ESP32-S3 N8, 8 MB flash, no PSRAM)
- Framework: ESP-IDF 5.5 via PlatformIO
- Parts list: [`BOM.md`](BOM.md)

## Pin map

Ground truth is [`include/pins.h`](include/pins.h) — this table mirrors
it. If the two ever disagree, pins.h wins; update the table.

| GPIO | Signal           | Direction | Peripheral               | Notes                                              |
| ---: | ---------------- | --------- | ------------------------ | -------------------------------------------------- |
|    1 | BATTERY_ADC      | in  (ADC) | ADC1_CH0                 | Reserved — needs external divider, not yet wired   |
|    2 | RFID_RST         | out       | RC522                    | Can tie to 3V3 and set pin to -1 for soft reset    |
|    4 | BTN_NEXT         | in  (PU)  | Button                   | Active-low, to GND                                 |
|    5 | I2S_BCLK         | out       | MAX98357A                | Validated Apr 2026 during speaker bring-up         |
|    6 | I2S_LRC          | out       | MAX98357A                |                                                    |
|    7 | I2S_DIN          | out       | MAX98357A                |                                                    |
|    8 | RFID_MOSI        | out       | RC522 (SPI3)             |                                                    |
|    9 | RFID_CS          | out       | RC522 (SPI3)             |                                                    |
|   10 | SD_CS            | out       | microSD (SPI2)           |                                                    |
|   11 | SD_MOSI          | out       | microSD (SPI2)           |                                                    |
|   12 | SD_SCLK          | out       | microSD (SPI2)           |                                                    |
|   13 | SD_MISO          | in        | microSD (SPI2)           |                                                    |
|   14 | BTN_PREV         | in  (PU)  | Button                   | Active-low, to GND                                 |
|   15 | ENC_A            | in        | EC11 encoder A           |                                                    |
|   16 | ENC_B            | in        | EC11 encoder B           |                                                    |
|   17 | ENC_BTN          | in  (PU)  | EC11 push-switch         | Active-low, to GND. **Also wired in parallel to DFR `KEY`** — pressing the encoder on a fully-off device grounds KEY → DFR enables Vout → ESP cold-boots. See "Power model" below. |
|   18 | RFID_MISO        | in        | RC522 (SPI3)             |                                                    |
|   21 | RFID_SCLK        | out       | RC522 (SPI3)             |                                                    |
|   38 | LEDS_RING        | out       | WS2812B ring (12 LEDs)   | **Power the ring from ESP 5V, not the amp rail**   |
|   47 | POWER_KEY        | OD out    | DFR1026 KEY              | **Open-drain** (firmware + encoder both pull LOW independently; DFR has internal pull-up). 100 ms keep-alive pulse every 20 s keeps the DFR from hitting its idle auto-off. |
|   48 | LEDS_DEBUG       | out       | On-board WS2812          | Dev heartbeat / error mirror                       |

Reserved / don't touch: **0, 3, 45, 46** (strapping) · **19, 20**
(USB-JTAG) · **26–32** (internal flash) · **33–37** (PSRAM pads on octal
parts) · **43, 44** (UART0 console).

## Wiring diagram

```
                          ESP32-S3-DevKitC-1
                       ┌──────────────────────┐
   BTN_NEXT    GPIO  4 ┤                      ├ GPIO 17 ── ENC_BTN ─┐
   I2S_BCLK    GPIO  5 ┤                      ├ GPIO 16   ENC_B     │ (SW pin also
   I2S_LRC     GPIO  6 ┤                      ├ GPIO 15   ENC_A     │  lands on DFR
   I2S_DIN     GPIO  7 ┤                      ├ GPIO 14   BTN_PREV  │  KEY — see
   RFID_MOSI   GPIO  8 ┤                      ├ GPIO 13   SD_MISO   │  note below)
   RFID_CS     GPIO  9 ┤                      ├ GPIO 12   SD_SCLK   │
   SD_CS       GPIO 10 ┤                      ├ GPIO 11   SD_MOSI   │
   RFID_RST    GPIO  2 ┤                      ├ GPIO 21   RFID_SCLK │
   BATT_ADC    GPIO  1 ┤                      ├ GPIO 18   RFID_MISO │
                       │                      │                     │
   POWER_KEY   GPIO 47 ┼──────── (open-drain, │                     │
                       │   to DFR KEY, in ────┼─── DFR KEY ─────────┤
                       │   parallel with ENC) │                     │
                       │                      ├ GPIO 38   LEDS_RING │
                       │    GPIO 48 = on-board LED                  │
                       └──────────────────────┘                     │
                                                                    │
                              GND ──────────────── encoder common ──┘
                              (pressing encoder grounds ENC_BTN + KEY simultaneously)

   MAX98357A  ──── I2S bus (BCLK/LRC/DIN) + GND + 5V (see power note)
   microSD    ──── SPI2  (CS/MOSI/SCLK/MISO) + GND + 3V3
   RC522      ──── SPI3  (CS/MOSI/SCLK/MISO/RST) + GND + 3V3
   WS2812 ring ─── DATA on GPIO 38 + GND + 5V  (ESP 5V, NOT amp rail)
   Buttons    ──── each pin to GND through the switch (internal pull-up)
   Encoder    ──── A/B to GPIO 15/16, SW to BOTH GPIO 17 AND DFR KEY, common to GND
   DFR1026    ──── KEY pad to GPIO 47 (open-drain) AND encoder SW,
                   5V OUT to ESP VIN + amp rail (split)
```

### Encoder ↔ KEY parallel wire

The encoder's SW pin lands on two places at once: GPIO 17 (firmware reads it
for play/pause, hold gestures, chord detection) and DFR1026's `KEY` pad
(DFR's own "power button" input). Four behaviours from this one wire:

- **Device fully off + battery**: DFR has cut its rail, ESP32 is unpowered.
  Encoder press grounds KEY → DFR enables Vout → ESP cold-boots. Encoder is
  the power button.
- **Device in deep sleep + any power**: ESP32 deep-sleep with EXT0 wake on
  GPIO 17. Encoder press grounds GPIO 17 → ESP wakes (cold-boot on S3).
- **Device running + firmware pulses KEY every 20 s**: a short-press from
  firmware (GPIO 47 open-drain, 100 ms low) resets the DFR's 35 s idle
  auto-off. GPIO 47 is open-drain specifically so it can pull KEY low
  *without* fighting the encoder switch — if the user happens to press the
  encoder during a firmware pulse, both just pull the same line low.
- **Graceful shutdown**: firmware enters deep sleep, stops pulsing KEY.
  On battery the DFR auto-cuts ~35 s later. On USB-C the rail stays up and
  encoder wake works indefinitely.

GPIO 47 MUST be open-drain (`GPIO_MODE_OUTPUT_OD`). Push-pull driving HIGH
while the encoder is simultaneously grounding KEY would short the output
driver to GND through the switch.

### Power rails (important)

Three issues caught during bring-up, worth burning into the wiring plan:

1. **MAX98357A crackle**: sharing a 5 V rail with the ESP32 couples
   switching noise into the audio amp. Phone-charger A/B test showed
   clean audio on a separate supply. Production path: the DFR1026 power
   board splits ESP and amp rails; until then, powering the amp from a
   USB charger eliminates the crackle.
2. **WS2812 data-line noise**: the ring's 800 kHz data stream on the
   amp's rail also caused audible crackle. Rule: **ring powered from
   ESP 5V, not the amp rail**, regardless of how the amp itself is
   powered.
3. **DFR1026 KEY is disabled while charging.** Per the vendor spec,
   short-press / long-press on KEY do nothing when USB-C is plugged in
   and the DFR is in charging mode. This is why firmware uses ESP32
   deep sleep as the "off" state rather than relying on the DFR's
   long-press-to-off — with USB attached, that path wouldn't fire.

## Build / flash

```bash
pio run                 # build
pio run -t upload       # flash over USB-C (native USB-JTAG-Serial)
pio device monitor      # serial log — 115200 8N1
```

First 3 s of boot are a deliberate `vTaskDelay` in `app_main` to let the
USB-CDC port re-enumerate before the interesting logs start. Removed
before shipping — once that's gone, cold boot from deep-sleep wake to
user-visible ring animation is ~800 ms (effectively instant, UX-wise).

## Where to look

- [`AGENTS.md`](AGENTS.md) — product spec: controls, LED ring behavior,
  content model, web-management mode, persistence rules.
- [`ARCHITECTURE.md`](ARCHITECTURE.md) — actor pattern, message bus,
  startup order, persistence model.
- [`PLAN.md`](PLAN.md) — phase-by-phase status ledger.
- [`BOM.md`](BOM.md) — parts list.
- [`webui/README.md`](webui/README.md) — static web-UI source + local dev.
