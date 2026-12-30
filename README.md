# dqix3ds

[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![Support me on Ko-fi](https://img.shields.io/badge/Ko--fi-support%20me-ff5e5b?logo=ko-fi&logoColor=white)](https://ko-fi.com/dhmetha)

Dragon Quest IX as a native 3DS application: the DS game's code is translated for the 3DS
processor instead of running in the console's DS mode. Designed for the console itself, all
models: 3DS, 3DS XL, 2DS, New 3DS, New 3DS XL, New 2DS XL.

**Contents**

- [What the repository contains, what you bring](#what-the-repository-contains-what-you-bring)
- [Status](#status)
- [Building the application](#building-the-application)
  - [Tools](#tools)
  - [The window](#the-window)
  - [One command](#one-command)
  - [On the console](#on-the-console)
  - [Reporting a problem](#reporting-a-problem)
- [Development](#development)
- [Layout](#layout)
- [Supporting the project](#supporting-the-project)
- [License and disclaimer](#license-and-disclaimer)

Supported versions of the game, each recognized by its hash:

| Version | Code | ROM SHA-1 | Folder on the SD card | Application |
|---|---|---|---|---|
| European (English, French, German, Spanish, Italian) | YDQP | `ff761d349709f329c8ac4bd0023fdce21861e8a1` | `/3ds/dqix3ds/` | `cias/dqix3ds.cia` |
| American (English, French, Spanish) | YDQE | `c7c3014c237900c8281289b8bc76a781969b6278` | `/3ds/dqix3ds-usa/` | `cias/dqix3ds-usa.cia` |
| Japanese | YDQJ | `4b219246c06343ad56cedfb183ea3bd737776eda` | `/3ds/dqix3ds-jpn/` | `cias/dqix3ds-jpn.cia` |

The application built from a version only reads the ROM of that version. Each version has its
own folder on the card (ROM, save, diagnostics) and its own title on the HOME Menu: they can be
installed side by side without sharing a save. Further down, `/3ds/dqix3ds/` and `dqix3ds.cia`
refer to those of the European version; replace them with those of your version.

An open-source ([MIT license](LICENSE)), unofficial project: it has no connection with Square
Enix, Level-5 or Nintendo, and neither contains nor distributes anything from the game. See
"License and disclaimer" at the bottom of this page.

## What the repository contains, what you bring

This repository can be shared freely: it only contains tools, the runtime code and facts about
the game (ROM hash, addresses, function names from
[dqix-decomp](https://github.com/DQIX/dqix-decomp), in the public domain). Not a single byte of
the game, and nothing from Nintendo: no BIOS, no firmware, no keys.

You bring what cannot be shared:
- **your copy of the game**, extracted from your cartridge (`.nds` file);
- if you want, **your save** in raw `.sav` format (linker, nds-bootstrap, DS emulator).

The tool builds everything else on your machine, from your ROM: the translated code, the icon
and the titles (taken from the game's banner), the HOME Menu image (a 3D scene made of the
game's own models and title), the 3DS application. What it produces contains the game: it is for
your console, do not share it.

## Status

Both DS 2D engines are drawn (software rendering), on PC and on the console: logos, opening
credits, title screen, menus and character creation are displayed and respond to the buttons;
the opening video plays. 3D has been drawn since 2026-12-20 (characters, scenery, battles: the DS
geometry engine; on the console, polygons drawn by the 3DS graphics chip, software rendering as a
fallback and on PC). On New 3DS, 2D is drawn on the third core while the game keeps running. It has
its sound since 2026-12-30: music, jingles, effects and the opening video's. On New 3DS, the
pictures fill the height of the screens (320×240: the whole bottom screen, the middle of the top
one), with the 3D drawn at that size; when the 3D is on the top screen (battles), it fills its whole
width (400×240). They are shown 60 times a second: measured on a New 3DS on 2026-12-28, 59.9
pictures a second walking in a town and in the field, 58 to 59 in battle, with short pauses when a
battle starts or the area changes. The game has not been tested on Old 3DS and 2DS yet, and its
speed there is not guaranteed. In the debug build, the frames per second are shown over the top of
the picture, and L+R+Y shows the log. See [docs/ROADMAP.md](docs/ROADMAP.md) for the milestones and
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the design.

## Building the application

### Tools

- Python 3.11 or newer;
- CMake and Ninja;
- devkitPro with devkitARM and libctru (`3ds-dev` package, see
  [devkitpro.org](https://devkitpro.org/wiki/Getting_Started)).

On Windows, the devkitPro installer provides MSYS2: CMake and Ninja are added to it with
`pacman -S mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja` (UCRT64 shell). The tool
also finds them there without any setting.

The game is installed on the HOME Menu (a `.cia`): you also need
[makerom](https://github.com/3DSGuy/Project_CTR/releases) and
[bannertool](https://github.com/carstene1ns/3ds-bannertool/releases), to be placed in the PATH
or in devkitPro's `tools/bin` (`C:\devkitPro\msys2\opt\devkitpro\tools\bin` on Windows).

### The window

```
python dqix3ds.py gui
```

(or double-click `dqix3ds_gui.pyw`). You choose your ROM, click "Fabriquer" (Build), and the
window tells you which files to copy to the SD card, and where. By default it opens no port and
does not use the network. The "Installer par le Wi-Fi (QR code)…" (Install over Wi-Fi) button
switches, if you want, to installing without removing the card (see "On the console" below);
"Arrêter le partage" (Stop sharing) goes back to copying to the card. It works on Windows, macOS
and Linux with the Tkinter shipped with Python (on Linux: `python3-tk` package if needed).

### One command

```
python dqix3ds.py build path/to/your-rom.nds
```

It recognizes your ROM's version and checks its hash, extracts the code, translates it to C,
compiles for the 3DS (about two minutes, longer the first time) and prepares `build/sd/`, to be
copied to the root of the SD card. For the European version:

```
cias/dqix3ds.cia           the application, to install on the HOME Menu
3ds/dqix3ds/dqix.nds       your ROM: the game reads its data from it (option --no-rom to not copy it)
```

(`cias/dqix3ds-usa.cia` and `3ds/dqix3ds-usa/dqix.nds` for the American one, `-jpn` for the
Japanese one.) Each version is built in its own folder (`build/` for the European one,
`build/usa/` and `build/jpn/` for the others): building one does not undo the others.

When the game is selected on the HOME Menu, the top screen shows a place and the title of the game in
3D, made from your ROM. The window has a list to choose another image, the command an option, `--banner`:

| `--banner` | HOME Menu image |
|---|---|
| `jeu` (default), `jeu-soir`, `jeu-nuit` | a place and the title of the game in 3D, from your ROM, by day, at sunset, at night; the title is in the language of your PC's regional settings, or in the one you choose (in the window, or with `--banner-lang`) |
| `jour`, `soir`, `nuit` | the top of the title screen of your ROM, flat, in the console's language, by day, at sunset, at night |

The HOME Menu keeps the images it has already shown: uninstall the application before you install one
with another image (your save, `dqix.sav`, is in the game's folder on the SD card, outside the
application).

By default the application is the game alone: no file on the card but the save (and a marker
during the first seconds, see "On the console"), no network, nothing on the screens but the
game. `--debug` (the "Mode debug" box in the window, unticked by default) builds the version for testing and development instead: the frames per second and the
load on the top screen, the log on the bottom screen, the captures and the reports on the SD
card, the live link with the PC and its remote control, the sampling profiler (see "Reporting a
problem"). It is built in its own folder (`build/3ds-debug/`, `build/usa/3ds-debug/`...), so
going from one to the other recompiles nothing; both install as the same application, with the
same save.

### On the console

You need a console with Luma3DS and FBI. The game is launched from the HOME Menu, like any other
game: install `cias/dqix3ds.cia` with FBI (SD > cias > dqix3ds.cia > Install CIA). After each
new build, reinstall it the same way. The `.cia` can then be deleted from the card; the ROM
must stay in `/3ds/dqix3ds/`.

**Installing over Wi-Fi, without touching the SD card.** The ROM must be on it once and for all
(`/3ds/dqix3ds/dqix.nds`); after that, each new version is installed from the PC. In the
window, the "Installer par le Wi-Fi (QR code)…" (Install over Wi-Fi) button (or
`python dqix3ds.py serve`) serves the `.cia` on your local network, as long as this mode is
open, and displays a QR code; in FBI: Remote Install > Scan QR Code. It is the `.cia` of the
version of the ROM chosen in the window; `serve` serves the last one built, or the one for
`--jeu usa` (`eur`, `jpn`). Without a camera: Remote Install > Receive URLs over the network,
then "Envoyer à la console" (Send to console) in the window with the address FBI displays (or
`python dqix3ds.py serve --send <console IP>`). The console and the PC must be on the
same network. The file goes from your PC to your console and nowhere else: do not put the
`.cia` online, it contains the game.

The save is written to `/3ds/dqix3ds/` (`dqix.sav`, in raw `.sav` format: you can put yours
there). It is written a fraction of a second after the game has finished saving, and when the
application is closed. Language and player name are those of the console (the Japanese version
is in Japanese whatever the language). The circle pad works as the D-pad in the menus; in the field it steers
the hero at any angle, the way a stylus drag on the bottom screen does (the D-pad keeps its eight
directions). ZR speeds the game up and ZL slows it back down, one step per press: x1, x2, x3,
x4 (New 3DS, or a Circle Pad Pro; the speed shows at the top right while it is not x1). The
game goes as fast as the console allows: a step the console cannot reach gives its top speed.
L+R+START+SELECT quits.

On New 3DS, the pictures fill the height of the screens: the bottom screen whole (320×240), and
the middle of the top one, with a black band on each side (the DS's 4:3, not stretched to the
full width). The 3D (characters, scenery, monsters) is drawn by the 3DS's graphics chip directly
at 320×240, with its outlines and fog worked out at that size: finer edges and details, not an
enlarged picture. When the 3D is on the top screen (battles), it is drawn 400 pixels wide and
fills the whole screen: the DS's view in the middle, and on each side the scene beyond its edges,
with the same camera. Some scenes may show the background colour on the sides, where the game
draws nothing beyond what a DS shows. What the game only has at the DS's size is enlarged by
1.25: the 2D (menus, map, sprites) and the text and icons the game draws with its 3D. Each pixel is
doubled, then the whole is smoothed to the screen's size: the text stays legible, without uneven
columns. The graphics chip puts the two together. The game draws its 3D 30 times a second; a
picture halfway between two of them makes it 60. On the other models, the pictures stay at their
DS size, in the middle of the screens.

If the application stops within its first ten seconds on New 3DS, the next start uses another way
of putting the screens together, slower, in case the graphics chip was the cause; the one after
tries the usual way again. A small file, `ecrans.essai`, is in the application's folder during those
seconds.

### Reporting a problem

This needs the debug version (`--debug`, or the "Mode debug" box in the window). Each of its
launches creates a diagnostics folder, `/3ds/dqix3ds/diag/<date>_<time>/` (the last 10 are
kept). It contains:

| File | Contents |
|---|---|
| `rapport.txt` | what the game used and what is still missing (3D, sound, video...), scene by scene, with the speed of each scene; rewritten every 10 seconds |
| `vitesse.csv` | the speed second by second (frames per second, load, time per part) |
| `journal.log` | the runtime log |
| `touches.txt`, `session.txt`, `sauvegarde_debut.sav` | everything needed to replay the session exactly on PC: buttons, stylus and circle pad frame by frame, clock, console language and name, save at the start |
| `capture_NN_<image>.png` / `.bin` | the captures: both screens, and the state of the video memory |

When something looks wrong (broken image, slowness, freeze), **press L+R+X** (on the
other models, where the picture keeps its DS size, touch the bottom screen to the right of it;
L+R+Y, or a touch outside the picture, shows the log): a capture is saved ("Capture 1 enregistrée" (Capture 1 saved) is
displayed) and noted in the report, to the exact frame; the game stops for about 5 seconds
meanwhile. If the application stops suddenly, it notes where, starts again by itself, and the new
session's log tells it. On PC,
`python dqix3ds.py replay <folder>` replays the session: same keys on the same frames, from the
same save, hence the same screens; it tells whether the two runs stayed identical (memory
hashes every 10 seconds).

**Without taking out the SD card**: on the PC, open the Wi-Fi mode (window >
"Installer par le Wi-Fi" (Install over Wi-Fi), or `python dqix3ds.py serve`), on the same
network as the console. As long as it is open, the game running on the console copies its
diagnostics folder to the PC **live**, into `build/rapports/<date>_<time>/`: log, speed, keys
as the game goes on, report every 10 seconds, captures as soon as they are taken. The game never
waits for the network; if the connection drops (sleep mode, PC turned off), it resumes it on its
own. Older sessions are sent from the end screen (L+R+START+SELECT, or after an error):
**"A : envoyer les rapports au PC"** (A: send the reports to the PC). Without this mode open on
the PC, the console only listens: nothing goes out. Windows may ask to allow Python on the
network: accept for private networks.

**Controlling the console from the PC** (to test a version without being in front of it): as
long as the console is connected live, `python dqix3ds.py console touches "A:5 _:30 DOWN:4"`
presses keys (key:frames; `_` none; `T128,96` touches the bottom screen; `S64` pushes the circle
pad in direction 64 of 256: 0 toward the camera, 64 right, 128 away, 192 left; `ZR` and `ZL`
change the speed), `console capture`
takes a capture, `console relancer` restarts the game, `console installer` installs the latest
built version on it (the debug one: a normal version would end the link) then restarts it,
`console etat` shows where things stand; `--attendre 30` follows the console's log. Each command is signed with a key
created at the first 3DS debug build (`build/pilotage.key`, never committed) and built into the
`.cia`: the console only obeys the PC that built its application. As soon as a key press comes
from the PC, the game saves to `dqix_pilote.sav` and no longer to your `dqix.sav`, until the
next launch.

This folder contains your save and your console's name: only give it to people you choose.

## Development

```
python dqix3ds.py info    <rom.nds>          # ROM header
python dqix3ds.py extract <rom.nds>          # decompressed code in build/extract/ (build/usa/extract/...)
python dqix3ds.py analyze [--jeu usa]        # flow analysis, report in build/analysis/
python dqix3ds.py recomp [--jeu usa]         # generated C in build/gen/ (build/usa/gen/...)
python dqix3ds.py disasm [--jeu jpn] main:020C3B74  # disassembles functions (name or address)
python dqix3ds.py check-decoder [--jeu usa]  # compares the decoder with objdump (devkitARM)
python dqix3ds.py build <rom.nds> --target pc  # PC version (gcc), to debug faster
python dqix3ds.py serve [--send IP]          # serves the latest .cia on the local network (QR code for FBI)
                                             # and receives the console's reports in build/rapports/
python dqix3ds.py replay <session folder> [--images 900,1200] [--fenetre]  # replays a session on PC
python -m unittest discover -s tools/tests
```

`--jeu` chooses the version (`eur` by default, `usa`, `jpn`), once its ROM has been extracted.
`import-functions` regenerates the function lists (`config/functions/eur.tsv`, `usa.tsv`,
`jpn.tsv`) from a clone of dqix-decomp. The addresses specific to each version (replaced
functions, addresses read by the runtime) are in `config/game.toml`; `replay` uses the ROM and
the PC version for the session's game version.

The PC version is launched with `build/pc/dqix3ds <rom.nds>` (`build/usa/pc/`, `build/jpn/pc/`
for the other versions): a window (SDL3) shows both screens. Options: `-v` (details in the
log), `-vv` (everything), `--scale N` (window size), `--headless` (no window and no waiting, for
tests), `--save file.sav` (default: the `.sav` next to the ROM), `--lang N` (firmware
language, 2 = French by default), `--name NAME` (player name). The log is displayed and written
to `dqix3ds.log` (current folder), the diagnostics session to `diag/` (current folder).

| Key | DS button |
|---|---|
| arrow keys | D-pad |
| X, Z, S, A | A, B, X, Y |
| Q, W | L, R |
| Enter, Backspace (or right Shift) | START, SELECT |
| mouse (left click) on the bottom screen | stylus |
| Tab (held) | fast forward |
| F12, Esc | capture into the session folder, quit |

Environment variables for testing:

| Variable | Effect |
|---|---|
| `DQIX_MAX_FRAMES=600` | stops after this number of frames |
| `DQIX_KEYS="900:START,905:,975:A+B,980:,990:TOUCH@128/96"` | presses buttons or the touch screen from these frames on (empty list: releases); `STICK@64` pushes the circle pad in that direction (0-255, as `S64` above); `DQIX_KEYS=@touches.txt` reads them from a file |
| `DQIX_RTC="2026-12-20 14:03:22"` | DS clock time at startup (afterwards, it follows the game's time) |
| `DQIX_DIAG=0` | no session folder |
| `DQIX_SHOTS=600,1200` | captures both screens at these frames (`shot_000600.png`) and writes the state of the 2D engines to the log |
| `DQIX_DUMP_VRAM=1` | with `DQIX_SHOTS`: also writes the VRAM, the palettes, the OAM and the registers (`vram_000600.bin`) |
| `DQIX_WATCH_IO=04001000-04001010` | writes to the log every write by the game to these registers |
| `DQIX_SELFTEST=interp` | compares the interpreter with the recompiled code on functions of the game, then stops |
| `DQIX_2D_COPY=1` | draws the 2D at the VBlank from a copy of the graphics memory, as the New 3DS does |
| `DQIX_3D_LATE=1` | draws the 3D one frame late, as the New 3DS does (`2`: without copying the textures the game replaces meanwhile) |
| `DQIX_CHECK_HIRES=18975` | at that frame, checks the 3D finishing at the screens' size (New 3DS) on the software picture enlarged, and writes it out (`hires_<frame>.bin`, 320×240 RGB565, 400×240 with `DQIX_WIDE`); with `DQIX_SHOTS`, `pure3d_<frame>.bin` tells where the screens would show that 3D |
| `DQIX_WIDE=1` | builds the 3D frames of the top screen for a wide picture, as the New 3DS does (the game must play the same); `2`: draws them squeezed into the DS's 256 columns, to see their sides |
| `DQIX_DUMP_POLYS=1200` | writes the polygons of the first 3D frame from that frame on to stderr (`DQIX_DUMP_VERTS=1`: with their vertices) |
| `DQIX_PROFILE=profil.bin` | records 4,000 times per second where the program is; `python tools/profile.py dqix3ds.exe profil.bin --frames 1700-3400` lists the functions where the time goes (Windows) |

## Layout

| Folder | Contents |
|---|---|
| `tools/dqix3ds/` | Python tools: ROM reading, analysis, recompiler, building of the application |
| `runtime/` | C library that replaces the DS hardware, for the 3DS and the PC |
| `cmake/` | 3DS build toolchain (devkitARM, libctru) |
| `config/` | ROM hashes, function lists and addresses of each version, game-specific settings |
| `build/` | Everything produced from your ROM, never committed (`build/usa/`, `build/jpn/`: the other versions) |
| `roms/` | Your ROMs and saves, never committed |

## Supporting the project

dqix3ds is free and will remain so. If you want to help cover the development costs, you can
support the project on Ko-fi: [ko-fi.com/dhmetha](https://ko-fi.com/dhmetha). A donation does
not give access to anything more: everything is already in this repository, for everyone.

## License and disclaimer

The code in this repository is under the **MIT** license (file [LICENSE](LICENSE)): anyone may
use, copy, modify, redistribute or sell it, for any purpose, on a single condition: keep the
copyright notice, which names dqix3ds and its address, and the license text in every copy of
the code, whole or partial. The list of functions (`config/functions/`) comes from dqix-decomp,
in the public domain.

The software is provided **as is, without any warranty**. Its author is not liable for any
damage related to its use: loss of save data, problem with the console or the computer, or
anything else. Installing an unofficial application on a 3DS (Luma3DS, FBI) is at your own
risk.

The license only covers the code in this repository. Dragon Quest IX, its data and what the
tool builds from your ROM (application, translated code, images) belong to their rights
holders: use your own copy of the game, obtained legally, and do not share what is derived from
it. Dragon Quest, Square Enix, Level-5, Nintendo DS and Nintendo 3DS are trademarks of their
respective owners; they are only mentioned to say what this project works with.
