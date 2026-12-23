# The US disc (`SLUS_212.99`)

The US game is the PAL game at slightly other addresses, with a few changed functions. We make the US version from our
PAL version and the player's US disc. A build is for one disc, chosen when configuring:

```sh
tools/regen.sh all                                  # the disc in game/dw5xl decides: recomp/dw5xl or recomp/dw5xl_us
cmake -S app -B app/build -DDW5XL_RELEASE=US ...    # PAL is the default; the other options are as in BUILDING.md
cd game/dw5xl && ../../app/build/dw5xl ./SLUS_212.99
```

`DW5XL_GAME_DIR=<folder>` makes `tools/regen.sh` read another game folder, so one checkout can generate both versions;
give each its own build folder.

## Where the differences live

- **Function maps and profiles:** `recomp/dw5xl_us/`, next to PAL's `recomp/dw5xl/`.
- **Our patches (`app/src`):** an address that differs is written as `palUs(PAL, US)` (`app/src/dw5xl_release.h`). The
  build picks one, so nothing is looked up while playing.
- **VU programs:** `app/setup/vu1lift/vu1_inputs_us.h` says how far they sit from PAL's place in the US files.

## After a change to PAL's maps, profiles, VU program list or patches

```sh
tools/us/make_us_profile.py <PAL game/dw5xl folder> <US game/dw5xl folder>
```

It lines up both programs (`disc_pair.py`: code that occurs once on each disc, then what lies between), writes the US maps
and profiles and the VU list, and checks every address in `app/src` against both discs. `--check` writes nothing and
fails when something is out of date. It reads your own disc files and writes addresses, sizes and checksums, never game
bytes. Then run `tools/debug/validate_function_map.py` on a changed map and `tools/find_missing_entries.py`.

Rows already in a US map are kept: the main map began as our Ghidra export of the US program. To make an overlay's map
anew, delete it first.

## Known facts

- Code sits 0 to 0x1800 bytes earlier than on PAL, data 0x1800 to 0x1900 earlier.
- Overlays load at 0x619000 (PAL 0x61A800). Overlay 01 has nine functions PAL does not have.
- The ten sound and I/O modules are the same files on both discs.
- The US game runs at 59.94 fields a second, PAL at 50.
- Load Original needs the US Dynasty Warriors 5 disc (`SLUS_211.53`).
- The launcher recognises the version by the Xtreme Legends disc (`app/setup/game_version.h`) and builds that version.
  Players can have both: PAL is in the player data folder itself, US in its `us` folder. A developer tree holds one.
