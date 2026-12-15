[README.md](https://github.com/user-attachments/files/36358595/README.md)
# SonicLabyrinthWide
A PC Widescreen Static Recompilation of Sonic Labyrinth for the Sega Game Gear.
# Sonic Labyrinth — Widescreen PC Port (Game Gear)

A native Windows/Linux port of **Sonic Labyrinth** (Sega Game Gear, 1995) that plays in true **16:9 widescreen**. In levels you see a 256×144 picture instead of the Game Gear's 160×144, and the extra width shows the real level, drawn from the game's own level map. The port runs on its own Game Gear engine (Z80, video chip and sound chip) with an SDL2 frontend, and adds an in-game menu with cheats and a stage select.

**No ROM is included.** You need your own copy of the game.

---

## Features

### True widescreen
- **256×144 (16:9) in levels:** 96 extra pixels of playfield, 60% more than the original.
- **Side areas drawn from the level map.** Sonic Labyrinth only keeps about 22×20 tiles around its 160×144 window up to date, so the console's own background can't fill a wider screen. This port reads the game's isometric level map (40 blocks wide) and draws the side areas directly from it, using the game's own tile graphics and palette. Nothing is stretched or mirrored.
- **Matches the game exactly.** In headless tests on Zones 1-1 to 4-3, the level-map model agreed with what the game itself writes to video memory. The only differences were about 20 cells per frame that were waiting to be updated, all outside the visible window.
- **Past the edge of the map**, you see that zone's own blue or black void, as the game would.
- **Menus stay native.** The title, menus and cutscenes show the original 160×144 picture, centred.
- **Widescreen on/off** at any time from the F1 menu.

### Cheats and options (F1 menu, game pauses while open)
- **Unlimited lives:** keeps lives at 9.
- **Unlimited time** (Normal Game): tops the countdown back up to 0'59 whenever it's about to run out.
- **Time lock 5:00** (Normal Game): pins the countdown at 5'00 so it never ticks down.
- **Stage select:** Zones 1-1 to 4-3. "Go to zone" resets the game; choose **Normal Game** and it starts at that stage.
- **Widescreen** and **vsync** toggles.

### PC features
- **Plug and play:** drop the ROM in the folder and run `play.bat`. The game is recognised by its contents, so any file name works.
- **Controller support** through SDL (Xbox/XInput, PlayStation, Switch and more), with hot-plug. Add a `gamecontrollerdb.txt` next to the exe for extra pad mappings.
- **Display options:** fullscreen, sharp or smooth filtering, integer scaling, stretch, black or mirrored side bars, and a resizable window.
- **Accurate timing:** paced at the Game Gear's 59.92 Hz, with SN76489 sound at 44.1 kHz.
- **IPS patch support** (`--patch FILE.ips`), applied in memory. Your ROM file is never modified.
- **Debug dumps:** F12 saves the current frame's memory and video state (`ggdump_N_*`) for bug reports.
- **Libretro fallback** for other Game Gear ROMs, through a core such as Genesis Plus GX (not included).

---

## Getting started (Windows)

1. Download the latest release zip and extract it.
2. Put your **Sonic Labyrinth** Game Gear ROM (`.gg`, 512 KB) in the folder. Any file name works.
3. Double-click `play.bat`.

## Controls

| Action | Keyboard | Gamepad |
|---|---|---|
| D-pad | Arrow keys | D-pad / left stick |
| Button 1 | Z | A / X |
| Button 2 | X | B / Y |
| Start | Enter | Start |
| Menu | F1 | — |
| Cycle view (wide / native / 4:3) | V | — |
| Fullscreen | F11 | — |
| Filter / Integer scale / Stretch | F / I / S | — |
| Side bars (black / mirrored) | B | — |
| Debug dump | F12 | — |
| Quit | Esc | — |

In the F1 menu, use Up/Down to select, Left/Right to change, Enter or Z to toggle or go, and F1 or Esc to close.

## Command line

```
ggfrontend [options] game.gg
  --scale N              initial window scale (default 4)
  --view MODE            wide (default), native, 4:3
  --fullscreen --linear --integer --stretch
  --bars black|mirror    fill for the side bars
  --patch FILE.ips       apply an extra IPS patch in memory
  --engine auto|builtin|libretro, --core PATH   use a libretro core instead
```

---

## Building from source

**Linux** (needs `libsdl2-dev`):
```sh
make
./ggfrontend labyrinth.gg
```

**Windows (MSYS2 MinGW64 shell):**
```sh
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-SDL2 make
make
```

**Cross-compiling for Windows from Linux** (mingw-w64 plus the SDL2 `-mingw` dev package):
```sh
x86_64-w64-mingw32-gcc -O2 -I$SDL/include/SDL2 -Dmain=SDL_main frontend.c ggcore.c \
  -o ggfrontend.exe -L$SDL/lib -lmingw32 -lSDL2main -lSDL2 -static-libgcc
```
Ship `SDL2.dll` next to the exe.

ROM files and third-party DLLs are listed in `.gitignore` so they can't be committed by accident.

---

## Known limits

- **Enemies and objects appear late at the new edges.** The game only spawns them near its original 160-pixel window.
- **Zone 5 and the special stages** haven't been tested in widescreen, and they can't be picked in the stage select. The 4th and 5th stages of each zone aren't selectable either.
- **No save states.** Sound is mono: the Game Gear's stereo headphone output isn't emulated.
- **Sonic Blast and Tails' Sky Patrol** are also recognised by this engine, but with older versions of their widescreen modes. Use their own releases instead.

## Technical notes

| What | Where |
|---|---|
| ROM detection | 512 KB, `TMR SEGA` header, column streamer `LD HL,CB80 / LD BC,(C046)` at `7933h` |
| Level map | ROM bank in RAM `C418`, map and block pointers `C410` / `C412` |
| Camera | tile position `C238` / `C239`, name-table origin `C23A` |
| Lives | `C506` |
| Countdown | `C503` / `C502` / `C501` (minutes / tens / units); game mode `C157` |
| Stage select | stage number written to `C150` when the loader reaches `762Bh` |
| In-level detection | object-update loop at `03A0h` |

## Licence

The source code is released under the **MIT License** (see [`LICENSE`](LICENSE)). Windows releases ship with SDL2, which is under the zlib licence.

## Legal

Sonic Labyrinth and Sonic the Hedgehog are trademarks of SEGA. This project is not affiliated with or endorsed by SEGA, and it contains no game data.
