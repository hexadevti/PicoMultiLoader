// pimoroni_pico_lipo2_rp2350.h - Pimoroni Pico LiPo 2 (RP2350B, 16 MB flash, 8 MB PSRAM, no
// wireless), for PicoMultiLoader in the PicoCalc's Pico socket. The Pico SDK 2.1 has no header for
// this board; this one follows the SDK's pimoroni_pico_plus2_rp2350.h.
//
//   cmake -B build-lipo2 -G Ninja -DPICO_BOARD=pimoroni_pico_lipo2_rp2350
//
// GP0-GP28 on the 40-pin header are where a Pico has them, so the PicoCalc pin map (src/board.h)
// is the same. Only what the loader needs is defined here: it doesn't use the LED, the button,
// the battery sense or the PSRAM (apps set up the PSRAM themselves).

// -----------------------------------------------------
// NOTE: THIS HEADER IS ALSO INCLUDED BY ASSEMBLER SO
//       SHOULD ONLY CONSIST OF PREPROCESSOR DIRECTIVES
// -----------------------------------------------------

// pico_cmake_set PICO_PLATFORM=rp2350

#ifndef _BOARDS_PIMORONI_PICO_LIPO2_RP2350_H
#define _BOARDS_PIMORONI_PICO_LIPO2_RP2350_H

// For board detection
#define PIMORONI_PICO_LIPO2_RP2350

// RP2350B: 48 GPIOs (the extra ones are on the board's other pads, not the Pico header)
#define PICO_RP2350A 0

// PSRAM chip select (QMI CS1), as on the other Pimoroni RP2350B boards
#define PIMORONI_PICO_LIPO2_PSRAM_CS_PIN 47

// --- UART ---
#ifndef PICO_DEFAULT_UART
#define PICO_DEFAULT_UART 0
#endif
#ifndef PICO_DEFAULT_UART_TX_PIN
#define PICO_DEFAULT_UART_TX_PIN 0
#endif
#ifndef PICO_DEFAULT_UART_RX_PIN
#define PICO_DEFAULT_UART_RX_PIN 1
#endif

// --- FLASH ---
#define PICO_BOOT_STAGE2_CHOOSE_W25Q080 1

#ifndef PICO_FLASH_SPI_CLKDIV
#define PICO_FLASH_SPI_CLKDIV 2
#endif

// pico_cmake_set_default PICO_FLASH_SIZE_BYTES = (16 * 1024 * 1024)
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (16 * 1024 * 1024)
#endif

// pico_cmake_set_default PICO_RP2350_A2_SUPPORTED = 1
#ifndef PICO_RP2350_A2_SUPPORTED
#define PICO_RP2350_A2_SUPPORTED 1
#endif

#endif
