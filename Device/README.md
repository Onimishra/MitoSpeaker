# Device Bootstrap (PlatformIO + ESP-IDF)

## Target

- Board: `esp32-s3-devkitc-1`
- Framework: `espidf`

## Current Firmware Flow

1. Boot and load saved provisioning from NVS.
2. If missing, start SoftAP setup portal (`Mito-Setup`).
3. User submits `ssid`, `password`, and `claimCode` in the local web page.
4. Device saves values in NVS and joins Wi-Fi.
5. Device calls server check-in with claim code to finalize ownership.
6. Device continues periodic check-ins without claim code.

## Configuration

Update `MITO_SERVER_URL` in `[include/app_config.h](include/app_config.h)` to match your local server host.

## Build/Flash

Use PlatformIO CLI from `Device/`:

```bash
pio run
pio run -t upload
pio device monitor
```

