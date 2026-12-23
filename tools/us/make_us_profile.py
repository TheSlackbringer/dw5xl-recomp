#!/usr/bin/env python3
"""Make the US recompiler profile from the PAL one and both discs (issue 068).

The two games are the same program at slightly other addresses. This lines up the PAL and US files (disc_pair.py) and
carries over what we know about PAL: the function maps, the settings (.toml) and where the VU programs sit. Rows that
are already in a US map stay: the main map began as our Ghidra export of the US program, and overlay 01 has code only
the US disc has. Run it again after a change to a PAL map or profile.

Usage: tools/us/make_us_profile.py [--check] <PAL game/dw5xl folder> <US game/dw5xl folder>
  writes recomp/dw5xl_us/ and app/setup/vu1lift/vu1_inputs_us.h; prints what has no place on US
  --check: writes nothing; fails when a file here is not what this makes, or when a US address in app/src
           (palUs(PAL, US)) is not where the PAL one is on the US disc
Reads the player's own files; writes addresses, sizes and checksums, never game bytes.
"""
import csv
import hashlib
import io
import pathlib
import re
import sys

from disc_pair import OVERLAY_BASE, PAL_ELF, US_ELF, Image, Pair, code_shape, is_branch, signed

ROOT = pathlib.Path(__file__).resolve().parents[2]
PAL_PROFILE, US_PROFILE = ROOT / "recomp/dw5xl", ROOT / "recomp/dw5xl_us"
VU_INPUTS, VU_INPUTS_US = (ROOT / "app/setup/vu1lift" / n for n in ("vu1_inputs.h", "vu1_inputs_us.h"))
MAP = "ghidra_functions.code.csv"


def read_rows(path):
    with open(path, newline="") as f:
        return [(r["Name"], int(r["Start"], 16), int(r["End"], 16), int(r["Size"])) for r in csv.DictReader(f)]


def map_text(rows):
    out = io.StringIO()
    out.write("Name,Start,End,Size\n")
    out.writelines(f"{n},0x{s:08X},0x{e:08X},{z}\n" for n, s, e, z in sorted(rows, key=lambda r: (r[1], -r[2])))
    return out.getvalue()


def renamed(name, pal, us):
    return re.sub(r"[0-9a-fA-F]{8}$", lambda m: f"{us:08x}" if int(m.group(0), 16) == pal else m.group(0), name)


def carry_rows(pair, pal_rows, us_rows, what):
    """The US rows, with every PAL row whose code is on the US disc and that no US row starts at yet."""
    have, added, lost = {r[1] for r in us_rows}, [], []
    pal_blocks, blocks = {r[1] for r in pal_rows if r[0].startswith("entry_")}, 0
    for name, s, e, size in pal_rows:
        start = pair.place(s)
        # A row ends where the next block of its function begins, else after its last instruction.
        end = pair.place(e) if e in pal_blocks else None
        if end is None:
            end = next((pair.map[e - 4 * k] + 4 * k for k in (1, 2) if e - 4 * k in pair.map), pair.place(e))
        if start is None or end is None or not 0 < end - start <= (e - s) + 0x400:
            lost.append((name, s, e))
        elif start in have:
            continue
        elif us_rows and name.startswith("entry_") and start not in pair.named_on_us:
            blocks += 1                             # a US export has its own blocks inside functions
        else:
            have.add(start)
            added.append((renamed(name, s, start), start, end, size + (end - start) - (e - s)))
    print(f"{what}: {len(us_rows)} rows there, {len(added)} from PAL, {len(lost)} PAL rows without a place, "
          f"{blocks} blocks inside functions left as the US export has them")
    for name, s, e in lost:
        print(f"  no place: PAL {name} 0x{s:X}-0x{e:X}")
    return us_rows + added


def us_only_rows(pair, rows, what):
    """Functions only the US disc has: code between the rows that no PAL word is lined up with. A function ends at a
    return or jump that no branch before it passes over."""
    covered, lined_up = bytearray(len(pair.us.words)), {(u - pair.us.base) // 4 for u in pair.map.values()}
    for _, s, e, _ in rows:
        covered[(s - pair.us.base) // 4:(e - pair.us.base) // 4] = b"\1" * ((e - s) // 4)
    first, last = (f(r[k] for r in rows) for f, k in ((min, 1), (max, 2)))
    i, stop, new = (first - pair.us.base) // 4, (last - pair.us.base) // 4, []
    while i < stop:
        if covered[i] or i in lined_up or pair.us.words[i] == 0:
            i += 1
            continue
        start = furthest = i
        code_end = max(covered.rfind(1, 0, start) + 1, (new[-1][2] - pair.us.base) // 4 if new else 0)
        returns = False
        while i < stop and not covered[i]:
            w = pair.us.words[i]
            if is_branch(w):
                furthest = max(furthest, i + 1 + signed(w & 0xFFFF))
            i += 1
            if (w == 0x03E00008 or w >> 26 == 2) and furthest <= i:
                i += 1                                                    # the instruction after a jump belongs to it
                returns = True
                break
        if not returns or any(pair.us.words[code_end:start]):
            continue                                                      # data: it does not follow code, or never returns
        s, e = (pair.us.base + 4 * k for k in (start, i))
        new.append((f"FUN_{s:08x}", s, e, e - s))
    print(f"{what}: {len(new)} functions only on US" + "".join(f" 0x{s:X}-0x{e:X}" for _, s, e, _ in new))
    return rows + new


def carry_settings(pair, text, what):
    """The PAL settings with every address of this image replaced by the US one, in the same spelling."""
    lost = []

    def move(m):
        prefix, digits = m.group(1), m.group(2)
        address = int(digits, 16)
        if address not in pair.pal and address != pair.pal.end:
            return m.group(0)
        us = pair.place(address)
        if us is None:
            lost.append(address)
            return "NO_PLACE"
        new = f"{us:0{len(digits)}x}"
        upper = prefix == "sub_" or (digits != digits.lower() if digits.upper() != digits.lower() else upper_line)
        return prefix + (new.upper() if upper else new)

    out = []
    for line in text.replace(PAL_ELF, US_ELF).replace("recomp/dw5xl/", "recomp/dw5xl_us/").replace("PAL XL", "US XL") \
            .splitlines(keepends=True):
        upper_line = re.search(r"0x[0-9a-f]*[A-F]", line)
        new = re.sub(r"\b(0x|entry_|sub_|FUN_)([0-9a-fA-F]{5,8})\b", move, line)
        if "NO_PLACE" in new:
            print(f"  {what}: no place, left out: {line.strip()}")
            continue
        out.append(new)
    return "".join(out)


def check_settings(pair, pal_text, us_text, what):
    """What the settings say about an address must hold on the US disc too."""
    bad = 0
    pal_mmio, us_mmio = (dict(re.findall(r'^"0x([0-9a-f]+)" = "0x([0-9a-f]+)"', t, re.M)) for t in (pal_text, us_text))
    for p, target in pal_mmio.items():                                    # the same instruction, offset included
        u = pair.place(int(p, 16))
        if u is not None:
            bad += us_mmio.get(f"{u:x}") != target or pair.pal.word(int(p, 16)) != pair.us.word(u)
    for table in re.findall(r'address = "0x([0-9A-Fa-f]+)"\nentries = \[(.*?)\]', us_text, re.S):
        at = int(table[0], 16)
        for index, target in re.findall(r'index = (\d+), target = "0x([0-9A-Fa-f]+)"', table[1]):
            bad += pair.us.word(at + 4 * int(index)) != int(target, 16)
    for (p, n), (u, m) in zip(*(re.findall(r"source = 0x([0-9a-f]+)\n.*\nsize = 0x([0-9a-f]+)", t) for t in (pal_text, us_text))):
        a, b = ([code_shape(i.word(int(x, 16) + 4 * k)) for k in range(int(n, 16) // 4)] for i, x in ((pair.pal, p), (pair.us, u)))
        bad += n != m or a != b
    print(f"{what}: settings checked against the US disc, {bad} wrong")
    return bad


def vu_list(pairs):
    """vu1_inputs_us.h: per file, from which PAL offset on the VU programs sit how many bytes further."""
    text = VU_INPUTS.read_text()
    chunks = sorted({(src.strip('"') if src != "nullptr" else "", int(off), int(size)) for off, size, src in
                     re.findall(r'\{\d+u, (\d+)u, (\d+)u, (nullptr|"[^"]+")\}', text)})
    moves, last = [], None
    for source, offset, size in chunks:
        pair = pairs[source]
        address = pair.pal.base + offset - pair.pal.offset
        us = pair.place(address)
        to = None if us is None else us - pair.us.base + pair.us.offset
        if to is None or pair.pal.file[offset:offset + size] != pair.us.file[to:to + size]:
            sys.exit(f"VU program data at {source or PAL_ELF} offset {offset}: not found on the US disc")
        if last != (source, to - offset):
            last = (source, to - offset)
            moves.append((source, offset, to - offset))
    sha = {s: hashlib.sha256(p.us.file).hexdigest() for s, p in pairs.items()}
    used = sorted({c[0] for c in chunks if c[0]})
    lines = ["#pragma once", "// Where the VU programs of vu1_inputs.h sit in the US files (SLUS_212.99): checksums and distances only.",
             "// Written by tools/us/make_us_profile.py; the bytes at each place are the same on both discs.",
             '#include "vu1_inputs.h"', "", "namespace dw5xl::vu1lift {", "",
             "// From this PAL offset on, up to the next entry of the same file, US has the same data `distance` bytes further.",
             "struct UsShift", "{", "    const char *source; // nullptr: the executable", "    uint32_t fromOffset;",
             "    int32_t distance;", "};", f'inline constexpr const char *kUsElfSha256 = "{sha[""]}";',
             "inline constexpr SourceFile kUsSourceFiles[] = {", *(f'    {{"{s}", "{sha[s]}"}},' for s in used), "};",
             "inline constexpr UsShift kUsShifts[] = {",
             *(f'    {{{chr(34) + s + chr(34) if s else "nullptr"}, {o}u, {d}}},' for s, o, d in moves), "};", "",
             "} // namespace dw5xl::vu1lift", ""]
    print(f"VU programs: {len(chunks)} pieces, {len(moves)} distances")
    return "\n".join(lines)


def check_patches(pairs):
    """Every palUs(PAL, US) address in app/src, against the place found here."""
    main, bad, seen = pairs[""], 0, 0
    for path in sorted((ROOT / "app/src").glob("dw5xl_*.cpp")):
        text = re.sub(r"//.*", "", path.read_text())
        for a, b in sorted({(int(a, 16), int(b, 16)) for a, b in
                            re.findall(r"palUs\(0x([0-9A-Fa-f]+)u, ?0x([0-9A-Fa-f]+)u\)", text)}):
            if a >> 26 == 3:                                              # a call instruction
                us = main.place((a & 0x3FFFFFF) << 2)
                us = None if us is None else 0x0C000000 | us >> 2
            elif a >> 24:                                                 # a load of a named address: its low half
                us = {a & 0xFFFF0000 | u & 0xFFFF for p, v in main.votes.items() if p & 0xFFFF == a & 0xFFFF for u in v}
                us = b if b in us else None
            elif a in pairs["OVL_02.BIN"].pal:                            # our overlay patches are for Load Original
                us = pairs["OVL_02.BIN"].place(a)
            elif a < 0x260000 and a not in range(0x100000, 0x200000) and path.stem == "dw5xl_pc_settings":
                us = main.place(main.pal.base + a - main.pal.offset)      # an offset in the executable file
                us = None if us is None else us - main.us.base + main.us.offset
            else:
                us = main.place(a)
            seen += 1
            if us != b:
                bad += 1
                print(f"  {path.name}: PAL 0x{a:08X} has US 0x{b:08X}, found {'nothing' if us is None else f'0x{us:08X}'}")
        # An address written once stands for both versions: it must be the same place on both discs.
        for a in sorted({int(a, 16) for a in re.findall(r"\b0x(00[0-9A-Fa-f]{6})u", re.sub(r"palUs\([^)]*\)", "", text))}):
            if a in main.pal:
                seen += 1
                if main.place(a) != a:
                    bad += 1
                    print(f"  {path.name}: 0x{a:08X} is used for both, but US has it at {main.place(a) or 0:#x}")
    print(f"patches: {seen} addresses in app/src checked, {bad} to look at")
    return bad


def main():
    args = [a for a in sys.argv[1:] if a != "--check"]
    check = len(args) != len(sys.argv) - 1
    if len(args) != 2:
        sys.exit(__doc__)
    pal_dir, us_dir = map(pathlib.Path, args)
    files, bad = {}, 0

    def profile(folder, toml, pal_file, us_file, program):
        nonlocal bad
        what = toml.removesuffix(".toml")
        pal_rows = read_rows(PAL_PROFILE / folder / MAP)
        bases = [0, 0] if program is None else OVERLAY_BASE.values()
        pair = Pair(*(Image(d / n, b) for d, n, b in zip((pal_dir, us_dir), (pal_file, us_file), bases)),
                    [(s, e) for _, s, e, _ in pal_rows], program,
                    [s for n, s, _, _ in pal_rows if not n.startswith("entry_")])
        own = US_PROFILE / folder / MAP
        rows = carry_rows(pair, pal_rows, read_rows(own) if own.exists() else [], what)
        files[own] = map_text(us_only_rows(pair, rows, what))
        pal_text = (PAL_PROFILE / folder / toml).read_text()
        us_text = carry_settings(pair, pal_text, what)
        bad += check_settings(pair, pal_text, us_text, what)
        files[US_PROFILE / folder / ("dw5xl_us.toml" if program is None else toml)] = us_text
        if program is not None:
            files[US_PROFILE / folder / "input.sha256"] = f"{hashlib.sha256(pair.us.file).hexdigest()}  {us_file}\n"
        return pair

    program = profile("", "dw5xl.toml", PAL_ELF, US_ELF, None)
    pairs = {"": program}
    for n in ("00", "01", "02"):
        name = f"OVL_{n}.BIN"
        pairs[name] = profile(f"overlays/ovl{n}", f"ovl{n}.toml", name, name, program)
    files[VU_INPUTS_US] = vu_list(pairs)
    bad += check_patches(pairs)
    for path, text in files.items():
        old = path.read_text() if path.exists() else None
        if old == text:
            continue
        print(("differs: " if check else "written: ") + str(path.relative_to(ROOT)))
        if check:
            bad += 1
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
