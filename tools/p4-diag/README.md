# PicoCalc ESP32-P4 diagnostic

A small firmware that checks, one at a time, everything PicoMultiLoader needs from a Waveshare
ESP32-P4-WIFI6 in the PicoCalc, and says what is wrong. Use it when the loader shows a blank
screen, can't read the SD card, or doesn't find the keyboard.

| Test | What it shows |
|---|---|
| Chip | Revision (PML needs v3.x), flash, PSRAM, and why it last reset: a *brownout* is a power problem |
| Pins | Each PicoCalc line, read with the P4's pull-up and pull-down. The mainboard pulls the keyboard I2C lines up, so seeing that proves the module reaches the mainboard |
| Keyboard | The PicoCalc's keyboard chip at I2C 0x1F: BIOS version, battery |
| LCD | The panel's ID, then full red, green, blue and white screens |
| SD card | One raw command to the card (does it answer at all?), then mounting at 400 kHz, 4 MHz and 20 MHz (the loader's speed), and a read test |

It ends with a verdict and what to try.

## Run it

1. Switch the PicoCalc on, with a card in the SD slot.
2. Flash the diagnostic over the module's USB-C port (it replaces the loader for now):
   ```
   esptool --chip esp32p4 -p PORT -b 460800 write-flash 0x0 p4-diag-full.bin
   ```
   `PORT` is `/dev/ttyACM0` on Linux, `COMx` on Windows.
3. Open the serial port at 115200 baud (`tio /dev/ttyACM0`, `minicom -D /dev/ttyACM0`, or PuTTY on
   Windows), then press the module's reset button. The report prints there, and on the PicoCalc
   screen if the LCD works.
4. Note whether the screen showed red, green, blue and white.
5. Keys, on the PicoCalc or in the terminal: **R** runs everything again, **L** the LCD test,
   **S** the SD test (to try another card).
6. Put the loader back:
   ```
   esptool --chip esp32p4 -p PORT -b 460800 write-flash 0x0 PicoMultiLoader-v1.3.2-esp32p4-full.bin
   ```
   The loader then starts; pick your app on the SD card again to run it.

## What a working PicoCalc prints

Readings from a working Waveshare ESP32-P4-WIFI6 in a PicoCalc (BIOS 1.6), switched on, with a 32 GB card:

- **Pins:**
  - KBD SDA, KBD SCL, LCD MISO and LCD CS read `H`.
  - Everything else reads `U`.
  - SD MISO may read `L`: the card can hold it low after a reset. That is not a fault.
- **Keyboard:** "Keyboard chip answers, BIOS 1.6" and the battery level.
- **LCD:**
  - The panel ID reads `FF FF FF FF` even on a working screen.
  - Judge the LCD by the red, green, blue and white screens instead.
- **SD:** the card answers CMD0 and mounts at 400 kHz, 4 MHz and 20 MHz. Reading 792 KB takes about 470 ms.

With the PicoCalc **switched off** and the module powered over USB alone:
- the I2C lines still read `H`;
- all four SD lines read `L`;
- the keyboard and the card are silent.

The verdict then says the PicoCalc is probably off. The loader in the same state logs "Failed to mount SD card" and "No keyboard".

## Build

`sh tools/p4-diag/build.sh` builds it with the isolated ESP32-P4 Arduino core (core 3.3.10, as the
other PicoCalc P4 apps) into `build-p4-diag/`: `p4-diag-full.bin` (flash at `0x0`) and
`p4-diag-app.bin` (the app alone).
