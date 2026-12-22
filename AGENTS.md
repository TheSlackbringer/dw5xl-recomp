# AGENTS.md — Dynasty Warriors 5 Xtreme Legends native port

Static recompilation of **Dynasty Warriors 5 Xtreme Legends** to a native program with **PS2Recomp** (MIPS R5900 → C++)
and the Vulkan paraLLEl-GS renderer. GitHub: TheSlackbringer/dw5xl-recomp.

**Goal:** XL fully playable natively, including **Load Original** (DW5 disc) and movies.
**Discs:** PAL `SLES_538.60` is supported. US `SLUS_212.99` is planned (issue 068): same game, same features, nothing
extra.

**Read first:** this file → the index `notes/issues/README.md` ("Waiting for you") → the issue's `spec.md` and
`work.md`.
**Look up when needed:** `docs/AGENT_REFERENCE.md` (repo map, running by hand, debug switches, checking tools, PCSX2,
Ghidra, pitfalls), `notes/PROJECT_SETUP.md` (setup, builds). History only: `notes/BRINGUP.md`,
`notes/CLAUDE_HANDOFF.md`.

## 1. Players first (retrospective, 2026-12-20)
- **Every spec opens with what the player gets.** Every status report starts with how far the player is from having it.
- **Smallest playable piece first,** behind a setting where there is a choice. The switch or installer step that
  brings it to players comes before refinements.
- **After three amendments to a spec, stop** and check the goal with the user.
- **Player reports come first:** a GitHub report gets a spec or a drafted reply within days (the user posts it). A
  player who can't start the game comes before internal work.
- **One issue in active work at a time.** Finish its last step (check, commit, merge question) before starting another.
- **Little paperwork:** one line per issue in the index; `work.md` holds results and decisions, not a diary; a handoff
  file only when work moves to another PC, deleted or archived when done. No new tool or process issue unless it
  unblocks a player-facing one.

## 2. Hard rules
**Honest tests**
- **Never change a test's pass criteria** (thresholds, tick windows, repeats, run mode) to make it pass. That is a spec
  change: the user approves it first. A failing or unfinished test is reported as such.
- **Every claimed result names its log** (`notes/issues/tests/out/...`). "Passes" means the run has finished.
- **No timing workarounds:** no delays, sleeps or knobs tuned to one game routine or one machine. Fix the root cause.
- **Long test series only on the user's yes, each time.** Without it, a change gets the unit tests, the go and the
  issue's short check: at most 3 game runs and 10 minutes together. Anything longer is a long series, whatever a spec
  calls it. If one is worth it, ask in one line: what it shows that the short checks don't, runs, minutes, your
  recommendation. No yes: write "full series not run" and carry on; it blocks no commit. Never start, queue or wait
  for one before the yes, and add no repeats. This wins over every spec's test plan, approved ones included.

**The user decides**
- **Only the user approves a spec.** Write "approved" only after they said so, with the date. No fixes or experimental
  code changes before that, unless the user explicitly allows it for that issue.
- **Never assume:** scope, priorities, library, graphics or native-vs-emulation choices are the user's. Offer 2–4
  options with a recommendation. A request to fix something is not agreement with a particular approach. Research may
  go on while you wait; applying a choice may not. The same goes for anything you need opened, installed or done: ask
  what, why, and what you recommend.
- **Ask before:** pushing (each push), downloads (name, source, size), installs, system settings, deleting outside your
  scratch space, any visible window, turning the PC off. Only the user publishes releases.

**Game files and releases**
- **Nothing derived from the game in Git:** no game files (`game/`, `discs/`), Ghidra databases, generated or lifted
  C++ (`recomp/*/output/`, `recomp/dw5xl/overlays/*/output/`, `recomp/dw5xl/vu0/`, `vu1/`, `iop/`), microcode, frame
  dumps, captures or screenshots. Scan before every commit and push. Never bypass the hooks in `.githooks/`
  (`git config core.hooksPath .githooks`; no `--no-verify`).
- **Releases contain only our code and freely licensed tools,** never the compiled game, disc files, an ISO or
  translated code: the player's PC builds the game. PS2Recomp is GPL-3.0, so shipping the compiled game would need
  written permission from its authors.
- Before relying on the game files, `notes/tools/check_game_files.sh` must pass.

**The user's PC**
- **The desktop is off limits:** no synthetic input, no screenshots of it (use frame dumps), never unlock it, never edit
  `~/.config/PCSX2`. Visible windows only for a manual test session or when asked.
- **Every game run and build goes through the slots** (`notes/issues/tests/slots.py`, shared with DBZIW): `alone` for
  anything timed, `beside` for results only (up to 4), `build` for one build at a time. Never around them. Nothing
  runs while the user has a game window open.
- **No verbose-log builds in the user's windows or in tests:** `PS2X_ENABLE_AGRESSIVE_LOGS=ON` puts the game in slow
  motion. Check the build folder's `CMakeCache.txt` first.
- **Audio:** tests use the silent sink `dw5xl_codex_tests`. Never change audio defaults or route other apps.
- **Never delete build folders containing `_deps`;** no `rm` with bare shell variables (use `"${VAR:?}"`).

## 3. How an issue runs
1. **Spec:** `notes/issues/NNN-short-name/spec.md` from `TEMPLATE-spec.md`, every section filled, in plain words.
   Finding facts for it is fine. Push back with reasons when a spec looks wrong; the user can overrule.
2. **Test first, and the cheapest that shows the bug:** a unit test (CTest) if possible, else a reading of the go's
   runs (`tests/go.py`), else a new game run with its reason in the spec. It must FAIL on the bug before the fix,
   where measurable. Tests are `notes/issues/tests/issue_NNN_*.py`, run by `run.py NNN`; helpers and routes are in
   `tests/dw5test.py`.
3. **Fix** in small milestones. User present: two lines per milestone, and at once when an approach doesn't pay off,
   with the alternative. User away: keep going and log it. Findings go in `work.md`, never only in chat.
4. **Check** (section 4), then one local commit per issue: `Fix #00N: …`. Other commits only on request.
5. **The user tests** only the 1–3 things that need a person. Push after they confirm the issue and agree to the push.

Commit notes changes in their own repo (`git -C notes`).

**While the user is away** you may: work on approved specs in the agreed order, run hidden tests, update `work.md` and
the index, make per-issue local commits, capture PCSX2 references headless, and draft new issues without fixing them.
Everything under "Ask before" waits, and so do spec changes. Stuck: write it under "Waiting for you" and take the next
approved issue.

## 4. Testing a change
- **Always:** CTest (`cd app/build && ctest`), the Python unit tests and the static checks. CI validates builds.
- **Performance:** the go, `run.py go` (Opening at 4x, Lu Bu fight at 4x, Opening at 1x; about 5.5 minutes after a
  compile).
- **An old game test** only for the area you changed (`run.py NNN`, `run.py area <name>`), on request, or before a
  release.
- **After at least three fixed specs,** recommend a standard-tier run and ask; never start a tier unasked. There is no
  full tier.
- **Scale:** every test except the go runs at 1x (`PS2X_GS_SCALE=1 PS2X_GS_SSAA=1`); check `[output] scale=1x` in the
  log.
- **Performance changes must give identical output:** same frames, same sound. Never time a run that saves frames.
- **Special tools, only when their area changes** (how: `docs/AGENT_REFERENCE.md`, "Checking tools"):
  - renderer, shader, VU graphics or presentation → `tools/debug/compare_frames.py`; a refactor must be IDENTICAL;
  - function maps, entry points, branch or delay-slot logic → `tools/debug/validate_function_map.py`;
  - replaced SDK functions → `tools/debug/audit_bindings.py`.
- **PAL and US:** work on one version must leave the other's generated code and behaviour unchanged. Say which disc a
  result came from.
- **The user's windows:** `run.py window NNN ...` for a test session, `run.py play` for normal play.

## 5. Engineering rules
- **Native over emulation;** imitate hardware only where the runtime must. Prefer the game's own SDK code over our
  stubs.
- **Root causes only,** no fixes that hide a symptom. Look for existing approaches before inventing one.
- **PS2 behaviour is what's correct.** Unsure how the original looks: compare with PCSX2 first
  (`tools/pcsx2_reference.py`), then ask the user about feel and sound.
- **Not specific to one machine:** Linux and Windows, any supported hardware. Label timings with the test hardware.
- **GPU renderer only** (Vulkan/paraLLEl-GS); no CPU-renderer work unless asked.
- **Never patch disc files or generated code by hand:** fix the recompiler, the maps or an override in `app/src`.
- **Reverse engineering:** use the Ghidra MCP whenever you can, `get_program_info` first; headless only on a copy.
- **Debug code:** `DW5XL-DEBUG` stays, behind an environment switch; remove `TEMP-DEBUG` before committing.
- **Parallel agents** (when the user wants them) get self-contained briefs and their own worktree, `app/build-<task>`
  and Ghidra copy. One integrator builds and runs the game.
- **Usage:** check it before expensive batches; at 10 % left or less, update `work.md` and the index before continuing.

## 6. Commands and commits
- **Build:** `notes/issues/tests/slots.py build -- cmake --build app/build` (`--target dw5xl` for the game only).
- **Regenerate code:** `tools/regen.sh main|ovl00|ovl01|ovl02|all` (needs the player's disc in `game/dw5xl/`).
- **Long fights:** `slots.py alone -- tools/heavy_battle_test.py` (counts towards the limits in section 2).
- **Commit identity:** `TheSlackbringer <15327900+TheSlackbringer@users.noreply.github.com>`; end messages with
  `Co-Authored-By: Claude <model> <noreply@anthropic.com>`. Keep a contributor as author of their own commits.
- **Vendored code:** `external/PS2Recomp/` changes are ordinary commits here. Our renderer fixes in `vendor/` are called
  "runtime patches".
- **This file:** edit it only with the user's permission for that edit. Tell them when it no longer matches how we work.
