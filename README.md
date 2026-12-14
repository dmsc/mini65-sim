Mini65 - Small 6502 simulator with Atari 8bit bios
==================================================

This is a small 6502 simulator intended to debug command line (console only)
Atari 8-bit programs.

It simulates a subset of the Atari BIOS and includes the Floating Point
package from the Altirra emulator for maximum compatibility.

Currently, the emulated calls are:
- CIO `E:` full Atari editor emulation: 40x24 screen, logical lines,
  wrapping, cursor/margins, tab stops, insert/delete, scrolling and screen
  readback.  A streaming mode is also available with `-o noeditor`.
- DOS `D:` device, implements file reading and writing to the host
  file-system.
- CIO `K:` device, implements character input from the console.
- RTCLOK is emulated using real time.
- A standard memory map with usable RAM up to 0xBFFF is provided.
- SIO disk device, including booting from an ATR disk image.
- Atari cartridge images in CART format (types 1, 2, 12, 13 and 15),
  including cartridge INIT/boot vectors and `$D500-$D5FF` bank switching.

The only hardware registers emulated are POKEY `RANDOM`, GTIA `CONSOL`
and PIA `PORTB` memory banking.

The simulator supports tracing to standard error with optional labels.

Memory map and options
----------------------

Physical memory uses the `SIM65_MAX_RAM` 256K address space:

- `$00000-$0FFFF`: 64K main system RAM (including RAM under the OS ROM)
- `$10000-$1FFFF`: 64K extended RAM (four 16K banks)
- `$20000-$23FFF`: 16K system ROM

  - `$21000-$23FFF` maps logical `$D000-$FFFF`
  - `$20000-$20FFF` maps logical `$C000-$CFFF` in XL mode
  - unused ROM bytes remain undefined

- `$24000-$247FF`: virtual hardware I/O window pages
- `$30000-$3FFFF`: 64K cartridge ROM region

CART images of types 1 (8K at `$A000-$BFFF`), 2 (16K at `$8000-$BFFF`),
12 (32K XEGS, 4 x 8K banks), 13 (64K XEGS, 8 x 8K banks) and 15 (OSS one
chip, 4 x 4K banks) are supported with `-C <file>`.  When no executable or
disk image is given, the cartridge INIT vector at `$BFFE/$BFFF` is called
and then the boot vector at `$BFFA/$BFFB` is started if requested by the
flags at `$BFFD`.  Accesses to `$D500-$D5FF` select banks as defined by
each cartridge type; type 15 can also disable the cartridge to expose
computer RAM.  The OS screen, `MEMTOP` and `RAMTOP` are moved below the
cartridge address range so screen memory does not overlap the cartridge.

XL/XE mode is the default (`-o 800` selects the Atari 800 map with
`$C000-$CFFF` RAM and 12K ROM at `$D000-$FFFF`).  In XL mode PORTB at
`$D301` implements 130XE banking: bit 0 selects OS ROM (1) or RAM under
ROM (0), bits 2-3 select the extended bank at `$4000-$7FFF`, bit 4
selects base RAM (1) or extended bank (0), and bit 5 is ignored.
XL mode also uses the XL OS screen defaults: `SAVMSC = $BC40` and
`MEMTOP = $BC1F`, below the OS ROM.  The hardware I/O window at
`$D000-$D7FF` always overlays mapped RAM or ROM.

Addresses are shown as `PP:LLLL`, where `PP` is the top two hex digits
of the 5-digit physical address and `LLLL` is the logical address (the
low 3 hex digits are shared).

Advanced options include `-o font` (Atari font at `$E000-$E3FF`) and
`-o cioload` (install a 6502 XEX loader at `$0400` that reads through
CIO channel 1 on `C:` from the host XEX file passed on the command line).
The `-B` dump breakpoint writes the full physical memory image, and
profiling is keyed by physical address.  `-B` accepts logical addresses,
labels, `PP:LLLL` hex shorthand and physical addresses; numeric addresses
use C syntax, so physical addresses need a `0x` prefix (for example
`0x30000`), while a bare number is interpreted as decimal.

