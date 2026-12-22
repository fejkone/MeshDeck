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

## Features (v1.3.0)

- **Dual Wireless Transport (switchable on-device in `CFG` or via hardware `BOOT` button):**
  - **BLE Companion (NimBLE Central):** Connects directly to MeshCore Companion BLE (`6E400001-...` Nordic UART Service) with an **interactive on-screen 6-digit dynamic PIN keypad** and persistent **NVS bonding** (pair once, auto-reconnect after reboot without re-entering the PIN).
  - **Wi-Fi TCP (`port 5000`):** Connects over LAN to MeshCore Companion Wi-Fi with automatic dead-peer detection (`SO_KEEPALIVE` + 20 s RX heartbeat watchdog), non-blocking reconnect backoff (`4 s → 8 s → 12 s → 15 s`) so the UI stays 100% responsive out of Wi-Fi range, and an async **Captive Portal DNS** (`MeshDeck-Setup` → `http://192.168.4.1`) that auto-opens on Android & iOS.
- **MeshCore v1.14+ Path Hash Modes (`1B / 2B / 3B`) & Per-Channel Regions (Flood Scopes):**
  - **Path Hash Size (`1B / 2B / 3B`):** Reads the radio's active path hash mode via `RESP_DEVICE_INFO` (v10+) and lets you switch **`Hash:1B / 2B / 3B`** live in `CFG` (sent directly to the radio via `CMD_SET_PATH_HASH_MODE`).
  - **Per-Channel Regions (Flood Scopes):** Assign a region per channel right in the `Reply` header (`Global`, `#europe`, `#pl`, `#pl-ds`, `#wro`, `#zachod`, plus any radio default scope auto-detected via `CMD_GET_DEFAULT_FLOOD_SCOPE`). Before each channel transmission, MeshDeck computes the `SHA-256` TransportKey and sends `CMD_SET_FLOOD_SCOPE_KEY` automatically. Per-channel assignments are persisted on microSD (`/sdcard/meshdeck/ch_regions.dat`).
  - **Customizable Region List:** Edit your own comma-separated regions anytime via the **Web Setup Portal (`192.168.4.1`)** or by placing a plain-text **`/sdcard/meshdeck/regions.txt`** file on your microSD card (see [Customization](#custom-regions--quick-replies-web-portal-or-microsd) below).
- **Per-Contact DM Threads, Delivery Confirmations (`ACK`) & Hop Counts:**
  - **Per-contact Direct Message threads:** The `DM` tab lists individual conversations with per-contact unread badges, last message previews, and dedicated conversation views (`< DM | Contact`).
  - **Real DM delivery status (`ACK`):** Outgoing DMs display a dedicated color-coded delivery footer: amber `Sending... (waiting ACK)` → green `Delivered [ACK] (340ms)` (via MeshCore's `PUSH_SEND_CONFIRMED` with round-trip time + confirmation chime) or red `Not delivered / No ACK` on radio error/timeout.
  - **Mesh hop count on every incoming message:** Clean compact hop indicator (`0h`, `1h`, `4h`) decoded from MeshCore's `path_len` right in the message header (while SNR remains tracked in `Radio & Info` and `chat.log`).
- **3 Desk Clock Faces (72 px Bold & Analog) + Automatic NTP Clock Sync:**
  - **3 selectable standby clock faces** in `CFG`: **Big Digital (`72 px` bold `HH:MM`)**, **Digital + Seconds (`72 px` + live `:SS`)**, and **Analog Watch Face** (circular dial with 12 markers + live hour/minute/second hands, digital readout & radio battery `%`).
  - **Automatic NTP sync (`pool.ntp.org` / `time.google.com`)** in Wi-Fi mode — keeps MeshDeck accurate to the second and automatically pushes `CMD_SET_DEVICE_TIME` to correct drifted MeshCore radio clocks! Also syncs RTC from the browser clock when saving in the Web Setup Portal (ideal for offline BLE use).
  - **4-way one-tap screen rotation** (Landscape R/L, Portrait Down/Up), **PWM backlight** (`100%` / `60%` / `25%`), and **Full Screen-Off night mode (`0%`)** — wakes instantly on touch, `BOOT` button, or any incoming message.
- **4-Level Speaker Volume, Distinct Chimes & `Radio & Info` Diagnostics:**
  - **4-step speaker volume (`OFF / LO / MED / HI`)** on `IO26` (SC8002B) with instant preview beep and distinct tones + WS2812 RGB LED pulses for channel messages, DMs, `ACK` confirmations, and disconnect alerts.
  - **`Radio & Info` screen** (`CFG → Radio & Info`): shows node name, radio model & firmware version, LoRa frequency (`MHz`), radio battery (`V` & `%`), last RX `SNR`, link status, clock source (`NTP` / `Radio`), contacts/channels/RX/ACK counters, uptime, free RAM/PSRAM, and microSD free/total space.
- **Custom Quick Replies & Polish/Symbol Keyboard (`PL`):**
  - **Editable 4 quick-reply buttons** configurable straight from the Web Setup Portal (`192.168.4.1`, stored in NVS) or via `/sdcard/meshdeck/replies.txt` on microSD.
  - **Dedicated `PL` keyboard toggle** inside `Reply` with full Polish diacritics (`ą ć ę ł ń ó ś ź ż` / `Ą Ć Ę Ł Ń Ó Ś Ź Ż`) and common symbols (`# @ ? ! : - _ / ( )`).
- **Android-Style `Chats`, `Nodes` & Persistent microSD History:**
  - Automatically syncs up to **24 channel slots** and **64 contacts** with type filters (`★ Favs` / `All` / `Chat` / `Rep`), favorite persistence, and persistent history in `/sdcard/meshdeck/` (survives reboots and screen rotations).
  - **Field-Ready Hardware Shortcuts (`BOOT` on `IO28`):** short press wakes display / toggles `CFG`; long press (~1.5 s) switches **`Wi-Fi TCP ↔ BLE`** without touching the screen.
  - **Bilingual UI (`EN` / `PL`):** Instant live language switch in `CFG` & Web Portal without rebooting.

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
3. Click **`Install MeshDeck v1.3.0`**, select the `CH340` serial port, and wait ~20 seconds. Done!

### Option B: M5Launcher (Recommended for Multi-Boot)
1. Download `MeshDeck_v1.3_NM-CYD-C5.bin` from [GitHub Releases](https://github.com/fejkone/MeshDeck/releases) (or [releases/MeshDeck_v1.3_NM-CYD-C5.bin](releases/MeshDeck_v1.3_NM-CYD-C5.bin)).
2. Copy it to the root of your microSD card (or upload via M5Launcher `WebUI`).
3. In **M5Launcher**, open **`SD`** → select `MeshDeck_v1.3_NM-CYD-C5.bin` → **`Install`**.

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

## Custom Regions & Quick Replies (Web Portal or microSD)

### Adding / Editing Channel Regions (Flood Scopes)
MeshDeck ships with built-in region presets (`Global`, `#europe`, `#pl`, `#pl-ds`, `#wro`, `#zachod`) and automatically detects your radio's configured default scope (`CMD_GET_DEFAULT_FLOOD_SCOPE`). You can customize the region list in two ways:
1. **Via Web Setup Portal (no microSD needed):** Open `CFG → Web Setup AP`, connect to `MeshDeck-Setup` (`http://192.168.4.1`), and edit the **Channel Regions** field as a comma-separated list (e.g., `europe,pl,pl-ds,wro,zachod` or `#us-west,#ca-bay`). Leading `#` is added automatically.
2. **Via microSD (`/sdcard/meshdeck/regions.txt`):** Create a plain-text file with one region per line (lines starting with `//` or `;` are ignored; takes priority over NVS):
   ```text
   // Custom MeshCore Flood Scope regions (one per line)
   #europe
   #pl
   #pl-ds
   #wro
   #zachod
   ```
To assign a region to a channel, open **`Reply`**, select your channel, and tap the region button next to the channel name (`Global` / `#pl-ds` / …).

### Custom Quick Replies
Edit the 4 quick-reply buttons either in the **Web Setup Portal (`192.168.4.1`)** or by creating **`/sdcard/meshdeck/replies.txt`** on your microSD card (up to 4 lines, one reply per line).

---

## Szybki start (PL)

1. **Najprościej (1 klik w przeglądarce):** podłącz płytkę do portu `USB-UART`, otwórz **[MeshDeck Web Flasher](https://fejkone.github.io/MeshDeck/)** w Chrome/Edge i kliknij **`Install MeshDeck v1.3.0`**. *(Jeśli używasz **M5Launchera**, pobierz sam plik `MeshDeck_v1.3_NM-CYD-C5.bin` z Releases i wgraj go z karty microSD.)*
2. Kliknij **`CFG`** (lub krótko przycisk **`BOOT`**) → zielony przycisk **`EN`** w górnym pasku, aby od razu przełączyć interfejs na język **polski (`PL`)**.
3. Wybierz tryb **BLE** (skanuj i wpisz 6-cyfrowy PIN z ekranu Helteca) lub **Wi-Fi TCP** (`Web Setup AP` → sieć `MeshDeck-Setup`).
4. W terenie wystarczy **przytrzymać przycisk `BOOT` przez ~1,5 s**, aby błyskawicznie przełączyć się między **Wi-Fi TCP** a **BLE**.

---

## License

Licensed under the [MIT License](LICENSE).
