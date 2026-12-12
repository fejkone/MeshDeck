# MeshDeck

[![Web Flasher](https://img.shields.io/badge/⚡_Install_via_Web_Flasher-Chrome_%2F_Edge-2196F3?style=for-the-badge)](https://fejkone.github.io/MeshDeck/)
[![Latest Release](https://img.shields.io/github/v/release/fejkone/MeshDeck?style=for-the-badge&color=00BCD4)](https://github.com/fejkone/MeshDeck/releases)

**Standalone touchscreen desktop & field companion for [MeshCore](https://github.com/meshcore-dev/MeshCore) LoRa radios**, built natively in **ESP-IDF 6.0** & **LVGL 8.4** for the **RockBase NM-CYD-C5** (`ESP32-C5` 2.8" Cheap Yellow Display).

Connects wirelessly to any **MeshCore Companion Radio** (e.g. Heltec V3/V4, RAK4631, T-Beam) over **BLE** or **Wi-Fi TCP (port 5000)** — turning an inexpensive ESP32 display into an always-on desk or portable chat station without tying up your smartphone.

---

## Gallery

| Live Feed (`All`) | Channels Overview (`Chats`) |
| :---: | :---: |
| ![Live Feed](docs/live-feed.jpg) | ![Chats Overview](docs/chats-overview.jpg) |
| **Quick Reply & QWERTY Keyboard** | **Desk Clock Standby (`15%` dim)** |
| ![Reply & Keyboard](docs/reply-keyboard.jpg) | ![Desk Clock Standby](docs/desk-clock.jpg) |

---

## Features (v1.1.1)

- **Dual Wireless Transport (switchable on-device in `CFG` or via hardware `BOOT` button):**
  - **BLE Companion (NimBLE Central):** Connects directly to MeshCore Companion BLE (`6E400001-...` Nordic UART Service) with an **interactive on-screen 6-digit dynamic PIN keypad** and persistent **NVS bonding** (pair once, auto-reconnect after reboot without re-entering the PIN).
  - **Wi-Fi TCP (`port 5000`):** Connects over LAN to MeshCore Companion Wi-Fi with automatic dead-peer detection (`SO_KEEPALIVE` + 20 s RX heartbeat watchdog), non-blocking reconnect backoff (`4 s → 8 s → 12 s → 15 s`) so the UI stays 100% responsive out of Wi-Fi range, and an async **Captive Portal DNS** (`MeshDeck-Setup` → `http://192.168.4.1`) that auto-opens on Android & iOS.
- **Field-Ready Hardware Shortcuts (`BOOT` button on `IO28`):**
  - **Short press `BOOT`:** Wake display / open or close **`CFG`** Settings.
  - **Long press `BOOT` (~1.5 s):** Instant **`Wi-Fi TCP ↔ BLE`** mode switch + reboot (works even without touching the screen!).
  - Tapping anywhere on the top status bar also opens **`CFG`**.
- **Android-Style `Chats` & `Nodes` Interface:**
  - Automatically syncs up to **24 channel slots** (`Public`, `#hashtags`, private channels) with color-coded badges, single-channel filtered views, and unread counters.
  - **`Nodes` (Contacts) tab** with pagination (up to 64 nodes), type filters (`★ Favs` / `All` / `Chat` / `Rep`), MeshCore favorite sync (`★`) + local star persistence on microSD, and **one-tap Direct Messages (DM)** to any contact.
- **Persistent microSD History:**
  - Automatically stores the last **80 messages** (`/sdcard/meshdeck/history.dat`), synced channel names (`/sdcard/meshdeck/chans.dat`), local favorites (`/sdcard/meshdeck/favs.dat`), and a plain-text archive (`/sdcard/meshdeck/chat.log`) in a dedicated `/sdcard/meshdeck/` folder (keeping M5Launcher's root `.bin` list clean). Survives reboots and screen rotations.
- **Desk-Friendly Display & Night Modes:**
  - **4-way one-tap screen rotation** (Landscape R/L, Portrait Down/Up) with synced XPT2046 touch mapping and DMA-synchronized shared SPI2 bus.
  - **PWM backlight control** (`100%` / `60%` / `25%`), **48 px Desk Clock standby** (`15%` dim), and **Full Screen-Off mode (`0%` backlight)** — wakes instantly on touch, `BOOT` button, or any incoming message!
  - **RTC clock sync** straight from your MeshCore radio (`HH:MM` timestamps on every message, configurable UTC offset).
- **Bilingual UI (EN / PL) & UTF-8 Fonts:**
  - Instant live language switch (**`EN` / `PL`**) in `CFG` & Web Portal without rebooting.
  - Custom anti-aliased `Segoe UI` fonts with full Polish & Central-European diacritics (`ą ć ę ł ń ó ś ź ż`) and clean filtering of unsupported 4-byte emojis.
- **Hardware Desk Alerts & Replies:**
  - **WS2812 RGB LED** status & pulse notifications (cyan for channel, magenta for DM) + **speaker** tone chimes (toggleable independently).
  - Quick replies + on-screen QWERTY keyboard targeting any synced channel or DM contact; Flood Advert safely tucked inside `CFG`.

---

## Supported Hardware

Currently configured for **RockBase IoT NM-CYD-C5 v1.0** (`ESP32-C5-WROOM-1-N16R8`, 16 MB Flash, 8 MB Quad PSRAM):

| Peripheral | Interface | GPIO Pin(s) |
|---|---|---|
| SPI Bus (shared) | `SPI2_HOST` | `SCK=IO6`, `MOSI=IO7`, `MISO=IO2` |
| 2.8" ST7789 TFT (240×320) | SPI + LEDC PWM | `CS=IO23`, `DC=IO24`, `BL=IO25` |
| XPT2046 Resistive Touch | SPI + IRQ | `CS=IO1`, `IRQ=IO3` |
| microSD Card Slot | SDSPI | `CS=IO10` |
| WS2812 RGB LED | RMT | `IO27` |
| SC8002B Speaker Amp | LEDC PWM | `IO26` |
| `BOOT` Button | GPIO Input (Pull-Up) | `IO28` |

> Porting to other ESP32 / ESP32-S3 / ESP32-C5 CYD boards only requires updating pin definitions in `main/app_config.h`.

---

## Quick Install

### Option A: One-Click Web Flasher (Easiest — No Software Needed!)
1. Plug your **NM-CYD-C5** into your computer using the **`USB-UART`** port.
2. Open the **[MeshDeck Web Flasher](https://fejkone.github.io/MeshDeck/)** in **Google Chrome** or **Microsoft Edge**.
3. Click **`Install MeshDeck v1.1.1`**, select the `CH340` serial port, and wait ~20 seconds. Done!

### Option B: M5Launcher (Recommended for Multi-Boot)
1. Download `MeshDeck_v1.1_NM-CYD-C5.bin` from [GitHub Releases](https://github.com/fejkone/MeshDeck/releases) (or [releases/MeshDeck_v1.1_NM-CYD-C5.bin](releases/MeshDeck_v1.1_NM-CYD-C5.bin)).
2. Copy it to the root of your microSD card (or upload via M5Launcher `WebUI`).
3. In **M5Launcher**, open **`SD`** → select `MeshDeck_v1.1_NM-CYD-C5.bin` → **`Install`**.

### Option C: Build & Flash from Source (Developers — ESP-IDF v6.0+)
```bash
git clone https://github.com/fejkone/MeshDeck.git
cd MeshDeck
idf.py set-target esp32c5
idf.py build
# Replace <PORT> with your board's USB-UART port (e.g. COM5 on Windows, /dev/ttyUSB0 on Linux, /dev/cu.usbserial-* on macOS)
idf.py -p <PORT> -b 460800 flash monitor
```

---

## First-Time Setup

- **BLE Mode (default):** Open **`CFG`** (or press `BOOT`) → **`Scan BLE`** → tap your MeshCore radio → enter the 6-digit PIN shown on your radio's screen and tap **`PAIR (OK)`**. Bonding keys are saved in NVS for automatic reconnects.
- **Wi-Fi TCP Mode:** Open **`CFG`** → **`Web Setup AP`** → connect your phone/PC to the open Wi-Fi **`MeshDeck-Setup`** (captive portal opens automatically, or browse to `http://192.168.4.1`) → enter your Wi-Fi credentials, MeshCore Wi-Fi Companion IP (port `5000`), timezone, and language → **Save & Reboot**.
- **Switching Home Wi-Fi ↔ Field BLE:** Either open **`CFG`** and tap **`Mode: BLE` / `Mode: Wi-Fi TCP`**, or simply **hold the physical `BOOT` button for 1.5 s**!

---

## Szybki start (PL)

1. **Najprościej (1 klik w przeglądarce):** podłącz płytkę do portu `USB-UART`, otwórz **[MeshDeck Web Flasher](https://fejkone.github.io/MeshDeck/)** w Chrome/Edge i kliknij **`Install MeshDeck v1.1.1`**. *(Jeśli używasz **M5Launchera**, pobierz sam plik `MeshDeck_v1.1_NM-CYD-C5.bin` z Releases i wgraj go z karty microSD.)*
2. Kliknij **`CFG`** (lub krótko przycisk **`BOOT`**) → zielony przycisk **`EN`** w górnym pasku, aby od razu przełączyć interfejs na język **polski (`PL`)**.
3. Wybierz tryb **BLE** (skanuj i wpisz 6-cyfrowy PIN z ekranu Helteca) lub **Wi-Fi TCP** (`Web Setup AP` → sieć `MeshDeck-Setup`).
4. W terenie wystarczy **przytrzymać przycisk `BOOT` przez ~1,5 s**, aby błyskawicznie przełączyć się między **Wi-Fi TCP** a **BLE**.

---

## License

Licensed under the [MIT License](LICENSE).
