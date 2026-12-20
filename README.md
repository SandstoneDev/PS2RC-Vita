# PS2RC-Vita

<p align="center"><b>Join the community on Discord: <a href="https://discord.gg/wV8x46ZTDu">discord.gg/wV8x46ZTDu</a></b></p>

> **Read [LICENSE](LICENSE) before you use the code.** This is free, source-available
> software. You may use it, fork it, change it and share your work for free, as long as you
> credit the original (see [Forks](#forks)).
> **No game data is included here**, and none may ever be added: you bring a disc you legally own.

PS2RC-Vita is a **converter**: it turns a PlayStation 2 game disc that you own into an application for the
**PS Vita**, entirely on your own PC. Under the hood it is a static recompiler: it translates the game's PS2
program into C, builds it with the open-source PS Vita toolchain (VitaSDK) together with a runtime that stands
in for the parts of the PS2 the PS Vita does not have, and packs the result for a PS Vita that runs homebrew.
It is based on [PS2RC](https://github.com/SandstoneDev/PS2RC), the same author's recompiler for the PSP.
PS2RC-Vita is developed as a converter for the PS2 version of Grand Theft Auto: San Andreas (NTSC disc SLUS-20946, version 3.00).
It is an independent project, see [Not affiliated](#not-affiliated).

**This repository is only a converter for a copy you legally own.** It contains no game, no game files and nothing
made from a game; what the converter makes from your disc stays with you.

```
your disc image -> PS2RC-Vita converter (on your PC) -> .vpk + data folder -> PS Vita
```

## Status of this repository

| Part | Here |
|---|---|
| Recompiler (R5900 to C), IOP module recompiler, VU0 microcode translator, runtime | yes |
| PS Vita platform layer (GXM renderer, audio output, controls, memory card, files) | yes |
| Converter (command line and window): identify the disc, translate, build, make the VPK and the data folder | yes |
| **Game pack for the disc above** (in `tree/src/games/` and `ps2rc_vita/packs/`: the per-game part the converter needs) | yes |

Nothing made from a game is, or will be, in this repository or its releases: no game files, no translated
code, no `eboot.bin` or VPK built from a game. Everything made from the game is generated on the player's PC
from the player's own disc and never leaves it.

## What you need

- A disc image made from **a disc you legally own** (for the supported disc: the NTSC disc named above, version
  3.00, as an ISO made with a PC drive).
- A **PS Vita or PS TV that runs homebrew**. PS2RC-Vita does not include, provide or link any means to make a
  console run homebrew.
- `libshacccg.suprx` in `ur0:data/` on the PS Vita.
- About 4 GB free on the memory card.
- A **64-bit Windows 10 (1809 or newer) or Windows 11** PC for the ready-made converter (version 1.0 is made for
  Windows only).

## Convert your disc

1. Download the converter archive from the Releases page of this repository and unpack it anywhere.
2. Start **PS2RC-Vita Converter.exe**. Pick your disc image and an output folder, then **Convert**. The LiveArea
   pictures (icon, background, start button) are made from your own disc on your PC by default; you can pick your
   own pictures or the converter's own look instead.
3. Install the `.vpk` it made with a homebrew file manager on your PS Vita, and copy the data folder it made
   to `ux0:data/` on the memory card (or let the converter upload both to your PS Vita over your local network:
   enter the console's address in the upload page). Start the game from the LiveArea. The first start compiles
   the GPU programs on the console once. The intro movies are not converted in version 1.0.

Everything the converter makes stays on your PC and on your own PS Vita: never share the VPK or the data folder
it makes.

## Saved games

Your saved games are kept in `ux0:data/PS2RCC001-saves/`, apart from the game's data folder
`ux0:data/PS2RCC001/`. The data folder can be replaced at any time (convert again, copy it anew, let the converter
upload it) without touching your saves. Do not delete `ux0:data/PS2RCC001-saves/`: that deletes your saved games.
To keep a backup, copy that folder to your PC.

## Controls (PS Vita)

The PS Vita has both sticks but no L2, R2, L3 and R3: the touch panels stand in for them.

| PS Vita | PS2 |
|---|---|
| Cross, Circle, Square, Triangle | the same |
| L / R | L1 / R1 |
| START / SELECT | START / SELECT |
| D-pad | D-pad |
| left stick / right stick | left stick / right stick |
| rear touch panel, top half, left / right | L2 / R2 |
| front touch screen, bottom half, left / right | L3 / R3 (stick clicks) |

The bottom half of the rear panel does nothing, so your fingers can rest there. Touches close to the left and
right edges are ignored (palms).

Port functions: **SELECT + L** shows or hides the frames-per-second counter (`show_fps` in the settings file sets
it at start). SELECT + R is reserved by the port. While these combinations are held they do not reach the game.
The PS button returns to the LiveArea.

### Change the controls

In the converter (page **Controls**) or later in `ps2rc.cfg` (section CONTROLS):

- `front_touch_triggers=1` - L2 / R2 on the top half of the front touch screen instead of the rear panel;
- `pad_touch_l3r3=rear` - L3 / R3 on the bottom half of the rear panel (left / right) instead of the front;
- `touch_x_margin` - the width of the ignored edge strips (panel units, default 100);
- `pad_deadzone` - the dead zone of the sticks (0 to 127, default 32);
- `pad_combo_block=0` - pass SELECT + L and SELECT + R to the game as well;
- `pad_layout=0` - the older layout: the four quarters of the rear panel are L2, R2, L3 and R3, no dead zone.

`session.log` shows the layout in effect.

### What the game's button prompts mean on the PS Vita

The game shows PS2 buttons. The PS2 actions below follow the public PS2 control lists of the game (game guides,
PlayStation section); the PS Vita column is this port's mapping.

| Action | PS2 | PS Vita |
|---|---|---|
| fire / attack | Circle | Circle |
| aim weapon, lock on | R1 | R |
| sprint / jump / enter or exit a vehicle | Cross / Square / Triangle | the same |
| crouch | L3 | front touch, bottom left |
| previous / next weapon or target | L2 / R2 | rear touch, top left / top right |
| look behind | R3 | front touch, bottom right |
| move the camera | right stick | right stick |
| accelerate / brake, reverse | Cross / Square | the same |
| handbrake | R1 | R |
| vehicle weapon / fire | L1 | L |
| look left / look right in a vehicle | L2 / R2 | rear touch, top left / top right |
| look behind in a vehicle | L2 + R2 | rear touch, top left and top right together |
| horn | L3 | front touch, bottom left |
| start / stop a side mission, landing gear | R3 | front touch, bottom right |
| radio station | D-pad Up / Down | D-pad Up / Down |
| special control (hydraulics, turret, tow truck arm) | right stick | right stick |
| rudder left / right in aircraft | L2 / R2 | rear touch, top left / top right |
| change the camera view / pause menu | SELECT / START | SELECT / START |

Every PS2 control of the game is reachable on the PS Vita. Cars with hydraulics and the bounce contest use the
right stick, as on the PS2.

## Build from source

This repository is the source of the converter download: `convert.py` and `ps2rc_vita/` (the converter: identify
the disc, translate, build, package), `gui/` (the window), `tree/src` (the recompiler, its runtime and the game
pack) and `tree/vita` (the PS Vita platform layer).

1. Install **Python 3.11 or newer** (64-bit) and **git**.
2. Get the code and the Python packages (PySide6 only for the window):

   ```
   git clone https://github.com/SandstoneDev/PS2RC-Vita.git
   cd PS2RC-Vita
   python -m pip install pyelftools PySide6
   ```

3. Get **VitaSDK** ([vitasdk.org](https://vitasdk.org)) or use the `toolchain` folder of the ready-made converter
   download. The converter looks for it in `--vitasdk DIR`, then `PS2RC_VITASDK`, then `VITASDK`, then
   `C:/vitasdk`.
4. Convert from the command line or start the window:

   ```
   python convert.py "<your disc image>" --out "<output folder>"
   python gui/run_gui.py
   ```

   `python convert.py --help` lists the options.

5. Optional, for a faster build: **profile-guided compilation (PGO)** in two steps. `--pgo-generate` makes an
   instrumented training build (bigger and slower). Play it with `--max-seconds N` in `args.txt` so the run ends
   through the runtime's own exit, which writes `pgo.bin` in the data folder; copy that file to the PC. Then build
   again with `--pgo-use <pgo.bin>` (repeat the option to merge several training runs). Use the same disc, profile
   and converter version as the training build, and train again after any change to the code: functions that
   changed build without a profile. `pgo.bin` comes from your own game: like every build file, it stays on your PC.

## Layout

| Path | What it is |
|---|---|
| `convert.py` | starts the converter from the command line (`python convert.py --help`) |
| `ps2rc_vita/` | the PS Vita converter: disc check, build recipe, ARM build with VitaSDK, VPK and LiveArea, data folder, FTP upload; the game pack's PS Vita part (`packs/`) |
| `gui/` | the converter window and the script that builds the Windows app folder |
| `tree/src/ps2rc/` | the translator and pipeline (Python), the IOP recompiler (`iop/`), the VU0 microcode translator (`vu/`) |
| `tree/src/runtime/` | the runtime the generated C is compiled against |
| `tree/src/hle/` | EE kernel, syscalls, hardware registers, Sony-library HLE, IOP RPC framework, disc and memory-card layers |
| `tree/src/audio/` | SPU2 model and audio output stage |
| `tree/src/games/` | game packs: the disc above, `_template` and `example` |
| `tree/src/mk/`, `tree/src/tools/` | build scripts and analysis tools for PS2 ELF files |
| `tree/vita/` | the PS Vita platform layer: GXM renderer and its `.cg` GPU programs, audio output, controls, memory card, files, threads |

## Porting another game

PS2RC-Vita's recompiler is game-neutral. The toolkit for porting other PS2 games, with an agent kit (instructions,
skills and field notes for an AI coding agent), is
[universal-ps2-recompiler](https://github.com/SandstoneDev/universal-ps2-recompiler). Game packs for other games
live in your own fork or repository, under the terms of the [LICENSE](LICENSE).

## Forks

You may fork this repository, change it and publish your fork and its releases under the licence. In short (the
[LICENSE](LICENSE) has the exact terms):

- everything you distribute must be **free**: no selling, renting, paywalls or subscriptions. Voluntary
  donations are fine as long as they gate nothing (no feature, build, download or early access tied to them);
- your README and every release page must carry this credit (PS2RC-Vita is built on PS2RC, so the licence's
  credit names PS2RC; a link to this repository is welcome next to it):

  ```
  Based on PS2RC by SandstoneDev
  https://github.com/SandstoneDev/PS2RC
  Community: https://discord.gg/wV8x46ZTDu
  ```

- the code in your fork that comes from this repository stays under the PS2RC License 1.2; keep `LICENSE` and
  `NOTICE.md` with your source;
- **never distribute game data**: no game files, no disc images, and nothing translated or built from a game
  (generated C, an `eboot.bin` or a VPK of a commercial game). Every user builds from their own disc.

If you break the terms, your permission ends; SandstoneDev may restore it in writing.

## Community

**Join the community** on Discord: [discord.gg/wV8x46ZTDu](https://discord.gg/wV8x46ZTDu) - questions, progress
reports, help with the converter. Please never post game files, disc images, VPKs or converted folders there.
Contributions: read [CONTRIBUTING.md](CONTRIBUTING.md). Security problems: see [SECURITY.md](SECURITY.md).
Other contact: GitHub issues, the Discord, or sandstonedevpsp@gmail.com.

**Takedown policy.** Rightsholders can reach the maintainer through GitHub issues, the Discord or
sandstonedevpsp@gmail.com. On a takedown or removal notice the named material is removed promptly and not
published again (no re-uploads or mirrors). On a rights holder's request the maintainer can also take down
the whole repository and its releases, without any court procedure: write to sandstonedevpsp@gmail.com.
GitHub's DMCA process applies as usual. Details: [TAKEDOWN.md](TAKEDOWN.md).

## Credits

PS2RC-Vita is written by SandstoneDev, based on PS2RC. Thanks to the people and projects whose public work it
uses or learned from. Each keeps its own licence; the licence texts and what exactly was used are in
[NOTICE.md](NOTICE.md).

- **TheFloW** - the touch layout (L2 / R2 on the rear panel, L3 / R3 on the front screen, ignored edge strips)
  follows the controls of his PS Vita ports (studied; no code taken);
- [VitaSDK](https://github.com/vitasdk): the open-source PS Vita toolchain, C library and system-library stubs;
- [Qt for Python (PySide6)](https://www.pyside.org) and [Qt](https://www.qt.io): the converter window;
- [Python](https://www.python.org) and [pyelftools](https://github.com/eliben/pyelftools): the converter;
- the people and projects credited in [PS2RC](https://github.com/SandstoneDev/PS2RC), whose work PS2RC-Vita
  inherits.

## Not affiliated

This project is not affiliated with, authorized or endorsed by Rockstar Games, Take-Two Interactive or Sony Interactive Entertainment.
The game's title is used only to say which disc the converter is made for; all trademarks belong to their owners.
"PlayStation", "PS2", "PS Vita" and "PS TV" are trademarks of Sony Interactive Entertainment Inc.
