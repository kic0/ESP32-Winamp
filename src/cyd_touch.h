#pragma once

#include <Arduino.h>
#include "pins.h"

// =========================================================================
// CYD XPT2046 Software Bit-Bang Touch Controller Driver
//
// By using software SPI bit-banging on pins 25, 32, 39, 33, this driver
// avoids hardware SPI bus contention with the SD card (VSPI) and TFT (HSPI).
// =========================================================================

class CYD_Touch {
public:
    CYD_Touch(uint8_t mosi = TOUCH_MOSI, uint8_t miso = TOUCH_MISO, 
              uint8_t clk = TOUCH_CLK, uint8_t cs = TOUCH_CS, 
              uint8_t irq = TOUCH_IRQ)
        : _mosi(mosi), _miso(miso), _clk(clk), _cs(cs), _irq(irq),
          _xMin(TOUCH_RAW_X_MIN), _xMax(TOUCH_RAW_X_MAX),
          _yMin(TOUCH_RAW_Y_MIN), _yMax(TOUCH_RAW_Y_MAX),
          _zThreshold(TOUCH_PRESSURE_THRESHOLD),
          _rotation(1), _invertX(false), _invertY(false) {}

    void begin() {
        pinMode(_cs, OUTPUT);
        digitalWrite(_cs, HIGH);

        pinMode(_clk, OUTPUT);
        digitalWrite(_clk, LOW);

        pinMode(_mosi, OUTPUT);
        digitalWrite(_mosi, LOW);

        pinMode(_miso, INPUT);
        if (_irq != 255) {
            pinMode(_irq, INPUT);
        }
    }

    void setRotation(uint8_t r) {
        _rotation = r % 4;
    }

    void setCalibration(int xMin, int xMax, int yMin, int yMax, int zThresh = 700) {
        _xMin = xMin;
        _xMax = xMax;
        _yMin = yMin;
        _yMax = yMax;
        _zThreshold = zThresh;
    }

    void setInversion(bool invertX, bool invertY) {
        _invertX = invertX;
        _invertY = invertY;
    }

    bool isTouched() {
        if (_irq != 255 && digitalRead(_irq) == HIGH) {
            return false;
        }
        int16_t z = getRawZ();
        return (z >= _zThreshold);
    }

    // Read mapped screen coordinates (returns true if touched)
    bool getTouch(int &x, int &y, int screenWidth = 320, int screenHeight = 240) {
        if (!isTouched()) {
            return false;
        }

        // 3-sample median filter for noise rejection
        int32_t rx[3], ry[3];
        for (int i = 0; i < 3; i++) {
            rx[i] = readAxis(0xD0); // X command
            ry[i] = readAxis(0x90); // Y command
        }

        // Sort 3 samples for median
        sort3(rx);
        sort3(ry);
        int32_t rawX = rx[1];
        int32_t rawY = ry[1];

        // Reject invalid bounds
        if (rawX < 100 || rawY < 100) return false;

        // Post-verification: ensure touch is still actively pressed!
        // This eliminates transient PWM EMI spikes that triggered isTouched()
        if (getRawZ() < _zThreshold) {
            return false;
        }

        rawX = constrain(rawX, (int32_t)_xMin, (int32_t)_xMax);
        rawY = constrain(rawY, (int32_t)_yMin, (int32_t)_yMax);

        // Coordinate transformation based on CYD orientation
        if (_rotation == 1) { // Landscape standard (USB at right)
            x = map(rawY, _yMax, _yMin, 0, screenWidth);
            y = map(rawX, _xMin, _xMax, 0, screenHeight);
        } else if (_rotation == 3) { // Landscape inverted (USB at left)
            x = map(rawY, _yMin, _yMax, 0, screenWidth);
            y = map(rawX, _xMax, _xMin, 0, screenHeight);
        } else if (_rotation == 0) { // Portrait
            x = map(rawX, _xMin, _xMax, 0, screenWidth);
            y = map(rawY, _yMin, _yMax, 0, screenHeight);
        } else { // Portrait inverted
            x = map(rawX, _xMax, _xMin, 0, screenWidth);
            y = map(rawY, _yMax, _yMin, 0, screenHeight);
        }

        if (_invertX) x = (screenWidth - 1) - x;
        if (_invertY) y = (screenHeight - 1) - y;

        x = constrain(x, 0, screenWidth - 1);
        y = constrain(y, 0, screenHeight - 1);

        return true;
    }

    static bool inRect(int tx, int ty, int x, int y, int w, int h) {
        return (tx >= x && tx < (x + w) && ty >= y && ty < (y + h));
    }

private:
    uint8_t _mosi, _miso, _clk, _cs, _irq;
    int _xMin, _xMax, _yMin, _yMax, _zThreshold;
    uint8_t _rotation;
    bool _invertX, _invertY;

    void sort3(int32_t a[3]) {
        if (a[0] > a[1]) { int32_t t = a[0]; a[0] = a[1]; a[1] = t; }
        if (a[1] > a[2]) { int32_t t = a[1]; a[1] = a[2]; a[2] = t; }
        if (a[0] > a[1]) { int32_t t = a[0]; a[0] = a[1]; a[1] = t; }
    }

    uint8_t transferByte(uint8_t data) {
        uint8_t received = 0;
        for (int i = 7; i >= 0; i--) {
            digitalWrite(_mosi, (data & (1 << i)) ? HIGH : LOW);
            digitalWrite(_clk, HIGH);
            delayMicroseconds(1);
            if (digitalRead(_miso)) {
                received |= (1 << i);
            }
            digitalWrite(_clk, LOW);
            delayMicroseconds(1);
        }
        return received;
    }

    uint16_t readAxis(uint8_t command) {
        digitalWrite(_cs, LOW);
        transferByte(command);
        uint8_t msb = transferByte(0x00);
        uint8_t lsb = transferByte(0x00);
        digitalWrite(_cs, HIGH);
        return ((msb << 8) | lsb) >> 3; // 12-bit result (0 - 4095)
    }

    int16_t getRawZ() {
        uint16_t z1 = readAxis(0xB0);
        uint16_t z2 = readAxis(0xC0);
        // Valid touch threshold check: when untouched, z1 is near 0
        if (z1 < 60) return 0;
        int16_t z = (int16_t)z1 + 4095 - (int16_t)z2;
        if (z < 0 || z > 4000) return 0;
        return z;
    }
};
