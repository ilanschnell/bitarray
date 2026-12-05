import unittest

from bitarray.util import (adjacent_xor, prefix_xor, count_xor,
                           parity, urandom)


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

    def test_runs(self):
        for n in range(1, 1000):
            a = urandom(n)
            number_of_runs = adjacent_xor(a)[1:].count() + 1
            self.assertEqual(number_of_runs - 1, count_xor(a[:-1], a[1:]))

    def test_linear(self):
        for n in range(1000):
            a = urandom(n)
            b = urandom(n)
            for func in adjacent_xor, prefix_xor:
                self.assertEqual(func(a ^ b), func(a) ^ func(b))


if __name__ == '__main__':
    unittest.main()
