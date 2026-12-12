# Winamp ESP32 CYD

An authentic, high-fidelity recreation of the legendary **Winamp 2.x** MP3 and WAV music player running on the **ESP32-2432S028 / ESP32-32E (E32R28T)** 2.8" development board (popularly known as the **"Cheap Yellow Display"** or **CYD**).

Combining the classic 1990s desktop audio aesthetic with modern portable embedded features, this project drives the onboard 2.8" 320×240 color TFT display, resistive touchscreen, MicroSD card reader, and onboard 1S LiPo battery circuit to stream 44.1 kHz 16-bit stereo audio over Bluetooth A2DP to wireless speakers, soundbars, or headphones — including a pocket-safe lock mode with Bluetooth AVRCP remote control support.

---

## Key Features

### Classic Winamp 2.x Interface
- **Authentic Winamp 2.x Skin Graphics:** Custom 320×240 CYD UI built from classic Winamp skin assets (`winamp_skin.h`), with zero-gap titlebars, bevels, and aligned controls.
- **Customizable 5-Second Boot Splash Screen:** Displays a centered 1:1 splash image (up to 320×240, 24-bit BMP) from `/data/splash.bmp` (or `/data/boot.bmp`, `/data/splash.bin`, `/data/splash.raw`) while preloading the `/mp3` library index in the background, with instant tap or `BOOT` button early-dismiss.
- **16-Band Real-Time Spectrum Analyzer:** Centered spectrum visualizer computed directly from the decoded PCM audio stream with classic decaying peak dots.
- **Neon-Green 7-Segment LED Timer:** Classic Winamp elapsed-time clock (`MM:SS`) with play/pause status indicator.
- **Structured 2-Box LCD Readout:**
  - **Box 1 (Top Marquee):** Scrolling neon-green track title (`Track#. Artist - Song Title`).
  - **Box 2 (Album & Specs):** Active album name above real-time audio specs (`kbps`, `kHz`, `MP3`/`WAV`) and the 3D **`[★ FAV]`** toggle button.
- **Interactive Progress Seeker Bar:** Full-width touch-scrubbable position bar with classic Winamp thumb handle.
- **6-Button Transport Bar:**
  - `|<<` : Previous track (respects Shuffle order)
  - `> / ||` : Toggle Play / Pause (preserves playback position)
  - `[]` : Stop playback and reset time to `0:00`
  - `>>|` : Next track (respects Shuffle order)
  - `⏏` : Winamp **Eject** — returns directly to Album selection (or Artists when playing Favourites)
  - `SHUF` : Toggle **Shuffle Mode** (enabled by default for Favourites)
- **5-Row Player Playlist Window:** Displays 5 visible tracks with track numbers, `★` favourite markers, and direct tap-to-play.
- **8-Row Browsing Lists with Auto-Marquee:** Artists, Albums, and Bluetooth Discovery screens show 8 rows simultaneously with smooth horizontal marquee scrolling on long selected titles.
- **Unified Metallic Footer (All Screens):**
  - **Left:** Bluetooth icon + connected speaker name.
  - **Center:** Hardware ADC battery gauge + percentage (Green `>50%`, Yellow `20–50%`, Red `<20%`) or **`USB`** charging indicator (animated Red → Yellow → Green while charging, static full green at 100%).
  - **Right:** Ascending triangle volume signal + cyan percentage (`xx%`), tapping opens the interactive Volume Slider Overlay.

### Audio Engine, Library & Performance
- **High-Fidelity Dual-Format Playback:** Fast integer Helix MP3 decoder ([`arduino-libhelix`](https://github.com/pschatzmann/arduino-libhelix), 64–320 kbps CBR/VBR, mono or stereo, automatic real-time integer resampling for non-44.1 kHz files such as 48 kHz / 32 kHz / 22.05 kHz, and instant ID3v2 cover-art skipping) plus native uncompressed 16-bit PCM WAV streaming over Bluetooth A2DP Source ([`ESP32-A2DP`](https://github.com/pschatzmann/ESP32-A2DP)) at 44.1 kHz 16-bit stereo.
- **Bluetooth AVRCP Remote Controls & Absolute Volume Sync:** Boots at a comfortable **30%** volume and synchronizes hardware speaker/headphone volume directly via AVRCP Absolute Volume (eliminating double-attenuation so 100% is true full speaker output), with remote Play/Pause, Next/Previous track, and Volume Up/Down working even while the screen is asleep or in Pocket Mode.
- **Dedicated Source-Only Bluetooth Stack:** Runs strictly as a non-discoverable A2DP Source (`ESP_BT_NON_CONNECTABLE`, `ESP_BT_NON_DISCOVERABLE`) with instant stack startup (no 10s boot delay) and clean per-track/pause A2DP `SUSPEND` → `START` handshakes so speaker audio buffers stay synchronized across long sessions.
- **Stutter-Free Audio & Low Heap Footprint:**
  - Runs at full **240 MHz** dual-core CPU clock for reliable simultaneous MP3 decoding, A2DP SBC encoding, and SD SPI transfers.
  - Zero-copy **4,096-sample PCM ring buffer** fed in 128-byte MP3 slices (guaranteeing at most one decoded MP3 frame per write at any bitrate with zero dropped samples), persistent `PersistentMP3Decoder` allocation (zero per-track heap fragmentation), and non-blocking audio-friendly SD refill throttling during folder browsing.
- **Preloaded Compact RAM Music Index:** During the 5-second boot splash screen, all artists and albums under `/mp3` are indexed once into a contiguous flat `char` pool (~2 KB RAM total), enabling instant zero-SD-access Artist/Album browsing with no `.dat` cache files needed.
- **Favourites Playlist & File-Offset Index:**
  - Pinned **"Favourites"** entry permanently anchored at index 0 of the Artists screen, defaulting to Shuffle playback.
  - Indexed at boot via 4-byte line offsets + 4-byte case-insensitive FNV-1a hashes (~12 bytes/track including shuffle order, scaling smoothly to 1,000+ favourites) with an in-RAM 5-row UI window & pinned active-track cache for zero SD reads during steady playback.
  - Tap **`[★ FAV]`** on the Player screen to add or remove the current song in `/data/favourites.txt` using O(1)-RAM streaming without duplicating audio files.
- **Strictly Scoped MicroSD Storage (Zero-SPIFFS / Zero-NVS):** Only touches `/data` (system config/assets) and `/mp3` (music library). Multi-speaker Bluetooth pairing history is saved in `/data/bt_devices.txt` (up to 10 devices).
- **UTF-8 Transliteration & Natural Sorting:** Automatically transliterates Portuguese and European accented characters (`ã, á, à, â, õ, ó, é, í, ú, ç, ñ`, etc.) to clean display ASCII while keeping original UTF-8 paths on SD, and sorts tracks naturally (`1, 2, ..., 9, 10, 11`).

### Portability, Pocket Mode & Battery Management
- **Pocket Mode (`BOOT` Short Press / GPIO 0):**
  - Single-press the onboard `BOOT` button at any time to lock the player into **Pocket Mode**: puts the ILI9341 LCD driver IC to sleep (`0x10`), turns off the backlight (`0%`), and disables touchscreen polling completely so pocket touches never interrupt playback.
  - Bluetooth AVRCP headphone/speaker controls continue working silently while locked.
  - Single-press `BOOT` again to wake the display and unlock touch.
- **Low-Power Charging Mode (`BOOT` 3-Second Hold when idle):**
  - While playback is stopped or paused, hold the onboard `BOOT` button for **3 seconds** to enter dedicated **Charging Mode**: completely shuts down the Bluetooth radio (`a2dp.end(true)`), unmounts the MicroSD card, disables touch polling, and underclocks the ESP32 CPU to **80 MHz** so more TP4054 charge current flows directly into the battery.
  - Keeps the display softly lit (40%) on a black background with `/data/splash.bmp`, a large centered animated battery charging bar, live battery `%`, and the onboard RGB breathing charging LED.
  - Single-press `BOOT` while in Charging Mode to toggle the display & backlight **OFF/ON** (puts ILI9341 to sleep while keeping the RGB charging LED active for maximum charging speed).
  - Hold `BOOT` for **3 seconds** again to cleanly reboot back into Winamp.
- **Two-Stage Automatic Display Power Saving:**
  - **Active:** Backlight at **75%** duty cycle (5 kHz LEDC hardware PWM).
  - **30s Idle:** Dims to **40%** brightness.
  - **60s Idle:** Issues ILI9341 Sleep In (`0x10`) and turns backlight completely off (**0%**) while audio continues uninterrupted. Tap anywhere to wake cleanly without activating underlying buttons.
- **Hardware Battery ADC & Smart USB Charging Detection:**
  - Reads the **ESP32-32E (E32R28T)** onboard `100 kΩ / 100 kΩ` `BAT_ADC` voltage divider on **GPIO 34 (`ADC1_CH6`)** using factory eFuse ADC calibration (`analogReadMilliVolts()`).
  - Infers USB charging vs. battery discharge reliably without a dedicated VBUS sense pin: `+40 mV` (3s) plug-in jump & `+16 mV` (8s) climb in normal mode, accelerated to 500 ms polling (`+22 mV` jump / `+4 mV` raw climb / 2.5s settle with `+25 mV` instant override) in quiet Charging Mode, plus load-decrease rebound cooldown, TP4054 CV-plateau full detection (`≥ 4170 mV` or `±3 mV` at `≥ 4130 mV` for 5 min), standby floor (`4090 mV`), and backlight wake-sag verification.
  - Applies `-75 mV` charging overpotential compensation while actively charging and caps displayed `%` at **`99%`** until full-charge termination completes (snapping cleanly to `100%` + steady green).
  - Tapping the footer battery icon while charging peeks your live percentage (e.g., `80%`) for 5 seconds without stopping the charging animation; while on battery, it forces an immediate fresh ADC reading.
- **Onboard RGB Charging Glow LED (`GPIO 22` Red / `GPIO 16` Green):** While charging on USB (even in Pocket Mode), gently breathes **Red (`<35%`) → Orange (`35–64%`) → Yellow (`65–89%`) → Green (`≥90%`)**, switches to **steady green** at 100% full, and turns completely **OFF** on battery power for zero drain.
- **Quiescent Power Optimizations:** Onboard RGB LED stays OFF on battery (`GPIO 22 / 16 / 17`), onboard FM8002E speaker amplifier is placed into `< 1 µA` hardware shutdown (`GPIO 4` held `HIGH`), and DAC audio input (`GPIO 26`) is grounded (`LOW`) on boot. Expect roughly **10–12 hours** on a 2000 mAh LiPo (**15–18 hours** on 3000 mAh) when used primarily in Pocket Mode.

---

## Hardware Architecture & Pinout

To guarantee simultaneous 44.1 kHz stereo Bluetooth streaming, smooth 320×240 rendering, and responsive touch input without bus contention, each peripheral runs on an isolated bus:

```
+-----------------------------------------------------------------------------------+
|                   ESP32-2432S028 / ESP32-32E (E32R28T CYD)                        |
|                                                                                   |
|   +-----------------------+     Hardware HSPI     +---------------------------+   |
|   |   ESP32 (Dual Core    |---------------------->| 2.8" TFT (ILI9341)        |   |
|   |   240 MHz)            |   MOSI:13, MISO:12    | 320x240 Color Display     |   |
|   |                       |   SCK:14, CS:15, DC:2 | Backlight PWM: GPIO 21    |   |
|   |                       |                       +---------------------------+   |
|   |                       |     Hardware VSPI     +---------------------------+   |
|   |                       |---------------------->| Built-in MicroSD Slot     |   |
|   |                       |   MOSI:23, MISO:19    | FAT32 /data & /mp3        |   |
|   |                       |   SCK:18, CS:5        +---------------------------+   |
|   |                       |                                                       |
|   |                       |   Software Bit-Bang   +---------------------------+   |
|   |                       |---------------------->| XPT2046 Resistive Touch   |   |
|   |                       |   DIN:32, DO:39       | Non-blocking 3-sample     |   |
|   |                       |   CLK:25, CS:33       | median driver (IRQ:36)    |   |
|   |                       |                       +---------------------------+   |
|   |   ADC1_CH6 (GPIO 34)  |<-- Onboard 100k/100k BAT_ADC Divider (E32R28T)        |
|   |   BTN_BOOT (GPIO 0)   |<-- Pocket Mode, Charging Mode (3s Hold) & Splash Skip |
|   +-----------------------+                                                       |
|                                                                                   |
|   Power Options:                                                                  |
|   1. Onboard USB-C / Micro-USB (5V + TP4054 LiPo Charging & Q3 Power Path)        |
|   2. Onboard 1S 3.7V LiPo Battery JST Port (optional SPST switch on + lead)       |
|   3. P1 Connector (Pin 1: Regulated 5V VIN, Pin 4: GND — do not combine with USB) |
+-----------------------------------------------------------------------------------+
```

### Complete Pinout Table

| Peripheral | Signal | ESP32 GPIO | Bus / Mode | Description |
| :--- | :--- | :--- | :--- | :--- |
| **TFT LCD** | `TFT_MOSI` | **GPIO 13** | Hardware HSPI | Display SPI Data In |
| | `TFT_MISO` | **GPIO 12** | Hardware HSPI | Display SPI Data Out |
| | `TFT_SCLK` | **GPIO 14** | Hardware HSPI | Display SPI Clock (40 MHz) |
| | `TFT_CS` | **GPIO 15** | Hardware HSPI | Display Chip Select |
| | `TFT_DC` | **GPIO 2** | Output | Data / Command Select |
| | `TFT_RST` | **-1** | Reset | Tied to ESP32 EN / Reset |
| | `TFT_BL` | **GPIO 21** | LEDC PWM (5 kHz) | Backlight Control (75% / 40% / 0%) |
| **MicroSD** | `SD_MOSI` | **GPIO 23** | Hardware VSPI | SD SPI MOSI |
| | `SD_MISO` | **GPIO 19** | Hardware VSPI | SD SPI MISO |
| | `SD_SCK` | **GPIO 18** | Hardware VSPI | SD SPI Clock (20 MHz) |
| | `SD_CS` | **GPIO 5** | Hardware VSPI | MicroSD Chip Select |
| **Touchscreen** | `TOUCH_MOSI` | **GPIO 32** | Bit-Bang SPI | XPT2046 Data In (`T_DIN`) |
| | `TOUCH_MISO` | **GPIO 39** | Bit-Bang SPI | XPT2046 Data Out (`T_DO`) |
| | `TOUCH_CLK` | **GPIO 25** | Bit-Bang SPI | XPT2046 Clock (`T_CLK`) |
| | `TOUCH_CS` | **GPIO 33** | Bit-Bang SPI | XPT2046 Chip Select (`T_CS`) |
| | `TOUCH_IRQ` | **GPIO 36** | Input | XPT2046 Touch Interrupt (`T_IRQ`) |
| **Battery ADC** | `BATTERY_ADC_PIN` | **GPIO 34** | ADC1_CH6 | Onboard 1:2 `BAT_ADC` divider (BT-safe) |
| **BOOT Button** | `BTN_BOOT` | **GPIO 0** | Input Pullup | Short press: Pocket Mode (or screen toggle in Charging Mode); 3s hold: Charging Mode / exit |
| **RGB LED** | `LED_RED` / `LED_GREEN` | **GPIO 22, 16** | LEDC PWM Ch 1–2 | Active-LOW USB charging glow (Red → Orange → Yellow → Green; OFF on battery) |
| | `LED_BLUE` | **GPIO 17** | Output (`HIGH`) | Active-LOW; held `HIGH` (OFF) at boot |
| **Power Saving** | `AUDIO_AMP_SHDN_PIN` | **GPIO 4** | Output (`HIGH`) | FM8002E speaker amp hardware shutdown (`< 1 µA`; also classic CYD Red LED) |
| | `AUDIO_AMP_PIN` | **GPIO 26** | Output (`LOW`) | DAC2 amp input grounded at boot |

See [`SCHEMATICS.md`](SCHEMATICS.md) for detailed wiring diagrams, battery power-switch wiring, and electrical characteristics.

---

## MicroSD Card Setup & Directory Structure

1. Format your MicroSD card as **FAT32** (32 GB or smaller recommended).
2. Place system files inside `/data` and music folders strictly inside `/mp3` (`Artist -> Album -> Tracks`). Direct audio files inside an artist folder are also supported and appear under `[Tracks]`:
   ```
   /
   ├── data/
   │   ├── splash.bmp                     <-- Optional boot splash, up to 320x240 (copy from docs/splash.bmp)
   │   ├── bt_devices.txt                 <-- Auto-managed saved Bluetooth speakers (up to 10)
   │   └── favourites.txt                 <-- Auto-managed favourite track paths
   └── mp3/
       ├── Daft Punk/
       │   └── Discovery/
       │       ├── 01 One More Time.mp3
       │       ├── 02 Aerodynamic.mp3
       │       └── 03 Digital Love.mp3
       ├── Queen/
       │   └── A Night at the Opera/
       │       ├── 01 Death on Two Legs.mp3
       │       └── 04 Bohemian Rhapsody.mp3
       └── Tool/
           └── Lateralus/
               ├── 01 The Grudge.mp3
               └── 02 Eon Blue Apocalypse.mp3
   ```
3. Supported audio formats:
   - **MP3:** MPEG-1/2 Layer III (64–320 kbps CBR/VBR, mono or stereo; automatic real-time integer resampling for non-44.1 kHz files such as 48 kHz / 32 kHz / 22.05 kHz).
   - **WAV:** Uncompressed 16-bit PCM WAV.

> **Note:** On boot, the firmware creates `/data` and `/mp3` automatically if missing and never scans or writes outside those two folders.

---

## Touchscreen & Hardware Controls

### 0. Boot Splash Screen (Optional)
- Displays `/data/splash.bmp` (or `/data/boot.bmp`, `/data/splash.bin`, `/data/splash.raw`, centered 1:1 up to 320×240) for 5 seconds while preloading the `/mp3` artist/album index into RAM.
- Tap the screen or press **`BOOT` (GPIO 0)** to dismiss early.
- A ready-to-use Winamp splash image is included at [`docs/splash.bmp`](docs/splash.bmp).

### 1. Bluetooth Discovery Screen
- **Saved Devices (`★`):** Remembers up to 10 Bluetooth audio devices in `/data/bt_devices.txt`, pinned at the top with gold stars.
- **Auto-Connect:** Immediately attempts reconnection to the most recently used speaker on boot; if unavailable, active inquiry automatically connects to any other saved speaker found in range.
- **Row Tap:** Tap a row to select it; tap the selected row again (or tap `CONNECT`) to connect.
- **Bottom Bar:** `^ UP`, `v DOWN`, `CONNECT`, `DELETE` / `SURE?` (4-second confirmation for saved devices), `RESCAN`.

### 2. Artists & Albums Selection Screens
- **Favourites:** Permanently anchored at row 0 of the Artists screen; tapping loads `/data/favourites.txt` and starts playback in Shuffle mode.
- **Direct Tap:** Tap any artist or album row to open it immediately (Artist → Album switching uses the in-RAM index with zero SD delay).
- **Bottom Bar:** `^ UP`, `v DOWN`, `SELECT`, `BACK`.

### 3. Player Screen (Now Playing)
- **Header:** Tap top-left **`WINAMP`** to toggle LCD color inversion; tap the center titlebar to return to Album (or Artist) selection.
- **Box 1 & Box 2:** Top scrolling marquee (`Track#. Artist - Title`), album name below, audio specs (`kbps`, `kHz`, `MP3`/`WAV`), and **`[★ FAV]`** toggle button (gold when favourited).
- **Progress Seeker:** Tap anywhere along the seeker bar to jump immediately to that track position.
- **Transport Bar:** `|<<` (Prev), `> / ||` (Play/Pause), `[]` (Stop), `>>|` (Next), `⏏` (Eject / Back), `SHUF` (Shuffle On/Off).
- **Playlist Window:** 5 visible track rows — tap any row to play immediately.
- **Footer:**
  - **Center Battery Gauge:** Tap while charging to peek live `%` for 5 seconds (keeping the charging animation running); tap while on battery to force a fresh ADC reading.
  - **Right Volume Readout (`xx%`):** Tap to open the interactive Volume Overlay (`[-]`, drag slider, `[+]`, `[X]`; auto-closes after 5 seconds).
- **Pocket Mode / Charging Mode:** Single-press the physical **`BOOT`** button to lock/sleep the screen and touch (press again to unlock); hold **`BOOT`** for **3 seconds** while not playing to enter low-power **Charging Mode** (single-press `BOOT` in Charging Mode to toggle the display OFF/ON; hold 3s again to reboot back into Winamp).

---

## Libraries & Dependencies

All external dependencies are declared in [`platformio.ini`](platformio.ini) and installed automatically by PlatformIO:

| Library / Platform | Role | GitHub Repository |
| :--- | :--- | :--- |
| **TFT_eSPI** (`^2.5.43`) | High-speed 40 MHz HSPI graphics driver for the 2.8" 320×240 ILI9341 LCD (`LOAD_GLCD` only) | [Bodmer/TFT_eSPI](https://github.com/Bodmer/TFT_eSPI) |
| **ESP32-A2DP** | Bluetooth Classic A2DP audio source streaming (44.1 kHz 16-bit stereo) & AVRCP remote control | [pschatzmann/ESP32-A2DP](https://github.com/pschatzmann/ESP32-A2DP) |
| **arduino-libhelix** | Fixed-point integer Helix MP3 decoder (64–320 kbps CBR/VBR) | [pschatzmann/arduino-libhelix](https://github.com/pschatzmann/arduino-libhelix) |
| **arduino-esp32** (`SD`, `SPI`, ESP-IDF BT) | Core ESP32 Arduino framework, 20 MHz VSPI FAT32 MicroSD driver, LEDC PWM, calibrated ADC, and BT GAP/A2DP/AVRCP APIs | [espressif/arduino-esp32](https://github.com/espressif/arduino-esp32) |
| **platform-espressif32** (`^6.3.2`) | PlatformIO Espressif 32 build platform & toolchain | [platformio/platform-espressif32](https://github.com/platformio/platform-espressif32) |

*(The XPT2046 resistive touchscreen driver in [`src/cyd_touch.h`](src/cyd_touch.h) and the Winamp classic skin assets in [`src/winamp_skin.h`](src/winamp_skin.h) are self-contained in this repository with no additional third-party dependencies.)*

---

## Building and Flashing

### Option 1: Flash Pre-Built `firmware.bin` in Your Browser (Easiest — No Tools Required)

You can flash the provided all-in-one **`firmware.bin`** (which merges the bootloader, custom 3.875 MB partition table, `boot_app0`, and Winamp app into a single image) directly from Chrome, Edge, or Brave using an online WebSerial ESP32 flasher such as **[Spacehuhn ESPTool](https://esptool.spacehuhn.com/)**:

1. Connect your **ESP32-2432S028 / E32R28T** board to your computer with a **data-capable USB cable** (disconnect any external P1 power first).
2. Open **[https://esptool.spacehuhn.com/](https://esptool.spacehuhn.com/)** in a WebSerial-compatible browser (**Chrome**, **Edge**, or **Brave**).
3. Click **Connect** (top right) and choose your board's serial port (e.g., `USB Serial` / `CH340` / `CP210x` / `ttyUSB0` / `COMx`).
   - *Tip:* If it fails to connect, hold the **`BOOT`** button while briefly pressing **`RESET`** (or while plugging in USB), then release **`BOOT`**.
4. *(Recommended on a brand-new board or clean install)* Click **Erase** to wipe any leftover factory firmware/partitions.
5. Set the flash offset address to **`0x0`** (or **`0x0000`**), click **Choose File**, and select the provided **`firmware.bin`**.
6. Click **Program** and wait ~25–30 seconds until flashing reaches `100%`.
7. Press the onboard **`RESET`** button (or unplug/replug USB) — the Winamp splash screen and Bluetooth Discovery screen will boot immediately!

> [!NOTE]
> The pre-built `firmware.bin` produced by `./build.sh` is a **merged image** intended for offset **`0x0`**. If you compile manually with `pio run` and flash the raw `.pio/build/esp32-2432s028/firmware.bin` instead, that unmerged app binary belongs at **`0x10000`** (alongside `bootloader.bin` at `0x1000`, `partitions.bin` at `0x8000`, and `boot_app0.bin` at `0xe000`).

---

### Option 2: Build from Source with PlatformIO

This project is built with [PlatformIO](https://github.com/platformio/platformio-core) using the minimal set of libraries listed above (zero `Preferences`/NVS, zero `SPIFFS`/`LittleFS`).

#### Using the Build Script
```bash
# Clean, compile, and generate merged all-in-one firmware.bin (offset 0x0)
./build.sh

# Clean, compile, and flash over USB
./build.sh --flash

# Erase flash completely and upload clean firmware
./build.sh --erase-flash --flash
```

#### Using PlatformIO CLI Directly
```bash
# Compile
pio run

# Upload firmware
pio run -t upload

# Open serial monitor (115200 baud)
pio device monitor -b 115200
```

---

## License

This project is open-source software licensed under the MIT License. Winamp skin graphics are based on the classic Winamp 2.x skin by Nullsoft.

## Donations

XMR: 46hHveE5bAQHv6AE9bbYSJMsJupA2je1BFBUYLmMp899i2yMC8MEn35QiUEZiS2Scd5QGKFrcDk5yZCxL91Rtm9FAz44MMA

BTC: bc1qu8ykfkqp3t8l7k37fanznh8wj5wuewdmvwfrs2

## Disclaimer

This software was developed with the help of AI LLM models, no warranty or support is to be expected.
