# PicoDrive in Genesis Plus GX ULTIMATE

The Sega 32X games of Genesis Plus GX ULTIMATE run on this copy of
[PicoDrive](https://github.com/irixxxx/picodrive) (notaz, irixxxx, fDave and
others, see AUTHORS), commit `07abb00550528f7bf53087d932dd3d747cf2d0df`,
through its libretro core (`platform/libretro`). PicoDrive's license is in
COPYING: non-commercial use, modified versions with their source code.

Left out of this copy: the platform front ends other than `common`,
`libretro` and `libpicofe`, the ARM CPU cores (`cpu/cyclone`, `cpu/DrZ80`),
`pico/cd/libchdr`, and of `dr_libs` all but `dr_mp3.h`. The CHD images (of the
Mega CD 32X games) are read with the libchdr of Genesis Plus GX
(`core/cd_hw/libchdr`), which `Makefile.gx` copies into `pico/cd/libchdr`
(ignored by git) for the build, with `use_libchdr=1`.

Changed (with `GPGX_ULTIMATE`): `find_bios()` in
`platform/libretro/libretro.c` first tries the Mega CD BIOS files set in
Genesis Plus GX ULTIMATE's System ROM Paths (`gx_cd_bios_path()`, in
`gx/pico32x.c`), then PicoDrive's own names in the `bios` folder. The Mega CD
32X games (a Mega CD disc that needs the 32X too) run on PicoDrive's Mega CD
with its 32X; `gx/pico32x.c` sends them to PicoDrive.

Changed (with `GPGX_ULTIMATE`): the Mega CD images (the files of a .cue, an
.iso, a .chd) are read ahead by a thread of Genesis Plus GX ULTIMATE
(`gx/pico32x_cd.c`), so a sector read does not stop the emulation while the SD
card or USB device answers. `pico/cd/cd_image.c` asks for it with
`pm_readahead()` after opening a track file. In `pico/cart.c`, `pm_read()`,
`pm_seek()` and `pm_close()` of a file then go through `gx_cdra_read()`,
`gx_cdra_seek()` and `gx_cdra_close()`; the CHD reader takes its hunks from
`gx_cdra_hunk()` (read and decompressed ahead with the thread's own CHD
handle) and its seeks tell `gx_cdra_seek_hunk()`. They are weak: without them
the images are read as before.

Added (with `GPGX_ULTIMATE` and `PPROF`, a diagnostic build, `make PROF=1` in
Genesis Plus GX ULTIMATE): `pico/gx_pprof.h`
gives PicoDrive's profiler points (`pprof_start`, `pprof_end`) a stack on the
Wii's time base, read by `gx/pico32x.c`; `pico_int.h` includes it instead of
`platform/linux/pprof.h`. New points: the 32X picture (`draw32x`), the SH-2
sync (`sync32x`, was `m68k`), the SH-2 code translated (`drc`, in
`cpu/sh2/compiler.c`) and the CD image reads (`cdread`, in `pico/cd/cdd.c` and
`pico/sound/sound.c`); `pico/draw.c` and `pico/sound/sound.c` end their point
before an early return.

Changed (with `GPGX_ULTIMATE`): `PicoCartAlloc()` in `pico/cart.c` takes a ROM
of more than 4 MB (the SSF2 bank mapper of the big 32X games) at its size
rounded up to 512 KB, not to the next power of two, so a 20 MB game takes
20 MB of the Wii's memory instead of 32 MB. The banks of the mapper are
checked against `Pico.romsize`.

Changed: `Byteswap()` in `pico/cart.c` copies the data on big endian CPUs
when the destination is another buffer (it did nothing there, so the 32X BIOS
files were never copied on the Wii and the games stayed on a black screen).

Changed: `PicoCartUnload()` in `pico/cart.c` undoes the idle loop patches
(`SekFinishIdleDet()`) before it frees the 32X memory, not after: the patches
of a 32X game are often in its 68k ROM bank, in that memory, and were written
back into freed memory when the game was unloaded.

Changed: `platform/libretro/libretro.c` (built with `GPGX_ULTIMATE`) also
reads the 32X settings of PicoDrive's own menu as options: PWM sound, PWM IRQ
optimization, idle loop detection and the SH-2 cycles (`picodrive_gx_*`), and
sets the SH-2 cores up again when the recompiler is turned on or off during a
game. They are in Genesis Plus GX ULTIMATE's System Settings > 32X Settings.

Changed: `retro_unload_game()` (with `GPGX_ULTIMATE`) frees the game (ROM, 32X
memory, recompiler tables, about 11 MB with a 4 MB game) at once, instead of
at the next load: Genesis Plus GX ULTIMATE goes on with its own games.

Changed: `pico/32x/32x.c` (with `GPGX_ULTIMATE`) counts the time each SH-2
runs (`gx_sh2_run_cycles`, with `gx_32x_cycles()` for the 68k cycle count),
for the automatic SH-2 overclock of `gx/pico32x.c`, which sets the speeds with
`Pico32xSetClocks()`.

Changed (with `GPGX_ULTIMATE`), for the automatic 68k overclock of
`gx/pico32x.c`: the FAME 68k core (`cpu/fame/famec.c`, `famec_opcodes.h`)
counts the cycles the main 68k waits, stopped or on an idle loop
(`gx_m68k_idle`), `pico/pico_cmn.c` the cycles it runs (`gx_m68k_cycles`) and
both from the start of a frame to its vertical interrupt
(`gx_m68k_vint_cycles`, `gx_m68k_vint_idle`), and
`platform/libretro/libretro.c` sets the overclock
(`gx_m68k_set_overclock()`).

Added (with `GPGX_ULTIMATE`) in `platform/libretro/libretro.c`: the codes of
Genesis Plus GX ULTIMATE's cheat menu on a 32X game, `gx_cheat_rom()` (ROM,
also in the copy of the first 64 KB the 68k reads in 32X mode),
`gx_cheat_code_changed()` (drops the SH-2 recompiled code after ROM patches)
and `gx_cheat_ram()` (68k RAM and 32X SDRAM, with the recompiled code there
dropped when it changes). PicoDrive's own cheat code (`pico/patch.c`) is not
used.

Changed (with `GPGX_ULTIMATE`), so the FM and PSG sound of the 32X games
follows Genesis Plus GX ULTIMATE's Audio settings: `pico/sound/ym2612.c` and
`pico/sound/sound.c` (the FM DAC) scale the FM output by `gx_fm_gain`, and
`pico/sound/sn76496.c` the PSG output by `gx_psg_gain` (256 is PicoDrive's own
level), which `gx/pico32x.c` sets from the FM and PSG volumes. Its YM2612 Type
and High-Quality FM choose PicoDrive's FM chip and FM filtering, and the
Genesis Plus GX filters and mono output are applied to the mixed sound.

Not changed, used as it is: the frame skip of the libretro core
(`picodrive_frameskip` "auto"), with `gx/pico32x.c` as the frontend's audio
buffer status: it says which frames to skip (32X Settings > Frame Skip).

Added: `Makefile.gx` and `pico32x_keep.txt`, which build the core for the Wii
and make `picodrive_core.o` of it (see `Makefile.wii`), and this file. The front end
is `gx/pico32x.c`.
