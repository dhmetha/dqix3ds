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

The target is the console itself: every step is validated on a real one, so far a New 3DS. The
same runtime also compiles for PC, where development and debugging are faster; a 3DS emulator is
not a target.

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
- **pycgfx** (MIT, https://github.com/skyfloogle/pycgfx): layout of the 3D models the HOME Menu
  shows. `tools/dqix3ds/cgfx.py` writes them with its own code. The scene is made on the
  user's PC (`banner3d.py`) from the 3D models and pictures of their ROM (`nds3d.py` reads them,
  `relief.py` prepares them).
- **3dsDL** (https://github.com/ankushKun/3dsDL), **3ds-d2** (https://github.com/exsilium/3ds-d2),
  **ClouDS Music FA** (https://github.com/Epic0522/ClouDS-Music-FA), **YANBF**
  (https://github.com/lifehackerhansol/YANBF) and **Universal-Updater**
  (https://github.com/Universal-Team/Universal-Updater): 3D models that the HOME Menu of a real console
  shows, and notes on those that crash it. `cgfx.py` refuses what goes beyond them, and says what the
  HOME Menu needs. Their code is not reused.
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
At a call or a return, only the registers and flags that changed and that somebody may read are
put back in the CPU state (`_Needs` in `recomp.py` works out, over the whole program, what each
function reads and leaves): 3.6 words on average instead of 17.
Most functions give back r4 to r11 and the stack pointer as they found them. `_Kept` proves it from
their code (14,330 of 15,111), and their callers do not read these registers again. A function reached
through a pointer is taken to do the same, by the calling convention; for those not proven, `rt_call`
compares the registers and writes a warning in the log.

**Functions answered by the runtime.** A few of the game's library functions, listed in
`config/game.toml` for each version, call the runtime first (`hook_...`), which does the same work
natively or shortens it: 3D commands sent in blocks (`gpu3d.c`), vectors made one long (`io.c`),
files looked for by name (`cart.c`: the names that cannot be the one sought are passed over, and
a search in an archive in memory starts at the right file). In the searches, the game still checks
what it is given.

**Overlays.** Each overlay is recompiled separately. The runtime knows which overlay occupies
each region, and the lookup table picks the right function.

**Memory.** A page table with 16 KiB pages maps DS addresses onto 3DS memory: main RAM and its
mirrors, ITCM, DTCM, WRAM. A read or a write to RAM costs a few instructions. Hardware
addresses (registers, VRAM) go through dedicated functions. When the recompiler can prove that
an access targets RAM, it generates a direct access.
On 3DS, the main RAM, its mirror and the DTCM are also mapped at one fixed place, laid out as the DS
sees them (`mem_window_init`). Nine accesses in ten fall there: one comparison instead of the table, and
one for all the fields of an object. Accesses to the stack need none: the stack pointer is checked where
it is set.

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
  game copies each line's registers at its HBlank, and at the VBlank the graphics memory the 2D
  reads; a thread on the third core draws the frame from these copies while the game computes the
  next one. On PC and on the other models, each line is drawn at once.
- 3D: the game's 3D commands (matrices, vertices, textures) are processed by the runtime
  (`gpu3d.c`, in fixed point like the DS: what the game reads back is exact); the frame's
  polygon list is drawn by the PICA200 (`pica3d.c`), or in software (`render3d.c`) on PC and
  as a fallback. DS textures, which use palettes that the PICA200 does not support, are
  converted and cached.
- DS effects: toon shading and transparency follow the DS (shadow polygons, which the game does
  not use, are only drawn by the software renderer). Outlines (edge marking) and fog are worked
  out by the PICA200 when it puts the screens together (below); otherwise by the processor, on the image read back with its depth and stencil. As on a DS, only
  pixels on the edge of their polygon can be outlined: the stencil's top bit marks them, and a
  polygon with transparent texels is drawn as an edge ring and an inside. The PICA200's drawing
  notes where each texture has them, in 16×16 cells: a polygon that shows none is drawn whole.
- Screens put together by the PICA200 (`g_direct3d`, `pica3d_compose`), the usual way on New 3DS:
  - Nothing is read back. The 3D is drawn at the screens' size into a texture, its outlines worked
    out by the GPU from the polygon numbers in the stencil, its fog from a table. The compositor
    gives, for engine A, what lies over the 3D (colour and how much of the 3D shows through) and
    what lies under it; the GPU enlarges them by 1.25 and puts the three together.
  - Only the 2D lines that changed are drawn again (`find_dirty`): their registers, the sprites on
    them, or their engine's memory and palettes, compared while they are copied at the VBlank.
  - 60 pictures a second from a game that draws its 3D 30 times: between two lists, a picture
    halfway (`mid_list`, render3d.c). `gpu3d.c` notes each group of vertices sent under one matrix;
    the same group in the list before gives its movement, and half of it moves its vertices. A
    group not found, or that jumped, stays where it is. The halfway picture is shown first, the
    list's own at the next refresh, each handed over just after a refresh so that none is replaced
    before it was seen.
    The polygons are gone through once for both pictures (`pica3d_draw_scenes`), without holding the
    GPU, so the 2D's thread can put the screens together meanwhile. The GPU gets the halfway picture
    alone, and the list's own once the screens were put together from the first (`send_later`): in a
    heavy place, waiting for both made the first one miss its refresh.
  - The top screen is wide as described below (`g_wide3d`), its polygons kept a little further out
    on all sides, for what enters the halfway pictures by an edge.
  - A screen whose picture did not change is not put together again (`screens_changed`): it keeps the
    one it shows.
  - The insides of opaque polygons with holes are drawn together while they share their settings, not one by one
    (`pica3d.c`).
  - Each screen has three buffers: a picture handed over is shown at the next refresh, and until
    then the one before is still on the screen; with two, the next one was drawn over it.
  - If a start with this way stops within its first ten seconds (`ecrans.essai` is still there), the
    next one uses the way below.
- Screens without that (`main_3ds.c`): on New 3DS, the pictures are 320×240, the height of the
  3DS screens (the whole bottom screen; on top, a band of 40 columns on each side keeps the 4:3).
  - The 3D is drawn at that size (`g_hires3d`): the PICA200 draws the polygons into a 320×240
    picture (the vertices are in the DS's clip space, so only the viewport changes), and the
    outlines and the fog are worked out on it as on the DS's (`finish_rows_hr`, one pixel wide at
    that size). The compositor's 256×192 picture is taken from it, 4 pixels of every 5 in each
    direction (those nearest each DS pixel's middle; an outline on a row or column left out goes
    to the next DS pixel). On PC, with that picture enlarged as input, the result is the DS
    finishing to the pixel (`DQIX_CHECK_HIRES`).
  - The rest is enlarged: every 4 pixels give 5, in both directions, the first and last being
    the pixels themselves and the three others mixing two neighbours (weights 3/32, 16/32,
    29/32), as a picture doubled and then smoothed would.
  - The compositor notes the pixels of engine A that show the 3D as it is (`g_pure3d`: 3D on top,
    no blending, no fade, no master brightness): there the screens take the 3D drawn at their
    size, elsewhere the enlarged picture. Flat polygons are left to the enlarged picture:
    textured, one w for all vertices, one texel per DS pixel, not turned (the game's text, icons
    and some characters drawn as sprites), only where their texture is not transparent; drawn at
    1.25 pixels per texel they would be uneven.
  - Wide top screen (`g_wide3d`): when the 3D is on the top screen (POWCNT1 bit 15), its frames
    are drawn 400×240, the DS's view in the middle 320 columns. The geometry engine (`gpu3d.c`)
    clips the polygons of the scene (perspective projection, whole-width viewport) at
    x = ±1.25 w instead of ±w, and keeps those only visible there; the polygon and vertex
    counts the game reads stay the DS's (`ds_np`, `ds_nv`). An orthographic polygon across the
    DS's whole width (a backdrop, a fade over the screen) is carried on to the new edges, its
    colour and texture coordinates extrapolated; the game's text and windows stay in the middle.
    The sides show that 3D as the DS picture shows the 3D at its first and last pixel of the
    line (`g_side3d`): as it is, with the same brightness effects, or black. What the game
    itself leaves out (objects out of the DS's view) is missing there.
  - A thread on the second core does it, following the 2D thread line by line; at VBlank the
    game waits for it only within the time left in the frame, otherwise the pictures go to the
    screens at the next VBlank. On the other models, the pictures are copied at their size.

**ARM7 and sound.** The ARM7 is not recompiled. The runtime answers in its place (`arm7.c`) what the
game asks of it: the start-up exchange, the save, the touch screen, the buttons and the clock. It
does not answer the wireless requests: local multiplayer is out of scope.

The sound is in three parts (`sound.h`), which share only the registers of the DS's 16 channels, one set
for each sound frame (5.2 ms):
- the driver (`sound.c`) runs the game's commands and sequences as the ARM7 does, on the game's thread and
  in the game's time, because the game waits on them. It is written from the behaviour of the game's own
  driver. Both were run side by side on a PC, on every sequence of the game and on random mixes: the
  registers are the same, bit for bit (this test is not in the repository);
- the mixer (`mixer.c`) turns these registers into samples: PCM, ADPCM, square waves and noise, without
  interpolation, as on the DS;
- each platform plays the samples. On the 3DS (`audio_3ds.c`), a thread mixes them on the third core
  into a ring that two CSND channels play. The DSP would need a program that each user has to extract
  from their console first; CSND needs nothing, and runs at the DS's own rate.

The game gives its sound frames in bursts, once per picture. 20 ms of sound wait ahead of them. The mixer
makes a frame a few samples longer or shorter to stay there, without changing the pitch; when the game is
late, the last notes go on, then fade out. At x2 to x4 the frames are shorter: the music goes faster, at
the same pitch. The opening video's music is a stream: the game refills its buffer as it is played, so it
follows the game's time exactly.

**Controls.** The 3DS buttons are those of the DS. The game moves the hero either with the
D-pad, in eight directions (turned by the camera, and pulled toward the line of the path), or
with a stylus drag on the bottom screen, at any angle. The circle pad gives the game the D-pad
(menus), and in the field the runtime answers the game's hero-control function with the pad's
own angle, as the stylus does (`stick.c`). The pad's direction, one of 256, is recorded with the
buttons, so sessions replay exactly. ZL and ZR, which the DS does not have, set the speed
(`main_3ds.c`): 1, 2, 3 or 4 DS frames per VBlank of the console. Between two VBlanks the
frames follow each other without waiting, and only the one the screens get is drawn. From x2 on
(`fast_forward`), the game makes at least one 3D list per refresh: there is no halfway picture, and
the third core draws only the lists a picture shows, when the 2D's thread is free to take it. When the
console does not reach the speed asked for, the frames to draw are chosen by the time since the last
one. The game itself sees the same frames at any speed, so the speed does not change a replay.

**Cartridge and save.** Cartridge reads fetch the data from the SD card, in pieces of 16 KiB
(`cart.c`); the last 8 MiB read stay in memory on New 3DS, and a thread reads ahead when a file
is read from start to end. The save keeps the DS format: you can take over your current `.sav`
file (nds-bootstrap, flashcard) and send it back there. The game writes it a page at a time; the
file is written once, 8 frames after the last page, and when the application is closed.

## Target consoles

| | Old 3DS / 2DS | New 3DS / New 3DS XL / New 2DS XL |
|---|---|---|
| Processor | 268 MHz, 2 cores | 804 MHz, 4 cores, L2 cache |
| Memory for the game | ~64 MiB | ~124 MiB (178 MiB in extended mode) |
| Screens | 400×240 and 320×240 | identical |
| Goal | as good as possible; not tested yet, speed not guaranteed | 60 pictures a second, reached in towns and in the field (2026-12-28) |

The XL models have the same screens, only larger: nothing to adapt. The only difference that
matters is the power of the New 3DS. A single application for all of them: it requests the
804 MHz and the L2 cache when they exist, and its debug build displays the speed so that each model
can be measured. On Old 3DS, the application's code (13 MiB) should fit in the available memory. The
speed is the open question: there, the game, the 2D and the 3D's preparation all run on one core.

## What will come on top

Once the game is faithful to the original:
- on the wide top screen, the objects the game leaves out beyond the DS's view (its own culling);
- the 3D's anti-aliasing, which the game asks for and neither renderer does yet.

What was considered and left out, with the reasons, is in [ROADMAP.md](ROADMAP.md#not-planned).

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
