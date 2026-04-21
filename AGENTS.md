# AGENTS.md — Mito

## Project Summary

Mito is a **local-first, DIY-friendly audio player for kids**. It plays music, audiobooks, and bedtime stories from a local SD card, each playlist triggered by a physical RFID/NFC card. Inspired by products like Yoto, but designed to be **reprinted and rebuilt by hobbyists**, not sold as a commercial competitor.

Everything runs on the device itself. There is no companion app, no cloud service, no external account system, no pairing flow.

## Core Principles

1. **Local-first, zero-cloud.** No server, no app, no external API. The device is the entire system.
2. **Owner-managed on-device.** All content and configuration is managed either by plugging the device into a PC (USB mass storage) or through the device's own embedded web UI (local Wi-Fi AP).
3. **Kid-friendly UX.** Physical buttons, RFID cards, visual feedback via LED ring. No screens, no pairing, no accounts.
4. **Reproducible hardware.** BOM is documented in `Device/BOM.md`; enclosure STL files live alongside firmware.

## Directory Layout

- `Device/` — ESP32-S3 firmware. This is the entire product.
- `Server/`, `App/`, `Web/` — **Deprecated.** Remnants of a previous cloud-oriented product vision (ownership/claim flow, sync, companion app). Safe to delete on a cleanup pass; kept around for now only in case any code or docs are worth salvaging.

## Near-Term Direction

The embedded web UI is the priority, because it's the only path for both content upload *and* playlist/card association. USB mass storage is a secondary content-loading path that can follow once the on-SD file and DB layout is stable.
