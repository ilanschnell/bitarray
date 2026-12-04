"""
Demonstrates how to memory map a file into a bitarray.
"""
import os

from bitarray.util import mmap_bitarray


filename = 'big.data'
filesize = 10_000_000

# create a large file with zeros
with open(filename, 'wb') as fo:
    fo.write(filesize * b'\0')

# open file in binary read-write mode for mapping into bitarray
with mmap_bitarray(filename, endian='little') as a:
    assert len(a) == 8 * filesize
    assert not a.any()  # no bits 1
    assert not a.readonly
    a[-1] = 1           # set the last bit in the array to 1

# open in binary read-only mode
with mmap_bitarray(filename, 'rb', 'little') as b:
    assert len(b) == 8 * filesize
    assert b.count() == 1  # only one bit is set
    assert b[-1] == 1      # the last one
    assert b.readonly
    try:
        b[0] = 1           # TypeError: cannot modify read-only memory
    except TypeError:
        pass
    assert b[0] == 0       # wasn't changed, still 0


os.unlink(filename)
print("OK")
