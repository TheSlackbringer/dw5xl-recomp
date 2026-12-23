"""PAL and US side by side (issue 068): which address on the US disc holds the same code or data as a PAL address.

Both programs are lined up word by word. Words that hold an address (calls, the halves of an address, pointers in data)
are compared without it, because the US program sits at slightly other addresses. Stretches that occur exactly once on
both discs are the anchors; what lies between two anchors is lined up on its own. Used by make_us_profile.py.
"""
import bisect
import collections
import difflib
import pathlib
import struct

PAL_ELF, US_ELF = "SLES_538.60", "SLUS_212.99"
OVERLAY_BASE = {"pal": 0x61A800, "us": 0x619000}    # where the game loads OVL_0N.BIN (their first header words agree)
ANCHOR = 12                                          # words that must match, and occur once, to start from


class Image:
    """One loaded file: the program's only segment, or an overlay."""

    def __init__(self, path, overlay_base):
        self.file = pathlib.Path(path).read_bytes()
        self.base, self.offset, data = overlay_base, 0, self.file
        if data[:4] == b"\x7fELF":
            self.offset, self.base, _, size = struct.unpack_from("<4I", data, struct.unpack_from("<I", data, 28)[0] + 4)
            data = data[self.offset:self.offset + size]
        self.words = struct.unpack(f"<{len(data) // 4}I", data[:len(data) // 4 * 4])
        self.end = self.base + 4 * len(self.words)

    def word(self, address):
        return self.words[(address - self.base) // 4]

    def __contains__(self, address):
        return self.base <= address < self.end


def is_branch(w):
    op = w >> 26
    return op in (1, 4, 5, 6, 7) or 0x14 <= op <= 0x17 or (op in (0x10, 0x11, 0x12) and w >> 21 & 31 == 8)


def code_shape(w):
    """An instruction without the parts that can hold an address or a distance."""
    op = w >> 26
    if op in (2, 3):                                            # j, jal
        return op
    if op in (0x09, 0x0D, 0x0F) or op in (0x1E, 0x1F) or op >= 0x20 or is_branch(w):   # addiu, ori, lui, loads, stores
        return w >> 16
    return w


def is_pointer(w):
    return 0x100000 <= w < 0x800000 and w % 4 == 0


def line_up(a, b):
    """Pairs (i, j), rising in both, of equal words of a and b."""
    def once(x):
        seen = {}
        for i in range(len(x) - ANCHOR + 1):
            k = tuple(x[i:i + ANCHOR])
            seen[k] = -1 if k in seen else i
        return seen
    in_b = once(b)
    pairs = sorted((i, in_b[k]) for k, i in once(a).items() if i >= 0 and in_b.get(k, -1) >= 0)
    # The longest run of anchors that rises on both sides: a stretch that only looks alike elsewhere drops out.
    tails, at, before = [], [], [-1] * len(pairs)
    for n, (_, j) in enumerate(pairs):
        k = bisect.bisect_left(tails, j)
        if k == len(tails):
            tails.append(j)
            at.append(n)
        else:
            tails[k], at[k] = j, n
        before[n] = at[k - 1] if k else -1
    chain, n = [], at[-1] if at else -1
    while n >= 0:
        chain.append(pairs[n])
        n = before[n]
    chain.reverse()
    match = {}
    for i, j in chain:
        for k in range(ANCHOR):
            match[i + k] = j + k
    # What lies between: from both ends as long as it is equal, the middle by comparing the two sequences.
    known = sorted(match.items())
    for (i0, j0), (i1, j1) in zip([(-1, -1)] + known, known + [(len(a), len(b))]):
        i0, j0 = i0 + 1, j0 + 1
        while i0 < i1 and j0 < j1 and a[i0] == b[j0]:
            match[i0] = j0
            i0, j0 = i0 + 1, j0 + 1
        while i0 < i1 and j0 < j1 and a[i1 - 1] == b[j1 - 1]:
            i1, j1 = i1 - 1, j1 - 1
            match[i1] = j1
        if i0 < i1 and j0 < j1 and (i1 - i0) * (j1 - j0) < 40_000_000:
            for i, j, n in difflib.SequenceMatcher(None, a[i0:i1], b[j0:j1], autojunk=False).get_matching_blocks():
                match.update({i0 + i + k: j0 + j + k for k in range(n)})
    return match


def gaps(match, a, b):
    """The stretches of both sides that are not lined up yet, as (start, start, end, end)."""
    known = [(-1, -1)] + sorted(match.items()) + [(a, b)]
    return [(i0 + 1, j0 + 1, i1, j1) for (i0, j0), (i1, j1) in zip(known, known[1:]) if i1 - i0 > 1 and j1 - j0 > 1]


def signed(half):
    return half - 0x10000 if half & 0x8000 else half


def start_gp(image):
    """The value the program gives the global pointer register, from its own start code."""
    a0 = None
    for w in image.words[:0x100]:
        if w >> 16 == 0x3C04:                                    # lui a0
            a0 = w << 16 & 0xFFFFFFFF
        elif a0 is not None and w >> 16 == 0x2484:               # addiu a0, a0
            a0 += signed(w & 0xFFFF)
        elif w == 0x0080E025:                                    # move gp, a0
            return a0
    raise SystemExit("no global pointer in the start code")


class Pair:
    """A PAL image and its US counterpart. code: the PAL [start, end) ranges that hold instructions.
    program: the Pair of the main program, for an overlay (its data points there too).
    functions: the PAL addresses where a function starts."""

    def __init__(self, pal, us, code, program=None, functions=()):
        self.pal, self.us = pal, us
        self.code = bytearray(len(pal.words))
        for s, e in code:
            self.code[(s - pal.base) // 4:(e - pal.base) // 4] = b"\1" * ((e - s) // 4)
        match = line_up([code_shape(w) for w in pal.words], [code_shape(w) for w in us.words])
        # Pointer tables do not look alike as instructions. Line up what is left once more as data, a pointer being
        # equal when it leads to code or data that is lined up already.
        def leads_to(w):
            if program and w in program.map:
                return program.map[w]
            k = match.get((w - pal.base) // 4) if w in pal else None
            return None if k is None else us.base + 4 * k
        for _ in range(2):
            a = [("to", leads_to(w)) if is_pointer(w) else w for w in pal.words]
            b = [("to", w) if is_pointer(w) else w for w in us.words]
            for i0, j0, i1, j1 in gaps(match, len(a), len(b)):
                match.update({i0 + i: j0 + j for i, j in line_up(a[i0:i1], b[j0:j1]).items()})
        # A few changed words in an otherwise equal place: the same number of them on both sides.
        for i0, j0, i1, j1 in gaps(match, len(a), len(b)):
            if i1 - i0 == j1 - j0 <= 16:
                match.update({i0 + k: j0 + k for k in range(i1 - i0)
                              if self.code[i0 + k] or not (is_pointer(pal.words[i0 + k]) and is_pointer(us.words[j0 + k]))})
        # Added or removed code often begins or ends like its neighbour, so its edge can sit a few words too late or too
        # early. Move the edge to where a function starts.
        starts = {(f - pal.base) // 4 for f in functions}
        a, b = ([code_shape(w) for w in x.words] for x in (pal, us))
        known = sorted(match.items())
        for (i0, j0), (i1, j1) in zip(known, known[1:]):
            if (i1 - i0 == 1) == (j1 - j0 == 1):
                continue                                         # no gap, or changed code rather than added code
            k = 0
            while k < 32 and i0 + 1 not in starts and match.get(i1 + k) == j1 + k and a[i0 + 1 + k] == b[j0 + 1 + k]:
                k += 1
                if i0 + 1 + k in starts:
                    for n in range(k):
                        del match[i1 + n]
                    match.update({i0 + 1 + n: j0 + 1 + n for n in range(k)})
                    break
            else:
                k = 0
            if k:
                continue
            while k < 32 and match.get(i0 - k) == j0 - k and a[i1 - 1 - k] == b[j1 - 1 - k]:
                if i0 - k in starts:
                    for n in range(k + 1):
                        del match[i0 - n]
                    match.update({i1 - 1 - n: j1 - 1 - n for n in range(k + 1)})
                    break
                k += 1
        self.map = {pal.base + 4 * i: us.base + 4 * j for i, j in match.items()}
        self.gp = program.gp if program else (start_gp(pal), start_gp(us))
        self.votes = collections.defaultdict(collections.Counter)   # PAL address named by code or data -> US address
        self.named_on_us = set()                                 # US addresses a call or pointer leads to
        self.disputed = {}
        self.read_references()

    def is_code(self, address):
        return bool(self.code[(address - self.pal.base) // 4])

    def read_references(self):
        """Every address that lined-up code or data names on both sides: calls, lui pairs, gp slots, pointers."""
        high = {}
        for p in sorted(self.map):
            u = self.map[p]
            a, b = self.pal.word(p), self.us.word(u)
            if not self.is_code(p):
                if is_pointer(a) and is_pointer(b):
                    self.vote(a, b)
                continue
            op, rs, rt = a >> 26, a >> 21 & 31, a >> 16 & 31
            if is_branch(a):
                self.vote(p + 4 + 4 * signed(a & 0xFFFF), u + 4 + 4 * signed(b & 0xFFFF), 3)
            elif a == 0x03E00008:                                # jr ra: a new function follows
                high.clear()
            elif op in (2, 3):
                self.vote((a & 0x3FFFFFF) << 2, (b & 0x3FFFFFF) << 2)
            elif op == 0x0F:
                high[rt] = (a << 16 & 0xFFFFFFFF, b << 16 & 0xFFFFFFFF, p)
            elif op in (0x09, 0x0D) or op >= 0x1E:
                low = (lambda w: w & 0xFFFF) if op == 0x0D else (lambda w: signed(w & 0xFFFF))
                if rs == 28:
                    self.vote(self.gp[0] + low(a), self.gp[1] + low(b))
                elif rs in high and p - high[rs][2] < 0x100:
                    self.vote(high[rs][0] + low(a), high[rs][1] + low(b))
                if op in (0x09, 0x0D) and rt in high:
                    del high[rt]

    def vote(self, pal, us, weight=1):
        if pal != us or self.map.get(pal, pal) == us:            # the same number on both discs is often no address
            self.votes[pal][us] += weight
            if weight == 1:
                self.named_on_us.add(us)

    def place(self, address):
        """The US address of the same thing, or None. The lined-up code decides when at least eight words from there on
        are lined up in one piece; near changed code, or when several places say so, what the code names decides."""
        here, votes = self.map.get(address), self.votes.get(address)
        named, count = votes.most_common(1)[0] if votes else (None, 0)
        if here is None and named is None and address >= self.pal.end:
            # Memory the game only fills while it runs: as far on as the named addresses on both sides of it.
            near = sorted((p, v.most_common(1)[0][0] - p) for p, v in self.votes.items() if abs(p - address) <= 0x400)
            below, above = [d for p, d in near if p < address], [d for p, d in near if p > address]
            return address + below[-1] if below and above and below[-1] == above[0] else None
        if here is None or named is None or here == named:
            return named if here is None else here
        self.disputed[address] = (here, dict(votes))
        solid = all(self.map.get(address + 4 * k) == here + 4 * k for k in range(8))
        return here if solid and count < 3 else named
