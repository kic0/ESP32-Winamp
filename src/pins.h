#pragma once

// =========================================================================
// ESP32-2432S028 / ESP32-32E (E32R28T "CYD") Pin Definitions
// =========================================================================

// --- 1. TFT Display (2.8" 320x240 ILI9341 - Hardware HSPI) ---
#define TFT_CS       15   // Chip select
#define TFT_DC        2   // Data / Command
#define TFT_MOSI     13   // SPI MOSI
#define TFT_MISO     12   // SPI MISO
#define TFT_SCLK     14   // SPI Clock
#define TFT_BL       21   // Backlight LED control (active HIGH / PWM)
#define TFT_RST      -1   // Tied to ESP32 EN / Reset

// --- 2. MicroSD Card Slot (Built-in slot - Hardware VSPI) ---
#define SD_CS         5   // MicroSD Chip Select (VSPI CS0)
#define SD_SCK       18   // SPI Clock (VSPI CLK)
#define SD_MOSI      23   // SPI MOSI (VSPI MOSI)
#define SD_MISO      19   // SPI MISO (VSPI MISO)

// --- 3. Resistive Touchscreen (XPT2046 - Software Bit-Bang SPI) ---
// Using software bit-bang SPI avoids bus contention between SD card (VSPI) and TFT (HSPI)
#define TOUCH_CS     33   // Touch Chip Select (T_CS)
#define TOUCH_CLK    25   // Touch SPI Clock (T_CLK)
#define TOUCH_MOSI   32   // Touch SPI Data In (T_DIN)
#define TOUCH_MISO   39   // Touch SPI Data Out (T_DO / SENSOR_VN - input only)
#define TOUCH_IRQ    36   // Touch Interrupt (T_IRQ / SENSOR_VP - input only)

// Touch Screen Calibration & Orientation Defaults for Landscape (320x240)
#define TOUCH_RAW_X_MIN   200
#define TOUCH_RAW_X_MAX  3800
#define TOUCH_RAW_Y_MIN   280
#define TOUCH_RAW_Y_MAX  3800
#define TOUCH_PRESSURE_THRESHOLD 700 // Z threshold for valid press (rejects backlight PWM EMI)

// --- 4. Onboard BOOT Button (Pocket Mode toggle, Charging Mode 3s hold / screen toggle, & splash dismiss) ---
#define BTN_BOOT      0

// --- 5. Onboard RGB LED (Active-LOW: HIGH = OFF, LOW = ON) ---
#define LED_RED      22   // Red LED on E32R28T (classic CYD used GPIO 4, which is held HIGH below)
#define LED_GREEN    16   // Green LED
#define LED_BLUE     17   // Blue LED

// --- 6. Onboard Speaker Amplifier (FM8002E on E32R28T) ---
#define AUDIO_AMP_SHDN_PIN  4  // Hardware shutdown / Audio_ENABLE (Active-LOW: HIGH = full <1uA shutdown; also classic CYD LED_RED)
#define AUDIO_AMP_PIN      26  // Audio_DAC input (held LOW to keep DAC input grounded & silent)

// --- 7. Battery Voltage Sensing (ADC1_CH6 / GPIO 34 - ESP32-32E / E32R28T onboard 100k/100k BAT_ADC) ---
#define BATTERY_ADC_PIN 34
