"""
The purpose of this script is to illustrate how find_sub_tables() in
_bitarray.c works.  It is a Python implementation of find_sub_tables() which
shows the anchor, the lookup-table masks, and the verification of complete
sub-bitarray candidates.

The table search does not look for the complete sub-bitarray immediately.
It first looks for its last (at most) eight bits, called the anchor.  For each
pair of adjacent bytes, prefix[current] & suffix[next] gives the bit positions
at which the anchor may start.  Each such anchor position is translated back
to the possible start of the complete sub-bitarray and then verified.

This program requires a debug build, in which the private _findstate() helper
exposes the anchor metadata and lookup tables used by the C implementation.
"""
import sys
import unittest
from functools import reduce
from operator import and_, or_
from random import choice, randint, randrange

from bitarray import bitarray
from bitarray.util import urandom, ba2int
from bitarray._bitarray import _findstate


class FindStateTests(unittest.TestCase):

    def check_tables(self, prefix, suffix, abits):
        # Both tables contain one mask for every possible byte value.  Neither
        # table may simply accept every anchor position for every byte.
        for blob in prefix, suffix:
            self.assertIs(type(blob), bytes)
            self.assertEqual(len(blob), 256)
            self.assertNotEqual(blob, 256 * b'\xff')

        # Every prefix position matches some bytes, but no prefix position
        # matches all bytes.
        self.assertEqual(reduce(and_, prefix), 0)
        self.assertEqual(reduce(or_, prefix), 0xff)

        # When the anchor fits in the current byte, no suffix bits need to be
        # checked and the corresponding mask bits are always set.  All other
        # suffix positions depend on the following byte.
        always_suffix = (1 << (9 - abits)) - 1
        self.assertEqual(reduce(and_, suffix), always_suffix)
        self.assertEqual(reduce(or_, suffix), 0xff)

        # At position i, the prefix and suffix compare m and r anchor bits.
        # Matching k fixed bits selects exactly 2**(8-k) of the 256 bytes;
        # together the two table entries constrain all abits anchor bits.
        sum_prefix = sum_suffix = 0
        for i in range(8):
            count_p = sum((value >> i) & 1 for value in prefix)
            count_s = sum((value >> i) & 1 for value in suffix)
            m = min(abits, 8 - i)
            r = abits - m
            self.assertEqual(count_p, 256 >> m)
            self.assertEqual(count_s, 256 >> r)
            self.assertEqual(count_p * count_s, 65_536 >> abits)
            sum_prefix += 1 << (i + 8 - m)
            sum_suffix += 1 << (i + 8 - r)

        self.assertEqual(sum(prefix), sum_prefix)
        self.assertEqual(sum(suffix), sum_suffix)

    def test_random(self):
        for n in range(2, 50):
            for _ in range(100):
                a = urandom(n, choice(['little', 'big']))
                abits, big_endian, pattern, prefix, suffix = \
                    _findstate(a, a.endian == 'big')
                self.assertEqual(abits, min(n, 8))
                self.assertEqual(big_endian, a.endian == 'big')
                self.assertEqual(pattern[0], ba2int(a[-abits:]))
                # pattern is stored in the least-significant abits bits
                self.assertLess(pattern[0], 1 << abits)
                self.check_tables(prefix, suffix, abits)
                # Finally, check the tables against the actual anchor at the
                # end of a.  Here j is its byte index and i its position within
                # that byte; both table masks must contain position i.
                b = bytes(a)
                j, i = divmod(len(a) - abits, 8)
                byte = b[j]
                next_byte = b[j + 1] if j + 1 < len(b) else 0
                self.assertTrue(prefix[byte] & suffix[next_byte] & (1 << i))


class FindSubTableTests(unittest.TestCase):

    def test_large_random(self):
        N = 1_000_000
        a = urandom(N, choice(['little', 'big']))
        s = a.to01()

        for _ in range(100):
            n = randrange(10, 25)
            b = urandom(n, choice(['little', 'big']))
            t = b.to01()
            start = randint(-N - 5, N + 5)
            stop = randint(-N - 5, N + 5)
            self.assertEqual(a.find(b, start, stop),
                             s.find(t, start, stop))
            self.assertEqual(a.find(b, start, stop, 1),
                             s.rfind(t, start, stop))
            self.assertEqual(a.count(b, start, stop),
                             s.count(t, start, stop))

# ---------------------------------------------------------------------------

verbose = False


def group8(s):
    "Return a string grouped into bytes."
    return ' '.join(s[i:i + 8] for i in range(0, len(s), 8))


def show_line(label, s):
    print('%-12s%s' % (label, group8(s)))


def mark_bits(n, start, width, char):
    "Return a marker line for a range of bits."
    s = [' '] * n
    for i in range(start, start + width):
        s[i] = char
    return ''.join(s)


def mask_string(mask):
    "Show mask bits in bit-position order (0 through 7)."
    return ''.join('1' if mask & (1 << i) else '0' for i in range(8))


def byte_string(value, big_endian):
    "Show a stored byte in bit-position order (0 through 7)."
    s = format(value, '08b')
    return s if big_endian else s[::-1]


def range_mask(lo, hi):
    "Return a mask with bits lo through hi set."
    return sum(1 << i for i in range(lo, hi + 1))


def complete_match(a, pos, sub):
    "Return whether sub matches a starting at pos."
    for i in range(len(sub)):
        if a[pos + i] != sub[i]:
            if verbose:
                print('  full comparison differs at bit %d: %d != %d' %
                      (i, a[pos + i], sub[i]))
            return False

    if verbose:
        print('  complete sub-bitarray matches')
    return True


def show_candidate(a, sub, pos, anchor_pos, abits, i):
    print('  table bit %d: anchor at %d, candidate at %d' %
          (i, anchor_pos, pos))
    show_line('a', a.to01())
    show_line('anchor', mark_bits(len(a), anchor_pos, abits, '^'))
    show_line('candidate', mark_bits(len(a), pos, len(sub), '='))


def find_sub_tables(a, sub, start=0, stop=None, right=False):
    "Python implementation of find_sub_tables() in _bitarray.c."
    sbits = len(sub)
    if sbits < 2:
        raise ValueError('sub-bitarray must contain at least 2 bits')

    # Normalize the range in the same way as a slice with step 1.  At this
    # point stop refers to a bit position in a, not a candidate start.
    start, stop, _ = slice(start, stop).indices(len(a))
    if start > stop:
        return -1

    # Convert [start, stop) into the range of positions at which the complete
    # sub-bitarray fits.  Candidate positions are now in [start, stop).
    stop -= sbits - 1
    if stop <= start:
        return -1

    # The tables use the last min(sbits, 8) bits of sub as an anchor.  astart
    # is the position of the anchor within sub.  The table bit order matches a
    # rather than sub, because the tables are used to inspect bytes of a.
    abits, big_endian, pattern, prefix, suffix = \
        _findstate(sub, int(a.endian == 'big'))
    assert abits == min(sbits, 8)
    assert big_endian == int(a.endian == 'big')
    astart = sbits - abits

    if verbose:
        print('a.endian =', a.endian)
        print('start =', start)
        print('stop =', stop, '(candidate positions)')
        print('abits =', abits)
        print('astart =', astart)
        print('pattern = 0x%02x' % pattern[0])
        print()
        show_line('a', a.to01())
        show_line('sub', sub.to01())
        show_line('anchor', ' ' * astart + sub[astart:].to01())

    # Work with the bytes as they are stored by a.  An anchor belonging to a
    # candidate at pos begins at pos + astart, so first and last are the bytes
    # in which the first anchor bit may occur.
    buff = bytes(a)
    first = (start + astart) >> 3
    last = (stop - 1 + astart) >> 3
    byte_range = (range(last, first - 1, -1) if right else
                  range(first, last + 1))

    for j in byte_range:
        current = buff[j]
        following = buff[j + 1] if j + 1 < len(buff) else 0

        # prefix says which initial parts of the anchor match current;
        # suffix says which remaining parts match following.  Hence their
        # intersection contains complete anchor matches crossing this byte
        # boundary (as well as matches wholly contained in current).
        pmask = prefix[current]
        smask = suffix[following]
        candidates = pmask & smask

        # In the first and last bytes, ignore mask bits which translate to
        # candidate positions outside [start, stop).
        lo = (start + astart) & 7 if j == first else 0
        hi = ((stop - 1 + astart) & 7) if j == last else 7
        allowed = range_mask(lo, hi)
        candidates &= allowed

        if verbose:
            print('\nbyte %d (anchor starts %d through %d)' %
                  (j, 8 * j, 8 * j + 7))
            print('current = 0x%02x, next = 0x%02x' %
                  (current, following))
            print('current     ' + byte_string(current, big_endian))
            print('next        ' + byte_string(following, big_endian))
            print('prefix      ' + mask_string(pmask))
            print('suffix      ' + mask_string(smask))
            print('allowed     ' + mask_string(allowed))
            print('candidates  ' + mask_string(candidates))

        positions = (range(hi, lo - 1, -1) if right else
                     range(lo, hi + 1))

        for i in positions:
            if not candidates & (1 << i):
                continue

            anchor_pos = 8 * j + i
            pos = anchor_pos - astart

            if verbose:
                show_candidate(a, sub, pos, anchor_pos, abits, i)

            # If astart is zero, the anchor is the complete sub-bitarray.
            # Otherwise the table has checked only its final eight bits.
            if astart == 0 or complete_match(a, pos, sub):
                if verbose:
                    print('  -> match at position %d' % pos)
                return pos

            if verbose:
                print('  -> reject position %d' % pos)

    return -1


def test_find_sub_tables():
    for endian in 'little', 'big':
        sub = bitarray('101100101', endian=endian)
        a = bitarray('00' + '001100101' + '000' + sub.to01() + '11',
                     endian=endian)

        for right in False, True:
            assert find_sub_tables(a, sub, right=right) == \
                a.find(sub, right=right)


def disp():
    test_find_sub_tables()

    global verbose
    verbose = True
    sub = bitarray('101100101', endian='big')

    # The first nine-bit candidate has the same eight-bit anchor as sub, but
    # differs in its first bit.  The second candidate is a complete match.
    a = bitarray('00 001100101 000' + sub.to01() + '11', endian='big')

    print('\nforward search')
    pos = find_sub_tables(a, sub)
    assert pos == a.find(sub)


if __name__ == '__main__':
    if '--disp' in sys.argv:
        disp()
        sys.exit()
    unittest.main()
