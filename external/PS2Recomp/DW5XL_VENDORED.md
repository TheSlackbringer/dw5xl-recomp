# Vendored PS2Recomp (modified)

This directory is a modified copy of [PS2Recomp](https://github.com/ran-j/PS2Recomp) (GPL-3.0, see `LICENSE`), vendored into the DW5XL port on 2026-10-13. It is not the unmodified upstream release.

- Upstream version: `a25c97a4284aab547cbf6f50758238c8cf4ac827` (2026-12-11).
- Applied on top: the PS2Recomp patch series kept in `../../vendor/runtime-patches/` (provenance in `../../THIRD_PARTY.md`), upstream pull requests #271 and #274, and the DW5XL runtime changes (VIF1 DIRECT/GIF PATH2 handling, libmpeg end-of-stream, PSS audio sub-stream filtering, memory card directory count, IOP SET_SREG forwarding, `sceCdBreak`, `GetSystemTimeLow`, PAL/NTSC cadence selection, paraLLEl-GS Vulkan compute renderer with 3-slot asynchronous readback ring buffer, and others).
- Changes after vendoring are recorded in this repository's Git history.

Build directories (`build/`) are local and ignored.

## Taking over a newer upstream version

This repository has no link to upstream: no remote, no submodule, no subtree, and none of its commits are in our history. The line
"Upstream version" above says what our copy is based on, and `tools/merge_ps2recomp.py` reads it.

1. Clone upstream somewhere outside this repository: `git clone https://github.com/ran-j/PS2Recomp.git <clone>`
2. `python tools/merge_ps2recomp.py merge --upstream <clone> --to <commit>` merges the version we are at, the new one and our
   folder. It changes files and the version line, and commits nothing. Large updates go in several steps.
3. Solve every conflict. Our changes are never just overridden: find out what a change of ours is for (its commit, its test),
   then keep it, or adapt it into upstream's new code. Drop it only where upstream's code does the same and a test or a
   comparison shows it. Read the files the script names as changed on both sides, too: they can fit as text and still not
   work together.
4. `python tools/merge_ps2recomp.py lost --upstream <clone>` lists what is missing of our changes. Every entry needs a reason.
5. Translate the game's code anew (`tools/regen.sh`), build, run the tests, and commit the step as an ordinary commit of ours
   that names the upstream version.
