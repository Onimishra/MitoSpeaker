# Device BOM (Working Baseline)

This BOM is the current working reference for firmware and hardware assumptions.

## Core Modules

- ESP32-S3 development board (generic, low-cost)
- DFR1026-style 1S lithium charge/discharge module (5V class output, KEY-controlled behavior)
- 1S LiPo battery (recommended 2000-3000 mAh, protected)
- RC522 RFID module (SPI)
- MAX98357A I2S amplifier module
- 4 ohm 3W speaker
- microSD SPI breakout (3.3V-native, passive-style board)
- microSD card (8-32GB, Class 10)

## User Input Components

- 1x momentary pushbutton (main user/action button)
- 1x momentary pushbutton (optional dedicated power/action role)
- 1x rotary encoder with push switch (EC11/KY-040 style) for volume/navigation

## Power and Signal Support Parts

- Resistors:
  - 220k ohm (x10)
  - 100k ohm (x10)
  - 10k ohm (x20)
  - 1k ohm (x10)
- Capacitors:
  - 100nF ceramic (x10)
  - 10uF ceramic (x10)
  - 220uF electrolytic >= 6.3V (x4)
  - 470uF electrolytic >= 6.3V (x2)
- Small signal components:
  - 1N4148 diodes (x4)
  - 2N3904 NPN transistors (x4)

## Wiring / Assembly

- JST-PH 2.0 pigtails/adapters (x4)
- Dupont jumper kit
- 2.54mm header pin kit
- Hookup wire + heatshrink
- Perfboard or prototype board
- USB-C cable (data/power)
- Enclosure + mounting hardware

## Notes / Open Hardware Decisions

- Display is intentionally omitted for v1.
- Cellular module is postponed for cost and power reasons.
- Confirm final rotary encoder part number before enclosure design.
- Validate exact behavior of chosen DFR1026-style board revision (KEY logic and charge/discharge transition behavior).

