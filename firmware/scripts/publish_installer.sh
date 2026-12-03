#!/bin/sh
# Copies the firmware just built (pio run -e sc64link) to docs/firmware/, where the installer
# on the project page takes it from (ESP Web Tools, docs/index.html#install).
set -e
cd "$(dirname "$0")/.."
VERSION=$(sed -n 's/^static const char \*FW_VERSION = "\(.*\)";/\1/p' src/main.cpp)
OUT=../docs/firmware
mkdir -p $OUT
cp .pio/build/sc64link/bootloader.bin .pio/build/sc64link/partitions.bin .pio/build/sc64link/firmware.bin $OUT/
cp ~/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin $OUT/
cat > $OUT/manifest.json <<JSON
{
  "name": "SC64 Link",
  "version": "$VERSION",
  "new_install_prompt_erase": true,
  "builds": [
    {
      "chipFamily": "ESP32-S3",
      "parts": [
        { "path": "bootloader.bin", "offset": 0 },
        { "path": "partitions.bin", "offset": 32768 },
        { "path": "boot_app0.bin", "offset": 57344 },
        { "path": "firmware.bin", "offset": 65536 }
      ]
    }
  ]
}
JSON
ls -la $OUT
