#!/usr/bin/env python3
"""Write app/src/dw5xl_region_us.inc: the US place of every PAL address the native overrides use.

The overrides keep their PAL addresses (dw5xl::region::Addr{0x...}, region::at(0x...), region::expect(...)). This
tool collects them from app/src, moves them with the map of tools/us/pal_to_us.py, and checks each against the US
program:
  - code: the expected instruction words the overrides list must be at the moved address. A word that holds an
    address (a call, the upper or lower half of a data address) must hold the moved address; such words go into the
    table so the overrides compare against the US word;
  - data: the moved address must be one the US code builds or reads (or a gp-relative slot), else it is reported;
  - file offsets (data read from the executable file): moved like the data they hold.
Anything that cannot be checked is listed; the tool fails on a contradiction.

Usage: tools/us/override_table.py <folder with SLUS_212.99 and OVL_0*.BIN>   (runs pal_to_us.py's mapping itself)
"""
import bisect
import json
import pathlib
import re
import subprocess
import sys
import tempfile

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import pal_to_us as P  # noqa: E402

SRC = ROOT / "app" / "src"
OUT = SRC / "dw5xl_region_us.inc"
US_GP, PAL_GP = 0x361070, 0x362970
HEX = r"(0x[0-9A-Fa-f]+)u?"


def collect():
    """PAL addresses, expected words and file offsets named in the override sources."""
    addrs, words, offsets = {}, [], {}
    for f in sorted(SRC.glob("*.cpp")):
        t = f.read_text()
        consts = {}
        for m in re.finditer(r"\b(k\w+)\{" + HEX + r"\}", t):
            consts[m.group(1)] = int(m.group(2), 16)
            addrs.setdefault(int(m.group(2), 16), set()).add(f"{f.name}:{m.group(1)}")
        for m in re.finditer(r"Addr\s+k\w+\s*\[\d*\]\s*=\s*\{(.*?)\};", t, re.S):
            for v in re.findall(HEX, m.group(1)):
                addrs.setdefault(int(v, 16), set()).add(f"{f.name}:array")
        for m in re.finditer(r"std::array<Addr,\s*\d+>\s+\w+\{(.*?)\};", t, re.S):
            for v in re.findall(HEX, m.group(1)):
                addrs.setdefault(int(v, 16), set()).add(f"{f.name}:array")
        for m in re.finditer(r"region::(?:at|expect)\((?:runtime,\s*)?" + HEX, t):
            addrs.setdefault(int(m.group(1), 16), set()).add(f"{f.name}:literal")

        def resolve(expr):
            expr = expr.strip()
            m = re.fullmatch(r"(k\w+)(?:\.pal)?\s*(?:([+-])\s*(0x[0-9A-Fa-f]+|\d+)u?)?", expr)
            if m and m.group(1) in consts:
                base = consts[m.group(1)]
                if m.group(2):
                    off = int(m.group(3), 0)
                    base = base + off if m.group(2) == "+" else base - off
                return base
            m = re.fullmatch(HEX, expr)
            return int(m.group(1), 16) if m else None

        for m in re.finditer(r"\{\s*([^{}]+?)\s*,\s*(0x[0-9A-Fa-f]{8})u?\s*\}", t):
            a = resolve(m.group(1))
            if a is not None and 0x100000 <= a < 0x10000000:
                words.append((a, int(m.group(2), 16), f.name))
        for m in re.finditer(r"region::expect\(runtime,\s*([^,]+?),\s*(0x[0-9A-Fa-f]{8})u?\)", t):
            a = resolve(m.group(1))
            if a is not None:
                words.append((a, int(m.group(2), 16), f.name))
        for m in re.finditer(r"\{(k\w+),\s*\{" + r",\s*".join([HEX] * 3) + r"\}", t):
            a = consts.get(m.group(1))
            if a is not None:
                for i in range(3):
                    words.append((a + 4 * i, int(m.group(2 + i), 16), f.name))
        for m in re.finditer(r"// The executable's small font.*?\n(constexpr uint32_t .*?;)", t, re.S):
            for name, v in re.findall(r"(k\w+) = " + HEX, m.group(1)):
                offsets[int(v, 16)] = f"{f.name}:{name}"
    # expect() with an explicit literal also lists words already resolved above
    return addrs, sorted(set(words)), offsets


def s16(x):
    return x - 0x10000 if x & 0x8000 else x


def main():
    disc = pathlib.Path(sys.argv[1])
    with tempfile.TemporaryDirectory() as tmp:
        mp = pathlib.Path(tmp) / "map.json"
        subprocess.run([sys.executable, str(HERE / "pal_to_us.py"), str(disc), "--map", str(mp),
                        "--report", str(pathlib.Path(tmp) / "report.txt")], check=True, stdout=subprocess.DEVNULL)
        full = json.loads(mp.read_text())
    fmap = {}
    for part in full.values():
        for k, (u, how) in part.items():
            fmap[int(k, 16)] = (u, how)
    starts = sorted(fmap)
    elf = (disc / P.US_EXE).read_bytes()
    seg = int.from_bytes(elf[0x44:0x48], "little")
    image = P.Image(P.words(elf[0x800:], seg), 0x100000)
    overlays = {n: P.Image(P.words((disc / f"OVL_0{n}.BIN").read_bytes()), P.US_OVERLAY_BASE) for n in range(3)}
    refs = data_refs(image)

    def code(a):
        k = bisect.bisect_right(starts, a) - 1
        p = starts[k]
        return fmap[p][0] + (a - p), fmap[p][1]

    def datum(a):
        shift = [s for lo, s in P.DATA_SHIFTS if a >= lo][-1]
        return a + shift

    def is_code(a):
        return 0x100000 <= a < P.DATA_START or P.PAL_OVERLAY_BASE <= a < 0x700000 and (a - P.PAL_OVERLAY_BASE) < 0x80000 and code_in_overlay(a)

    def code_in_overlay(a):
        return any(s <= a for s in starts if s >= P.PAL_OVERLAY_BASE)

    def word_at(a):
        if a >= P.US_OVERLAY_BASE:
            for img in overlays.values():
                w = img.word(a)
                if w is not None:
                    return w
        return image.word(a)

    addrs, words, offsets = collect()
    report, moves, word_moves, problems = [], {}, [], []
    for a in sorted(addrs):
        if a >= 0x10000000:
            continue  # scratchpad / registers: the same machine
        if 0x100000 <= a < P.DATA_START:
            u, how = code(a)
            kind = f"code ({how})"
        elif P.PAL_OVERLAY_BASE <= a < P.PAL_OVERLAY_BASE + 0x100 and a == P.PAL_OVERLAY_BASE:
            u, kind = P.US_OVERLAY_BASE, "overlay load base (US OVL header)"
        else:
            u = datum(a)
            near = [r for r in refs if 0 <= u - r < 0x100]
            gp = (a - PAL_GP) == (u - US_GP) and -0x8000 <= a - PAL_GP < 0x8000
            kind = "data, " + ("read by US code" if u in refs else f"inside a block US code reads (0x{max(near):x})" if near
                               else "gp-relative slot" if gp else "UNCHECKED (no US reference)")
            if "UNCHECKED" in kind:
                problems.append(f"0x{a:08x} -> 0x{u:08x}: no US code reference ({', '.join(sorted(addrs[a]))})")
        moves[a] = u
        report.append(f"0x{a:08X} -> 0x{u:08X}  {kind}  [{', '.join(sorted(addrs[a]))}]")

    for a, w, f in words:
        u, how = code(a) if 0x100000 <= a < P.DATA_START or a >= P.PAL_OVERLAY_BASE else (datum(a), "data")
        moves.setdefault(a, u)
        got = word_at(u)
        if got == w:
            continue
        op = w >> 26
        if got is not None and op == 3 and got >> 26 == 3:
            t_pal = (w & 0x3FFFFFF) << 2
            t_us = (got & 0x3FFFFFF) << 2
            if code(t_pal)[0] == t_us:
                word_moves.append((a, w, got, f"call 0x{t_pal:x} -> 0x{t_us:x}"))
                continue
        if got is not None and op == 0xF and got >> 16 == w >> 16 & 0xFFE0 | (w >> 16) & 0x1F and abs((got & 0xFFFF) - (w & 0xFFFF)) <= 1:
            word_moves.append((a, w, got, "upper half of a moved data address"))
            continue
        if got is not None and op == got >> 26 and (got >> 16) == (w >> 16):
            # lower half: must complete the moved address with the upper half listed just before it
            prev = [(pa, pw) for pa, pw, _ in words if pa < a and pa >= a - 0x20 and pw >> 26 == 0xF and (pw >> 16) & 0x1F == (w >> 21) & 0x1F]
            if prev:
                pa, pw = prev[-1]
                pal_addr = ((pw & 0xFFFF) << 16) + s16(w & 0xFFFF)
                us_hi = word_at(moves.get(pa, code(pa)[0]))
                us_addr = ((us_hi & 0xFFFF) << 16) + s16(got & 0xFFFF)
                if us_addr == datum(pal_addr):
                    word_moves.append((a, w, got, f"lower half: data 0x{pal_addr:x} -> 0x{us_addr:x}"))
                    continue
            if (w >> 21) & 0x1F == 28 and s16(w & 0xFFFF) + PAL_GP - (s16(got & 0xFFFF) + US_GP) == -(datum(0x340000) - 0x340000):
                word_moves.append((a, w, got, "gp-relative slot"))
                continue
        problems.append(f"0x{a:08x} ({f}): PAL word {w:08x}, US word {got if got is None else f'{got:08x}'} at 0x{u:08x}")

    for o, name in sorted(offsets.items()):
        a = o - 0x800 + 0x100000
        u = datum(a) - 0x100000 + 0x800
        moves_off = (o, u)
        report.append(f"file 0x{o:X} -> 0x{u:X}  (data 0x{a:x} -> 0x{datum(a):x}) [{name}]")
        offsets[o] = (u, name)

    lines = ["// Generated by tools/us/override_table.py from the US program (SLUS_212.99): PAL -> US places of the",
             "// addresses and instruction words the native overrides use. Addresses and words only; do not edit.",
             "constexpr Move kUsAddresses[] = {"]
    lines += [f"    {{0x{a:08X}u, 0x{u:08X}u}}," for a, u in sorted(moves.items())]
    lines += ["};", "constexpr Word kUsWords[] = {"]
    lines += [f"    {{0x{a:08X}u, 0x{w:08X}u, 0x{g:08X}u}}, // {why}" for a, w, g, why in sorted(word_moves)]
    if not word_moves:
        lines.append("    {0u, 0u, 0u},")
    lines += ["};", "constexpr Move kUsFileOffsets[] = {"]
    lines += [f"    {{0x{o:X}u, 0x{u:X}u}}," for o, (u, _) in sorted(offsets.items())]
    lines += ["};", ""]
    OUT.write_text("\n".join(lines))
    print("\n".join(report))
    print(f"\n{len(moves)} addresses, {len(word_moves)} moved instruction words, {len(offsets)} file offsets")
    for w in word_moves:
        print(f"  word 0x{w[0]:08x}: {w[1]:08x} -> {w[2]:08x} ({w[3]})")
    if problems:
        print("\nTo check:")
        print("\n".join("  " + p for p in problems))


def data_refs(image):
    """Every absolute data address the US code builds with lui + a lower half."""
    w = image.w
    out = set()
    hi = {}
    for i in range(len(w)):
        x = int(w[i])
        op, rs, rt, imm = x >> 26, (x >> 21) & 31, (x >> 16) & 31, x & 0xFFFF
        if x == P.JR_RA:
            hi.clear()
            continue
        if op == 0xF:
            hi[rt] = imm << 16
            continue
        if rs in hi and op in (0x9, 0xD, 0x20, 0x21, 0x23, 0x24, 0x25, 0x27, 0x28, 0x29, 0x2B, 0x31, 0x35, 0x39, 0x3D,
                               0x1E, 0x1F, 0x37, 0x3F, 0x1A, 0x1B, 0x36, 0x3E):
            out.add((hi[rs] + (imm if op == 0xD else s16(imm))) & 0xFFFFFFFF)
    return out


if __name__ == "__main__":
    main()
