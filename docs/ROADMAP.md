# Roadmap: Dragon Quest IX on 3DS

Each phase ends with a result that can be verified. If a phase gets stuck, we see it before
having invested in the following ones.

The target is the console: 3DS, 3DS XL, 2DS, New 3DS, New 3DS XL, New 2DS XL. Since
phase 2, each step also produces the 3DS application, to measure the speed on each model as we
go (an emulator does not measure it). So far only the New 3DS has been tested. The 3DS, 3DS XL
and 2DS remain a target, without any guarantee of speed.

## Phase 1: extraction and analysis

- [x] Reading the ROM: header, overlay tables, file system
- [x] Decompression of the ARM9 and the overlays (verified on all 35 overlays)
- [x] ROM verification by SHA-1 (`config/game.toml`)
- [x] Three versions of the game (2026-12-20): European (YDQP), American (YDQE), Japanese
      (YDQJ), recognized by the header code then verified by SHA-1. Each has its own function
      list (`config/functions/`, from dqix-decomp), its addresses in `config/game.toml`
      (replaced functions, runtime addresses, written to `build/gen/version.c`), its build
      folder (`build/`, `build/usa/`, `build/jpn/`), its folder on the SD card and its title on
      the HOME menu. Verified on PC: the American and Japanese versions get as far as the intro
      scene after character creation. Pitfall resolved for the Japanese version: the first
      anti-copy check (`021D9B60`) was taken for a function of overlay 30 at the same address;
      the entry points of the three checks are now declared in overlay 29 for each version
- [x] ARM and Thumb instruction decoder (ARMv5TE), identical to devkitARM's objdump on all
      726,528 executable instructions of the game (`check-decoder`)
- [x] Function list imported from dqix-decomp (`config/functions/eur.tsv`) and completed by
      the analysis: 14,809 functions, 33 of them added
- [x] Flow analysis: code and data separated, 441 jump tables, no unknown targets
- [x] Overlay 29 (encrypted anti-copy code) identified: left to the interpreter

**Result:** `python dqix3ds.py analyze` produces `build/analysis/report.txt`.

## Phase 2: recompiler and minimal runtime (PC)

- [x] C generation for every function (`recomp`): 14,809 functions, 727,594 instructions,
      81 files; 3 instructions left to the runtime, all in replaced functions
- [x] Runtime: processor state, page table, "address → function" table (overlays recognized
      by their contents), fallback ARM/Thumb interpreter
- [x] Interpreter verified against the recompiled code (`DQIX_SELFTEST=interp`: 3,651 cases,
      including the complete decompression of the ARM9, 8 million instructions)
- [x] The game's startup code runs up to its main loop: decompression of the ARM9, anti-copy
      checks of overlay 29 (interpreted), threads, reading the save, intro overlays, then the
      frame loop of overlay 17

**Result:** the game starts on PC, with no picture, with a log of what it does (threads,
loaded overlays, save, exchanges with the ARM7, loops where the time goes).

Console data (resolved on 2026-12-19): at startup, the game reads data that the firmware of a
real console places in memory, including its MAC address (`OS_GetMacAddress`, 6 bytes at
`027FFCF4`). Without this data, it ends up spinning indefinitely on the loading screen that
follows character creation. Startup (`runtime/src/boot.c`) provides it the way the firmware
does, with an address that has a Nintendo prefix.

Resolved on 2026-12-20: the Mobiclip video decoder (overlay 16, hand-written assembly) is
recompiled as well. It goes from one block to another through computed jumps, and calls its
routines by setting lr itself. The analysis now follows both (`tools/dqix3ds/analysis.py`), and
such a jump no longer nests C calls (`tail_run`, `runtime/src/dispatch.c`). On New 3DS the
opening video plays at 59.8 frames per second, without the interpreter (22 to 30 before).

Resolved in phase 4: the game did not react to buttons because the simulated ARM7 wrote X, Y
and the debug button in the layout of the hardware register; the game saw them as permanently
pressed and closed the title screen.

## Phase 3: system

- [x] SDK threads as coroutines, interrupts, VBlank, timers, memory transfers
- [x] Cartridge: ROM reads, `.sav`-compatible save
- [x] Communication between the two processors: a simulated ARM7
      (`runtime/src/arm7.c`) answers the startup synchronization, save requests, the touch
      screen, the clock (console date and time) and the sound commands (phase 5). The game waits on its
      tunes: the church save never completed while every tune ended at once, before 2026-12-20.
      Sessions recorded before replay with that old timing (`son=` line of `session.txt`). The ARM7 itself
      will not be recompiled: in the 75 sessions recorded on the console up to 2026-12-29
      (about 17 hours of play), the game asked it for nothing beyond this list

**Expected result:** the game runs on PC, goes through its frames one after another and reads
its files.

## Phase 4: display on PC

- [x] 2D engines rendered in software, line by line (`runtime/src/gpu2d.c`): text, affine,
      bitmap and extended backgrounds, extended palettes, sprites (affine, bitmap, window),
      windows, transparency, brightness. Without mosaic and display capture (see "Not planned")
- [x] SDL3 window on PC, PNG screenshots and engine state for testing
- [x] Controls and touch screen (keyboard, mouse)
- [x] Geometry FIFO interrupt (the game was waiting for its 3D submissions to finish)
- [x] 3D engine (2026-12-20): the DS geometry engine in fixed point, exact
      (`runtime/src/gpu3d.c`: matrices and stacks, lighting, texture coordinates, triangles,
      quads and strips, back-face culling, clipping, box, position and vector tests, GXSTAT
      and RAM_COUNT), and software rendering (`runtime/src/render3d.c`: Z- or W-buffer,
      perspective-correct colors and textures, the seven texture formats, modulation, decal,
      toon and highlight, alpha test and blending, shadows, edge marking, fog; decoded
      textures cached). The 3D layer is blended with the 2D using its alpha. Verified on PC
      with a replayed console session: village, cutscenes, battle. On PC, 1.3 ms per 3D frame
      for 1,800 polygons (about 150,000 pixels filled); one division every 16 pixels, the rest
      in fixed point, for the ARM11
- [ ] 3D: anti-aliasing. The game asks for it in 74 of the 75 console sessions. On New 3DS the
      graphics chip seems to have time left for it (about 4 ms per 3D picture): to be tried

**Result:** logos, opening credits, title screen, menus and character creation are displayed
and respond to buttons (around frame 2000). Since 2026-12-20, 3D as well. Since 2026-12-19,
character creation is followed by its loading, then by the first scene (its first line of
dialogue is displayed): the game was waiting for
the ARM7 clock, then could not find the console data described in phase 2.

**Expected result:** the game playable on PC, 3D included.

The opening video (Mobiclip, overlay 16) plays too, in directly displayed VRAM.

## Phase 5: the 3DS

- [x] Build with devkitARM (`cmake/3ds.cmake`, without depending on MSYS2's CMake):
      33 MiB `.3dsx`, icon and titles taken from the ROM's banner
- [x] `python dqix3ds.py build <rom>`: from the ROM to the folder for the SD card, in one command
- [x] First launch on the console (New 3DS, installed as a `.cia`): same sequence as on PC
      up to overlay 4, 59.8 fps, 9.5% of a frame used in the overlay 17 loop (without
      rendering or sound, so not yet representative)
- [ ] Same measurement on Old 3DS: not tested yet, speed not guaranteed. For an idea of it, the
      game's work was measured on a New 3DS slowed down to 268 MHz (2026-12-29, in the church):
      14.5 ms per frame instead of 5.25. An Old 3DS also draws the 2D and prepares the 3D on
      that same core
- [x] Both DS screens on the console (software 2D rendering copied into the framebuffers),
      speed above, log by touching the bottom screen outside the image
- [x] 3D on the console: the polygon list of each frame is drawn on the third core of the
      New 3DS while the game continues (one frame of lag, not visible); on Old 3DS, at
      VBlank. The drawing time of each 3D frame is measured (`vitesse.csv`, report:
      "dessin 3D" ("3D drawing"))
- [x] 3D on the PICA200 (2026-12-20, `runtime/src/pica3d.c`, citro3d): the polygons of the DS
      list, already transformed and clipped by `gpu3d.c`, are sent as they are (pass-through
      shader `runtime/shaders/gx.v.pica`); decoded textures cached (RGBA5551, RGBA8 for
      A3I5/A5I3), Z- or W-buffer, alpha test and blending, translucent polygons sorted as on
      the DS. The image, the depth and the stencil (polygon ID, fog) are read back so that
      edge marking, fog and blending with the 2D remain those of `render3d.c`. A test at
      startup checks the orientation of rows, textures and stencil; if it fails, software
      rendering. Test passed on New 3DS on 2026-12-20: all 3D frames go through the chip
- [x] 2D on the third core of the New 3DS (2026-12-20): at each HBlank, the game only copies
      the line's registers; a thread draws the lines and converts the images for the screens;
      at VBlank, the game waits for the last line. On PC and Old 3DS, drawing remains
      immediate (pixel-identical images)
- [x] Sound (2026-12-30): music, jingles, effects, and the music the opening video plays without a
      sequence. The driver, the mixer and the output are described in the architecture. Run on PC
      beside the game's own driver, ours gives the same registers for the 16 channels, on the 1,964
      sequences of the game. Measured on New 3DS, standing in the field: 0.1 ms per picture at most on
      the game's core, 4% of the third core. Not tried on Old 3DS, where the mixing is on the game's core
- [x] Controls (buttons, circle pad) and touch screen
- [x] HOME button, and lid closed for a few seconds, while a music plays (2026-12-31, New 3DS): the
      sound stops, then resumes with the game
- [ ] Lid closed for long: still to be checked while a music plays, and several times. A console once
      stayed stuck after a closing: the sound waited for an answer that did not come. It no longer
      waits, and 17 minutes with the lid closed went well (2026-12-30)

**Expected result:** the title screen on the console (New 3DS first, Old 3DS still to be tested).

## Phase 6: playable

- [x] Profiling and optimization: stable 30 fps on New 3DS, passed on 2026-12-28 with 60 pictures
      a second (measurements at the end of this item). First measurement on New 3DS: 10 to 15 fps
      during character creation. On PC, 91% of the time there went
      into 2D rendering. Since 2026-12-19:
      - 2D rendering works per tile (one tile row read at once);
      - layers are painted from back to front, instead of being walked through at each
        pixel;
      - a pixel is blended with the layer below only if a transparency effect requires it.
      Result: 3.7 times faster on PC during character creation, with identical frames
      (43 screenshots compared). On 3DS:
      - copy to the screens in strips of 16 columns, without a color table;
      - when running late, at most one frame in two is not drawn;
      - a status line details the time per frame (2D, display, DS load).
      Measured on New 3DS on 2026-12-20 (3D in software): 33.9 ms per frame in the field
      (game 25, 2D 6.6, display 2.2), i.e. half speed; 17.9 ms in battle.
      Since then:
      - 3D on the graphics chip, 2D on the third core (phase 5);
      - the game's background loader thread (`BackgroundLoaderThreadFunction`) polled its
        state about 2,000 times per frame while waiting for the main thread: a call that
        changes nothing now lets time advance to the next interrupt, like the Halt
        instruction (`hook_BackgroundLoaderThread`, threads.c).
        On PC, 60% less time in the game's code, identical frames;
      - a direct call now saves and reloads only the registers that the called function (and
        the functions it calls directly) can touch (`_call_registers`, recomp.py): code 7%
        smaller, memory bit-identical on two replayed sessions;
      - the report gives the time per game thread, and on New 3DS a sampling profiler
        (`runtime/src/sampler_3ds.c`, third core) lists the game functions where the time
        goes (debug build only: CMake option `DQIX3DS_DEBUG`), and what the third core is used
        for;
      - the ROM is read from the SD card in 64 KiB chunks kept in memory (`cart.c`): the game
        requests it in 512-byte blocks, and each read from the card cost a system call (548
        reads instead of more than 19,000 over one session);
      - after the graphics chip, edge marking, fog and image conversion are done in a single
        pass (`finish_gpu`, render3d.c), verified pixel-identical on PC;
      - memory-to-memory DMA copies are done in whole pages.
      Measured on New 3DS on 2026-12-20 with the graphics chip: 20 to 25 ms per frame in the
      field and in battle. The core running the game waits for the 2D a third of the time: it
      computes the frame, then waits for the third core to draw it. Since then:
      - the 2D of each frame is drawn on the third core while the game computes the next one,
        from a copy taken at the VBlank of what the 2D reads (VRAM pages of the backgrounds and
        sprites, extended palettes, palettes, OAM: about 200 KiB per frame); checked on PC
        (`DQIX_2D_COPY=1`): pixel-identical pictures;
      - the session files are written to the SD card by a thread of their own (system core):
        writing the report used to stop the game 120 to 150 ms every 10 seconds;
      - the ROM is read without a stdio buffer: a 64 KiB piece is one read from the card
        instead of 64 (10 ms each on the console);
      - smoothness is measured on the console: time between two pictures shown, the slowest
        1 % ("1 % low"), and each frame over 80 ms is logged with what took the time
        (ROM reads, wait for the 2D, interpreter, the game's own code and its most sampled
        functions);
      - while a 3D list waits to be drawn, a texture bank the game takes back is copied for it
        first (`render3d_vram_changing`); `DQIX_3D_LATE=1` draws the 3D one frame late on PC,
        as on the console;
      - on the third core, the 3D's thread goes before the 2D's: with the 2D first, the world
        was redrawn only 5 to 20 times a second;
      - the game no longer waits for the 2D past the end of its frame: a frame the 2D's thread
        cannot take is not drawn. With 3D (the game draws it every other frame), only the
        frames that bring a new 3D picture are given to the 2D, which first waits for that
        picture; the status line shows the new 3D pictures per second;
      - the sprites on each line are listed once per frame (they were looked for among the
        128 at each line); without any layer a pixel could be blended with, the layer under
        each pixel is not kept;
      - while the game reads a file, the next pieces of the ROM are read ahead by a thread;
        the pieces are now 16 KiB (48 kept): entering an area, the game reads a few KiB in six
        places at once, and six 64 KiB pieces took 50 ms;
      - the last 8 MiB of the ROM read stay in memory on New 3DS (the game reads the same files at
        each battle and each door), and what follows in a file is read 64 KiB at once;
      - the GPU puts the screens together, the 2D lines that did not change are not drawn again,
        and a picture halfway between two 3D lists gives 60 pictures a second;
      - on the third core, less work per picture: the GPU's picture goes straight to the
        compositor's form where neither outline nor fog applies, empty runs of a layer are
        skipped four pixels at a time, the pixels no effect can change are copied as they are,
        and the pictures go to the console's screens two pixels per write;
      - the console's sampler counts the 3D when it runs (it was counted as 2D when it
        interrupted it) and splits the 2D into sprites, backgrounds and composition;
      - the 3D list swapped at a VBlank goes to the renderer at line 215, where a DS starts
        drawing it: the textures the game uploads during the VBlank are then in place (taken
        at the VBlank, a list showed the old contents of a fresh texture for one frame). Each
        2D frame shows the 3D list handed over before its VBlank, as on a DS, whatever the
        timing of the threads;
      - outlines follow the DS: only the pixels on the edge of the polygon that drew them can
        get one. A polygon whose texture has holes is drawn as the ring of its edge pixels and
        its inside (`render3d_inset`); the text, 16×16 textured squares, was otherwise
        outlined inside each letter, dark and hard to read;
      - the divider and square root registers are worked out when read: a 64-bit division
        set up by 32-bit writes was made 9 times (2 % of the game's time in
        `Vector3fix_Normalize` alone); the usual card DMA copies a whole block at once;
      - at each new link with the PC, the network thread reads the session files itself:
        read by the game's thread, they held it up 150 to 300 ms;
      - after a switch between the game's threads, the sampler counts the time to the thread
        that resumes (it went to the divider's context function);
      - the polygons are gone through once for the two pictures of a 3D list, without holding the
        GPU: with four characters in a town this took 20 ms, and the second picture missed its
        refresh;
      - the save file is written once per save: rewritten for each page, a save stopped the game
        for 6 seconds.
      Measured on New 3DS on 2026-12-28: walking in a town with four characters, 59.9 pictures a
      second (42.4 before the last two changes), 1 % low 60 (20 before); in the field 59.8;
      in battle 58 to 59; no slowdown when saving. Left: a pause of about 0.1 s when a battle
      starts, 0.1 to 0.2 s at doors and changes of area.
      Since then, less work for the same pictures (2026-12-29):
      - a call or a return puts back only the registers that changed and that somebody may read
        (3.6 words instead of 17);
      - 3D commands sent in blocks are decoded where they are, and a model sent by DMA in pieces
        goes at once, without an interrupt for each;
      - the timers are counted when they are read, no longer at each event;
      - a search in an archive in memory starts at the right file: entering a battle, the game
        opened 1,176 of them one after the other;
      - on the third core, polygons with holes are drawn together while they share their settings,
        and a screen whose picture did not change is left as it is.
      Measured on New 3DS on 2026-12-29, the game core's work per frame (16.7 ms at most on
      average): church 5.2 ms (8.3 before), field 9.7 to 10.2 (16.0 to 16.2), its slowest 1 % 20 to
      21 (39); in the field 59.8 pictures a second, none late. In battle, the 3D pictures are as
      many as on PC, where the game's work takes no time: the longer ones are the game's own
      pace. The longest frame when a battle starts: 74 ms (87 to 95 before), and its loading remains.
      Then the translated code itself (2026-12-29): memory at a fixed place, fewer checks per access,
      registers that a function gives back not read again, signed comparisons made by the processor's
      own condition. Measured on New 3DS over a fixed route (town, field, a battle), three runs against
      one before: 6.8 ms per frame instead of 8.05, the game's code alone 3.1 instead of 4.4.
      Tried without gain, and not kept: the game's code compiled for size, its most used functions
      side by side, vertices shared between polygons, the processor at 268 MHz (same battery use
      as at 804 MHz).
      PC profiler: `DQIX_PROFILE=<file>`, then `tools/profile.py`
- [x] `.cia` with icon and title taken from your ROM (banner: the top of the title screen,
      logo in the game's 5 languages), installed and launched on New 3DS; since 2026-12-19,
      it is the only form of the application (no more `.3dsx`), makerom and bannertool are
      required
- [x] HOME Menu image in 3D (2026-12-30), the default: a place and the title of the game built from the
      ROM's own models, seen on New 3DS. The first scenes froze the HOME Menu: their files
      lacked things that the working ones have (list at the top of `cgfx.py`)
- [ ] The same image at sunset and at night (`jeu-soir`, `jeu-nuit`): still to be seen on a console
- [x] Window (Tkinter): ROM, build, then the files to copy to the SD card; on request only,
      installation over Wi-Fi with FBI (QR code or sending the address directly), the PC
      serving the `.cia` on the local network as long as this mode is open
- [ ] Import and export of your current save: the raw `.sav` format is already the runtime's
      (`/3ds/dqix3ds/dqix.sav`); still to be verified with a real save
- [ ] Settings for Old 3DS based on the measurements, if it is playable
- [ ] The game played from start to finish on the console: 15 of its 35 overlays have not been
      loaded there yet (2026-12-30)
- [ ] American and Japanese versions on the console: built, checked on PC only
- [ ] Local multiplayer is out of scope: `arm7.c` does not answer the wireless requests. To be
      checked: entering it must not freeze the game

**Expected result:** DQIX installed like a 3DS game, played from start to finish.

## Phase 7: improvements

- [x] Pictures enlarged to the height of the screens on New 3DS (2026-12-21): 320×240, ×1.25
      with a sharp filter; touches mapped back to the DS picture. First by a thread on the second
      core, now by the graphics chip (2026-12-28), the thread being kept as a fallback
- [x] 3D drawn at 320×240 by the PICA200 on New 3DS (2026-12-22): outlines and fog at that size,
      the compositor's picture taken from it; the screens show it where the DS picture shows the
      3D as it is, the enlarged picture elsewhere (2D, and the text, icons and sprites the game
      draws flat with its 3D). Since 2026-12-28 the graphics chip works out the outlines and the
      fog and nothing is read back; seen on the console in the field, in towns and in battle
- [x] Top screen at 400×240 when it shows the 3D (2026-12-22): the scene beyond the DS's edges on
      the sides, same camera; polygons clipped at ±1.25 w for the picture only (the counts the
      game reads stay the DS's: replays identical), full-width orthographic backdrops carried on.
      Seen on the console (2026-12-28). Left: the objects the game itself leaves out of the DS's view
      (some scenes show the background colour on the sides)
- [x] 60 pictures a second on New 3DS (2026-12-28): between two 3D frames of the game, a picture
      halfway, worked out from the movement of each group of vertices; the game itself still runs
      its 3D at 30, so its speed and the replays do not change
- [x] Smoother x2, x3 and x4 (2026-12-30): only the 3D lists a picture shows are drawn, no halfway
      picture. Measured on New 3DS the same day, over a few seconds of walking at each step, with
      about 1,800 polygons: 55 to 57 pictures a second, the slowest 1 % at 30. There the game runs
      1.8 to 1.9 times as fast as on a DS at all three steps: its work takes about 8.9 ms per frame
      on its core, which is the limit
- [x] Smooth in the heaviest places on New 3DS (2027-01-02): in a cave with 1,800 to 2,500 polygons
      per 3D list, a list took about 34 ms from its polygons to the screens, more than the 33 ms
      between two lists, and pictures were left out. The halfway picture is now shown without waiting
      for the list's own, fewer polygons are drawn in two parts, and the geometry engine works less
      per vertex. Measured in that cave at x1: about 20 ms; walking, 59.8 pictures a second instead of
      45 to 59 (only seven seconds of walking measured after the change); at x2, 118 frames a second
      instead of 112, of the 120 asked for
- [ ] Fallback used after a start that stops too early: still to be tried on the console, by
      putting an empty `ecrans.essai` file in the application's folder before a start

## Not planned

These points were on the list and left it on 2026-12-30:
- 60 fps computed by the game itself: the screens already get 60 pictures a second. In the field
  on New 3DS, a frame with a new 3D list often takes 15.5 ms or more of the 16.7 available: one
  at every refresh would leave no margin. The game's logic would also have to be modified.
- Sharp 1:1 pixels as an option on New 3DS: the pictures now fill the height of the screens.
- Stereoscopic 3D: only the top screen can show it, and 23% of the 3D frames recorded on the
  console are on that screen (battles, some scenes). Each would have to be drawn twice.
- Mosaic, display capture, 3D background taken from an image: the game asked for none of them in
  the 75 console sessions.
- x1.5, which existed until then: the game draws its 3D every other frame, so below x2 some
  refreshes get no 3D list of their own. The pictures worked out for them made each list longer to
  draw: with about 2,000 polygons, the world moved by the same step at about half of the refreshes
  only (x2, same place: 85 to 99 %). Without them, one picture in four was shown twice.
- Wireframe polygons: 299 in a single session. Lines: not drawn, and the report does not count
  them.

## Diagnostics

Each launch, on PC as on the console, writes a session folder
(`diag/<date>_<time>/`, `runtime/src/diag.c`): a report of the hardware functions that the
game uses and that are missing, scene by scene (a scene = the overlays in memory), speed per
scene and second by second, screenshots on demand (L+R+X on New 3DS; bottom screen, to the
right of the image, on the other models; F12 on PC), and the recording of the inputs. The run depends only on the starting save, the
starting clock (the DS clock then follows game time) and the inputs:
`python dqix3ds.py replay <session>` replays a console session on PC, frame by frame, and
compares memory hashes. Verified identical from one run to the next on PC, and between the
console and the PC on a session of more than an hour (2026-12-28).

On the console, the session is copied live to the PC over Wi-Fi as long as the PC is in
Wi-Fi mode (`runtime/src/net_3ds.c` ↔ `tools/dqix3ds/reports.py`, into `build/rapports/`): the
PC announces itself over UDP (port 8644), the console connects to it over TCP and sends the
folder, then each addition, at VBlank, without ever blocking the game. Validated on New 3DS on
2026-12-20.

Over the same link, the PC can control the console (`python dqix3ds.py console ...`,
`tools/dqix3ds/pilot.py`): buttons, screenshots, restart, installation of a new version
(AM, then relaunch of the application). Commands are signed with HMAC-SHA256 using a key
specific to the PC that does the build (`build/pilotage.key`, embedded in the `.cia`), a nonce
per connection and a counter; the playthrough is then saved separately (`dqix_pilote.sav`).
Tested on the PC side with a fake console (`tools/tests/test_pilot.py`). Validated on New 3DS
on 2026-12-20 (installation and relaunch of a new version, buttons, screenshots).

## Tools

| Tool | For | Status |
|---|---|---|
| Python 3.11+ | the `dqix3ds` tools | installed |
| gcc, CMake, Ninja, SDL3 (devkitPro's MSYS2 ucrt64, `C:\devkitPro\msys2\ucrt64`) | PC runtime | installed |
| devkitARM r68, libctru 2.7.1, citro3d 1.7.1 (`C:\devkitPro\msys2\opt\devkitpro`) | 3DS build | installed |
| makerom 0.19.0, bannertool 1.2.3 (devkitPro's `tools/bin`) | building the `.cia` | installed |
| A 3DS with Luma3DS and FBI | installing the `.cia` | needed now |
