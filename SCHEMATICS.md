# Winamp ESP32 CYD Hardware & Wiring Guide

This document details the hardware architecture, pin mapping, SPI bus partitioning, power supply options, battery voltage sensing, and optional battery power-switch wiring for **Winamp ESP32 CYD** running on the **ESP32-2432S028 / ESP32-32E (LCDwiki E32R28T)** 2.8" Cheap Yellow Display.

---

## 1. System Block Diagram

```
+-----------------------------------------------------------------------------------+
|                   ESP32-2432S028 / ESP32-32E (E32R28T CYD)                        |
|                                                                                   |
|   +-----------------------+     Hardware HSPI     +---------------------------+   |
|   |   ESP32 (Dual Core    |---------------------->| 2.8" TFT LCD (ILI9341)    |   |
|   |   240 MHz)            |   MOSI:13, MISO:12    | 320x240 Color Display     |   |
|   |                       |   SCK:14, CS:15, DC:2 | Backlight PWM: GPIO 21    |   |
|   |                       |                       +---------------------------+   |
|   |                       |     Hardware VSPI     +---------------------------+   |
|   |                       |---------------------->| Built-in MicroSD Slot     |   |
|   |                       |   MOSI:23, MISO:19    | FAT32 (/data & /mp3)      |   |
|   |                       |   SCK:18, CS:5        +---------------------------+   |
|   |                       |                                                       |
|   |                       |   Software Bit-Bang   +---------------------------+   |
|   |                       |---------------------->| XPT2046 Resistive Touch   |   |
|   |                       |   DIN:32, DO:39       | 3-sample median filter    |   |
|   |                       |   CLK:25, CS:33       | Interrupt: GPIO 36        |   |
|   |                       |                       +---------------------------+   |
|   |   ADC1_CH6 (GPIO 34)  |<-- Onboard 100k/100k BAT_ADC Divider (1:2 ratio)      |
|   |   BTN_BOOT (GPIO 0)   |<-- Pocket Mode, Charging Mode (3s Hold) & Splash Skip |
|   |   GPIO 22, 16 / 17    |--> RGB LED (22/16 PWM USB Glow, OFF on bat; 17 HIGH)  |
|   |   GPIO 4 / GPIO 26    |--> FM8002E Speaker Amp (GPIO 4 HIGH = Shutdown, 26 LOW)|
|   +-----------------------+                                                       |
|                                                                                   |
|   Power Path (E32R28T):                                                           |
|   - USB-C / Micro-USB (5V) -> TP4054 1S LiPo Charger + Q3 MOSFET Power Path       |
|   - Onboard 1S LiPo JST Port (3.0V–4.2V) -> 3.3V LDO Regulator (powers entire PCB)|
|   - P1 Connector (Pin 1: Regulated 5V VIN, Pin 4: GND — never combine with USB)   |
+-----------------------------------------------------------------------------------+
```

---

## 2. Bus Architecture & Multi-SPI Concurrency

The ESP32 has two general-purpose hardware SPI controllers (**HSPI / SPI2** and **VSPI / SPI3**). Isolating each peripheral eliminates bus contention during real-time 44.1 kHz stereo MP3 decoding and Bluetooth A2DP SBC streaming:

1. **Hardware HSPI (TFT LCD — 40 MHz):** Dedicated exclusively to the ILI9341 320×240 panel for flicker-free spectrum bars, 7-segment LED clock updates, and smooth list marquee scrolling.
2. **Hardware VSPI (MicroSD — 20 MHz):** Dedicated exclusively to FAT32 reads from `/data` and `/mp3`, protected by `audio_mutex` with audio-friendly yield intervals when scanning album tracks.
3. **Software Bit-Bang SPI (Touchscreen):** The XPT2046 resistive touch controller (`src/cyd_touch.h`) uses GPIO 25, 32, 33, 39 (with `T_IRQ` on GPIO 36), a 3-sample median filter, and post-verification against backlight PWM EMI. Touch polling is completely bypassed while **Pocket Mode** or **Charging Mode** is active.

---

## 3. Complete GPIO Pinout Matrix

| Peripheral | Signal (`src/pins.h`) | ESP32 GPIO | Bus / Mode | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **TFT Display** | `TFT_MOSI` | **GPIO 13** | Hardware HSPI | SPI Data In |
| | `TFT_MISO` | **GPIO 12** | Hardware HSPI | SPI Data Out |
| | `TFT_SCLK` | **GPIO 14** | Hardware HSPI | 40 MHz SPI Clock |
| | `TFT_CS` | **GPIO 15** | Hardware HSPI | Display Chip Select |
| | `TFT_DC` | **GPIO 2** | Output | Data / Command Select |
| | `TFT_RST` | **-1** | Reset | Tied to ESP32 EN / Reset |
| | `TFT_BL` | **GPIO 21** | LEDC PWM Ch 0 | 5 kHz PWM (75% active, 40% dim, 0% off) |
| **MicroSD Card** | `SD_MOSI` | **GPIO 23** | Hardware VSPI | VSPI MOSI |
| | `SD_MISO` | **GPIO 19** | Hardware VSPI | VSPI MISO |
| | `SD_SCK` | **GPIO 18** | Hardware VSPI | 20 MHz VSPI Clock |
| | `SD_CS` | **GPIO 5** | Hardware VSPI | MicroSD Chip Select |
| **Touchscreen** | `TOUCH_MOSI` | **GPIO 32** | Bit-Bang SPI | XPT2046 `T_DIN` |
| | `TOUCH_MISO` | **GPIO 39** | Bit-Bang SPI | XPT2046 `T_DO` (`SENSOR_VN`, input only) |
| | `TOUCH_CLK` | **GPIO 25** | Bit-Bang SPI | XPT2046 `T_CLK` |
| | `TOUCH_CS` | **GPIO 33** | Bit-Bang SPI | XPT2046 `T_CS` |
| | `TOUCH_IRQ` | **GPIO 36** | Input | XPT2046 `T_IRQ` (`SENSOR_VP`, input only) |
| **Battery ADC** | `BATTERY_ADC_PIN` | **GPIO 34** | ADC1_CH6 | Onboard 100 kΩ / 100 kΩ `BAT_ADC` divider (BT-safe) |
| **BOOT Button** | `BTN_BOOT` | **GPIO 0** | Input Pullup | Short press: Pocket Mode (or display toggle in Charging Mode); 3s hold: Charging Mode / exit |
| **RGB LED** | `LED_RED` | **GPIO 22** | LEDC PWM Ch 1 | Active-LOW on E32R28T; USB charging glow (OFF on battery) |
| | `LED_GREEN` | **GPIO 16** | LEDC PWM Ch 2 | Active-LOW; USB charging glow / steady green at 100% (OFF on battery) |
| | `LED_BLUE` | **GPIO 17** | Output (`HIGH`) | Active-LOW; held `HIGH` (OFF) at boot |
| **Speaker Amp** | `AUDIO_AMP_SHDN_PIN` | **GPIO 4** | Output (`HIGH`) | FM8002E `Audio_ENABLE` shutdown (`HIGH` = `< 1 µA` OFF; also classic CYD `LED_RED`) |
| | `AUDIO_AMP_PIN` | **GPIO 26** | Output (`LOW`) | FM8002E `Audio_DAC` input grounded |

---

## 4. Power Architecture, Battery & Optional Switch

### 4.1 USB Power & Integrated 1S LiPo Charger (ESP32-32E / E32R28T)
The E32R28T board includes an onboard **TP4054** 1S LiPo charger IC and a **Q3 P-channel MOSFET** automatic power-path switch:
- **When USB is connected:** USB 5V powers the board's 3.3V LDO regulator directly while **Q3 isolates `BAT+`** from the system load and the TP4054 charges the battery up to 4.20V. The board also operates normally on USB with no battery connected (or with a battery switch turned OFF).
- **When USB is disconnected:** Q3 automatically switches the 1S LiPo (`3.0V–4.2V`) onto the 3.3V LDO input. All onboard subsystems (ESP32, ILI9341 LCD, XPT2046 touch, and MicroSD card) run from the regulated **3.3V** rail.

### 4.2 Adding an Optional Battery On/Off Switch
To physically disconnect the battery when storing the player, wire a small **SPST slide/toggle switch** rated for ≥ 1A inline on the **positive (`+`, red) battery lead** between the LiPo cell and the board's JST battery connector:

```
  1S LiPo Battery (3.7V)
   ├── (+) Red Lead ────[ SPST Switch ]────> Board Battery JST (+)
   └── (-) Black Lead ─────────────────────> Board Battery JST (-)
```

- **Switch OFF + USB unplugged:** Zero battery drain (complete physical isolation, even eliminating the ~21 µA resistor divider draw).
- **Switch OFF + USB plugged in:** Board runs normally on USB; battery is disconnected and will not charge until the switch is turned ON.
- **Switch ON + USB plugged in:** Board runs on USB and TP4054 charges the battery normally.

### 4.3 External 5V Power via Connector P1 (Alternative)
If powering a classic CYD (without onboard battery JST) from an external regulated 5V supply via the rear 4-pin JST 1.25 mm **P1** connector:

| P1 Pin | Silk Label | Function | Connection |
| :---: | :---: | :--- | :--- |
| **1** | `VIN` / `5V` | +5V Power Input | Regulated +5V DC (≥ 1.0A) |
| **2** | `TX` | GPIO 1 (UART0 TX) | *Leave disconnected* |
| **3** | `RX` | GPIO 3 (UART0 RX) | *Leave disconnected* |
| **4** | `GND` | Ground (0V) | Ground (0V) |

> [!CAUTION]
> **Do not connect external 5V power on P1 and USB at the same time.** Disconnect P1 before plugging the board into a computer USB port to flash firmware. Never apply > 5.25V to P1.

---

## 5. Hardware Battery Voltage Sensing (`GPIO 34 / BAT_ADC`)

The ESP32-32E (E32R28T) routes `BAT+` through an onboard `100 kΩ / 100 kΩ` resistor divider directly to **GPIO 34 (`ADC1_CH6`)**:

```
  BAT+ (3.0V – 4.2V)
        |
     [100 kΩ] (R2)
        |
        +-----> ESP32 GPIO 34 (ADC1_CH6 / BAT_ADC)
        |
     [100 kΩ] (R3)
        |
       GND
```

### Electrical Characteristics
- **Why ADC1 (`GPIO 34`)?** `ADC1` remains completely accurate and unaffected while the Bluetooth A2DP radio is active (unlike `ADC2`).
- **Division Ratio:** 1:2 (`BATTERY_DIVIDER_NUM = 2`, `BATTERY_DIVIDER_DEN = 1`), read using factory eFuse calibration (`analogReadMilliVolts()` with `ADC_11db` attenuation, 16-sample median/trimmed average + EMA smoothing).
- **Voltage Mapping (1S LiPo Discharge Curve under ~150–250 mA load):**
  - `≥ 4.08V` → `100%` (USB full-charge CV plateau reads `~4.13V–4.22V`)
  - `3.78V` → `50%`
  - `3.62V` → `20%` (yellow → red threshold)
  - `≤ 3.30V` → `0%`
- **Quiescent Divider Current:** `4.2V / 200 kΩ ≈ 21 µA`.

### Smart USB Charging Detection (Without a VBUS Pin)
Because the board has no dedicated VBUS-sense GPIO, the firmware distinguishes USB charging from battery discharge using `BAT_ADC` behavior:
- **USB Detection (Unified 1 s polling in Normal Mode & Charging Mode):** Anchored in battery mode once TFT backlight and Bluetooth boot load are active (`update_battery_reading(true)` after `setup()`), then enters charging mode on **5 consecutive non-falling 1-second samples at `≥ 4195 mV`**, a sustained `+40 mV` (3 s) upward jump when plugging USB into a low-IR LiPo (`+100 mV` threshold during the 15-second load-decrease rebound cooldown, overridden immediately by a sharp `≥ 35 mV` single-sample USB plug-in jump), or a steady `+16 mV` (8 s) EMA climb above the resting floor (catching boards that boot already plugged into USB). Keeping the full 15-second rebound cooldown in Charging Mode prevents post-playback LiPo relaxation from falsely triggering USB when entering Charging Mode unplugged. Single-press `BOOT` in Charging Mode toggles the ILI9341 display & backlight OFF/ON while keeping the RGB charging LED active.
- **Charging Percentage & UI:** Subtracts a **`105 mV` charging overpotential offset** while actively charging and caps displayed `%` at **`99%`** (allowing smooth `1%` upward steps), snapping cleanly to **`100%`** + static full green once `≥ 4195 mV` immediately **or** after holding steady (`±3 mV`) at `≥ 4180 mV` for 5 minutes (TP4054 CV plateau). Tapping the footer battery icon in normal mode peeks the live `%` for 5 seconds without interrupting the charging animation.
- **Unplug & TP4054 Thermal/Standby Handling:** Compares against the smoothed charging EMA (instead of single-sample `prev_raw_mv`) so brief upward ADC spikes and gradual TP4054 thermal foldback never false-trigger unplug. Exits to battery mode (including while in `is_usb_full` standby) on a sustained 2-second drop below EMA (`≥ 35 mV` mid-charge / `≥ 25 mV` when full), a sustained 3-second drop `≥ 55 mV` below charging EMA peak, backlight **wake-sag** (`≥ 15 mV` below EMA), or discharge below `4120 mV` when in full standby.

---

## 6. MicroSD Card Interface & Storage Layout

```
 ESP32 GPIO 5  --------> SD_CS   (Chip Select, active LOW)
 ESP32 GPIO 18 --------> SD_SCK  (VSPI Clock, 20 MHz)
 ESP32 GPIO 23 --------> SD_MOSI (Master Out Slave In)
 ESP32 GPIO 19 <-------- SD_MISO (Master In Slave Out)
 3.3V Rail     --------> VDD     (Power)
 Ground Rail   --------> VSS     (Ground)
```

The firmware strictly limits all SD card I/O to two directories:
- **`/data/`** — System files only:
  - `splash.bmp` (optional boot splash up to 320×240, centered 1:1; also supports `boot.bmp`, `splash.bin`, `splash.raw`)
  - `bt_devices.txt` (up to 10 saved Bluetooth speakers in `MAC|Name` format)
  - `favourites.txt` (favourite track paths under `/mp3/...`; indexed at boot via 4-byte line offsets + 4-byte FNV-1a hashes with a 5-row RAM cache and O(1)-RAM streaming add/remove)
- **`/mp3/`** — Music library (`Artist/Album/*.mp3` or `*.wav`). Preloaded into a compact ~2 KB RAM index during the boot splash screen; no `.dat` cache files are written to the card.
