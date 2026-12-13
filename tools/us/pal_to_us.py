#!/usr/bin/env python3
"""Derive the US (NTSC-U, SLUS_212.99) recompiler profile from the PAL one, without a PAL disc.

The US and PAL builds of Dynasty Warriors 5 Xtreme Legends are the same code, moved by small amounts where the two
builds differ. This tool finds those moves from the player's own US files and the PAL function maps kept in this
repository, then writes a US profile next to the PAL one. It reads no PAL game bytes and writes none of the US ones:
only addresses, sizes and checksums go into the outputs, like the PAL profile.

How the move is found:
  1. Every function the US program calls (each `jal` target) must be the start of a PAL function, moved by the local
     shift. A dynamic program picks, call target by call target, the shift that makes most targets land on PAL starts
     while changing the shift as rarely as possible. Each matched call target is an exact anchor.
  2. PAL functions between two anchors with the same shift take that shift. Between anchors with different shifts,
     the split point is chosen where the US code shows function boundaries (a `jr ra` just before, a stack frame
     opened, a call target).
  3. Data addresses (jump tables, copied SDK blocks) are found by their contents: a jump table is the list of its
     moved targets; a copied code block is found by its instructions' shape.
Every result is checked; the report lists anything uncertain.

Usage: tools/us/pal_to_us.py <folder with SLUS_212.99, OVL_00.BIN, OVL_01.BIN, OVL_02.BIN> [--report <file>]
"""
import argparse
import bisect
import csv
import hashlib
import json
import pathlib
import re
import sys

import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
PAL = ROOT / "recomp" / "dw5xl"
US = ROOT / "recomp" / "dw5xl_us"
US_EXE = "SLUS_212.99"
PAL_EXE = "SLES_538.60"
US_OVERLAY_BASE = 0x619000
PAL_OVERLAY_BASE = 0x61A800
JR_RA = 0x03E00008
# PAL data moves by -0x1800 up to the small-data area, then by -0x1900 (the global pointer: PAL 0x362970, US 0x361070).
# Measured from the jump tables, the copied SDK blocks and gp-relative reads; DATA_START is where PAL game code ends.
DATA_START = 0x30F000
DATA_SHIFTS = [(DATA_START, -0x1800), (0x330000, -0x1900)]


def words(data, size=None):
    if size is not None:
        data = data[:size]
    data = data[: len(data) // 4 * 4]
    return np.frombuffer(data, dtype="<u4").astype(np.int64)


def read_csv(path):
    with open(path, newline="") as f:
        return [(r["Name"], int(r["Start"], 16), int(r["End"], 16), int(r["Size"])) for r in csv.DictReader(f)]


class Image:
    """Instruction words of one US image (the executable's code segment or an overlay) at their addresses."""

    def __init__(self, w, base):
        self.w, self.base = w, base
        self.end = base + 4 * len(w)
        op = w >> 26
        self.jal = set()
        for i in np.nonzero(op == 3)[0]:
            self.jal.add(((int(w[i]) & 0x3FFFFFF) << 2) | ((base + 4 * int(i)) & 0xF0000000))
        n = len(w)
        b = np.zeros(n, np.int8)
        b[2:] += (w[:-2] == JR_RA)
        b += ((w >> 16) == 0x27BD) & ((w & 0x8000) != 0)
        for t in self.jal:
            if base <= t < self.end:
                b[(t - base) // 4] += 1
        self.boundary = b

    def word(self, a):
        i = (a - self.base) // 4
        return int(self.w[i]) if 0 <= i < len(self.w) else None

    def is_boundary(self, a):
        i = (a - self.base) // 4
        return 0 <= i < len(self.w) and self.boundary[i] > 0


def align_calls(image, pal_starts, lo, hi, dlo, dhi, switch=4.0, miss=-0.35):
    """Dynamic program over US call targets in [lo,hi): pick the shift (us - pal) per target."""
    palset = set(pal_starts)
    targets = sorted(t for t in image.jal if lo <= t < hi)
    ds = np.arange(dlo // 4, dhi // 4 + 1) * 4
    score = np.zeros(len(ds))
    back = []
    for t in targets:
        hit = np.fromiter(((t - int(d)) in palset for d in ds), bool, len(ds))
        bi = int(score.argmax())
        jump = score[bi] - switch
        stay = score >= jump
        back.append(np.where(stay, -1, bi).astype(np.int32))
        score = np.where(stay, score, jump) + np.where(hit, 1.0, miss)
    k = int(score.argmax())
    path = []
    for b in reversed(back):
        path.append(int(ds[k]))
        if b[k] != -1:
            k = int(b[k])
    path.reverse()
    anchors = sorted((t - d, t) for t, d in zip(targets, path) if (t - d) in palset)
    return anchors, len(targets)


def map_functions(image, rows, anchors):
    """Map every PAL function start to a US start. Returns {pal_start: (us_start, how)}."""
    starts = sorted({s for _, s, _, _ in rows})
    by_pal = dict(anchors)
    apal = [p for p, _ in anchors]
    out = {}
    i = 0
    while i < len(starts):
        p = starts[i]
        if p in by_pal:
            out[p] = (by_pal[p], "anchor")
            i += 1
            continue
        k = bisect.bisect_left(apal, p)
        left = anchors[k - 1] if k > 0 else None
        right = anchors[k] if k < len(anchors) else None
        dl = left[1] - left[0] if left else None
        dr = right[1] - right[0] if right else None
        # the run of unanchored starts between these anchors
        j = i
        while j < len(starts) and starts[j] not in by_pal and (right is None or starts[j] < right[0]):
            j += 1
        run = starts[i:j]
        if dl is None or dr is None or dl == dr:
            d = dl if dl is not None else dr
            for q in run:
                out[q] = (q + d, "between" if dl == dr else "edge")
        else:
            # choose the split: run[:s] keep dl, run[s:] take dr; best boundary evidence, US order kept
            best, bs = None, 0
            for s in range(len(run) + 1):
                if s and s < len(run) and run[s - 1] + dl >= run[s] + dr:
                    continue
                sc = sum(image.is_boundary(q + dl) for q in run[:s]) + sum(image.is_boundary(q + dr) for q in run[s:])
                if best is None or sc > best:
                    best, bs = sc, s
            for q in run[:bs]:
                out[q] = (q + dl, "split")
            for q in run[bs:]:
                out[q] = (q + dr, "split")
        i = j
    return out


def translate_rows(rows, fmap, rename):
    """US rows: moved starts; ends follow the next function where PAL functions were contiguous."""
    # PAL rows may nest (an entry inside a larger function); the US rows keep exactly the PAL relations.
    rows = sorted(rows, key=lambda r: r[1])
    out = []
    dropped = []
    for name, s, e, size in rows:
        us, how = fmap[s]
        ue = fmap[e][0] if e in fmap else us + (e - s)   # an end that is another function's start follows that start
        if ue <= us or abs((ue - us) - (e - s)) > 0x800:   # that start moved elsewhere (reordered code): keep the size
            ue = us + (e - s)
        if ue <= us:
            dropped.append((name, s, how))
            continue
        out.append((rename(name, s, us), us, ue, ue - us, how))
    # a US overlap PAL did not have means a PAL-only function was squeezed out by the move: drop the guessed one
    pal_by_us = {r[1]: r for r in out}
    keep = []
    for k, r in enumerate(out):
        prev = keep[-1] if keep else None
        if prev and r[1] < prev[2]:
            ps = [x for x in rows if x[1] == pal_start_of(prev, fmap)]
            rs = [x for x in rows if x[1] == pal_start_of(r, fmap)]
            if ps and rs and rs[0][1] < ps[0][2]:   # PAL nested them too
                keep.append(r)
                continue
            loser = r if (prev[4] == "anchor" or r[4] != "anchor") else prev
            dropped.append((loser[0], pal_start_of(loser, fmap), loser[4] + ":overlap"))
            if loser is prev:
                keep.pop()
                keep.append(r)
            continue
        keep.append(r)
    return keep, dropped


def pal_start_of(row, fmap, _cache={}):
    key = id(fmap)
    if key not in _cache:
        _cache.clear()
        _cache[key] = {u: p for p, (u, _) in fmap.items()}
    return _cache[key].get(row[1])


def untrusted_spans(anchors, min_run=10, near=0x400):
    """US address ranges where the shift does not follow a steady trend: code that differs between the builds.

    A run of anchors with one shift is trusted if it is long, or if its shift sits close to both trusted neighbours.
    The span between two trusted runs is untrusted when it holds an untrusted run."""
    runs = []
    for p, u in sorted(anchors, key=lambda a: a[1]):
        d = u - p
        if runs and runs[-1][0] == d:
            runs[-1][2] = u
            runs[-1][3] += 1
        else:
            runs.append([d, u, u, 1])
    trusted = [r[3] >= min_run for r in runs]
    for _ in range(2):
        for k, r in enumerate(runs):
            if trusted[k]:
                continue
            prev = next((runs[j] for j in range(k - 1, -1, -1) if trusted[j]), None)
            nxt = next((runs[j] for j in range(k + 1, len(runs)) if trusted[j]), None)
            if prev and nxt and abs(r[0] - prev[0]) <= near and abs(r[0] - nxt[0]) <= near and \
                    min(prev[0], nxt[0]) - 0x40 <= r[0] <= max(prev[0], nxt[0]) + 0x40:
                trusted[k] = True
    spans = []
    k = 0
    while k < len(runs):
        if trusted[k]:
            k += 1
            continue
        j = k
        while j < len(runs) and not trusted[j]:
            j += 1
        lo = runs[k - 1][2] + 4 if k > 0 else runs[k][1]
        hi = runs[j][1] if j < len(runs) else runs[j - 1][2] + 4
        spans.append((lo, hi))
        k = j
    return spans


def us_functions(image, lo, hi, extra_targets=()):
    """Function starts in [lo,hi) found from the US code alone: call and jump targets, code addresses the program
    builds or stores, and stack frames opened right after a return."""
    w, base = image.w, image.base
    cand = {t for t in image.jal if lo <= t < hi}
    cand |= {t for t in extra_targets if lo <= t < hi}
    for i in range((lo - base) // 4, (hi - base) // 4):
        x = int(w[i])
        if x >> 26 == 2:  # j: tail calls
            t = ((x & 0x3FFFFFF) << 2) | ((base + 4 * i) & 0xF0000000)
            if lo <= t < hi:
                cand.add(t)
        a = base + 4 * i
        if i >= 2 and int(w[i - 2]) == JR_RA and x != 0:
            # after `jr ra; delay`: a new function if it opens a stack frame or follows padding
            if (x >> 16) == 0x27BD and (x & 0x8000):
                cand.add(a)
        if i >= 1 and int(w[i - 1]) == 0 and i >= 3 and int(w[i - 3]) == JR_RA and x != 0:
            cand.add(a)
    cand.add(lo)
    return sorted(cand)


def code_pointers(image, lo, hi):
    """Code addresses in [lo,hi) that appear as data words or are built with lui/addiu."""
    w = image.w
    out = set()
    sel = (w >= lo) & (w < hi) & ((w & 3) == 0)
    for i in np.nonzero(sel)[0]:
        out.add(int(w[i]))
    hi_reg = {}
    for i in range(len(w)):
        x = int(w[i])
        op, rs, rt, imm = x >> 26, (x >> 21) & 31, (x >> 16) & 31, x & 0xFFFF
        if op == 0xF:
            hi_reg[rt] = imm << 16
        elif op == 0x9 and rs in hi_reg:
            a = (hi_reg[rs] + (imm - 0x10000 if imm & 0x8000 else imm)) & 0xFFFFFFFF
            if lo <= a < hi and not a & 3:
                out.add(a)
    return out


def rebuild_spans(image, rows, spans, pointers):
    """Replace mapped rows inside untrusted spans with functions found from the US code."""
    out = [r for r in rows if not any(lo <= r[1] < hi for lo, hi in spans)]
    added = []
    for lo, hi in spans:
        starts = us_functions(image, lo, hi, pointers)
        for k, s in enumerate(starts):
            e = starts[k + 1] if k + 1 < len(starts) else hi
            if e > s:
                added.append((f"FUN_{s:08x}", s, e, e - s, "us"))
    out += added
    out.sort(key=lambda r: r[1])
    # a mapped function running into a rebuilt span ends where the span's first function starts
    fixed = []
    for k, r in enumerate(out):
        nxt = next((x for x in out[k + 1:] if x[4] == "us"), None)
        if r[4] != "us" and nxt and r[1] < nxt[1] < r[2] and any(lo <= nxt[1] < hi for lo, hi in spans):
            r = (r[0], r[1], nxt[1], nxt[1] - r[1], r[4])
        fixed.append(r)
    return fixed, len(added)


def split_at_targets(rows, targets, report):
    starts = {r[1] for r in rows}
    rows = sorted(rows, key=lambda r: r[1])
    for t in targets:
        if t in starts:
            continue
        k = bisect.bisect_right([r[1] for r in rows], t) - 1
        if k >= 0 and rows[k][1] < t < rows[k][2]:
            r = rows[k]
            rows[k] = (r[0], r[1], t, t - r[1], r[4])
            rows.insert(k + 1, (f"FUN_{t:08x}", t, r[2], r[2] - t, "split-call"))
        else:
            nxt = rows[k + 1][1] if k + 1 < len(rows) else t + 8
            rows.insert(k + 1, (f"FUN_{t:08x}", t, nxt, nxt - t, "call"))
        starts.add(t)
        if report is not None:
            report.append(f"call target 0x{t:x} made a function start")
    return rows


def close_new_gaps(rows, pal_rows, fmap, image, report, limit=0x100):
    """Where PAL functions were back to back but the US rows leave a few unowned instruction words between them
    (the size change of a moved function landed between two rows), the earlier row keeps them."""
    pal_starts = {s for _, s, _, _ in pal_rows}
    inv = {u: p for p, (u, _) in fmap.items()}
    pal_end = {s: e for _, s, e, _ in pal_rows}
    out = sorted(rows, key=lambda r: r[1])
    top, covered_to = [], 0
    for k, r in enumerate(out):
        if r[1] >= covered_to:
            top.append(k)
        covered_to = max(covered_to, r[2])
    for a, b in zip(top, top[1:]):
        prev, nxt = out[a], out[b]
        end = max(x[2] for x in out[a:b])
        gap = nxt[1] - end
        if not 0 < gap <= limit:
            continue
        p = inv.get(prev[1])
        if p is None or pal_end.get(p) not in pal_starts:
            continue
        if all(image.word(x) == 0 for x in range(end, nxt[1], 4)):
            continue
        out[a] = (prev[0], prev[1], nxt[1], nxt[1] - prev[1], prev[4])
        report.append(f"row 0x{prev[1]:x} extended over 0x{end:x}..0x{nxt[1]:x} (unowned US code)")
    return out


def rename(name, pal, us):
    m = re.fullmatch(r"(FUN|entry|thunk_FUN|sub)_([0-9a-fA-F]{8})", name)
    if m and int(m.group(2), 16) == pal:
        digits = f"{us:08x}" if m.group(2).islower() or m.group(2).isdigit() else f"{us:08X}"
        return f"{m.group(1)}_{digits}"
    return re.sub(r"[0-9a-fA-F]{8}$", lambda mm: f"{us:08x}" if int(mm.group(0), 16) == pal else mm.group(0), name)


def write_csv(path, rows):
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", newline="") as f:
        f.write("Name,Start,End,Size\n")
        for name, s, e, size, _ in rows:
            f.write(f"{name},0x{s:08X},0x{e:08X},{size}\n")


class Mapper:
    """PAL -> US for code (through the function map) and data (through measured data shifts)."""

    def __init__(self, fmap, data_shifts, code_range):
        self.fmap = fmap
        self.starts = sorted(fmap)
        self.data = sorted(data_shifts)  # [(pal_from, shift)]
        self.code_lo, self.code_hi = code_range

    def code(self, a):
        k = bisect.bisect_right(self.starts, a) - 1
        if k < 0:
            raise KeyError(hex(a))
        p = self.starts[k]
        return self.fmap[p][0] + (a - p)

    def datum(self, a):
        k = bisect.bisect_right([p for p, _ in self.data], a) - 1
        if k < 0:
            raise KeyError(hex(a))
        return a + self.data[k][1]

    def any(self, a):
        return self.code(a) if self.code_lo <= a < self.code_hi else self.datum(a)


def find_jump_table(image_words, base, targets_us, hint, span=0x6000):
    """US address of a table whose words are exactly the moved targets (indices may be sparse)."""
    idx = sorted(targets_us)
    first = idx[0]
    best = None
    for d in range(-span, span + 4, 4):
        a = hint + d
        ok = True
        for i in idx:
            k = (a + 4 * i - base) // 4
            if not (0 <= k < len(image_words)) or int(image_words[k]) != targets_us[i]:
                ok = False
                break
        if ok and (best is None or abs(d) < abs(best - hint)):
            best = a
    return best


def find_code_copy(image, hint, size, functions, span=0x6000):
    """US address of a copied SDK block: every listed function ends with `jr ra` + delay slot where PAL's did."""
    found = []
    for d in range(-span, span + 4, 4):
        a = hint + d
        ok = True
        for off, fsize in functions:
            end8, end4 = image.word(a + off + fsize - 8), image.word(a + off + fsize - 4)
            if end8 != JR_RA and end4 not in (0x0000000C, 0x42000018):   # return, or a syscall / eret ending it
                ok = False
                break
        if ok:
            found.append(a)
    found.sort(key=lambda a: abs(a - hint))
    return found


TOML_HEX = re.compile(r"0x[0-9A-Fa-f]+")


def translate_main_toml(text, m, image, report):
    out = []
    section = ""
    table_lines = []
    lines = text.splitlines()
    i = 0
    copies = []
    while i < len(lines):
        line = lines[i]
        s = line.strip()
        if s.startswith("["):
            section = s
        if s.startswith("input ="):
            line = f'input = "game/dw5xl/{US_EXE}"'
        elif s.startswith("ghidra_output ="):
            line = 'ghidra_output = "recomp/dw5xl_us/ghidra_functions.code.csv"'
        elif s.startswith("output ="):
            line = 'output = "recomp/dw5xl/output/"   # same folder as PAL: the build compiles whichever was generated'
        elif line.startswith("# PS2Recomp configuration for:"):
            line = f"# PS2Recomp configuration for: {US_EXE} (US, derived from the PAL profile by tools/us/pal_to_us.py)"
        elif section == "[mmio]" and s.startswith('"0x'):
            k, v = s.split("=")
            pa = int(k.strip().strip('"'), 16)
            line = f'"0x{m.code(pa):x}" = {v.strip()}'
        elif section.startswith("[[jump_tables") and s.startswith("address ="):
            # gather the whole table, then place it by content
            j = i
            block = [line]
            j += 1
            while j < len(lines) and not lines[j].strip().startswith("]"):
                block.append(lines[j])
                j += 1
            block.append(lines[j])
            pal_addr = int(TOML_HEX.search(line).group(0), 16)
            entries = {int(a): int(t, 16) for a, t in re.findall(r"index = (\d+), target = \"(0x[0-9a-fA-F]+)\"", "\n".join(block))}
            moved = {k: m.code(v) for k, v in entries.items()}
            us_addr = find_jump_table(image.w, image.base, moved, m.datum(pal_addr))
            if us_addr is None:
                report.append(f"FAIL jump table 0x{pal_addr:x}: not found in US data")
                us_addr = m.datum(pal_addr)
            else:
                report.append(f"ok   jump table 0x{pal_addr:x} -> 0x{us_addr:x} (shift {us_addr - pal_addr:+#x})")
            out.append(f'address = "0x{us_addr:x}"')
            for b in block[1:]:
                out.append(re.sub(r'target = "(0x[0-9a-fA-F]+)"', lambda mm: f'target = "0x{m.code(int(mm.group(1), 16)):x}"', b))
            i = j + 1
            continue
        elif section == "[[code_copies]]" and s.startswith("source ="):
            pal_src = int(TOML_HEX.search(s).group(0), 16)
            # functions line follows: read ahead
            fl = next(l for l in lines[i:i + 6] if l.strip().startswith("functions"))
            size_l = next(l for l in lines[i:i + 6] if l.strip().startswith("size"))
            funcs = [(int(a, 16), int(b, 16)) for a, b in re.findall(r"\[(0x[0-9a-f]+), (0x[0-9a-f]+)\]", fl)]
            cands = find_code_copy(image, m.datum(pal_src), int(TOML_HEX.search(size_l).group(0), 16), funcs)
            if not cands:
                report.append(f"FAIL code copy 0x{pal_src:x}: not found")
                us_src = m.datum(pal_src)
            else:
                us_src = cands[0]
                report.append(f"ok   code copy 0x{pal_src:x} -> 0x{us_src:x} (shift {us_src - pal_src:+#x}; {len(cands)} candidates)")
            line = line.replace(TOML_HEX.search(s).group(0), f"0x{us_src:x}")
        elif s.startswith('"') and "@0x" in s:
            line = re.sub(r"@(0x[0-9A-Fa-f]+)", lambda mm: f"@0x{m.code(int(mm.group(1), 16)):08X}", line)
        elif section == "[general]" and re.match(r'\s*"0x[0-9A-Fa-f]+"', line):
            line = re.sub(r'"(0x[0-9A-Fa-f]+)"', lambda mm: f'"0x{m.code(int(mm.group(1), 16)):08X}"', line)
        elif section == "[performance]" and "sub_" in s:
            line = re.sub(r"sub_([0-9A-Fa-f]{8})", lambda mm: f"sub_{m.code(int(mm.group(1), 16)):08X}", line)
        out.append(line)
        i += 1
    return "\n".join(out) + "\n"


def translate_overlay_toml(text, m, name, image, report, us_sha):
    out = []
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        line = lines[i]
        s = line.strip()
        if s.startswith("input ="):
            line = f'input = "game/dw5xl/{name.upper().replace("OVL", "OVL_")}.BIN"'
        elif s.startswith("raw_base"):
            line = f"raw_base = 0x{US_OVERLAY_BASE:X}"
        elif s.startswith("ghidra_output"):
            line = f'ghidra_output = "recomp/dw5xl_us/overlays/{name}/ghidra_functions.code.csv"'
        elif s.startswith("output ="):
            line = f'output = "recomp/dw5xl/overlays/{name}/output"'
        elif line.startswith("# PAL XL"):
            line = line.replace("# PAL XL", "# US XL (derived from the PAL profile by tools/us/pal_to_us.py)")
        elif s.startswith("address ="):
            j = i + 1
            block = [line]
            while not lines[j].strip().startswith("]"):
                block.append(lines[j])
                j += 1
            block.append(lines[j])
            pal_addr = int(TOML_HEX.search(line).group(0), 16)
            entries = {int(a): int(t, 16) for a, t in re.findall(r"index = (\d+), target = \"(0x[0-9a-fA-F]+)\"", "\n".join(block))}
            moved = {k: m.code(v) for k, v in entries.items()}
            us_addr = find_jump_table(image.w, image.base, moved, pal_addr + (US_OVERLAY_BASE - PAL_OVERLAY_BASE))
            if us_addr is None:
                report.append(f"FAIL {name} jump table 0x{pal_addr:x}: not found")
                us_addr = pal_addr + (US_OVERLAY_BASE - PAL_OVERLAY_BASE)
            else:
                report.append(f"ok   {name} jump table 0x{pal_addr:x} -> 0x{us_addr:x}")
            out.append(f'address = "0x{us_addr:X}"')
            for b in block[1:]:
                out.append(re.sub(r'target = "(0x[0-9a-fA-F]+)"', lambda mm: f'target = "0x{m.code(int(mm.group(1), 16)):x}"', b))
            i = j + 1
            continue
        else:
            line = re.sub(r'"(0x[0-9A-Fa-f]{6,8})"', lambda mm: f'"0x{m.code(int(mm.group(1), 16)):X}"', line)
        out.append(line)
        i += 1
    return "\n".join(out) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("disc", type=pathlib.Path, help="folder with the US disc's SLUS_212.99 and OVL_0*.BIN")
    ap.add_argument("--report", type=pathlib.Path, default=US / "port_report.txt")
    ap.add_argument("--map", type=pathlib.Path, help="also write the full PAL->US map as JSON (local use)")
    args = ap.parse_args()
    report = []

    elf = (args.disc / US_EXE).read_bytes()
    if b"\x7fELF" != elf[:4]:
        sys.exit(f"{US_EXE} is not an ELF file")
    # the single code+data segment: file offset 0x800, address 0x100000
    seg_off, seg_addr, seg_size = 0x800, 0x100000, int.from_bytes(elf[0x44:0x48], "little")
    w = words(elf[seg_off:], seg_size)
    image = Image(w, seg_addr)
    report.append(f"{US_EXE} sha256 {hashlib.sha256(elf).hexdigest()}")

    rows = read_csv(PAL / "ghidra_functions.csv")
    code_rows = read_csv(PAL / "ghidra_functions.code.csv")
    code_hi = 0x312000
    pal_starts = sorted({s for _, s, _, _ in rows if s < code_hi})
    anchors, ncalls = align_calls(image, pal_starts, seg_addr, code_hi, -0x3000, 0x1000)
    report.append(f"main: {len(anchors)} of {ncalls} US call targets land on PAL function starts")
    fmap = map_functions(image, [r for r in rows if r[1] < DATA_START], anchors)
    # past the game code (PAL 0x30F000) the map lists the SDK blocks kept in data: they move with the data
    for _, s, _, _ in rows:
        if s >= DATA_START:
            fmap[s] = (s + DATA_SHIFTS[0][1], "data")
    how = {}
    for v in fmap.values():
        how[v[1]] = how.get(v[1], 0) + 1
    report.append(f"main functions: {how}")

    # data: small data / bss follow gp, rodata before it is measured from the copied blocks and jump tables
    m = Mapper(fmap, DATA_SHIFTS, (seg_addr, DATA_START))

    us_rows, dropped = translate_rows(rows, fmap, rename)
    us_code_rows, dropped_code = translate_rows(code_rows, fmap, rename)
    spans = untrusted_spans(anchors)
    pointers = code_pointers(image, seg_addr, code_hi)
    for lo, hi in spans:
        report.append(f"US-only span 0x{lo:x}..0x{hi:x}: functions taken from the US code")
    us_rows, n_us = rebuild_spans(image, us_rows, spans, pointers)
    us_code_rows, n_us_code = rebuild_spans(image, us_code_rows, spans, pointers)
    # every US call target must start a function: split the function holding it
    us_code_rows = split_at_targets(us_code_rows, sorted(t for t in image.jal if seg_addr <= t < code_hi), report)
    us_rows = split_at_targets(us_rows, sorted(t for t in image.jal if seg_addr <= t < code_hi), None)
    us_code_rows = close_new_gaps(us_code_rows, code_rows, fmap, image, report)
    us_rows = close_new_gaps(us_rows, rows, fmap, image, [])
    report.append(f"US-only spans: {len(spans)}, {n_us_code} functions found from US code")
    for d in dropped_code:
        report.append(f"drop {d[0]} (PAL 0x{d[1]:x}, {d[2]})")
    write_csv(US / "ghidra_functions.csv", us_rows)
    write_csv(US / "ghidra_functions.code.csv", us_code_rows)
    toml = translate_main_toml((PAL / "dw5xl.toml").read_text(), m, image, report)
    (US / "dw5xl_us.toml").write_text(toml)

    full = {"main": {f"0x{p:x}": [u, h] for p, (u, h) in fmap.items()}}
    for name in ("ovl00", "ovl01", "ovl02"):
        data = (args.disc / f"{name.upper().replace('OVL', 'OVL_')}.BIN").read_bytes()
        ow = words(data)
        oimg = Image(ow, US_OVERLAY_BASE)
        orows = read_csv(PAL / "overlays" / name / "ghidra_functions.code.csv")
        ostarts = sorted({s for _, s, _, _ in orows})
        oanchors, oc = align_calls(oimg, ostarts, US_OVERLAY_BASE, oimg.end, -0x3000, 0x0800)
        report.append(f"{name}: {len(oanchors)} of {oc} US call targets land on PAL function starts")
        ofmap = map_functions(oimg, orows, oanchors)
        om = Mapper({**fmap, **ofmap}, DATA_SHIFTS + [(PAL_OVERLAY_BASE, US_OVERLAY_BASE - PAL_OVERLAY_BASE)],
                    (seg_addr, 0x700000))
        orows_us, odrop = translate_rows(orows, ofmap, rename)
        for d in odrop:
            report.append(f"drop {name} {d[0]} (PAL 0x{d[1]:x}, {d[2]})")
        write_csv(US / "overlays" / name / "ghidra_functions.code.csv", orows_us)
        sha = hashlib.sha256(data).hexdigest()
        (US / "overlays" / name / "input.sha256").write_text(f"{sha}  {name.upper().replace('OVL', 'OVL_')}.BIN\n")
        (US / "overlays" / name / f"{name}.toml").write_text(
            translate_overlay_toml((PAL / "overlays" / name / f"{name}.toml").read_text(), om, name, oimg, report, sha))
        full[name] = {f"0x{p:x}": [u, h] for p, (u, h) in ofmap.items()}
        how = {}
        for v in ofmap.values():
            how[v[1]] = how.get(v[1], 0) + 1
        report.append(f"{name} functions: {how}")

    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text("\n".join(report) + "\n")
    if args.map:
        args.map.write_text(json.dumps(full))
    print("\n".join(l for l in report if not l.startswith("drop")))
    print(f"{sum(l.startswith('drop') for l in report)} PAL functions not carried over (see {args.report})")


if __name__ == "__main__":
    main()
