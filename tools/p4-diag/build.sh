#!/bin/sh
# build.sh - build the PicoCalc ESP32-P4 diagnostic with the isolated P4 Arduino core (as emu8 and
# the other P4 apps). Output in build-p4-diag/ at the repository root:
#   p4-diag-full.bin  bootloader + partition table + app: flash at 0x0
#   p4-diag-app.bin   the app alone
set -e
here=$(cd "$(dirname "$0")" && pwd)
out="$here/../../build-p4-diag"
mkdir -p "$out"
ARDUINO_DIRECTORIES_DATA="$HOME/.emu6502-p4/data" ARDUINO_DIRECTORIES_USER="$HOME/.emu6502-p4/user" \
arduino-cli compile \
  --fqbn esp32:esp32:esp32p4:PSRAM=enabled,FlashSize=16M,ChipVariant=postv3,PartitionScheme=huge_app,DebugLevel=error \
  --build-path "$out/build" "$here"
b="$out/build"
cp "$b/p4-diag.ino.bin" "$out/p4-diag-app.bin"
# The merged image without the 16 MB padding: bootloader at 0x2000, partitions 0x8000,
# boot_app0 (otadata) 0xe000, app 0x10000.
boot_app0=$(find "$HOME/.emu6502-p4/data/packages/esp32/hardware/esp32" -name boot_app0.bin | head -1)
esptool --chip esp32p4 merge_bin -o "$out/p4-diag-full.bin" --flash_mode dio --flash_freq 80m --flash_size 16MB \
  0x2000 "$b/p4-diag.ino.bootloader.bin" 0x8000 "$b/p4-diag.ino.partitions.bin" \
  0xe000 "$boot_app0" 0x10000 "$b/p4-diag.ino.bin"
ls -l "$out"/p4-diag-*.bin
