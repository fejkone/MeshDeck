# Changelog

## v1.1.1 — 2026-12-12 (Field Reliability Update)
- **Non-blocking Wi-Fi reconnect backoff (`4s → 8s → 12s → 15s`):** Eliminates CPU starvation and UI freezes on single-core ESP32-C5 when outside saved Wi-Fi range.
- **Auto-pause Wi-Fi retries in `CFG`:** Opening Settings immediately pauses background Wi-Fi scans/retries so switching to BLE or editing settings is always instant.
- **SPI2 DMA synchronization:** `lvgl_flush_cb` now waits for DMA completion before releasing the shared SPI2 mutex, preventing display/touch bus collisions during frequent status updates.
- **Async `Web Setup AP`:** Captive portal Wi-Fi scanning moved to a background worker task so LVGL never freezes when opening Web Setup.
- **Hardware `BOOT` button (`IO28`) shortcuts:** Short press wakes screen / toggles `CFG`; long press (~1.5 s) toggles **`Wi-Fi TCP ↔ BLE`** and reboots immediately.
- **Tappable top status bar** + enlarged `CFG` button (`46×26`) for easier resistive touch access.
- Disabled Wi-Fi STA modem sleep (`WIFI_PS_NONE`) to eliminate `wifi:m f null` warnings.

## v1.1.0 — 2026-12-10
- Initial public release for **RockBase NM-CYD-C5** (`ESP32-C5` 2.8" 320×240).
- Dual BLE (NimBLE Central + dynamic 6-digit PIN + NVS bonding) and Wi-Fi TCP (port 5000 + Captive Portal DNS).
- Bilingual EN/PL live UI, 4-way screen rotation, PWM backlight + Desk Clock / Screen-Off modes, up to 24 channels, paginated `Nodes` with favorites (`★`), and persistent `/sdcard/meshdeck/` history.
