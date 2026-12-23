"""tools/us: lining up two versions of a program (made-up code, no game files)."""
import pathlib
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "us"))
import disc_pair
import make_us_profile

BASE = 0x100000
JR_RA = 0x03E00008


def function(seed, length=24):
    """A made-up function: its own instructions, a return, the return's delay slot."""
    return [0x27BDFFF0, 0xFFBF0000] + [0x00850018 + (seed * 64 + i) * 0x800 for i in range(length)] + [0xDFBF0000, JR_RA, 0x27BD0010]


def program(functions, table=()):
    """The functions one after the other, then a table of pointers to those named. Returns words and starts."""
    words, starts = [0x3C040020, 0x24840000, 0x0080E025], []
    for f in functions:
        starts.append(BASE + 4 * len(words))
        words += f
    words += [0x7F7F7F7F] * 8 + [starts[i] for i in table] + [0x12345679] * 4
    return words, starts


class LineUp(unittest.TestCase):
    def pair(self, pal, us, code):
        images = []
        with tempfile.TemporaryDirectory() as folder:
            for name, words in (("pal", pal), ("us", us)):
                path = pathlib.Path(folder, name)
                path.write_bytes(struct.pack(f"<{len(words)}I", *words))
                images.append(disc_pair.Image(path, BASE))
        return disc_pair.Pair(*images, code, functions=[s for s, _ in code])

    def setUp(self):
        shared = [function(n) for n in range(5)]
        only_us = function(9)
        self.pal, self.pal_starts = program(shared, table=(0, 2, 4))
        # US has one more function before the third, and its table is in another order.
        self.us, self.us_starts = program(shared[:2] + [only_us] + shared[2:], table=(5, 0, 3))
        self.code = [(s, s + 4 * len(f)) for s, f in zip(self.pal_starts, shared)]

    def test_functions_are_found_behind_an_added_one(self):
        pair = self.pair(self.pal, self.us, self.code)
        self.assertEqual([pair.place(s) for s in self.pal_starts], [self.us_starts[i] for i in (0, 1, 3, 4, 5)])

    def test_the_added_function_becomes_a_row_of_its_own(self):
        pair = self.pair(self.pal, self.us, self.code)
        pal_rows = [(f"FUN_{s:08x}", s, e, e - s) for s, e in self.code]
        rows = make_us_profile.us_only_rows(pair, make_us_profile.carry_rows(pair, pal_rows, [], "test"), "test")
        added = self.us_starts[2]
        self.assertIn((f"FUN_{added:08x}", added, self.us_starts[3], self.us_starts[3] - added), rows)
        self.assertEqual(sorted(r[1] for r in rows), self.us_starts)

    def test_settings_keep_their_spelling_and_other_numbers(self):
        pair = self.pair(self.pal, self.us, self.code)
        pal, us = self.pal_starts[4], self.us_starts[5]
        text = f'input = "game/dw5xl/SLES_538.60"\n"0x{pal:x}" = "0x70003f80"\n  "sub_{pal:08X}",\n'
        self.assertEqual(make_us_profile.carry_settings(pair, text, "test"),
                         f'input = "game/dw5xl/SLUS_212.99"\n"0x{us:x}" = "0x70003f80"\n  "sub_{us:08X}",\n')

    def test_an_unknown_place_is_not_guessed(self):
        us, _ = program([function(n) for n in (0, 1, 3, 4)])     # the third function is gone
        self.assertIsNone(self.pair(self.pal, us, self.code).place(self.pal_starts[2] + 0x20))


if __name__ == "__main__":
    unittest.main()
