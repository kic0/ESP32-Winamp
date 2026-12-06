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
if [ -f ".pio/build/${ENV_NAME}/firmware.bin" ]; then
    cp ".pio/build/${ENV_NAME}/firmware.bin" .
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
