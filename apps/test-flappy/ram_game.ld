/* RAM-only game linker script for ESP32-S3 N8R8 baseline.
 *
 * The BIOS loader only allows the game to write into the fixed windows below:
 * - IRAM: 32KB for code
 * - PSRAM: 256KB for data/bss/heap
 * Keep this in sync with `bios/main/game_window.h`.
 */

ENTRY(game_entry)

MEMORY
{
  IRAM (rx)  : ORIGIN = 0x403C3000, LENGTH = 0x8000
  DRAM (rw)  : ORIGIN = 0x3CA60000, LENGTH = 0x40000
}

SECTIONS
{
  .text :
  {
    /* .literal* must precede .text*: l32r can only reach literal pools placed before the code
       that references them. Our own game.c is compiled with -mtext-section-literals (literals
       merged into each function's own .text.* section, so relative order doesn't matter for it),
       but precompiled library code (e.g. libm.a for float math) uses separate .literal.* sections
       that need this global ordering to be valid. */
    *(.literal*)
    *(.text*)
  } > IRAM

  /* Constants (string literals, initializers, lookup tables) live in the PSRAM window, not IRAM:
     IRAM on the ESP32-S3 only allows aligned 32-bit reads through its instruction-bus address,
     so a game reading its own .rodata byte-by-byte (e.g. `char s[8] = "abc";` copying its
     initializer) faults with a LoadStoreError there. */
  .rodata :
  {
    *(.rodata*)
    KEEP(*(.bios_app_info)) /* app version record, see bios.h */
  } > DRAM

  .data :
  {
    *(.data*)
  } > DRAM

  .bss (NOLOAD) :
  {
    *(.bss*)
    *(COMMON)
  } > DRAM

  . = ALIGN(16);
  PROVIDE(end = .);
}
