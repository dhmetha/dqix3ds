# Architecture

## The principle

A DS game is a program for two ARM processors: an ARM9 at 67 MHz that runs the game, and an
ARM7 at 33 MHz that handles sound, the touch screen and Wi-Fi. The game drives the DS hardware
directly (2D and 3D display, sound, memory transfers): there is no operating system in between.

dqix3ds splits the work into two parts:

1. **The recompiler** (Python, on PC) reads the ROM, finds every function of the game and
   translates it into C. This C is compiled for the 3DS: the game's code runs directly on the
   ARM11 processor, at 804 MHz on New 3DS, instead of 67 MHz.
2. **The runtime** (C) replaces the DS hardware: memory, interrupts, timers, transfers,
   cartridge and save, 2D and 3D display on the 3DS graphics chip (PICA200), and sound.

The target is the console itself: every step is validated on a real 3DS. The same runtime also
compiles for PC, where development and debugging are faster; a 3DS emulator is not a target.

The split between platforms is clean: `boot.c` and the rest of the runtime are shared;
`main_3ds.c` and `coro_ctr.c` (3DS), `main_pc.c` and `coro_win32.c` (PC) connect it to the
machine (`platform.h`: input, frame pacing, log, exit).

On the 3DS, the developers' tools are in the debug build only (CMake option `DQIX3DS_DEBUG`,
`build --debug`, define `DQIX_DEBUG`): the diagnostics session and the log on the SD card
(`diag.c`, `log.c`, which do nothing until a session is opened), the captures, the live link
with the PC and its remote control (`net_3ds.c`, `sha256.c`), the sampling profiler
(`sampler_3ds.c`, and the generated functions noting themselves, `DQIX_PROF_FN`), the speed and
the load on the screen. The normal build, the default, compiles none of them: the game alone,
with an error screen if it stops. The PC build always has its tools.

## What the repository contains, what the user provides

The repository is shareable: it contains only tools, code written for the project and facts
about the game (SHA-1 hash of the ROM, addresses, function names taken from dqix-decomp, which
is in the public domain). Not a single byte of the game, and nothing from Nintendo: no BIOS, no
firmware, no keys. The runtime itself reimplements what the DS BIOS and firmware do.

The user provides what cannot be shared: their copy of the game (and, if they wish, their
save). `python dqix3ds.py build` does everything else on their machine: extraction,
translation into C, icon and titles taken from the ROM's banner, compilation, a folder ready
for the SD card. What comes out of it contains the game: it is for their console, not for
sharing.

```
ROM .nds ──extract──▶ decompressed code ──analyze──▶ functions ──recomp──▶ generated C
                                                                                │
                     config/ (fixes, settings) ─────────────────────────────────┤
                                                                                ▼
                                            runtime (3DS or PC) ──compilation──▶ .cia / .exe
```

## What we know about Dragon Quest IX (YDQP)

The figures below are those of the European version. The American (YDQE) and Japanese (YDQJ)
versions have the same layout (35 overlays in the same regions), but their code is at other
addresses: a few bytes lower for the American version, lower still for the Japanese version,
whose overlays are also loaded elsewhere. Hence a function list and addresses per version
(`config/functions/`, `config/game.toml`).

Found by `python dqix3ds.py extract`:

- ARM9: 972 KiB fixed at 0x02000000, plus 6 KiB copied to ITCM at startup. NitroSDK 4.2.
- 35 overlays (2.1 MiB): pieces of code that the game loads on demand. They are spread over 6
  distinct memory regions, with only one overlay loaded per region at a time.
- ARM7: 164 KiB, Nintendo's standard sound and system component.
- Embedded libraries: Mobiclip (cutscene videos), local Wi-Fi, Nintendo Wi-Fi Connection
  (a service shut down since 2014, to be neutralized).
- 7,516 data files.

Found by `python dqix3ds.py analyze`:

- 14,809 functions, totalling 726,528 executable instructions. The game is almost entirely
  ARM code: only 184 functions are Thumb, almost all of them in overlay 31.
- 441 jump tables (the `switch` statements of the original C), all recognized.
- 1,115 indirect calls (virtual methods, function pointers), resolved at run time.
- 654 calls target a region shared by several overlays: the target depends on the overlay
  loaded at that moment.
- Overlay 29 contains the anti-copy code, encrypted in the ROM and decrypted by the game at
  startup. It cannot be recompiled ahead of time: the runtime's interpreter executes it.

## External sources

- **[dqix-decomp](https://github.com/DQIX/dqix-decomp)** (public domain): its European,
  American and Japanese configurations target exactly our ROMs. We import its function lists
  (`config/functions/`, via `import-functions`), which our analysis completes.
- **DQ9Recompiled** (MIT) and **dqix-enhanced** (GPL-3.0): recompilations of DQIX for PC
  and Android. They prove that the game's code can be recompiled, and their fixes (60 fps
  mode) serve as a reference for understanding the game. Their code is not reused
  (see "License").

What does not exist yet, and this is the bulk of the work, is a runtime for the 3DS.

## Design choices

**Translation into C, one C function per game function.** The DS processor's registers are
local variables, which the compiler places in the ARM11's registers. Direct calls become C
calls. Indirect jumps (function pointers, jump tables) go through a "DS address → C function"
lookup table. A fallback interpreter executes any code that was not found ahead of time.

**Overlays.** Each overlay is recompiled separately. The runtime knows which overlay occupies
each region, and the lookup table picks the right function.

**Memory.** A page table with 16 KiB pages maps DS addresses onto 3DS memory: main RAM and its
mirrors, ITCM, DTCM, WRAM. A read or a write to RAM costs a few instructions. Hardware
addresses (registers, VRAM) go through dedicated functions. When the recompiler can prove that
an access targets RAM, it generates a direct access.

**Threads.** The Nintendo SDK's small thread system is replaced by coroutines, each game
thread having its own stack. The code that switches threads is replaced by a call into the
runtime: it is the only place where execution leaves the "C call/return" model.

**Timing and interrupts.** The game syncs itself to the screen refresh (VBlank). The runtime
runs the game until it waits for VBlank, then processes the frame: interrupts, rendering,
sound. The hardware responds instantly (transfers, 3D computations), so loops that wait for an
operation to finish exit immediately. A loop that waits for another game thread without
sleeping (the background loader) is treated like the Halt instruction: an iteration that
changes nothing lets time advance to the next interrupt.

**Display.**
- 2D: a software renderer working line by line, simple and exact (`gpu2d.c`). On New 3DS, the
  game copies each line's registers at its HBlank and a thread on the third core draws; the
  game waits for the last line at VBlank, before touching video memory.
- 3D: the game's 3D commands (matrices, vertices, textures) are processed by the runtime
  (`gpu3d.c`, in fixed point like the DS: what the game reads back is exact); the frame's
  polygon list is drawn by the PICA200 (`pica3d.c`), or in software (`render3d.c`) on PC and
  as a fallback. DS textures, which use palettes that the PICA200 does not support, are
  converted and cached.
- DS effects: outlines (edge marking) and fog are applied afterwards on the read-back image,
  using depth and stencil; toon shading, transparency and shadow polygons follow the DS. As on
  a DS, only pixels on the edge of their polygon can be outlined: the stencil's top bit marks
  them, and a polygon with transparent texels is drawn as an edge ring and an inside.
- Screens (`main_3ds.c`): on New 3DS, each 256×192 DS picture is enlarged to 320×240, the height
  of the 3DS screens (the whole bottom screen; on top, a band of 40 columns on each side keeps
  the 4:3). Every 4 pixels give 5, in both directions: the first and last are the pixels
  themselves, the three others mix two neighbours (weights 3/32, 16/32, 29/32), as a picture
  doubled and then smoothed would. A thread on the second core does it, following the 2D thread
  line by line; at VBlank the game waits for it only within the time left in the frame,
  otherwise the pictures go to the screens at the next VBlank. On the other models, the
  pictures are copied at their size.

**Sound.** The ARM7 is recompiled like the ARM9. Its 16 sound channels are mixed by the runtime
and then played by the 3DS DSP. All of this runs on a core separate from the game.

**Controls.** The 3DS buttons are those of the DS. The game moves the hero either with the
D-pad, in eight directions (turned by the camera, and pulled toward the line of the path), or
with a stylus drag on the bottom screen, at any angle. The circle pad gives the game the D-pad
(menus), and in the field the runtime answers the game's hero-control function with the pad's
own angle, as the stylus does (`stick.c`). The pad's direction, one of 256, is recorded with the
buttons, so sessions replay exactly. ZL and ZR, which the DS does not have, set the speed
(`main_3ds.c`): 1, 1.5, 2, 3 or 4 DS frames per VBlank of the console. Between two VBlanks the
frames follow each other without waiting, and only the one the screens get is drawn. The game
itself sees the same frames at any speed, so the speed does not change a replay.

**Cartridge and save.** Cartridge reads fetch the data from the SD card: no more cartridge
loading times. The save keeps the DS format: you can take over your current `.sav` file
(nds-bootstrap, flashcard) and send it back there.

## Target consoles

| | Old 3DS / 2DS | New 3DS / New 3DS XL / New 2DS XL |
|---|---|---|
| Processor | 268 MHz, 2 cores | 804 MHz, 4 cores, L2 cache |
| Memory for the game | ~64 MiB | ~124 MiB (178 MiB in extended mode) |
| Screens | 400×240 and 320×240 | identical |
| Goal | as good as possible, to be assessed once performance is measured | stable 30 fps, then options |

The XL models have the same screens, only larger: nothing to adapt. The only difference that
matters is the power of the New 3DS. A single application for all of them: it requests the
804 MHz and the L2 cache when they exist, and displays its speed so that each model can be
measured. On Old 3DS, the translated code (33 MiB) fits in the available memory; the speed will
tell how far we can go.

## What will come on top

Once the game is faithful to the original:
- top screen at 400×240 (widened 3D camera, repositioned interface);
- 60 fps as an option: the game's speed depends on the number of frames, so the game logic has
  to be modified, as DQ9Recompiled did;
- 3D drawn at the resolution of the enlarged pictures (the DS's 2D, text and menus only exist at
  256×192; the 3D could be drawn by the PICA200 at 320×240 and combined with them);
- choice of rendering: sharp 1:1 pixels or enlarged;
- possibly stereoscopic 3D.

## License

MIT (`LICENSE` file at the root): free for any use, provided that the copyright notice (which
names dqix3ds and its web address) and the license are kept in copies, together with the
disclaimer of warranty and liability.

Consequence for development: no GPL-licensed code may enter the repository (melonDS,
dqix-enhanced...), because it would impose the GPL on the whole. These projects and GBATEK
serve to understand how the hardware and the game behave; the code is written here.
MIT-licensed code (DQ9Recompiled) can only be reused with its copyright notice, kept alongside
it. The linked libraries (libctru, citro3d, SDL3) are under the zlib license, which is
compatible.
