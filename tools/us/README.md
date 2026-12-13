# The US release (SLUS-21299)

The port was built against the English PAL disc (`SLES_538.60`). The US disc runs the same game code, built a
little differently: functions and data sit at slightly different addresses, and a few stretches of code differ. These
tools carry the PAL work over to the US program **without a PAL disc**, and check the result. They read only the
player's US files and the address maps already in this repository; they write addresses, sizes and checksums, never
game bytes.

Run them from the repository root after changing a PAL map or an override, with the folder holding your US
`SLUS_212.99` and `OVL_00.BIN`..`OVL_02.BIN`:

```sh
tools/us/pal_to_us.py game/dw5xl          # recomp/dw5xl_us/: function maps and recompiler profiles
tools/us/override_table.py game/dw5xl     # app/src/dw5xl_region_us.inc: addresses the overrides use
tools/us/vu_inputs_us.py game/dw5xl       # app/setup/vu1lift/vu1_inputs_us.h: where the VU programs are
```

## How the moves are found and checked

| What | How | Check |
| --- | --- | --- |
| Code | Every function the US program calls must start a PAL function, moved by the local shift. A dynamic program picks the shifts (5565 of 5590 call targets match, in steady runs from 0 to -0x17A0 bytes). Functions between two matched calls take their shift; where the shift changes, the split goes where the US code shows function boundaries. | `tools/debug/validate_function_map.py` on the US map: 0 errors. Every US call target starts a function; all US code is covered except gaps the PAL map has too. |
| Code that differs | Nine short stretches (about 26 KB) match no PAL code at any shift. Their functions are taken from the US code itself: call and jump targets, code addresses the program builds or stores, stack frames opened after a return. | Listed in `recomp/dw5xl_us/port_report.txt`. No override touches them. |
| Data | -0x1800 up to the small-data area, -0x1900 from there (the global pointer: PAL 0x362970, US 0x361070). | Jump tables found by their moved targets; the copied SDK kernel blocks by their instructions; each data address an override uses is one the US code reads (or a gp slot). |
| Overlays | Load at 0x619000 instead of 0x61A800; aligned like the main program (996/996, 857/865, 304/304 call targets). | Their jump tables found by content. |
| VU microcode | Same bytes at other offsets (-0x1800 in the program, -0x80/-0x60 in OVL_00). | Every range rebuilt from the US files has the SHA-256 the PAL list records. |
| Overrides | Each keeps its PAL addresses (`dw5xl::region::Addr`); the US table gives the US ones. | Every expected instruction word an override checks is at the moved US address, or differs only by the moved address it holds (5 calls/data halves, listed in the table). |

## What is not carried over

- **Load Original**: on the US release it is automatic, from a US DW5 disc image (`SLUS-21153`; the US game itself
  asks for `SLUS_211.53`) placed next to the game, see `app/setup/load_original.h`. The image's executable is not
  pinned to a checksum yet (no US DW5 disc was at hand): the log prints its SHA-256, and putting it in
  `kUsOriginalSha256` makes the check exact. The menu's manual Load Original (the game's own disc check) is not
  redirected to the image.
- **The installer window** of release builds knows only the PAL disc's file checksums. Building from source (see
  `BUILDING.md`) works for the US disc.
- **IOP modules**: if the US disc's sound/IO modules differ from the PAL ones, `tools/regen.sh` leaves them to the
  IOP interpreter (same behaviour, a little slower).
- Some tests in `app/` compile PAL functions by their PAL names; they are built only for PAL code.
