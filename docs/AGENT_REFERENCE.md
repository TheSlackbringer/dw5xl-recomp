# Agent reference

Look-ups for `AGENTS.md`: read the section you need, not the whole file. The rules are in `AGENTS.md` and win over
anything here.

## Checking tools: when and how
- **Exact saved-frame comparison (2026-10-22):** Use `tools/debug/compare_frames.py` for renderer/shader,
  VU graphics math, framebuffer/presentation changes, optimizations/refactors in those paths, and visual-regression
  investigations. This is a targeted visual debugging/correctness check, not a requirement after every change.
  Compare a small set of corresponding before/after frames covering the affected scene, with the same input/frame,
  machine/GPU/driver, output kind and settings (Vulkan, scale=1, SSAA=1). For renderer changes, replay the same saved
  GS recording in both builds. For game/VU changes, capture matching output from each build so the changed code
  actually runs; replaying an old GS recording bypasses those changes. If matching evidence is unavailable,
  record the comparison as pending and explain why; unrelated frames cannot establish output equality.
  Output-preserving optimizations/refactors must be IDENTICAL. For intended graphics fixes, inspect the heatmap
  and explain the expected differences against the approved spec. Record the report, heatmap and capture details
  in the issue's work log; use `--context` to check declared correspondence. See `tools/debug/compare_frames.md`.
  FPS/frame-time measurements assess performance; profilers locate costs and waits. This tool compares pixels,
  not FPS. Capture images separately from timing runs: saving frames can itself cause stutter. Do not require this
  comparison for documentation, packaging, CI, launcher-only, audio-only or other changes unrelated to rendered
  output. It does not automatically trigger a full gameplay suite or replace existing sound/gameplay checks.
- **Function-map and generated-code validation (2026-10-24):** Use `tools/debug/validate_function_map.py`
  when changing function maps, Ghidra exports, entry-point configuration, or recompiler logic affecting
  boundaries, branch exits or delay slots. Also use it during missing-target or omitted-instruction
  investigations. Check edited maps before regeneration; audit corresponding generated output afterwards.
  Record the selected passes, findings and coverage limits in the issue's work log. Unrelated changes,
  ordinary play and FPS profiling do not require it. See `tools/debug/validate_function_map.md`.
- **Selected SDK binding reviews:** Use `tools/debug/audit_bindings.py`
  when investigating a suspected SDK replacement error or reviewing changes
  to binding selection, arguments, returns, memory/state effects, callbacks
  or ownership. Audit only the relevant bindings and questions.
  Establish original expectations independently and cite the evidence.
  Record the report, checked cases and remaining uncertainty in the issue's
  work log. Missing evidence remains unresolved; a clean report does not
  prove complete behavioral or gameplay equivalence.
  Ordinary play, FPS profiling and unrelated changes do not require an audit.
  See `tools/debug/audit_bindings.md`.
- **Game runs and builds go through the slots (2026-11-11, issue 064; replaces "one game at a time"):**
  `notes/issues/tests/slots.py` shares the PC between sessions and between the ports (DW5 and DBZIW use the same
  slots). `alone`: a run that measures time (FPS, late fields, frame times, hitches, sound gaps) has the PC to itself.
  `beside`: runs that only check results (pictures, crashes, save states), up to 4 at once. `build`: one build at a
  time, at low priority, never during an `alone` run. A run waits for its slot; it does not fail. Tests take their
  slot in `dw5test.py` (`alone` unless the test's file is in `dw5test.SIDE_BY_SIDE`; a test joins that list only
  after its pass criteria were read for anything timed). By hand: `slots.py alone|beside|build -- <command>`;
  `slots.py status` shows who holds what. Never start a game or a build around the slots, and never ask for `beside`
  for a run whose result depends on time. Each session works in its own worktree and build folder.
  No builds or test runs while the user has a window open (`run.py play|window` take the whole PC; a game started by
  hand makes every run wait). Tests use the silent sink `dw5xl_codex_tests`; live play uses the default output.
  Never change audio defaults or route other apps.

## Repository map
- `external/PS2Recomp/` — vendored upstream runtime/recompiler plus our runtime fixes (ordinary files; provenance in
  `external/PS2Recomp/DW5XL_VENDORED.md` and `THIRD_PARTY.md`).
  - `ps2xRuntime/` — EE runtime: memory, DMA, VIF, VU0/VU1 (interpreter `src/lib/vu/ps2_vu1_core.cpp`, lifted-code
    support `include/runtime/ps2_vu1_lift.h`), GS front end + Vulkan paraLLEl-GS backend, kernel/syscalls, SDK HLE
    stubs (`src/lib/Kernel/Stubs/`), EE scheduler (`src/lib/Kernel/EeScheduler.cpp`), async device queue
    (`src/lib/ps2_device_queue.cpp`), GIF arbiter + GS worker (`src/lib/gs/ps2_gif_arbiter.cpp`).
  - `ps2xIOP/` — IOP R3000 interpreter running the game's real IRX modules (KOEISND, LIBSD, CDVDSTM, MCMAN …),
    IOP kernel `src/emulator/core/iop_kernel.cpp`, SPU2 model `src/emulator/core/iop_spu2.cpp`.
  - `ps2xRecomp/` — the recompiler `ps2_recomp` (VU0 macro ops: `src/lib/vu_translator.cpp`).
- PAL and US (issue 068): the paths below are PAL's. US has the same under `recomp/dw5xl_us/` (`dw5xl_us.toml`), its
  executable is `SLUS_212.99`, and its build is configured with `-DDW5XL_RELEASE=US`. See `tools/us/README.md`.
- `recomp/dw5xl/dw5xl.toml` — recompiler config (stubs, entry points, `[mmio]` map, jump tables, `[patches]`).
  `recomp/dw5xl/output/` and `recomp/dw5xl/overlays/ovl0N/output/` — generated C++ (gitignored; `tools/regen.sh`).
  `recomp/dw5xl/vu1/` — lifted VU1 C++ and `recomp/dw5xl/vu0/` — lifted VU0 microprograms (issue 025; both
  gitignored, game-derived), written by the VU translator `app/setup/vu1lift/` (`dw5xl_vu1lift [--vu0]`, run by the
  launcher and `tools/regen.sh`; the only translator since issue 025 Step 6). Its disc inputs (offsets, sizes,
  hashes only) are `app/setup/vu1lift/vu1_inputs.h`.
- `app/` — our executable: `src/dw5xl_pad2.cpp` (pad bridge), `dw5xl_images.cpp` + `ipu_idec.*` (native IPU stills),
  `dw5xl_overlays.cpp` (overlay lifecycle/dispatch); tests in `app/tests/` (CTest).
- `tools/` — `regen.sh` (recompiler + VU translator), `heavy_battle_test.py`, `pcsx2_reference.py`, `gsreplay/`,
  `ghidra_scripts/`, `debug/`.
- Local, gitignored: `game/dw5xl/` (extracted XL disc; run from here; `mc0/`,`mc1/` memory cards), `game/dw5/`,
  `discs/`, `ghidra/` (project dw5xl), `ghidra_iop/` (project koeisnd), `notes/` (issues, evidence, history).

## How our code reaches the game
Generated C++ registers every game function under its PS2 address; calls go through that table. Overrides in `app/src`
register for the build's disc (`PS2_REGISTER_GAME_OVERRIDE(..., DW5XL_SERIAL, ...)`; an address that differs is written
`palUs(PAL, US)`, `app/src/dw5xl_release.h`), verify the expected instruction,
then `runtime.replaceFunction(addr, fn)`; `runtime.lookupFunction(addr)` returns the original so a replacement can wrap
it. No mid-function hooks. Never patch disc files or generated output by hand.

## Running the game by hand (prefer the issue tests and helpers)
From `game/dw5xl`: `PS2X_GS_BACKEND=vulkan PS2X_HIDDEN=1 PS2X_GS_SCALE=1 PS2X_GS_SSAA=1 PULSE_SINK=dw5xl_codex_tests
PS2X_HOST_INPUT="<tick>:<KEY>:<hold>,..." PS2X_DUMP_DIR=<dir> PS2X_DUMP_EVERY=<n> PS2X_EXIT_TICK=<n>
../../notes/issues/tests/slots.py alone -- timeout <s> ../../app/build/dw5xl ./SLES_538.60 > run.log 2>&1` (the slot:
`alone`, or `beside` for a run that measures no time). US build: `./SLUS_212.99`. Ticks are the disc's
vsyncs (PAL 50/s, US 59.94/s). Keys: ENTER (Start), X (Cross),
C (Circle), Z (Square), V (Triangle), UP DOWN LEFT RIGHT, Q/E (L1/R1); leave ~100 ticks between menu presses.
Known routes (main menu, Opening, battle resume, heavy fight, defeat): `notes/issues/tests/dw5test.py`.
Timeline: Koei logo 0–200, Start at 400 skips to the main menu (up by ~750).
A host-input script disables real keyboard polling for the whole run: never set `PS2X_HOST_INPUT`/`PS2X_INPUT` for
manual play. Silent sink missing after a reboot: `pactl load-module module-null-sink sink_name=dw5xl_codex_tests`.
Stop a game with `kill <pid>` (never `pkill -f dw5xl` from a shell whose own command line contains that string).
Presented-window timing without touching the desktop: instead of `PS2X_HIDDEN=1`, prefix the game with
`gamescope --backend headless -W 2560 -H 1440 -w 2560 -h 1440 -r 240 --` (example test display; used by
`tools/heavy_battle_test.py` and the 007 test). Frame dumps are the presented frames (`frame_<tick>.png`); contact
sheet: `magick montage frame_*.png -tile 4x4 -geometry 256x179+2+2 -label '%f' sheet.png`.

## Debug switches (env, all optional)
Pacing/perf: `PS2X_STATS` (vsync/s per second) · `PS2X_HUD_LOG` ([hud] fps/vsync/frameMs/maxFrameMs every 0.5 s) ·
`PS2X_LATE_VBLANK` (fields >3 ms late) · `PS2X_VU1_ASYNC_TRACE` (device worker busy/drains per second; "explicit=N"
render syncs = 2 x game FPS) · `PS2X_VU1_CENSUS=<file>` (per-VU1-program runs/cycles/host ns; columns
liftedRuns/liftedHostNs = translated share; resumes filed under the pc they continue from) · `PS2X_VU1_LIFT=0`
(interpret all VU1) · `PS2X_VU1_ASYNC=0` (synchronous device) · `PS2X_GS_ASYNC=0` (GS inline, no worker thread) ·
`PS2X_GS_LAG=0` (the render sync waits until the GS worker has drawn everything; otherwise it may be one picture behind).
VU0 microprograms (`VCALLMS`, issue 025): `PS2X_VU0_LIFT=0` (interpret them) · `PS2X_VU0_LIFT_VERIFY=1` (every
native VU0 run repeated by the interpreter and compared; `[vu0verify]`) · `PS2X_VU0_CENSUS=<file>` (per-program
runs/cycles/host ns + the 4 KB image, game data) · `[vu0lift:hit|miss]` counters give the native share.
Test runs without a silent sink (Windows): `PS2X_MUTE=1` (master volume 0, audio timing unchanged).
Logging: `PS2X_STDIO_DIRECT=1` (stdout/stderr written directly instead of through the background log pump, which keeps
a slow log destination from stalling game threads; for crash hunting, where the pump could lose the last lines; issue 025).
VU1 exactness/speed: `PS2X_VU1_LIFT_VERIFY=1` (every native VU1 run repeated by the interpreter and compared; slow) ·
`PS2X_DEVICE_PROFILE=1` with the async trace (device time: transfer/VU1/GIF submit/VIF unpack) ·
`PS2X_VU1_RUN_CAPTURE=<prefix>` + `_PC/_FROM/_COUNT` (real run starts for `dw5xl_vu1_lift_test benchcap`; game data,
local only). Translator: `DW5XL_VU1_STATIC=all|none|<segments>` (static timing, default all);
`dw5xl_vu1lift --find-range <census image> <entry pc> <name> [disc files]` prints the `vu1_inputs.h` entries that add
a VU1 program to the lift from a local census image.
Graphics: `PS2X_GS_SCALE` / `PS2X_GS_SSAA` · `PS2X_NO_WEAVE` · `PS2X_GS_SYNCREADBACK` · `PS2X_GS_DESCRIPTORS=fallback` (issue 071: draw the way an Intel Arc on Windows has to, with plain descriptor sets while the descriptor buffer extension is on) · `PS2X_GS_TRACE=<file>` +
`_FROM/_TO` · `PS2X_GS_RECORD=<file>` + `_FROM/_TO` · `PS2X_VRAM_DUMP=<file>` (decode: `tools/debug/gs_vram_ct32.py`) ·
`PS2X_XGKICK_CAPTURE=<prefix>` + `_FROM/_TO` · `PS2X_DEBUG_ZALWAYS`, `PS2X_ZWATCH` (experiments only).
Window/presentation (issue 023): `PS2X_HOST_FPS=field` (one window frame per PS2 field) · `PS2X_PRESENT_STATS` (window
frames, new pictures, skipped fields per second; cheap) · `PS2X_FIELD_SCANOUT=0` (old window-time field read, A/B) ·
`PS2X_WEAVE_TRACE` (per picture: weave, fingerprint, row profile `[upload:rows]` used by the 023 test; costs ~30 ms
per 4x frame, never for timing) · `PS2X_VBL_DRAW_TRACE` (display-buffer draws per VBlank edge) · `PS2X_LATCH_TRACE` ·
`PS2X_VSYNC=1` (swap-interval experiment) · `PS2X_SCREEN_ON_HIDDEN=1` (issue 067: a hidden window counts as shown
for the rule that keeps the screen on while the game is played; `[display]` lines say when the screen is asked for
and let go, the screen's state at the start and every switch of the screen the system tells the game of, with its field).
Sound/IOP: `PS2X_SPU2_TRACE` · `PS2X_LIBSD_TRACE` · `PS2X_KSNG_TRACE` / `PS2X_KSNH_TRACE` (sound RPCs) ·
`PS2X_AUDIO_DUMP=<wav>` (s16 stereo 48 kHz) · `PS2X_AUDIO_TRACE` · `PS2X_SIFAUDIO_TRACE` · `PS2X_MPEGAUDIO_TRACE` ·
`PS2X_IOP_HEAP_TRACE` · `PS2X_IO_TRACE`. Heavy IOP tracing starves audio streams: judge audio untraced.
Other: `PS2X_IPU_DUMP=<dir>` / `PS2X_IPU_TRACE` · `PS2X_MPG_TRACE` · `PS2X_VIF1_CHAIN_TRACE` · `PS2X_PAD2_TRACE` ·
`PS2X_RAM_DUMP_TICKS=t1,t2` · `PS2X_RAM_WATCH=addr:len` · `PS2X_CTRL=<file>` (dev command file: press/shot/threads/quit).
Debug code in the runtime is tagged `DW5XL-DEBUG`; temporary probes `TEMP-DEBUG` (remove before committing).
Profiling (a debugging tool, not CI): `tools/profile/` (`CONTRACT.md`); markers only in `-DDW5XL_DEVELOPER_DIAGNOSTICS=ON` builds with `PS2X_PROFILE_MARKERS=<file>`.
No `perf` on this machine: profile with `gprofng collect app` (see notes) or `tools/debug/gdb_sample_profile.sh`.

## Comparing with the original (PCSX2)
`tools/pcsx2_reference.py --out <scratch> --seconds <n> [--interval 0.5] [--keys "<sec>:<keysym>,..."]` runs the
local PCSX2 instance headless on a private Xvfb display with a throwaway copy of its config and the software renderer,
taking F8 screenshots into `<out>/snaps` (keys: Cross=x, Start=Return, Circle=c, Square=z, Triangle=v, D-pad=arrows).
Capture the same moment from the port and compare side by side. Screenshots are game-derived (scratch or
`notes/evidence/` only). Never touch the user's `~/.config/PCSX2` or send input to the real desktop.

## Rendering bugs: record and replay one frame
`PS2X_GS_RECORD=<file> PS2X_GS_RECORD_FROM=<tick> PS2X_GS_RECORD_TO=<tick>` records every renderer call (starts with
a VRAM snapshot; ~2 MB/tick in battle). `app/build/dw5xl_gsrender <rec> <cpu|vulkan> <outdir> <ticks> [--fb ...]
[--stop-at <record>] [--probe "x,y;..." --z zbp,zpsm]` replays it; bisect with `--stop-at`.
`dw5xl_gsrec dump <rec> --from N --count M --fields` lists the draws. Vulkan renderer fixes are runtime patches in
`vendor/parallel-gs-patches/` (shader SPIR-V via `tools/parallel_gs_splice_shader.py`).

## Ghidra
- Ghidra 12.1.4, official build (install path, extensions and MCP registration: `notes/PROJECT_SETUP.md`). EE language
  `r5900:LE:32:default` (ghidra-emotionengine-reloaded); IRX modules `MIPS:LE:32:default`. GhidraMCP plugin serves the
  active CodeBrowser tab at `http://127.0.0.1:8080/`. Call `get_program_info` first: the GUI may show another program.
- **MCP (interactive, fastest for many small lookups):** Ghidra GUI → File → Open Project `ghidra/dw5xl.gpr` →
  double-click the program (SLES_538.60, OVL_00.BIN, LIBSD.IRX …) → CodeBrowser with GhidraMCP serves
  `http://127.0.0.1:8080/`. Tools: get_program_info (FIRST), decompile_function_by_address, disassemble_function,
  get_function_by_address, get_xrefs_to/from, get_function_calls, list_functions/strings/segments,
  rename_function_by_address, set_*_comment. Limits: hardware registers (0x10000000+, 0x12000000+) and scratchpad
  (0x70000000+) have no xrefs → use the `[mmio]` map in `dw5xl.toml`. Unreachable (GUI closed) → headless.
- **Second MCP, `ghidra-bethington`** (`mcp__ghidra-bethington__*`; bethington GhidraMCP 7.0.0 in the project window,
  `http://127.0.0.1:8089/`): reaches every program open in the project, so pass `program=<name>` instead of asking for
  a tab switch (`list_open_programs` shows the names). Call it through its MCP tools, not `curl`; tools missing → ask
  the user to restart the session.
- **Switching projects (works unattended):** `open_project` with `path=<absolute .gpr>`, `headless=false`,
  `program=/<program>`, then `get_program_info` to confirm. It goes through Ghidra's own File → Open Project: saves
  changed programs and tool layouts, closes the old project's CodeBrowser and opens one on the new program (8080
  follows). It refuses with an error, not a dialog, while analysis runs or a change can't be saved. This needs the
  locally patched bethington plugin (`notes/PROJECT_SETUP.md`); the stock 7.0.0 switch breaks the GUI. If the project
  window doesn't follow or the CodeBrowser just closes, stop and tell the user.
  Never call `exit_ghidra`, `delete_file`, `archive_project`/`restore_project`, `import_*`, `prompt_policy` or the
  checkout/server tools; `close_program` only with the default `save=true`. One CodeBrowser at a time: a second can't
  bind 8080.
- ONE source project `ghidra/dw5xl.gpr` (renames/comments go here, via GUI/MCP). Headless never runs on it: copy
  `ghidra/dw5xl.gpr` + `ghidra/dw5xl.rep` (KOEISND: `ghidra_iop/koeisnd.*`) to your scratch dir, run
  `analyzeHeadless <dir> dw5xl -process SLES_538.60 -noanalysis -readOnly -scriptPath tools/ghidra_scripts
  -postScript DecompileAt.java 0xADDR ...` (also `CallersOf.java`, `DecompileAll.java <out>`), then delete the copy.
  Output lines are prefixed `INFO  <Script>.java>`; batch addresses (30–60 s JVM start per run).
- IOP module bases at runtime: SIO2MAN 0x10000, MCMAN 0x11000, MCSERV 0x38400, SIO2D 0x3bc00, DBCMAN 0x3ea00,
  DS2O_D 0x43c00, LIBSD 0x46400, SDHD 0x4c100, CDVDSTM 0x4ef00, KOEISND 0x53b00 (Ghidra addresses are module-relative).
- Overlay import (e.g. OVL_00.BIN): Raw Binary, `r5900:LE:32:default`, base 0x61A800, file offset 0 (MWo3 header
  0x61A800–0x61A87F; US: base 0x619000); no auto-analysis; then `ImportFunctionList.java` with
  `recomp/dw5xl/overlays/ovl00/ghidra_functions.code.csv`.
- Re-create the EE project: `analyzeHeadless ghidra dw5xl -import game/dw5xl/SLES_538.60 -overwrite -processor
  r5900:LE:32:default -scriptPath tools/ghidra_scripts -postScript ExportPS2Functions.java <abs>/recomp/dw5xl/ghidra.toml
  <abs>/recomp/dw5xl/ghidra_functions.csv`, then `tools/fix_ghidra_csv.py ghidra_functions.csv
  ghidra_functions.code.csv 310CE8`.
- Quick look at one function: the generated `recomp/dw5xl/output/*_0x<addr>.cpp` comments every instruction.

## Pitfalls (details in notes/BRINGUP.md and the issue work logs)
- Keep `[patches]` in `dw5xl.toml` empty: `ps2_analyzer` falsely flags ordinary stores as self-modifying code.
- Runtime SDK HLE stubs often differ from the real library (libgraph clears, libvu0 matrix order, libvif tags): prefer
  unbinding them so the game's own code runs; HLE only what touches hardware.
- VIF1 DIRECT carries only its own payload; GIF PATH2 state continues IMAGE transfers across DIRECTs.
- VU0 macro ops are generated by `vu_translator.cpp`, separately from the (better tested) VU1 interpreter: when
  culling/visibility looks wrong on the EE side, compare the op with the VU1 version (VCLIP bug, issue 005).
- IOP RPC server functions run outside any IOP thread; blocking waits there need the host-wait pump (issue 004).
- Never measure stutter with frame dumps on (PNG dumps cause 40 ms hitches); the F2 overlay/[hud] VSync figure reads 48–51
  by aliasing even when pacing is perfect — use late fields and game FPS.
- Lifted VU1 code must stay cycle-exact with the interpreter (Q/flag/XGKICK timing is observable by the game).
