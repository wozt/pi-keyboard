/* app slot: stored at flash offset 0x10000, below the boot-control
 * block at 0x3f0000 — the bootloader vector-jumps to it, so it must
 * be linked at the address it runs from (no bootrom chain) */
FLASH(rx) : ORIGIN = 0x10010000, LENGTH = 0x3e0000
