import re
import doctest
from glob import glob
from os.path import basename
from sysconfig import get_config_var
from io import StringIO

import bitarray.util
import bitarray.bitfields


BASE_URL = "https://github.com/ilanschnell/bitarray"

DOC_LINK_TMPL = "`%s <" + BASE_URL + "/blob/master/doc/%s>`__"

NEW_IN = {
    'bitarray':              ['2.3: optional `buffer` argument',
                              '3.4: allow initializer `bytes` or `bytearray` '
                                   'to set buffer directly'],
    'bitarray.buffer_info':   '3.7: return named tuple',
    'bitarray.bytereverse':  ['2.2.5: optional start and stop arguments',
                              '3.9.1: clip arguments instead of raising '
                                     '`IndexError`'],
    'bitarray.clear':         '1.4',
    'bitarray.count':        ['1.1.0: optional start and stop arguments',
                              '2.3.7: optional step argument',
                              '2.9: add non-overlapping sub-bitarray count'],
    'bitarray.decode':       ['3.0: returns iterator (equivalent to past '
                                   '`.iterdecode()`)',
                              '3.9: returns public `decodeiterator` object'],
    'bitarray.endian':        '3.4: replaces former `.endian()` method',
    'bitarray.extend':        '3.4: allow `bytes` object',
    'bitarray.fill':         '3.12: add optional alignment argument',
    'bitarray.find':         ['2.1',
                              '2.9: add optional keyword argument `right`'],
    'bitarray.frombytes':     '2.5.0: allow bytes-like argument',
    'bitarray.index':         '2.9: add optional keyword argument `right`',
    'bitarray.invert':        '1.5.3: optional index argument',
    'bitarray.pack':          '2.5.0: allow bytes-like argument',
    'bitarray.search':       ['2.9: optional start and stop arguments - '
                                   'add optional keyword argument `right`',
                              '3.0: returns iterator (equivalent to past '
                                   '`.itersearch()`)'],
    'bitarray.to01':          '3.3: optional `group` and `sep` arguments',
    'bitarray.rotate':        '3.9',
    'decodeiterator.index':   '3.9',
    'decodeiterator.skipbits':'3.9',
    'decodetree':             '1.6',
    'decodetree.nodes':      '3.10',
    'decodetree.todict':     '3.10',
    'frozenbitarray':         '1.1',
    'get_default_endian':     '1.3',
    'util.any_and':           '2.7',
    'util.byteswap':          '3.4',
    'util.ba2base':          ['1.9',
                              '3.3: optional `group` and `sep` arguments'],
    'util.base2ba':          ['1.9',
                              '3.3: ignore whitespace'],
    'util.ba2hex':            '3.3: optional `group` and `sep` arguments',
    'util.hex2ba':            '3.3: ignore whitespace',
    'util.correspond_all':    '3.4',
    'util.count_n':           '2.3.6: optional value argument',
    'util.deserialize':      ['1.8',
                              '2.5.0: allow bytes-like argument'],
    'util.intervals':         '2.7',
    'util.ones':              '2.9',
    'util.parity':            '1.9',
    'util.adjacent_xor':     '3.13',
    'util.prefix_xor':       '3.13',
    'util.sum_indices':      ['3.6',
                              '3.7: add optional mode argument'],
    'util.xor_indices':       '3.2',
    'util.pprint':            '1.8',
    'util.serialize':         '1.8',
    'util.urandom':           '1.7',
    'util.random_k':          '3.6',
    'util.random_p':          '3.5',
    'util.mmap_bitarray':    '3.13',
    'util.gen_primes':        '3.7',
    'util.sc_encode':         '2.7',
    'util.sc_decode':         '2.7',
    'util.sc_stat':          '3.11',
    'util.rl_decode':        '3.11',
    'util.rl_encode':        '3.11',
    'util.vl_decode':         '2.2',
    'util.vl_encode':         '2.2',
    'util.huffman_code':     ['3.10: return a codedict mapping to '
                                    'frozenbitarrays'],
    'util.canonical_huffman':['2.5',
                              '3.10: return a codedict mapping to '
                                    'frozenbitarrays'],
    'util.canonical_decode':  '2.5',
}

DOCS = {
    'ba3':    ('Bitarray 3 transition', 'bitarray3.rst'),
    'codecs': ('Comparison of bitarray codecs', 'codecs.rst'),
    'chc':    ('Canonical Huffman Coding', 'canonical.rst'),
    'prefix': ('Variable-length prefix codes', 'prefix_codes.rst'),
    'repr':   ('Bitarray representations', 'represent.rst'),
    'random': ('Random Bitarrays', 'random_p.rst'),
    'sc':     ('Compression of sparse bitarrays', 'sparse_compression.rst'),
    'vl':     ('Variable length bitarray format', 'variable_length.rst'),
    'fields': ('Bit-field structures', 'bitfields.rst'),
}

DOC_LINKS = {
    'bitarray.encode':        'prefix',
    'bitarray.decode':        'ba3 prefix',
    'bitarray.search':        'ba3',
    'decodetree':             'prefix',
    'util.canonical_huffman': 'chc',
    'util.canonical_decode':  'chc',
    'util.ba2base':           'repr',
    'util.base2ba':           'repr',
    'util.deserialize':       'repr',
    'util.huffman_code':      'prefix',
    'util.random_p':          'random',
    'util.serialize':         'repr',
    'util.sc_decode':         'sc codecs',
    'util.sc_encode':         'sc codecs',
    'util.sc_stat':           'sc',
    'util.rl_decode':         'codecs',
    'util.rl_encode':         'codecs',
    'util.vl_decode':         'vl codecs',
    'util.vl_encode':         'vl codecs',
}

NOTES = {
    'bitarray.pack': """\
   This method, as well as the ``.unpack()`` method, are meant for efficient
   transfer of data between bitarray objects to other Python objects (for
   example NumPy's ndarray object) which have a different memory view.""",

    'bitarray.rotate': """\
   When bitarray ``a`` is not empty, rotating one step to the right is
   equivalent to ``a.insert(0, a.pop())``, and rotating one step to the left
   is equivalent to ``a.append(a.pop(0))``.
   The same convention is used by the ``.rotate()`` method of
   the ``collections.deque`` object.""",

    'bitarray.search': """\
   For example, ``a.search(1)`` is the easiest (and most efficient) way
   to create an iterator over all active indices in ``a``.""",

    'bitarray.tolist': """\
   Note that the list object being created will require 32 or 64 times more
   memory (depending on the machine architecture) than the bitarray object,
   which may cause a memory error if the bitarray is very large.""",

    'util.byteswap': """\
   We should mention that Python's ``array.array`` object has a
   method ``.byteswap()`` with similar functionality.  However, unlike
   bitarray's ``util.byteswap()`` function, this method is limited to
   swapping 2, 4, or 8 consecutive bytes.""",

    'util.gen_primes': """\
   Apart from working with prime numbers, this function is useful for
   testing, as it provides a simple way to create a well-defined bitarray
   of any length.""",

    'util.count_xor': "   This is also known as the Hamming distance.",
}

GETSET = {
    'bitarray.endian':      'str',
    'bitarray.nbytes':      'int',
    'bitarray.padbits':     'int',
    'bitarray.readonly':    'bool',
    'decodeiterator.index': 'int',
}

_NAMES = set()

sig_pat = re.compile(r"""
(                # group 1
  (\w+)          # function name, group 2
  \([^()]*\)     # (...)
)
(                # optional group 3
  \s->\s(.+)     # return type, group 4
)?
""", re.VERBOSE)

def get_doc(name):
    parts = name.split('.')
    obj = bitarray.bitfields if parts[0] == "Struct" else bitarray
    while parts:
        obj = getattr(obj, parts.pop(0))

    lines = obj.__doc__.splitlines()

    if name in GETSET:
        sig = '``%s`` -> %s' % (obj.__name__, GETSET[name])
        return sig, lines

    m = sig_pat.match(lines[0])
    if m is None:
        raise Exception("signature invalid: %r" % lines[0])
    sig = '``%s``' %  m.group(1)
    assert m.group(2) == obj.__name__, lines[0]
    if m.group(4):
        sig += ' -> %s' % m.group(4)
    assert lines[1] == ''
    return sig, lines[2:]


def write_doc(fo, name):
    _NAMES.add(name)
    sig, lines = get_doc(name)
    fo.write(sig + '\n')
    for line in lines:
        out = line.rstrip()
        fo.write("   %s\n" % out.replace('`', '``') if out else "\n")

    note = NOTES.get(name)
    if note:
        fo.write("\n%s\n" % note)

    links = DOC_LINKS.get(name)
    if links:
        fo.write("\n   See also: ")
        fo.write(", ".join(DOC_LINK_TMPL % DOCS[s] for s in links.split()))
        fo.write("\n")

    new_in = NEW_IN.get(name)
    if new_in:
        for line in new_in if isinstance(new_in, list) else [new_in]:
            fo.write("\n   New in version %s\n" % line.replace('`', '``'))

    fo.write('\n\n')


def get_names(cl, getset=False):
    for name in sorted(dir(cl)):
        if name.startswith('_'):
            continue
        name = '%s.%s' % (cl.__name__, name)
        if getset == (name in GETSET):
            yield name

def write_reference_for_class(fo, cl):
    class_name = cl.__name__
    heading = "%s methods:" % class_name
    fo.write("%s\n%s\n\n" % (heading, '^' * len(heading)))
    for name in get_names(cl):
        write_doc(fo, name)

    getset_names = list(get_names(cl, True))
    if getset_names:
        heading = "%s attributes:" % class_name
        fo.write("%s\n%s\n\n" % (heading, '^' * len(heading)))
        if class_name == "bitarray":
            fo.write("Attributes were added in version 2.6.\n\n")
        for name in getset_names:
            write_doc(fo, name)

def write_reference_bitfields(fo):
    for func in sorted(bitarray.bitfields.__all__):
        if func == 'PaddingError':  # already mentioned in bitfields.rst
            continue
        write_doc(fo, 'bitfields.%s' % func)
    write_reference_for_class(fo, bitarray.bitfields.Struct)
    fo.write("""\
Struct attributes:
^^^^^^^^^^^^^^^^^^

``width`` -> int
   Total number of bits in the compiled structure.

``values`` -> int
   Number of values consumed by ``pack()`` and returned by ``unpack()``.
""")


def write_reference(fo):
    fo.write("""\
Reference
=========

bitarray version: %s -- `change log <%s>`__

In the following, ``item`` and ``value`` are usually a single bit -
an integer 0 or 1.

Also, ``sub_bitarray`` refers to either a bitarray, or an ``item``.


The bitarray object:
--------------------

""" % (bitarray.__version__, BASE_URL + "/blob/master/doc/changelog.rst"))
    write_doc(fo, 'bitarray')

    write_reference_for_class(fo, bitarray.bitarray)
    write_reference_for_class(fo, bitarray.decodeiterator)
    write_reference_for_class(fo, bitarray.decodetree)

    fo.write("Other objects:\n"
             "--------------\n\n")
    write_doc(fo, 'frozenbitarray')
    write_doc(fo, 'decodetree')

    fo.write("Functions defined in the `bitarray` module:\n"
             "-------------------------------------------\n\n")
    for func in sorted(['test', 'bits2bytes', 'get_default_endian']):
        write_doc(fo, func)

    fo.write("Functions defined in `bitarray.util` module:\n"
             "--------------------------------------------\n\n"
             "This sub-module was added in version 1.2.\n\n")
    for func in sorted(bitarray.util.__all__):
        write_doc(fo, 'util.%s' % func)

    link = DOC_LINK_TMPL % DOCS['fields']
    fo.write("The `bitarray.bitfields` module:\n"
             "--------------------------------\n\n"
             "This sub-module was added in version 3.12.\n"
             "For a detailed description, see: %s\n\n" % link)
    write_reference_bitfields(fo)

    for name in list(NEW_IN) + list(DOC_LINKS):
        assert name in _NAMES, name


def update_bitfields(path):
    with open(path, 'r') as fi:
        data = fi.read()

    with StringIO() as fo:
        for line in data.splitlines():
            fo.write("%s\n" % line.rstrip())
            if line == 'Reference':
                break
        fo.write("---------\n\n")
        write_reference_bitfields(fo)
        new_data = fo.getvalue()

    with open(path, 'w') as f:
        f.write(new_data)


def update_readme(path):
    ver_pat = re.compile(r'(bitarray.+?)\s(\d+\.\d+\.\d+)')

    with open(path, 'r') as fi:
        data = fi.read()

    with StringIO() as fo:
        for line in data.splitlines():
            if line == 'Reference':
                break
            line = ver_pat.sub(r'\1 ' + bitarray.__version__, line)
            fo.write("%s\n" % line.rstrip())

        write_reference(fo)
        new_data = fo.getvalue()

    if new_data == data:
        print("already up-to-date")
    else:
        with open(path, 'w') as f:
            f.write(new_data)


def write_changelog(fo):
    ver_pat = re.compile(r'(\d{4}-\d{2}-\d{2})\s+(\d+\.\d+\.\d+)')
    hash_pat = re.compile(r'#([0-9a-f]+)')
    link_pat = re.compile(r'\[(.+)\]\((.+)\)')

    def hash_replace(match):
        group1 = match.group(1)
        if len(group1) >= 7:
            if len(group1) != 8:
                print("Warning: commit hash length != 8, got", len(group1))
            url = "%s/commit/%s" % (BASE_URL, group1)
        else:
            url = "%s/issues/%d" % (BASE_URL, int(group1))
        return "`%s <%s>`__" % (match.group(0), url)

    fo.write("Change log\n"
             "==========\n\n")

    for line in open('./CHANGE_LOG'):
        line = line.rstrip()
        match = ver_pat.match(line)
        if match:
            line = match.expand(r'**\2** (\1):')
        elif line.startswith('-----'):
            line = ''
        elif line.startswith('  '):
            line = line[2:]
            line = line.replace('`', '``')
            line = hash_pat.sub(hash_replace, line)
            line = link_pat.sub(r"`\1 <\2>`__", line)
        fo.write(line + '\n')

def can_import(name):
    try:
        __import__(name)
    except ImportError:
        return False
    return True

def run_doctest(path, args):
    if args.verbose:
        print("testing:", path)
    doctest.testfile(path, verbose=False)

def main():
    from argparse import ArgumentParser

    p = ArgumentParser(description=("build documentation"))
    p.add_argument('-t', "--test", action="store_true",
                   help="only run doctests")
    p.add_argument('-v', "--verbose", action="store_true",
                   help="show which files are being doctested")
    args = p.parse_args()

    if not args.test:
        update_readme('./README.rst')
        update_bitfields('./doc/bitfields.rst')
        with open('./doc/reference.rst', 'w') as fo:
            write_reference(fo)
        with open('./doc/changelog.rst', 'w') as fo:
            write_changelog(fo)

    run_doctest('./README.rst', args)

    for path in glob("./doc/*.rst"):
        fn = basename(path)
        if ((fn == 'bitfields-bitstruct.rst' and
             not can_import("bitstruct")) or
            (fn == 'ndarray.rst' and not can_import("numpy")) or
            (fn == 'free_threading.rst' and
             not get_config_var("Py_GIL_DISABLED"))):
            print("skip testing:", path)
            continue
        run_doctest(path, args)

    for path in glob("./examples/*.rst"):
        run_doctest(path, args)


if __name__ == '__main__':
    main()
