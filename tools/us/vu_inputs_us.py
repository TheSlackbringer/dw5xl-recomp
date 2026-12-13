#!/usr/bin/env python3
"""Find the US file offsets of the VU1/VU0 programs listed (PAL offsets) in app/setup/vu1lift/vu1_inputs.h.

Each listed range carries the SHA-256 of its rebuilt microcode. The US release has the same microcode at other file
offsets, so a US offset is accepted only when the range rebuilt from the US files has exactly that SHA-256.
Writes app/setup/vu1lift/vu1_inputs_us.h (offsets and checksums only).

Usage: tools/us/vu_inputs_us.py <folder with SLUS_212.99 and OVL_00.BIN>
"""
import hashlib
import itertools
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
INPUTS = ROOT / "app/setup/vu1lift/vu1_inputs.h"
OUT = ROOT / "app/setup/vu1lift/vu1_inputs_us.h"


def parse(text):
    chunks = {}
    for name, body in re.findall(r"inline constexpr Chunk (\w+)\[\] = \{(.*?)\};", text):
        chunks[name] = [(int(pc), int(off), int(size), None if src == "nullptr" else src.strip('"'))
                        for pc, off, size, src in re.findall(r"\{(\d+)u, (\d+)u, (\d+)u, (nullptr|\"[^\"]+\")\}", body)]
    def ranges(block):
        return [(key, int(s), int(e), name, ch, sha) for key, s, e, name, ch, n, sha in
                re.findall(r'\{"(\w+)", (\d+)u, (\d+)u, "(\w+)", (\w+), (\d+)u, "([0-9a-f]{64})"\}', block)]
    vu1 = ranges(text[text.index("inline constexpr Range kRanges[]"):text.index("};", text.index("inline constexpr Range kRanges[]"))])
    i = text.index("inline constexpr Range kVu0Ranges[]")
    vu0 = ranges(text[i:text.index("};", i)])
    return chunks, vu1, vu0


def solve(chunks, ranges, files, size, own, candidates):
    images, covered = {}, {}
    moves = {}
    for key, start, end, name, cname, sha in ranges:
        parts = chunks[cname]
        sources = sorted({p[3] or "" for p in parts})
        found = None
        for combo in itertools.product(*(candidates[s] for s in sources)):
            shift = dict(zip(sources, combo))
            image = bytearray(images.get(key, bytes(size)))
            mine = bytearray(size)
            ok = True
            for pc, off, n, src in parts:
                blob = files[src or ""]
                o = off + shift[src or ""]
                if o < 0 or o + n > len(blob):
                    ok = False
                    break
                image[pc:pc + n] = blob[o:o + n]
                mine[pc:pc + n] = blob[o:o + n]
            if not ok:
                continue
            checked = mine if own else image
            if hashlib.sha256(bytes(checked[start:end + 8])).hexdigest() == sha:
                found = shift
                images[key] = bytes(image)
                break
        if found is None:
            sys.exit(f"no US offsets reproduce range {name}")
        for pc, off, n, src in parts:
            moves[(src, off)] = off + found[src or ""]
    return moves


def main():
    disc = pathlib.Path(sys.argv[1])
    files = {"": (disc / "SLUS_212.99").read_bytes(), "OVL_00.BIN": (disc / "OVL_00.BIN").read_bytes()}
    chunks, vu1, vu0 = parse(INPUTS.read_text())
    candidates = {"": [-0x1800, -0x1900, -0x1780, -0x17A0], "OVL_00.BIN": list(range(-0x1000, 0x1004, 4))}
    candidates["OVL_00.BIN"].sort(key=abs)
    moves = solve(chunks, vu1, files, 16384, False, candidates)
    moves.update(solve(chunks, vu0, files, 4096, True, candidates))
    lines = [
        "#pragma once",
        "// The US release (SLUS_212.99): where the VU programs of vu1_inputs.h sit in its files. Written by",
        "// tools/us/vu_inputs_us.py, which accepted each offset only when the range it rebuilds has the listed SHA-256.",
        "#include <cstdint>",
        "",
        "namespace dw5xl::vu1lift {",
        "",
        "struct OffsetMove",
        "{",
        "    const char *source; // nullptr: the executable",
        "    uint32_t pal, us;",
        "};",
        f'inline constexpr const char *kElfSha256Us = "{hashlib.sha256(files[""]).hexdigest()}";',
        "inline constexpr SourceFile kSourceFilesUs[] = {",
        f'    {{"OVL_00.BIN", "{hashlib.sha256(files["OVL_00.BIN"]).hexdigest()}"}},',
        "};",
        "inline constexpr OffsetMove kUsOffsets[] = {",
    ]
    for (src, pal), us in sorted(moves.items(), key=lambda kv: (kv[0][0] or "", kv[0][1])):
        lines.append(f'    {{{"nullptr" if src is None else chr(34) + src + chr(34)}, {pal}u, {us}u}},')
    lines += ["};", "", "} // namespace dw5xl::vu1lift", ""]
    OUT.write_text("\n".join(lines))
    shifts = sorted({(src, us - pal) for (src, pal), us in moves.items()}, key=str)
    print(f"{len(moves)} chunk offsets; shifts {shifts}")


if __name__ == "__main__":
    main()
