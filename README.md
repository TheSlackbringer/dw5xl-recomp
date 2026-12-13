<h1 align="center">DW5XL Recomp</h1>

<p align="center"><b>Dynasty Warriors 5: Xtreme Legends (PS2) as a native PC game, built on your PC from your own disc.</b></p>

<p align="center">
  <a href="https://github.com/TheSlackbringer/dw5xl-recomp/actions/workflows/build.yml"><img alt="build" src="https://img.shields.io/github/actions/workflow/status/TheSlackbringer/dw5xl-recomp/build.yml?branch=main&label=build&logo=github"></a>
  <img alt="platform: Windows | Linux" src="https://img.shields.io/badge/platform-Windows%20%7C%20Linux-0a7bbb">
  <img alt="graphics: Vulkan" src="https://img.shields.io/badge/graphics-Vulkan-ac162c">
  <a href="LICENSE"><img alt="license: GPL-3.0" src="https://img.shields.io/badge/license-GPL--3.0-6a9a1f"></a>
  <img alt="status: playable (beta)" src="https://img.shields.io/badge/status-playable%20(beta)-e6a200">
  <img alt="disc: PAL SLES-53860" src="https://img.shields.io/badge/disc-PAL%20SLES--53860-555">
</p>

A native PC port of **Dynasty Warriors 5: Xtreme Legends** for the PlayStation 2, built with PS2Recomp: the game's code is translated into C++ and runs natively, with graphics on **Vulkan through paraLLEl-GS**. Windows and Linux releases build the game on your PC from your own disc.

> [!IMPORTANT]
> You need your own legal copy of **Dynasty Warriors 5: Xtreme Legends** (English PAL, `SLES_538.60`). Nothing from the game is in this repository or in its releases: no disc images, game executables, IRX modules, game assets or translated game code.

## This fork: US disc and texture packs

This fork adds three things to the upstream port:

- **The US release** (`SLUS-21299`, *Dynasty Warriors 5 Xtreme Legends* NTSC-U) can be built and played, alongside the PAL one. The US profile in `recomp/dw5xl_us/` was derived from the PAL profile without a PAL disc: `tools/us/pal_to_us.py` finds where each PAL function and data block moved in the US program and checks the result (call targets, jump tables, copied SDK blocks, VU microcode checksums, the overrides' expected instructions). See [tools/us/README.md](tools/us/README.md). Load Original happens by itself on boot when a US *Dynasty Warriors 5* disc image (`SLUS-21153`) is next to the game: any `.iso` in `game/dw5xl/`, `game/`, or `game/dw5/`, or the file named by `PS2X_DW5_ISO`. The image is checked (its `SYSTEM.CNF` must boot `SLUS_211.53`, which must be a PS2 executable) but never copied or extracted; the log shows which image was used.
- **Texture dumping and replacement** with PCSX2's texture names, so a PCSX2 texture pack for the same disc can be dropped in. See [Texture packs](#texture-packs).
- **Faster player characters**: the characters the players control play C1 (charge attack 1, Triangle from standing or running) at 1.25x speed, so its hits land sooner, and run 20% faster (PC SETTINGS -> GAMEPLAY). Enemies and allies keep the game's speeds. See [Player speed](#player-speed).

The installer window (release builds) still knows only the PAL disc. To build for Windows from the US disc, use the two scripts in [tools/windows/README.md](tools/windows/README.md#quick-path-two-scripts) (WSL2 for the code generation, then a native Windows build).

## Texture packs

Put the pack's files in `textures/<SERIAL>/replacements/` next to the game files (for the US disc: `game/dw5xl/textures/SLUS-21299/replacements/`; subfolders are fine), the folder PCSX2 uses. A different place can be set with `PS2X_TEXTURES=<folder>` (the serial folder goes inside it). The game logs how many replacements it found and each one it uses (`[gs:textures]`).

- `PS2X_TEXTURE_DUMP=1` writes every texture the game uses to `textures/<SERIAL>/dumps/`, named the way the replacements are looked up: edit a dump (any size, for example 4x) and put it in `replacements/` with the same name.
- Supported now: PNG replacements of whole textures without mipmaps. Not yet: DDS files, PCSX2's region (`-r...`) and mip-level (`-mip...`) names, and textures the game draws itself (render targets).
- Replacements are sampled with the original texture's coordinates, so a larger image only adds detail; the game's own filtering, wrapping and clamping still apply.
- Do not commit or redistribute texture packs or dumps: they are made from the game's art.

## Player speed

PC SETTINGS has a **GAMEPLAY** page: **C1 SPEED** (100 % to 200 %, default 125 %) and **RUN SPEED** (100 % to 150 %, default 120 %), in 5 % steps; 100 % is the game's own speed and DEFAULT restores 125 % / 120 %. The values are kept in `dw5xl.ini`:

```
player_c1_speed = 1.25
player_run_speed = 1.20
```

- Only the players' characters change, in one- and two-player games. C1 is recognised as a charge press from a non-attack move on the ground, so C2-C6 and jump charges keep their speed (a charge attack on horseback is not checked yet: it may count as C1); the parts of C1 that follow on by themselves keep the higher speed.
- While the Speed Up item is active the game's own Speed Up speed applies (no extra 20% on top).
- `PS2X_PLAYER_SPEED_TRACE=1` logs every move a player starts, marking the ones treated as C1.
- US release only checked so far (the PAL addresses are translated, not tested).

## Status

**Beta: all modes work** — boot, menus, Legend/Musou/Free modes, the opening and event movies, music, voices and sound effects, saving and loading, and Load Original. We are still testing for bugs and performance, so expect rough edges: report them in [Issues](https://github.com/TheSlackbringer/dw5xl-recomp/issues).

**Known issues:** in busy battles the frame rate on Windows is lower than on Linux and the picture can jump; higher resolutions cost more on Windows.

## What you need

- **Dynasty Warriors 5: Xtreme Legends**, English PAL (`SLES_538.60`), as an `.iso`. Required.
- Optional: **Dynasty Warriors 5**, English PAL (`SLES_533.39`), to unlock the original game's Musou and Free modes through **Load Original** in the game.
- A 64-bit CPU with AVX2 (Intel since 2013, AMD Ryzen) and a graphics card with a current Vulkan driver; about 10 GB of free space.
- Windows 10 (1903 or newer) / 11, or Linux with glibc 2.31 or newer.

Other regions and revisions are not supported (every file is checked against known checksums).

## Playing

Download the latest release from the [Releases](https://github.com/TheSlackbringer/dw5xl-recomp/releases) page. It contains our program, the source code, a compiler and the tools; nothing else needs to be installed and nothing is downloaded while it builds.

- **Windows:** unzip `DW5XL-<version>-windows-x64.zip` close to the drive root, e.g. `C:\Games\` (deep paths trip up Windows), and start **`DW5XL.exe`**. It is not signed: if Windows says *"Windows protected your PC"*, choose **More info → Run anyway**.
- **Linux:** make `DW5XL-RECOMP-<version>-x86_64.AppImage` executable and open it. AppImage update tools such as AppImageUpdate can update it to the newest release.

**First start:** choose your XL disc image (and optionally the DW5 one) and press **Start**. The disc is checked, and the game is translated and compiled for your PC — about 10 minutes, once. Every later start opens the game directly; a new release rebuilds once without asking for the disc again.

**Load Original:** when the game asks for the Dynasty Warriors 5 disc, a window opens over the game: choose that disc image and press **Install**. You can also add or repair discs any time with **F10**. Once your DW5 disc is installed, the game starts with Musou and Free Mode already unlocked.

Saves, settings and logs are kept in `%LOCALAPPDATA%\DW5XL` (Windows) or `~/.local/share/dw5xl` (Linux), so updating the release keeps them. If something goes wrong, please attach the files from its `logs` folder to an issue.

## Controls

| Keyboard | PS2 input |
| --- | --- |
| Arrow keys or WASD | D-pad |
| X or Space / C | Cross / Circle |
| Z / V | Square / Triangle |
| Q / E | L1 / R1 |
| Left Shift / Right Shift | L2 / R2 |
| Enter / Tab | Start / Select |
| Esc | PC SETTINGS |

Gamepads work too. Holding the gamepad's **Back** (Select) button for ¾ of a second opens PC SETTINGS; a short press is still Select in the game.

### PC SETTINGS

**PC SETTINGS** is in the game's Options menu (where the PS2's SCREEN ADJUST was), in the game's own style. It is also in the in-play menu (below).
Its pages: **GRAPHICS** (render scale, anti-aliasing, sharpen, field of view), **DISPLAY** (window or fullscreen, aspect ratio, vsync, FPS counter) and **GAMEPLAY** (C1 speed and run speed for your character; see [Player speed](#player-speed)).

### In-play menu

**Esc** or holding **Back** opens the in-play menu at any time: **RESUME**, **SAVE STATE**, **LOAD STATE** and **PC SETTINGS**. The game pauses until you close it with Esc, Triangle or Back (from a list, Back returns to the menu).

- **SAVE STATE** saves the game exactly as it is, while it stays paused, to **QUICK** (the F5 slot) or **SLOT 1–5**. Each slot shows when it was made and a picture of that moment; replacing a used slot asks for a second Cross.
- **LOAD STATE** goes back to a saved moment and closes the menu. **UNDO LAST LOAD** goes back to where you were before the last load (like Shift+F9).
- A state made before your last in-game save is marked with **!**: loading it brings back the older save the game had then (see below).

| Setting | Values |
| --- | --- |
| **GRAPHICS** | |
| RENDER SCALE | 1×, 2×, 4×: how much detail the game draws |
| ANTI-ALIASING | Off, 2×, 4×, 8×, 16× |
| SHARPEN | On / Off (above 1×): crisper edges, with some grain |
| FIELD OF VIEW | 80–130 %. How far you see in battle. |
| DEFAULT | Restores this page's settings |
| **DISPLAY** | |
| DISPLAY | Window / Fullscreen |
| ASPECT RATIO | 4:3, 16:9, 21:9. The shape of the whole game; in battle, wide shapes show more. |
| VSYNC | On / Off |
| SHOW FPS | On / Off |
| DEFAULT | Restores this page's settings |

Cross opens a page, Back returns from it. Up/Down picks a setting, Left/Right changes it, and Cross on DEFAULT resets that page. Changes apply right away and are remembered.

### Function keys

| Key | Description |
| --- | --- |
| **F1** | Runtime debugger (developer builds only). |
| **F2** | Show or hide the frame rate (same as SHOW FPS). |
| **F3** | Cycle anti-aliasing (1× → 2× → 4× → 8× → 16×). |
| **F4** | Cycle the resolution (1× → 2× → 4×). |
| **F5** | Save state: saves the game as it is right now to the quick slot. Not possible while a movie plays or the memory card is in use. |
| **F8** | Show the build ID and game tick (for bug reports). |
| **F9** | Load state: goes back to the moment of the last F5. |
| **Shift+F9** | Undo the last load: goes back to where you were before pressing F9. |
| **F10** | Discs window: see the installed discs, add or repair the DW5 disc, check the files. |
| **F11** | Developer capture: only active when started with `PS2X_GS_RECORD_FROM=key` or `PS2X_VIF1_CAPTURE_FROM=key` (see AGENTS.md). |

Save states (the quick slot, SLOT 1–5, and the state before the last load, each with its picture) are kept in the `states` folder next to the game files and keep working after updates; a state is only refused when an update changed what a state holds.

Save states and memory-card saves are separate: a state does not change your memory card. When you load a state made before your last in-game save, the game shows the save it had at that moment; the newer save is still on the card and the game reads it the next time it starts. Saving in the game after such a load replaces the newer save.

## Building from source

See [BUILDING.md](BUILDING.md) for building on Linux from source, the developer tools and making a release.

## License and attribution

The port's own source and tools are licensed under GPL-3.0; see [LICENSE](LICENSE). This license grants no rights to the original games or their assets.

The vendored [PS2Recomp](https://github.com/ran-j/PS2Recomp) runtime and recompiler are modified versions of the upstream project by ran-j and contributors. Revision and maintenance details are in [DW5XL_VENDORED.md](external/PS2Recomp/DW5XL_VENDORED.md). Third-party code retains its applicable licenses; see [THIRD_PARTY.md](THIRD_PARTY.md) and the accompanying notices.

Dynasty Warriors is a trademark of KOEI TECMO. This project is not affiliated with or endorsed by KOEI TECMO.
