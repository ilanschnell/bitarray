import operator
import unittest
from functools import reduce
from random import randint, randrange

from bitarray.util import (adjacent_xor, prefix_xor, count_xor, xor_indices,
                           parity, ba2int, int2ba, urandom)


class Tests(unittest.TestCase):

    def test_misc(self):
        for n in range(1000):
            a = urandom(n)
            # exact inverses:
            self.assertEqual(prefix_xor(adjacent_xor(a)), a)
            self.assertEqual(adjacent_xor(prefix_xor(a)), a)

            # adjacent_xor() is a discrete derivative over GF(2):
            self.assertEqual(adjacent_xor(a), (a >> 1) ^ a)

            # prefix_xor() is the corresponding discrete integral.
            # It can also be expressed using successively doubled shifts:
            b = a.copy()
            shift = 1
            while shift < len(b):
                b ^= b >> shift
                shift *= 2
            self.assertEqual(prefix_xor(a), b)

    def test_parity(self):
        for n in range(1, 1000):
            a = urandom(n)
            self.assertEqual(prefix_xor(a)[-1], parity(a))
            self.assertEqual(parity(adjacent_xor(a)), a[-1])

    def test_parity_range(self):
        n = 10_000
        a = urandom(n)
        p = prefix_xor(a)
        p.insert(0, 0)
        for _ in range(1000):
            stop = randint(0, n)
            start = randint(0, stop)
            self.assertEqual(parity(a[start:stop]), p[start] ^ p[stop])

    def test_runs(self):
        for n in range(1, 1000):
            a = urandom(n)
            number_of_runs = adjacent_xor(a)[1:].count() + 1
            self.assertEqual(number_of_runs - 1, count_xor(a[:-1], a[1:]))

    def test_linear_xor(self):
        for n in range(1000):
            a = urandom(n)
            b = urandom(n)
            for f in adjacent_xor, prefix_xor, parity, xor_indices:
                self.assertEqual(f(a ^ b), f(a) ^ f(b))
            if n:
                self.assertEqual(ba2int(a ^ b), ba2int(a) ^ ba2int(b))

    def test_linear_int2ba(self):
        f = lambda i: int2ba(i, length=10)
        for _ in range(1000):
            i = randrange(1 << 10)
            j = randrange(1 << 10)
            self.assertEqual(f(i ^ j), f(i) ^ f(j))

    def test_translation(self):
        for n in range(1000):
            a = urandom(n)
            b = urandom(n)
            c = urandom(n)
            # A common XOR translation leaves the difference unchanged:
            self.assertEqual((a ^ c) ^ (b ^ c), a ^ b)
            # translation invariance:
            self.assertEqual(count_xor(a ^ c, b ^ c), count_xor(a, b))
            for f in adjacent_xor, prefix_xor, parity, xor_indices:
                self.assertEqual(f(a ^ c) ^ f(b ^ c), f(a) ^ f(b))
            if n:
                self.assertEqual(ba2int(a ^ c) ^ ba2int(b ^ c),
                                 ba2int(a) ^ ba2int(b))

    def test_period(self):
        n = 100
        k = 128  # power of two greater than or equal to n
        for func in adjacent_xor, prefix_xor:
            a = urandom(n)
            b = a.copy()
            for _ in range(k):
                a = func(a)
            self.assertEqual(a, b)

    def test_indices(self):
        for n in range(100):
            a = urandom(n)
            # Since: adjacent_xor(a) == a ^ (a >> 1)
            self.assertEqual(xor_indices(adjacent_xor(a)),
                             xor_indices(a) ^ xor_indices(a >> 1))

            # Each set bit at index i contributes ones from i through the end
            # of prefix_xor(a), and therefore XOR(range(i, len(a))).
            self.assertEqual(xor_indices(prefix_xor(a)),
                             reduce(operator.xor, (
                                 reduce(operator.xor, range(i, len(a)), 0)
                                 for i in a.search(1)
                             ), 0))


if __name__ == '__main__':
    unittest.main()
