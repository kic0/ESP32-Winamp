#!/bin/bash
# Exit immediately if a command exits with a non-zero status.
set -e

# --- Parse Arguments ---
SHOULD_FLASH=false
SHOULD_ERASE=false
ENV_NAME="esp32-2432s028"

for arg in "$@"
do
    case $arg in
        --flash)
        SHOULD_FLASH=true
        shift
        ;;
        --eraseflash|--erase-flash)
        SHOULD_ERASE=true
        shift
        ;;
        --env=*)
        ENV_NAME="${arg#*=}"
        shift
        ;;
    esac
done

# --- Main Script ---

# Check if PlatformIO is installed, and install it if not.
if ! command -v pio &> /dev/null
then
    echo "PlatformIO could not be found, installing..."
    pip install platformio
fi

echo "Target environment: ${ENV_NAME}"

# Clean the project
echo "Cleaning project..."
pio run --target clean --environment "${ENV_NAME}"

# Install dependencies and compile the project
echo "Installing dependencies and compiling..."
pio run --environment "${ENV_NAME}"

# Build a single merged all-in-one firmware.bin (flashable at offset 0x0 in web flashers)
BUILD_DIR=".pio/build/${ENV_NAME}"
PIO_HOME="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}"
ESPTOOL_PY="${PIO_HOME}/packages/tool-esptoolpy/esptool.py"
BOOT_APP0="${PIO_HOME}/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin"

if [ -f "${BUILD_DIR}/firmware.bin" ] && [ -f "${ESPTOOL_PY}" ] && [ -f "${BOOT_APP0}" ]; then
    echo "Merging bootloader, partitions, boot_app0, and app into all-in-one firmware.bin (offset 0x0)..."
    python3 "${ESPTOOL_PY}" --chip esp32 merge_bin \
        -o firmware.bin \
        --flash_mode dio --flash_freq 40m --flash_size 4MB \
        0x1000 "${BUILD_DIR}/bootloader.bin" \
        0x8000 "${BUILD_DIR}/partitions.bin" \
        0xe000 "${BOOT_APP0}" \
        0x10000 "${BUILD_DIR}/firmware.bin"
elif [ -f "${BUILD_DIR}/firmware.bin" ]; then
    cp "${BUILD_DIR}/firmware.bin" .
fi

# Erase flash if requested
if [ "$SHOULD_ERASE" = true ]; then
    echo "Erasing the flash..."
    pio run --target erase --environment "${ENV_NAME}"
fi

# If --flash is passed, upload the firmware
if [ "$SHOULD_FLASH" = true ]; then
    echo "Flashing the firmware..."
    pio run --target upload --environment "${ENV_NAME}"
fi
