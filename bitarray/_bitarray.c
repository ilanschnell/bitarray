/*
   Copyright (c) 2008 - 2027, Ilan Schnell; All Rights Reserved
   bitarray is published under the PSF license.

   This file is the C part of the bitarray package.
   All functionality of the bitarray object is implemented here.

   Author: Ilan Schnell
*/

#define PY_SSIZE_T_CLEAN
#include "Python.h"
#include "compat.h"
#include "bitarray.h"

/* size used when reading / writing blocks from files (in bytes) */
#define BLOCKSIZE  65536

/* translation table - setup during module initialization */
static char reverse_trans[256];

static PyTypeObject Bitarray_Type;

#define bitarray_Check(obj)  PyObject_TypeCheck((obj), &Bitarray_Type)


static size_t
new_allocation(size_t size, size_t allocated, size_t newsize)
{
    assert(allocated >= size);
    assert(newsize > 0);

    if (allocated >= newsize) {
        /* current buffer is large enough to host the requested size */
        if (newsize >= allocated / 2)
            return allocated;  /* minor downsize - keep current allocation */

        return newsize;  /* major downsize - shrink to exact size */
    }
    else {
        /* need to grow buffer */
        size_t new_alloc = newsize;
        /* overallocate when previous size isn't zero and when growth
           is moderate */
        if (size != 0 && newsize / 2 <= allocated) {
            /* overallocate proportional to the bitarray size and
               add padding to make the allocated size multiple of 4 */
            new_alloc += (newsize >> 4) + ((newsize < 8) ? 3 : 7);
            new_alloc &= ~(size_t) 3;
        }
        return new_alloc;
    }
}

static int
resize(bitarrayobject *self, Py_ssize_t nbits)
{
    const size_t size = Py_SIZE(self);
    const size_t allocated = self->allocated;
    const size_t newsize = BYTES(nbits);
    size_t new_allocated;
    char *item;

    if (self->ob_exports > 0) {
        PyErr_SetString(PyExc_BufferError,
                        "cannot resize bitarray that is exporting buffers");
        return -1;
    }
    if (self->buffer) {
        PyErr_SetString(PyExc_BufferError, "cannot resize imported buffer");
        return -1;
    }
    if (nbits < 0) {
        PyErr_Format(PyExc_OverflowError, "bitarray resize %zd", nbits);
        return -1;
    }

#ifndef NDEBUG
    assert(self->readonly == 0);
    assert(allocated >= size && size == BYTES(self->nbits));
    if (self->ob_item == NULL)
        assert(size == 0 && allocated == 0);
    assert(self->readonly == 0);
#endif

    /* bypass everything when buffer size hasn't changed */
    if (newsize == size)
        goto done;

    if (newsize == 0) {
        PyMem_Free(self->ob_item);
        self->ob_item = NULL;
        Py_SET_SIZE(self, 0);
        self->allocated = 0;
        goto done;
    }

    new_allocated = new_allocation(size, allocated, newsize);
    if (new_allocated == allocated) {
        /* bypass reallocation */
        Py_SET_SIZE(self, newsize);
        goto done;
    }

    assert(new_allocated >= newsize);
    item = PyMem_Realloc(self->ob_item, new_allocated);
    if (item == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    self->ob_item = item;
    Py_SET_SIZE(self, newsize);
    self->allocated = new_allocated;
 done:
    self->nbits = nbits;
    return 0;
}

/* create new bitarray object without initialization of buffer */
static bitarrayobject *
newbitarrayobject(PyTypeObject *type, Py_ssize_t nbits, int endian)
{
    const size_t nbytes = BYTES(nbits);
    bitarrayobject *obj;

    assert(nbits >= 0);

    obj = (bitarrayobject *) type->tp_alloc(type, 0);
    if (obj == NULL)
        return NULL;

    if (nbytes == 0) {
        obj->ob_item = NULL;
    }
    else {
        /* allocate exact size */
        obj->ob_item = (char *) PyMem_Malloc(nbytes);
        if (obj->ob_item == NULL) {
            PyObject_Del(obj);
            PyErr_NoMemory();
            return NULL;
        }
    }
    Py_SET_SIZE(obj, nbytes);
    obj->allocated = nbytes;  /* no overallocation */
    obj->nbits = nbits;
    obj->endian = endian;
    obj->ob_exports = 0;
    obj->weakreflist = NULL;
    obj->buffer = NULL;
    obj->readonly = 0;
    return obj;
}

/* return new copy of bitarray object self */
static bitarrayobject *
bitarray_cp(bitarrayobject *self)
{
    bitarrayobject *res;

    res = newbitarrayobject(Py_TYPE(self), self->nbits, self->endian);
    if (res == NULL)
        return NULL;
    if (Py_SIZE(self))
        memcpy(res->ob_item, self->ob_item, (size_t) Py_SIZE(self));
    return res;
}

static void
bitarray_dealloc(bitarrayobject *self)
{
    if (self->weakreflist)
        PyObject_ClearWeakRefs((PyObject *) self);

    if (self->buffer) {
        PyBuffer_Release(self->buffer);
        PyMem_Free(self->buffer);
    }
    else if (self->ob_item) {
        /* only free object's buffer - imported buffers cannot be freed */
        assert(self->buffer == NULL);
        PyMem_Free((void *) self->ob_item);
    }

    Py_TYPE(self)->tp_free((PyObject *) self);
}

/* Return 1 if buffers overlap, 0 otherwise.

   'other' may be 'self'.  In that case the buffers overlap unless the
   bitarray is empty.  Empty buffers never overlap.
*/
static int
buffers_overlap(bitarrayobject *self, bitarrayobject *other)
{
    if (Py_SIZE(self) == 0 || Py_SIZE(other) == 0)
        return 0;

/* is pointer ptr in buffer of bitarray a ? */
#define PIB(a, ptr)  (a->ob_item <= ptr && ptr < a->ob_item + Py_SIZE(a))
    return PIB(self, other->ob_item) || PIB(other, self->ob_item);
#undef PIB
}

/* reverse bits in first n characters of p */
static void
bytereverse(char *p, Py_ssize_t n)
{
    assert(n >= 0);
    while (n--) {
        *p = reverse_trans[(unsigned char) *p];
        p++;
    }
}

/* The following two functions operate on first n bytes in buffer.
   Within this region, they shift all bits by k positions to right,
   i.e. towards higher addresses.
   They operate on little-endian and big-endian bitarrays respectively.
   As we shift right, we need to start with the highest address and loop
   downwards such that lower bytes are still unaltered.
   See also devel/shift_r8.c
*/
static void
shift_r8le(unsigned char *buff, Py_ssize_t n, int k)
{
    Py_ssize_t w = 0, r = n;

#if HAVE_BUILTIN_BSWAP64 || PY_LITTLE_ENDIAN   /* use shift word */
    w = n / 8;                    /* number of words used for shifting */
    r = n % 8;                    /* number of remaining bytes */
#endif
    while (r--) {                 /* shift in byte-range(8 * w, n) */
        Py_ssize_t i = r + 8 * w;
        buff[i] <<= k;            /* shift byte */
        if (r || w)               /* add shifted next lower byte */
            buff[i] |= buff[i - 1] >> (8 - k);
    }
    assert(w == 0 || ((uintptr_t) buff) % 8 == 0);
    while (w--) {                 /* shift in word-range(0, w) */
        uint64_t *p = ((uint64_t *) buff) + w;
#if HAVE_BUILTIN_BSWAP64 && PY_BIG_ENDIAN
        *p = builtin_bswap64(*p);
        *p <<= k;
        *p = builtin_bswap64(*p);
#else
        *p <<= k;
#endif
        if (w)                    /* add shifted byte from next lower word */
            buff[8 * w] |= buff[8 * w - 1] >> (8 - k);
    }
}

static void
shift_r8be(unsigned char *buff, Py_ssize_t n, int k)
{
    Py_ssize_t w = 0, r = n;

#if HAVE_BUILTIN_BSWAP64 || PY_BIG_ENDIAN      /* use shift word */
    w = n / 8;                    /* number of words used for shifting */
    r = n % 8;                    /* number of remaining bytes */
#endif
    while (r--) {                 /* shift in byte-range(8 * w, n) */
        Py_ssize_t i = r + 8 * w;
        buff[i] >>= k;            /* shift byte */
        if (r || w)               /* add shifted next lower byte */
            buff[i] |= buff[i - 1] << (8 - k);
    }
    assert(w == 0 || ((uintptr_t) buff) % 8 == 0);
    while (w--) {                 /* shift in word-range(0, w) */
        uint64_t *p = ((uint64_t *) buff) + w;
#if HAVE_BUILTIN_BSWAP64 && PY_LITTLE_ENDIAN
        *p = builtin_bswap64(*p);
        *p >>= k;
        *p = builtin_bswap64(*p);
#else
        *p >>= k;
#endif
        if (w)                    /* add shifted byte from next lower word */
            buff[8 * w] |= buff[8 * w - 1] << (8 - k);
    }
}

/* shift bits in byte-range(a, b) by k bits to right */
static void
shift_r8(bitarrayobject *self, Py_ssize_t a, Py_ssize_t b, int k)
{
    unsigned char *buff;
    Py_ssize_t n = b - a;       /* number of bytes to be shifted */
    Py_ssize_t s = 0;           /* distance to next aligned pointer */

    assert(0 <= k && k < 8);
    assert(0 <= a && a <= Py_SIZE(self));
    assert(0 <= b && b <= Py_SIZE(self));
    assert(self->readonly == 0);
    if (k == 0 || n <= 0)
        return;

    assert(Py_SIZE(self));
    buff = (unsigned char *) self->ob_item + a;

    if (n >= 8) {
        s = to_aligned(buff);
        buff += s;  /* align pointer for casting to (uint64_t *) */
        n -= s;
    }

    if (IS_LE(self)) {          /* little endian */
        shift_r8le(buff, n, k);
        if (s) {
            buff[0] |= buff[-1] >> (8 - k);
            shift_r8le(buff - s, s, k);
        }
    }
    else {                      /* big endian */
        shift_r8be(buff, n, k);
        if (s) {
            buff[0] |= buff[-1] << (8 - k);
            shift_r8be(buff - s, s, k);
        }
    }
}

/* Copy n bits from other (starting at b) onto self (starting at a).
   Please see devel/copy_n.py for more details.

   Notes:
     - self and other may have opposite bit-endianness
     - other may equal self - copy a section of self onto itself
     - when other and self are distinct objects, their buffers
       may not overlap
*/
static void
copy_n(bitarrayobject *self, Py_ssize_t a,
       bitarrayobject *other, Py_ssize_t b, Py_ssize_t n)
{
    Py_ssize_t p3 = b / 8, i;
    int sa = a % 8, sb = -(b % 8);
    char t3 = 0;  /* silence uninitialized warning on some compilers */

    assert(0 <= n && n <= self->nbits && n <= other->nbits);
    assert(0 <= a && a <= self->nbits - n);
    assert(0 <= b && b <= other->nbits - n);
    assert(self == other || !buffers_overlap(self, other));
    assert(self->readonly == 0);
    if (n == 0 || (self == other && a == b))
        return;

    if (sa + sb < 0) {
        t3 = other->ob_item[p3++];
        sb += 8;
    }
    if (n > sb) {
        const Py_ssize_t p1 = a / 8, p2 = (a + n - 1) / 8, m = BYTES(n - sb);
        const char *table = ones_table[IS_BE(self)];
        char *cp1 = self->ob_item + p1, m1 = table[sa];
        char *cp2 = self->ob_item + p2, m2 = table[(a + n) % 8];
        char t1 = *cp1, t2 = *cp2;

        assert(p1 + m <= Py_SIZE(self) && p3 + m <= Py_SIZE(other));
        memmove(cp1, other->ob_item + p3, (size_t) m);
        if (self->endian != other->endian)
            bytereverse(cp1, m);

        shift_r8(self, p1, p2 + 1, sa + sb);
        if (m1)
            *cp1 = (*cp1 & ~m1) | (t1 & m1);     /* restore bits at p1 */
        if (m2)
            *cp2 = (*cp2 & m2) | (t2 & ~m2);     /* restore bits at p2 */
    }
    for (i = 0; i < sb && i < n; i++)            /* copy first sb bits */
        setbit(self, i + a, t3 & BITMASK(other, i + b));
}

/* starting at start, delete n bits from self */
static int
delete_n(bitarrayobject *self, Py_ssize_t start, Py_ssize_t n)
{
    const Py_ssize_t nbits = self->nbits;

    assert(0 <= start && start <= nbits);
    assert(0 <= n && n <= nbits - start);
    /* start == nbits implies n == 0 */
    assert(start != nbits || n == 0);

    copy_n(self, start, self, start + n, nbits - start - n);
    return resize(self, nbits - n);
}

/* starting at start, insert n (uninitialized) bits into self */
static int
insert_n(bitarrayobject *self, Py_ssize_t start, Py_ssize_t n)
{
    const Py_ssize_t nbits = self->nbits;

    assert(0 <= start && start <= nbits);
    assert(n >= 0);

    if (n > PY_SSIZE_T_MAX - nbits) {
        PyErr_Format(PyExc_OverflowError, "cannot insert %zd bits into "
                     "bitarray of length %zd", n, nbits);
        return -1;
    }

    if (resize(self, nbits + n) < 0)
        return -1;
    copy_n(self, start + n, self, start, nbits - start);
    return 0;
}

/* repeat self m times (negative m is treated as 0) */
static int
repeat(bitarrayobject *self, Py_ssize_t m)
{
    Py_ssize_t q, k = self->nbits;

    assert(self->readonly == 0);

    if (k == 0 || m == 1)       /* nothing to do */
        return 0;

    if (m <= 0)                 /* clear */
        return resize(self, 0);

    assert(m > 1 && k > 0);
    if (k > PY_SSIZE_T_MAX / m) {
        PyErr_Format(PyExc_OverflowError,
                     "cannot repeat bitarray (of size %zd) %zd times", k, m);
        return -1;
    }
    q = k * m;  /* number of resulting bits */
    if (resize(self, q) < 0)
        return -1;

    /* k: number of bits which have been copied so far */
    while (k <= q / 2) {        /* double copies */
        copy_n(self, k, self, 0, k);
        k *= 2;
    }
    assert(q / 2 < k && k <= q);

    copy_n(self, k, self, 0, q - k);  /* copy remaining bits */
    return 0;
}

/* Apply vi to the nonempty normalized slice self[start:stop:step] for
   steps 2 through 4: 0 clears, 1 sets, and 2 invert selected bits. */
static void
apply_range_234(bitarrayobject *self,
                Py_ssize_t start, Py_ssize_t stop, Py_ssize_t step, int vi)
{
    const int be = IS_BE(self);
    const char *table = bitmask_table[be];
    const Py_ssize_t byte_start = start / 8;
    const Py_ssize_t byte_stop = (stop - 1) / 8;
    const int advance = 8 % step;
    char *buff = self->ob_item;
    char masks[4] = {0};
    int phase = (start % 8) % step, k;
    Py_ssize_t byte;

    assert(0 <= start && start < stop && stop <= self->nbits);
    assert(2 <= step && step <= 4);

    /* masks[r] contains the positions in a byte congruent to r. */
    for (k = 0; k < 8; k++)
        masks[k % step] |= table[k];

    for (byte = byte_start; byte <= byte_stop; byte++) {
        char mask = masks[phase];

        if (byte == byte_start)
            mask &= ~ones_table[be][start % 8];
        if (byte == byte_stop && stop % 8)
            mask &= ones_table[be][stop % 8];

        switch (vi) {
        case 0: buff[byte] &= ~mask; break;  /* set masked bits to 0 */
        case 1: buff[byte] |= mask;  break;  /* set masked bits to 1 */
        case 2: buff[byte] ^= mask;  break;  /* invert masked bits */
        default: Py_UNREACHABLE();
        }
        phase -= advance;
        if (phase < 0)
            phase += step;
        assert(0 <= phase && phase < step);
    }
}

/* Apply vi to a nonempty normalized slice with step > 1:
   0 clears, 1 sets, and 2 inverts selected bits. */
static void
apply_range_step(bitarrayobject *self,
                 Py_ssize_t start, Py_ssize_t stop, Py_ssize_t step, int vi)
{
    assert(step > 1);

    if (start >= stop)
        return;

    if (step <= 4) {
        apply_range_234(self, start, stop, step, vi);
    }
    else {
        const char *table = bitmask_table[IS_BE(self)];
        char *buff = self->ob_item;
        Py_ssize_t i;

        switch (vi) {
        case 0:
            for (i = start; i < stop; i += step)
                buff[i >> 3] &= ~table[i & 7];
            break;
        case 1:
            for (i = start; i < stop; i += step)
                buff[i >> 3] |= table[i & 7];
            break;
        case 2:
            for (i = start; i < stop; i += step)
                buff[i >> 3] ^= table[i & 7];
            break;
        default:
            Py_UNREACHABLE();
        }
    }
}

/* Apply vi to a short range self[a:a + n] where n < 8:
   0 clears, 1 sets, and 2 inverts selected bits. */
static void
apply_short_range(bitarrayobject *self, Py_ssize_t a, int n, int vi)
{
    const Py_ssize_t byte = a / 8;
    unsigned char *buff = (unsigned char *) self->ob_item;
    unsigned int mask;

    assert(0 <= a && a <= self->nbits - n);
    assert(0 < n && n < 8);

    mask = place_bits(IS_BE(self), a, n, (1U << n) - 1);
    switch (vi) {
    case 0:
        buff[byte] &= ~(unsigned char) mask;
        mask >>= 8;
        if (mask)
            buff[byte + 1] &= ~(unsigned char) mask;
        break;
    case 1:
        buff[byte] |= (unsigned char) mask;
        mask >>= 8;
        if (mask)
            buff[byte + 1] |= (unsigned char) mask;
        break;
    case 2:
        buff[byte] ^= (unsigned char) mask;
        mask >>= 8;
        if (mask)
            buff[byte + 1] ^= (unsigned char) mask;
        break;
    default:
        Py_UNREACHABLE();
    }
}

/* invert self[i] in-place */
static int
invert_index(bitarrayobject *self, Py_ssize_t i)
{
    assert(self->readonly == 0);

    if (i < 0)
        i += self->nbits;

    if (i < 0 || i >= self->nbits) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return -1;
    }

    self->ob_item[i / 8] ^= BITMASK(self, i);
    return 0;
}

/* invert bits self[a:b] in-place */
static void
invert_span(bitarrayobject *self, Py_ssize_t a, Py_ssize_t b)
{
    const Py_ssize_t n = b - a;  /* number of bits to invert */
    Py_ssize_t i;

    assert(0 <= a && a <= self->nbits);
    assert(0 <= b && b <= self->nbits);
    assert(self->readonly == 0);

    if (n >= 64) {
        uint64_t *words;
        Py_ssize_t p1, p2, w;

        w = aligned_words(self->ob_item, BYTES(a), b / 8, &p1, &p2);

        invert_span(self, a, 8 * p1);

        words = w ? (uint64_t *) (self->ob_item + p1) : NULL;
        for (i = 0; i < w; i++)
            words[i] = ~words[i];

        invert_span(self, 8 * p2, b);
    }
    else if (n >= 8) {
        const Py_ssize_t ca = BYTES(a);       /* char-range(ca, cb) */
        const Py_ssize_t cb = b / 8;
        char *buff = self->ob_item;

        invert_span(self, a, 8 * ca);
        for (i = ca; i < cb; i++)
            buff[i] = ~buff[i];
        invert_span(self, 8 * cb, b);
    }
    else if (n > 0) {                         /* (bit-) range(a, b) */
        apply_short_range(self, a, n, 2);
    }
}

/* invert bits self[start:stop:step] in-place */
static void
invert_range(bitarrayobject *self,
             Py_ssize_t start, Py_ssize_t stop, Py_ssize_t step)
{
    assert(self->readonly == 0);

    adjust_slice(self->nbits, &start, &stop, &step);

    if (step == 1)
        invert_span(self, start, stop);
    else
        apply_range_step(self, start, stop, step, 2);
}

/* set bits self[a:b] to vi */
static void
set_span(bitarrayobject *self, Py_ssize_t a, Py_ssize_t b, int vi)
{
    const Py_ssize_t n = b - a;  /* number of bits to set */

    assert(0 <= a && a <= self->nbits);
    assert(0 <= b && b <= self->nbits);
    assert(self->readonly == 0);

    if (n >= 8) {
        const Py_ssize_t ca = BYTES(a);  /* char-range(ca, cb) */
        const Py_ssize_t cb = b / 8;

        assert(a + 8 > 8 * ca && 8 * cb + 8 > b);

        set_span(self, a, 8 * ca, vi);
        memset(self->ob_item + ca, vi ? 0xff : 0x00, (size_t) (cb - ca));
        set_span(self, 8 * cb, b, vi);
    }
    else if (n > 0) {                    /* (bit-) range(a, b) */
        apply_short_range(self, a, n, vi);
    }
}

/* set bits self[start:stop:step] to vi */
static void
set_range(bitarrayobject *self,
          Py_ssize_t start, Py_ssize_t stop, Py_ssize_t step, int vi)
{
    assert(self->readonly == 0);

    adjust_slice(self->nbits, &start, &stop, &step);

    if (step == 1)
        set_span(self, start, stop, vi);
    else
        apply_range_step(self, start, stop, step, vi);
}

/* Return number of 1 bits in self[a:b]; cannot fail. */
static Py_ssize_t
count_span(bitarrayobject *self, Py_ssize_t a, Py_ssize_t b)
{
    const char *buff = self->ob_item;
    const Py_ssize_t n = b - a;
    Py_ssize_t cnt = 0;

    assert(0 <= a && a <= self->nbits);
    assert(0 <= b && b <= self->nbits);

    if (n >= 64) {
        Py_ssize_t p1, p2, w;

        w = aligned_words(buff, BYTES(a), b / 8, &p1, &p2);

        cnt += count_span(self, a, 8 * p1);
        if (w)
            cnt += popcnt_words((uint64_t *) (buff + p1), w);
        cnt += count_span(self, 8 * p2, b);
    }
    else if (n >= 8) {
        const Py_ssize_t ca = BYTES(a);   /* char-range(ca, cb) */
        const Py_ssize_t cb = b / 8, m = cb - ca;

        assert(8 * ca - a < 8 && b - 8 * cb < 8 && 0 <= m && m < 8);

        cnt += count_span(self, a, 8 * ca);
        if (m) {                /* starting at ca count in m bytes */
            uint64_t tmp = 0;
            /* copy bytes we want to count into tmp word */
            memcpy((char *) &tmp, buff + ca, (size_t) m);
            cnt += popcnt_64(tmp);
        }
        cnt += count_span(self, 8 * cb, b);
    }
    else if (n > 0) {                     /* (bit-) range(a, b) */
        cnt = popcnt_64(get_bits((unsigned char *) buff, IS_BE(self), a, n));
    }
    return cnt;
}

/* return number of bits 'vi' in self[start:stop:step] */
static Py_ssize_t
count_range(bitarrayobject *self,
            Py_ssize_t start, Py_ssize_t stop, Py_ssize_t step, int vi)
{
    Py_ssize_t slicelength, cnt = 0;

    slicelength = adjust_slice(self->nbits, &start, &stop, &step);

    if (step == 1) {
        cnt = count_span(self, start, stop);
    }
    else {
        Py_ssize_t i;

        for (i = start; i < stop; i += step)
            cnt += getbit(self, i);
    }
    return vi ? cnt : slicelength - cnt;
}

/* return first (or rightmost in case right=1) occurrence
   of vi in self[a:b], -1 when not found */
static Py_ssize_t
find_bit(bitarrayobject *self, int vi, Py_ssize_t a, Py_ssize_t b, int right);

static Py_ssize_t
find_bit_words(bitarrayobject *self, int vi,
               Py_ssize_t a, Py_ssize_t b, int right)
{
    const uint64_t word = vi ? 0 : ~0;
    const uint64_t *words;
    Py_ssize_t p1, p2, n, q, res, i;

    n = aligned_words(self->ob_item, BYTES(a), b / 8, &p1, &p2);
    words = n ? (uint64_t *) (self->ob_item + p1) : NULL;

    if (right) {
        if ((res = find_bit(self, vi, 8 * p2, b, 1)) >= 0)
            return res;

        for (i = n - 1; i >= 0; i--) {  /* skip uint64 words */
            if (word ^ words[i]) {
                q = 8 * p1 + 64 * i;
                return find_bit(self, vi, q, q + 64, 1);
            }
        }
        return find_bit(self, vi, a, 8 * p1, 1);
    }
    else {
        if ((res = find_bit(self, vi, a, 8 * p1, 0)) >= 0)
            return res;

        for (i = 0; i < n; i++) {       /* skip uint64 words */
            if (word ^ words[i]) {
                q = 8 * p1 + 64 * i;
                return find_bit(self, vi, q, q + 64, 0);
            }
        }
        return find_bit(self, vi, 8 * p2, b, 0);
    }
}

static Py_ssize_t
find_bit_bytes(bitarrayobject *self, int vi,
               Py_ssize_t a, Py_ssize_t b, int right)
{
    const Py_ssize_t ca = BYTES(a);  /* char-range(ca, cb) */
    const Py_ssize_t cb = b / 8;
    const char *buff = self->ob_item;
    const char c = vi ? 0 : ~0;
    Py_ssize_t res, i;

    if (right) {
        if ((res = find_bit(self, vi, 8 * cb, b, 1)) >= 0)
            return res;

        for (i = cb - 1; i >= ca; i--) {  /* skip bytes */
            if (c ^ buff[i])
                return find_bit(self, vi, 8 * i, 8 * i + 8, 1);
        }
        return find_bit(self, vi, a, 8 * ca, 1);
    }
    else {
        if ((res = find_bit(self, vi, a, 8 * ca, 0)) >= 0)
            return res;

        for (i = ca; i < cb; i++) {       /* skip bytes */
            if (c ^ buff[i])
                return find_bit(self, vi, 8 * i, 8 * i + 8, 0);
        }
        return find_bit(self, vi, 8 * cb, b, 0);
    }
}

static Py_ssize_t
find_bit(bitarrayobject *self, int vi, Py_ssize_t a, Py_ssize_t b, int right)
{
    const Py_ssize_t n = b - a;
    Py_ssize_t i;

    assert(0 <= a && a <= self->nbits);
    assert(0 <= b && b <= self->nbits);
    assert(vi == 0 || vi == 1);
    if (n <= 0)
        return -1;

    /* When the search range is greater than 64 bits, we skip uint64 words.
       Note that we cannot check for n >= 64 here as the function could then
       go into an infinite recursive loop when a word is found. */
    if (n > 64)
        return find_bit_words(self, vi, a, b, right);

    /* For the same reason as above, we cannot check for n >= 8 here. */
    if (n > 8)
        return find_bit_bytes(self, vi, a, b, right);

    /* finally, search for the desired bit by stepping one-by-one */
    for (i = right ? b - 1 : a; a <= i && i < b; i += right ? -1 : 1)
        if (getbit(self, i) == vi)
            return i;

    return -1;
}

/* To search for a sub-bitarray, the tables use its last 2 through 8 bits as
   an anchor.  For sub-bitarrays of at most 8 bits, the anchor is the entire
   sub-bitarray.  For longer ones, an anchor match identifies a candidate
   whose complete contents must still be verified.

   For every possible byte c, prefix[c] and suffix[c] are masks of possible
   anchor start positions.  Bit i in prefix[c] is set when the portion of
   an anchor beginning at bit i that fits in c matches.  Bit i in suffix[c]
   is set when the remaining portion of an anchor beginning at bit i in the
   previous byte matches the beginning of c.  Thus,
   prefix[current] & suffix[next] gives all matching anchor start
   positions in current, using next when the anchor crosses the byte boundary.

   find_sub_tables() scans these masks, translates each anchor match to the
   corresponding start position of sub, and, when the anchor is shorter than
   sub, uses match_prefix() to verify the candidate.
*/
typedef struct {
    int abits;                  /* number of bits in anchor */
    unsigned char pattern;      /* packed anchor */
    unsigned char prefix[256];  /* anchor-prefix match masks */
    unsigned char suffix[256];  /* anchor-suffix match masks */
} findstate;

/* Return last abits bits of sub, packed into a byte using the specified
   bit-endianness. */
static unsigned char
pack_sub(bitarrayobject *sub, int abits, int endian)
{
    const Py_ssize_t astart = sub->nbits - abits;  /* anchor start position */
    const int be = endian == ENDIAN_BIG;
    unsigned char pattern = 0;
    int k;

    assert(2 <= abits && abits <= 8);

    for (k = 0; k < abits; k++) {
        if (getbit(sub, astart + k))
            pattern |= 1U << (be ? abits - 1 - k : k);
    }
    return pattern;
}

/* Set the table entries for byte c.  Bit i in prefix[c] records whether
   the part of an anchor starting at position i matches c; bit i in
   suffix[c] records whether the remaining part matches c when the anchor
   started at position i in the preceding byte. */
static void
findstate_set_byte(findstate *state, unsigned char c, int be)
{
    const int abits = state->abits;
    const unsigned char pattern = state->pattern;
    unsigned char prefix = 0, suffix = 0;
    int i;

    for (i = 0; i < 8; i++) {
        /* Split the anchor at the byte boundary: m bits fit in the current
           byte and r remain for the next; mask selects fields of those
           widths. */
        const int m = Py_MIN(abits, 8 - i);
        const int r = abits - m;
        unsigned char mask;
        int pshift, cshift;

        pshift = be ? r : 0;
        cshift = be ? 8 - i - m : i;
        mask = (1U << m) - 1;
        if (((pattern >> pshift) & mask) == ((c >> cshift) & mask))
            prefix |= 1U << i;

        if (r == 0) {
            suffix |= 1U << i;
            continue;
        }
        pshift = be ? 0 : m;
        cshift = be ? 8 - r : 0;
        mask = (1U << r) - 1;
        if (((pattern >> pshift) & mask) == ((c >> cshift) & mask))
            suffix |= 1U << i;
    }
    state->prefix[c] = prefix;
    state->suffix[c] = suffix;
}

/* Setup tables for finding an anchor of length 2 through 8.  Bit i in
   prefix[c] indicates that the part of the anchor in byte c, starting at
   position i, matches.  Bit i in suffix[c] indicates that the remaining part
   matches at the beginning of the following byte c. */
static findstate *
findstate_new(bitarrayobject *sub, int endian)
{
    const int be = endian == ENDIAN_BIG;
    findstate *state;
    int c;

    state = PyMem_Malloc(sizeof(findstate));
    if (state == NULL) {
        PyErr_NoMemory();
        return NULL;
    }

    state->abits = (int) Py_MIN(sub->nbits, 8);
    state->pattern = pack_sub(sub, state->abits, endian);

    for (c = 0; c < 256; c++)
        findstate_set_byte(state, c, be);

    return state;
}

/* A state is only reused with one self, whose bit-endianness is immutable.
   Return whether state matches the anchor at the end of sub. */
static int
findstate_matches(findstate *state, bitarrayobject *sub, int endian)
{
    if (state == NULL) {
        return 0;
    }
    else {
        const int abits = (int) Py_MIN(sub->nbits, 8);

        return (state->abits == abits &&
                state->pattern == pack_sub(sub, abits, endian));
    }
}

/* Ensure that state contains tables for the current sub and
   self bit-endianness. */
static int
findstate_update(findstate **state, bitarrayobject *sub, int endian)
{
    findstate *newstate;

    assert(sub->nbits >= 2);

    if (findstate_matches(*state, sub, endian))
        return 0;

    newstate = findstate_new(sub, endian);
    if (newstate == NULL)
        return -1;

    PyMem_Free(*state);
    *state = newstate;
    return 0;
}

/* Return whether the first n bits of sub match self starting at pos. */
static int
match_prefix(bitarrayobject *self, Py_ssize_t pos,
             bitarrayobject *sub, Py_ssize_t n)
{
    const unsigned char *self_buff = (unsigned char *) self->ob_item;
    const unsigned char *sub_buff = (unsigned char *) sub->ob_item;
    const int self_be = IS_BE(self), sub_be = IS_BE(sub);
    Py_ssize_t i = 0;

    assert(0 <= pos && pos <= self->nbits - sub->nbits);
    assert(0 <= n && n <= sub->nbits);

    for (; i < n % 8; i++) {
        if (getbit(self, pos + i) != getbit(sub, i))
            return 0;
    }

    for (; i + 8 <= n; i += 8) {
        unsigned char x = get_bits(self_buff, self_be, pos + i, 8);
        unsigned char y = get_bits(sub_buff, sub_be, i, 8);

        if (self_be != sub_be)
            y = reverse_trans[y];

        if (x != y)
            return 0;
    }

    return 1;
}

/* Search candidate start positions in [start:stop], where stop is exclusive.
   For sub-bitarrays longer than the anchor, verify candidates completely. */
static Py_ssize_t
find_sub_tables(bitarrayobject *self, bitarrayobject *sub, findstate *state,
                Py_ssize_t start, Py_ssize_t stop, int step)
{
    const unsigned char *buff = (unsigned char *) self->ob_item;
    const Py_ssize_t astart = sub->nbits - state->abits;
    const Py_ssize_t first = (start + astart) >> 3;
    const Py_ssize_t last = (stop - 1 + astart) >> 3;
    Py_ssize_t j;               /* byte index */

    assert(0 <= start && start < stop && stop <= self->nbits);
    assert(step == -1 || step == 1);
    assert(0 <= astart && astart < self->nbits);
    assert(0 <= first && first <= last && last < Py_SIZE(self));

    for (j = step < 0 ? last : first; first <= j && j <= last; j += step) {
        unsigned char next, candidates;
        int lo, hi, i;

        next = j + 1 < Py_SIZE(self) ? buff[j + 1] : 0;
        candidates = state->prefix[buff[j]] & state->suffix[next];
        if (candidates == 0)
            continue;

        lo = j == first ? (int) ((start + astart) & 7) : 0;
        hi = j == last ? (int) ((stop - 1 + astart) & 7) : 7;

        for (i = step < 0 ? hi : lo; lo <= i && i <= hi; i += step) {
            if (candidates & (1U << i)) {
                Py_ssize_t pos = 8 * j + i - astart;

                if (astart == 0 || match_prefix(self, pos, sub, astart))
                    return pos;
            }
        }
    }
    return -1;
}

static Py_ssize_t
find_sub_scalar(bitarrayobject *self, bitarrayobject *sub,
                Py_ssize_t start, Py_ssize_t stop, int step)
{
    const Py_ssize_t sbits = sub->nbits;
    Py_ssize_t pos;

    assert(0 <= start && start <= stop && stop <= self->nbits);
    assert(step == -1 || step == 1);

    for (pos = step < 0 ? stop - 1 : start;
              start <= pos && pos < stop; pos += step) {
        if (match_prefix(self, pos, sub, sbits))
            return pos;
    }
    return -1;
}

/* Limit initial scalar search to this many bit comparisons in the
   worst case. */
#define FIND_SCALAR_WORK  4000

/* Return first (or rightmost when right=1) occurrence of sub-bitarray
   (in self), such that sub is contained within self[start:stop],
   -1 when sub is not found, or -2 on error. */
static Py_ssize_t
find_sub(bitarrayobject *self, bitarrayobject *sub,
         Py_ssize_t start, Py_ssize_t stop, int right, findstate **state)
{
    const Py_ssize_t sbits = sub->nbits;
    const int step = right ? -1 : 1;

    assert(0 <= start && start <= self->nbits);
    assert(0 <= stop && stop <= self->nbits);

    if (start > stop)
        return -1;

    if (sbits == 0)
        return right ? stop : start;

    if (sbits == 1)
        return find_bit(self, getbit(sub, 0), start, stop, right);

    stop -= sbits - 1;
    if (stop <= start)
        return -1;

    if (!findstate_matches(*state, sub, self->endian)) {
        /* Number of positions to search scalarly before using tables. */
        const Py_ssize_t n = Py_MIN(stop - start, FIND_SCALAR_WORK / sbits);
        const Py_ssize_t a = right ? stop - n : start;
        const Py_ssize_t b = right ? stop : start + n;
        Py_ssize_t pos;

        pos = find_sub_scalar(self, sub, a, b, step);
        if (pos >= 0)
            return pos;

        /* Exclude the portion already searched scalarly. */
        if (right)
            stop = a;
        else
            start = b;

        if (stop <= start)
            return -1;
    }

    if (findstate_update(state, sub, self->endian) < 0)
        return -2;

    return find_sub_tables(self, sub, *state, start, stop, step);
}

/* Set up tables when searching a range of n bits scalarly would exceed
   FIND_SCALAR_WORK.  Return -1 on allocation failure, 0 otherwise. */
static int
findstate_prepare(findstate **state, bitarrayobject *sub,
                  int endian, Py_ssize_t n)
{
    const Py_ssize_t sbits = sub->nbits;

    if (sbits < 2 || sbits > n)
        return 0;

    if (n - sbits + 1 <= FIND_SCALAR_WORK / sbits)
        return 0;

    return findstate_update(state, sub, endian);
}

/* return the number of non-overlapping occurrences of sub-bitarray within
   self[start:stop] */
static Py_ssize_t
count_sub(bitarrayobject *self, bitarrayobject *sub,
          Py_ssize_t start, Py_ssize_t stop)
{
    const Py_ssize_t sbits = sub->nbits;
    findstate *state = NULL;
    Py_ssize_t pos, cnt = 0;

    assert(0 <= start && start <= self->nbits);
    assert(0 <= stop && stop <= self->nbits);

    if (start > stop)
        return 0;

    if (sbits == 0)
        return stop - start + 1;

    if (sbits == 1)
        return count_range(self, start, stop, 1, getbit(sub, 0));

    if (findstate_prepare(&state, sub, self->endian, stop - start) < 0)
        return -1;

    stop -= sbits - 1;
    while (start < stop) {
        if (state)
            pos = find_sub_tables(self, sub, state, start, stop, 1);
        else
            pos = find_sub_scalar(self, sub, start, stop, 1);

        if (pos < 0)
            break;

        start = pos + sbits;
        cnt++;
    }
    PyMem_Free(state);
    return cnt;
}

/* set item i in self to given value */
static int
set_item(bitarrayobject *self, Py_ssize_t i, PyObject *value)
{
    int vi;

    if (!conv_pybit(value, &vi))
        return -1;

    setbit(self, i, vi);
    return 0;
}

/* Expand the first n bits of c into bytes using the given bit masks. */
static inline void
unpack_byte(char *str, char c, const char *mask, int n, char zero, char one)
{
    int k;

    assert(n <= 8);

    for (k = 0; k < n; k++)
        str[k] = (c & mask[k]) ? one : zero;
}

/* For each bit in self, write one byte to str using the given byte values. */
static void
unpack_bits(bitarrayobject *self, char *str, char zero, char one)
{
    const char *mask = bitmask_table[IS_BE(self)];
    const char *buff = self->ob_item;
    const Py_ssize_t nbits = self->nbits;
    Py_ssize_t i;

    for (i = 0; i < nbits / 8; i++, str += 8)
        unpack_byte(str, buff[i], mask, 8, zero, one);

    if (nbits % 8)
        unpack_byte(str, buff[i], mask, nbits % 8, zero, one);
}

static int
extend_bitarray(bitarrayobject *self, bitarrayobject *other)
{
    /* We have to store the sizes before we resize, and since
       other may be self, we also need to store other->nbits. */
    const Py_ssize_t self_nbits = self->nbits;
    const Py_ssize_t other_nbits = other->nbits;

    if (other_nbits > PY_SSIZE_T_MAX - self_nbits) {
        PyErr_Format(PyExc_OverflowError, "cannot extend bitarray of length "
                     "%zd with %zd bits", self_nbits, other_nbits);
        return -1;
    }

    if (resize(self, self_nbits + other_nbits) < 0)
        return -1;

    copy_n(self, self_nbits, other, 0, other_nbits);
    return 0;
}

static int
extend_iter(bitarrayobject *self, PyObject *iter)
{
    const Py_ssize_t nbits = self->nbits;
    PyObject *item;

    assert(PyIter_Check(iter));
    while ((item = PyIter_Next(iter))) {
#if SIZEOF_VOID_P < 8
        if (self->nbits == PY_SSIZE_T_MAX) {
            PyErr_Format(PyExc_OverflowError, "cannot append to bitarray of "
                         "length %zd", self->nbits);
            goto error;
        }
#endif
        if (resize(self, self->nbits + 1) < 0 ||
            set_item(self, self->nbits - 1, item) < 0)
            goto error;
        Py_DECREF(item);
    }
    if (PyErr_Occurred())
        return -1;

    return 0;
 error:
    Py_DECREF(item);
    resize(self, nbits);
    return -1;
}

static int
extend_sequence(bitarrayobject *self, PyObject *sequence)
{
    const Py_ssize_t nbits = self->nbits;
    Py_ssize_t n, i;

    if ((n = PySequence_Size(sequence)) < 0)
        return -1;

    if (n > PY_SSIZE_T_MAX - nbits) {
        PyErr_Format(PyExc_OverflowError, "cannot extend bitarray of length "
                     "%zd with %zd bits", nbits, n);
        return -1;
    }

    if (resize(self, nbits + n) < 0)
        return -1;

    for (i = 0; i < n; i++) {
        PyObject *item = PySequence_GetItem(sequence, i);
        if (item == NULL || set_item(self, nbits + i, item) < 0) {
            Py_XDECREF(item);
            resize(self, nbits);
            return -1;
        }
        Py_DECREF(item);
    }
    return 0;
}

/* Store the first nbytes of a bit-endian word at the 64-bit-aligned
   bit position start. */
static void
store_word(bitarrayobject *self, Py_ssize_t start, uint64_t word, int nbytes)
{
    assert(start % 64 == 0);
    assert(0 < nbytes && nbytes <= 8);

    if (IS_BE(self) != PY_BIG_ENDIAN)
        word = swap_uint64_bytes(word);

    memcpy(self->ob_item + start / 8, &word, nbytes);
}

static int
extend_unicode01(bitarrayobject *self, PyObject *unicode)
{
    const int big_endian = IS_BE(self);
    const Py_ssize_t nbits = self->nbits;
    const Py_ssize_t length = PyUnicode_GET_LENGTH(unicode);
    Py_ssize_t i = nbits, j;  /* i is the current write index in self */
    uint64_t w;          /* bit accumulator */
    int k = nbits % 64;  /* number of bits in current output word */

    if (length > PY_SSIZE_T_MAX - nbits) {
        PyErr_Format(PyExc_OverflowError, "cannot extend bitarray of length "
                     "%zd with %zd bits", nbits, length);
        return -1;
    }

    /* preserve existing bits in an initial partial word */
    w = zlw(self);
    if (big_endian != PY_BIG_ENDIAN)
        w = swap_uint64_bytes(w);

    if (resize(self, nbits + length) < 0)
        return -1;

    for (j = 0; j < length; j++) {
        Py_UCS4 ch = PyUnicode_READ_CHAR(unicode, j);

        switch (ch) {
        case '0':
        case '1':
            /* Shift the value 0 or 1 into its position in the word. */
            w |= ((uint64_t) (ch == '1')) << (big_endian ? 63 - k : k);
            i++;
            if (++k == 64) {  /* write complete word and reset */
                store_word(self, i - 64, w, 8);
                w = k = 0;
            }
            continue;
        case '_':
            continue;
        }
        if (Py_UNICODE_ISSPACE(ch))
            continue;

        PyErr_Format(PyExc_ValueError, "expected '0' or '1' (or whitespace "
                     "or underscore), got '%c' (0x%02x)", ch, ch);
        resize(self, nbits);  /* no bits added on error */
        return -1;
    }

    if (k && i > nbits)  /* flush partial word when bits were appended */
        store_word(self, i - k, w, BYTES(k));

    return resize(self, i);  /* in case we ignored characters */
}

static int
extend_dispatch(bitarrayobject *self, PyObject *obj)
{
    PyObject *iter;

    /* dispatch on type */
    if (bitarray_Check(obj))                              /* bitarray */
        return extend_bitarray(self, (bitarrayobject *) obj);

    if (PyUnicode_Check(obj))                       /* Unicode string */
        return extend_unicode01(self, obj);

    if (PySequence_Check(obj))                            /* sequence */
        return extend_sequence(self, obj);

    if (PyIter_Check(obj))                                    /* iter */
        return extend_iter(self, obj);

    /* finally, try to get the iterator of the object */
    if ((iter = PyObject_GetIter(obj))) {
        int res = extend_iter(self, iter);
        Py_DECREF(iter);
        return res;
    }

    PyErr_Format(PyExc_TypeError,
                 "'%s' object is not iterable", Py_TYPE(obj)->tp_name);
    return -1;
}

static PyTypeObject *
import_frozen_type(void)
{
    PyTypeObject *frozen;

    frozen = (PyTypeObject *) bitarray_module_attr("frozenbitarray");
    if (frozen == NULL)
        return NULL;

    /* in case user changes bitarray.frozenbitarray */
    if (!PyType_Check(frozen) || !PyType_IsSubtype(frozen, &Bitarray_Type)) {
        PyErr_SetString(PyExc_TypeError,
                        "frozenbitarray is not a bitarray type");
        Py_DECREF(frozen);
        return NULL;
    }
    return frozen;
}

/* Set readonly member to 1 if self is an instance of frozenbitarray.
   Return PyObject of self.  On error, set exception and return NULL. */
static PyObject *
freeze_if_frozen(bitarrayobject *self)
{
    PyTypeObject *frozen;
    int is_frozen;

    assert(self->ob_exports == 0 && self->buffer == NULL);

    if (Py_TYPE(self) == &Bitarray_Type)  /* shortcut for common case */
        return (PyObject *) self;

    frozen = import_frozen_type();
    if (frozen == NULL)
        return NULL;

    is_frozen = PyObject_IsInstance((PyObject *) self,
                                    (PyObject *) frozen);
    Py_DECREF(frozen);
    if (is_frozen < 0)
        return NULL;

    if (is_frozen) {
        set_padbits(self);
        self->readonly = 1;
    }
    return (PyObject *) self;
}

/**************************************************************************
                     Implementation of bitarray methods
 **************************************************************************/

/*
   All methods which modify the buffer need to raise an exception when the
   buffer is read-only.  This is necessary because the buffer may be imported
   from another object which has a read-only buffer.

   We decided to do this check at the top level here, by adding the
   RAISE_IF_READONLY macro to all methods which modify the buffer.
   We could have done it at the low level (in setbit(), etc.), however as
   many of these functions have no return value we decided to do it here.

   The situation is different from how resize() raises an exception when
   called on an imported buffer.  There, it is easy to raise the exception
   in resize() itself, as there only one function which resizes the buffer,
   and this function (resize()) needs to report failures anyway.
*/

/* raise when buffer is readonly */
#define RAISE_IF_READONLY(self, ret_value)                                  \
    if (((bitarrayobject *) self)->readonly) {                              \
        PyErr_SetString(PyExc_TypeError, "cannot modify read-only memory"); \
        return ret_value;                                                   \
    }

static PyObject *
bitarray_all(bitarrayobject *self)
{
    Py_ssize_t pos;

    Py_BEGIN_CRITICAL_SECTION(self);
    pos = find_bit(self, 0, 0, self->nbits, 0);
    Py_END_CRITICAL_SECTION();

    return PyBool_FromLong(pos == -1);
}

PyDoc_STRVAR(all_doc,
"all() -> bool\n\
\n\
Return `True` when all bits in bitarray are 1.\n\
`a.all()` is a faster version of `all(a)`.");


static PyObject *
bitarray_any(bitarrayobject *self)
{
    Py_ssize_t pos;

    Py_BEGIN_CRITICAL_SECTION(self);
    pos = find_bit(self, 1, 0, self->nbits, 0);
    Py_END_CRITICAL_SECTION();

    return PyBool_FromLong(pos >= 0);
}

PyDoc_STRVAR(any_doc,
"any() -> bool\n\
\n\
Return `True` when any bit in bitarray is 1.\n\
`a.any()` is a faster version of `any(a)`.");


static int
append_lock_held(bitarrayobject *self, int vi)
{
    if (self->nbits == PY_SSIZE_T_MAX) {
        PyErr_Format(PyExc_OverflowError, "cannot append to bitarray of "
                    "length %zd", self->nbits);
        return -1;
    }
    if (resize(self, self->nbits + 1) < 0)
        return -1;

    setbit(self, self->nbits - 1, vi);
    return 0;
}

static PyObject *
bitarray_append(bitarrayobject *self, PyObject *value)
{
    int ret, vi;

    RAISE_IF_READONLY(self, NULL);

    if (!conv_pybit(value, &vi))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    ret = append_lock_held(self, vi);
    Py_END_CRITICAL_SECTION();

    if (ret < 0)
        return NULL;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(append_doc,
"append(item, /)\n\
\n\
Append `item` to the end of the bitarray.");


static PyObject *
bitarray_bytereverse(bitarrayobject *self, PyObject *args)
{
    Py_ssize_t start = 0, stop = PY_SSIZE_T_MAX;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTuple(args, "|nn:bytereverse", &start, &stop))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    if (PySlice_AdjustIndices(Py_SIZE(self), &start, &stop, 1) > 0)
        bytereverse(self->ob_item + start, stop - start);
    Py_END_CRITICAL_SECTION();

    Py_RETURN_NONE;
}

PyDoc_STRVAR(bytereverse_doc,
"bytereverse(start=0, stop=<end of buffer>, /)\n\
\n\
For each byte in byte-range(`start`, `stop`) reverse bits in-place.\n\
The start and stop indices are given in terms of bytes (not bits) and\n\
are interpreted like slice bounds and clipped to the buffer size.\n\
Also note that this method only changes the buffer; it does not change the\n\
bit-endianness of the bitarray object.  Pad bits are left unchanged such\n\
that two consecutive calls will always leave the bitarray unchanged.");


static PyObject *
bitarray_buffer_info(bitarrayobject *self)
{
    PyObject *info, *address, *readonly, *imported, *res = NULL;
    void *ob_item;
    Py_ssize_t nbytes, padbits, allocated;
    int endian, is_readonly, is_imported, exports;

    info = bitarray_module_attr("BufferInfo");
    if (info == NULL)
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    ob_item = self->ob_item;
    nbytes = Py_SIZE(self);
    endian = self->endian;
    padbits = PADBITS(self);
    allocated = self->allocated;
    is_readonly = self->readonly;
    is_imported = self->buffer ? 1 : 0;
    exports = self->ob_exports;
    Py_END_CRITICAL_SECTION();

    address = PyLong_FromVoidPtr(ob_item);
    readonly = PyBool_FromLong(is_readonly);
    imported = PyBool_FromLong(is_imported);
    if (address == NULL || readonly == NULL || imported == NULL)
        goto finish;

    res = PyObject_CallFunction(info, "OnsnnOOi",
                                address, nbytes, ENDIAN_STR(endian), padbits,
                                allocated, readonly, imported, exports);
 finish:
    Py_XDECREF(address);
    Py_XDECREF(readonly);
    Py_XDECREF(imported);
    Py_DECREF(info);
    return res;
}

PyDoc_STRVAR(buffer_info_doc,
"buffer_info() -> BufferInfo\n\
\n\
Return named tuple with following fields:\n\
\n\
0. `address`: memory address of buffer\n\
1. `nbytes`: buffer size (in bytes)\n\
2. `endian`: bit-endianness as a string\n\
3. `padbits`: number of pad bits\n\
4. `alloc`: allocated memory for buffer (in bytes)\n\
5. `readonly`: memory is read-only (bool)\n\
6. `imported`: buffer is imported (bool)\n\
7. `exports`: number of buffer exports");


static PyObject *
bitarray_clear(bitarrayobject *self)
{
    int ret;

    RAISE_IF_READONLY(self, NULL);

    Py_BEGIN_CRITICAL_SECTION(self);
    ret = resize(self, 0);
    Py_END_CRITICAL_SECTION();

    if (ret < 0)
        return NULL;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(clear_doc,
"clear()\n\
\n\
Remove all items from bitarray.");


static PyObject *
bitarray_copy(bitarrayobject *self)
{
    bitarrayobject *res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = bitarray_cp(self);
    Py_END_CRITICAL_SECTION();

    if (res == NULL)
        return NULL;

    return freeze_if_frozen(res);
}

PyDoc_STRVAR(copy_doc,
"copy() -> bitarray\n\
\n\
Return copy of bitarray (with same bit-endianness).");


static PyObject *
bitarray_count(bitarrayobject *self, PyObject *args)
{
    PyObject *sub = Py_None;
    Py_ssize_t start = 0, stop = PY_SSIZE_T_MAX, step = 1;
    Py_ssize_t cnt = 0;

    if (!PyArg_ParseTuple(args, "|Onnn:count",
                          &sub , &start, &stop, &step))
        return NULL;

    if (step == 0) {
        PyErr_SetString(PyExc_ValueError, "step cannot be zero");
        return NULL;
    }

    if (PyIndex_Check(sub) || sub == Py_None) {
        int vi = 1;

        if (PyIndex_Check(sub) && !conv_pybit(sub, &vi))
            return NULL;

        Py_BEGIN_CRITICAL_SECTION(self);
        cnt = count_range(self, start, stop, step, vi);
        Py_END_CRITICAL_SECTION();
        return PyLong_FromSsize_t(cnt);
    }

    if (bitarray_Check(sub)) {   /* sub-bitarray count */
        if (step != 1) {
            PyErr_SetString(PyExc_ValueError,
                            "step must be 1 for sub-bitarray count");
            return NULL;
        }
        Py_BEGIN_CRITICAL_SECTION2(self, sub);
        if (start <= self->nbits) {
            PySlice_AdjustIndices(self->nbits, &start, &stop, 1);
            cnt = count_sub(self, (bitarrayobject *) sub, start, stop);
        }
        Py_END_CRITICAL_SECTION2();
        if (cnt < 0)
            return NULL;
        return PyLong_FromSsize_t(cnt);
    }

    return PyErr_Format(PyExc_TypeError, "sub_bitarray must be bitarray or "
                        "int, not '%s'", Py_TYPE(sub)->tp_name);
}

PyDoc_STRVAR(count_doc,
"count(value=1, start=0, stop=<end>, step=1, /) -> int\n\
\n\
Number of occurrences of `value` bitarray within `[start:stop:step]`.\n\
Optional arguments `start`, `stop` and `step` are interpreted in\n\
slice notation, meaning `a.count(value, start, stop, step)` equals\n\
`a[start:stop:step].count(value)`.\n\
The `value` may also be a sub-bitarray.  In this case non-overlapping\n\
occurrences are counted within `[start:stop]` (`step` must be 1).");


/* Extend self without running arbitrary Python code while self is locked. */
static int
extend_thread_safe(bitarrayobject *self, PyObject *obj)
{
#ifdef Py_GIL_DISABLED
    int res1, res2;
    bitarrayobject *tmp;

    if (bitarray_Check(obj)) {
        Py_BEGIN_CRITICAL_SECTION2(self, obj);
        res1 = extend_bitarray(self, (bitarrayobject *) obj);
        Py_END_CRITICAL_SECTION2();
        return res1;
    }

    /* Build input into a temporary bitarray first, so arbitrary iteration
       and Python conversions happen outside self's critical section. */
    tmp = newbitarrayobject(&Bitarray_Type, 0, self->endian);
    if (tmp == NULL)
        return -1;
    /* Even on failure, tmp may contain successfully consumed prefix bits.
       Append them below to preserve partial-extension behavior. */
    res1 = extend_dispatch(tmp, obj);

    Py_BEGIN_CRITICAL_SECTION(self);
    /* Append accumulated bits to self in one protected operation. */
    res2 = extend_bitarray(self, tmp);
    Py_END_CRITICAL_SECTION();
    Py_DECREF(tmp);
    return (res1 < 0 || res2 < 0) ? -1 : 0;
#else
    return extend_dispatch(self, obj);
#endif
}

static PyObject *
bitarray_extend(bitarrayobject *self, PyObject *obj)
{
    RAISE_IF_READONLY(self, NULL);
    if (extend_thread_safe(self, obj) < 0)
        return NULL;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(extend_doc,
"extend(iterable, /)\n\
\n\
Append items from iterable to the end of the bitarray.\n\
If `iterable` is a (Unicode) string, each `0` and `1` are appended as\n\
bits (ignoring whitespace and underscore).");


static Py_ssize_t
bitarray_fill_lock_held(bitarrayobject *self, Py_ssize_t m)
{
    const Py_ssize_t nbits = self->nbits;
    Py_ssize_t p;

    assert(m > 0);
    assert(self->readonly == 0);

    p = nbits % m;
    if (p)
        p = m - p;

    if (p > PY_SSIZE_T_MAX - nbits) {
        PyErr_SetString(PyExc_OverflowError, "bitarray size overflow");
        return -1;
    }
    if (p > PADBITS(self)) {
        if (resize(self, nbits + p) < 0)
            return -1;
        set_span(self, nbits, nbits + p, 0);
    }
    else if (p) {
        /* Extending into existing pad bits does not require resize().
           Avoiding it allows fill() to work on imported or exported buffers
           when the buffer size remains unchanged. */
        set_padbits(self);
        self->nbits += p;
    }
    return p;
}

static PyObject *
bitarray_fill(bitarrayobject *self, PyObject *args)
{
    Py_ssize_t m = 8, p;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTuple(args, "|n:fill", &m))
        return NULL;
    if (m <= 0) {
        PyErr_SetString(PyExc_ValueError, "m must be a positive integer");
        return NULL;
    }

    Py_BEGIN_CRITICAL_SECTION(self);
    p = bitarray_fill_lock_held(self, m);
    Py_END_CRITICAL_SECTION();

    if (p < 0)
        return NULL;
    return PyLong_FromSsize_t(p);
}

PyDoc_STRVAR(fill_doc,
"fill(m=8, /) -> int\n\
\n\
Add zeros to the end of the bitarray, such that the length will be\n\
a multiple of the positive integer `m`, and return the number of bits\n\
added (in `range(m)`).");


static PyObject *
bitarray_find(bitarrayobject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"", "", "", "right", NULL};
    Py_ssize_t start = 0, stop = PY_SSIZE_T_MAX, pos = -1;
    int right = 0;
    PyObject *sub;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|nni", kwlist,
                                     &sub, &start, &stop, &right))
        return NULL;

    if (PyIndex_Check(sub)) {
        int vi;

        if (!conv_pybit(sub, &vi))
            return NULL;

        Py_BEGIN_CRITICAL_SECTION(self);
        PySlice_AdjustIndices(self->nbits, &start, &stop, 1);
        pos = find_bit(self, vi, start, stop, right);
        Py_END_CRITICAL_SECTION();
        return PyLong_FromSsize_t(pos);
    }

    if (bitarray_Check(sub)) {   /* find sub-bitarray */
        findstate *state = NULL;

        Py_BEGIN_CRITICAL_SECTION2(self, sub);
        if (start <= self->nbits) {
            PySlice_AdjustIndices(self->nbits, &start, &stop, 1);
            pos = find_sub(self, (bitarrayobject *) sub,
                           start, stop, right, &state);
        }
        Py_END_CRITICAL_SECTION2();
        PyMem_Free(state);
        if (pos == -2)
            return NULL;
        return PyLong_FromSsize_t(pos);
    }

    return PyErr_Format(PyExc_TypeError, "sub_bitarray must be bitarray or "
                        "int, not '%s'", Py_TYPE(sub)->tp_name);
}

PyDoc_STRVAR(find_doc,
"find(sub_bitarray, start=0, stop=<end>, /, right=False) -> int\n\
\n\
Return lowest (or rightmost when `right=True`) index where sub_bitarray\n\
is found, such that sub_bitarray is contained within `[start:stop]`.\n\
Return -1 when sub_bitarray is not found.");


static PyObject *
bitarray_index(bitarrayobject *self, PyObject *args, PyObject *kwds)
{
    PyObject *res;

    res = bitarray_find(self, args, kwds);
    if (res == NULL)
        return NULL;

    assert(PyLong_Check(res));
    if (PyLong_AsSsize_t(res) < 0) {
        Py_DECREF(res);
        return PyErr_Format(PyExc_ValueError, "%A not in bitarray",
                            PyTuple_GET_ITEM(args, 0));
    }
    return res;
}

PyDoc_STRVAR(index_doc,
"index(sub_bitarray, start=0, stop=<end>, /, right=False) -> int\n\
\n\
Return lowest (or rightmost when `right=True`) index where sub_bitarray\n\
is found, such that sub_bitarray is contained within `[start:stop]`.\n\
Raises `ValueError` when sub_bitarray is not present.");


static int
insert_lock_held(bitarrayobject *self, Py_ssize_t i, int vi)
{
    const Py_ssize_t n = self->nbits;

    if (i < 0) {
        i += n;
        if (i < 0)
            i = 0;
    }
    if (i > n)
        i = n;

    if (insert_n(self, i, 1) < 0)
        return -1;

    setbit(self, i, vi);
    return 0;
}

static PyObject *
bitarray_insert(bitarrayobject *self, PyObject *args)
{
    Py_ssize_t i;
    int vi, ret;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTuple(args, "nO&:insert", &i, conv_pybit, &vi))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    ret = insert_lock_held(self, i, vi);
    Py_END_CRITICAL_SECTION();

    if (ret < 0)
        return NULL;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(insert_doc,
"insert(index, value, /)\n\
\n\
Insert `value` into bitarray before `index`.");


static PyObject *
bitarray_invert(bitarrayobject *self, PyObject *args)
{
    PyObject *arg = Py_None;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTuple(args, "|O:invert", &arg))
        return NULL;

    if (PyIndex_Check(arg)) {
        Py_ssize_t i;
        int ret;

        i = PyNumber_AsSsize_t(arg, NULL);
        if (i == -1 && PyErr_Occurred())
            return NULL;

        Py_BEGIN_CRITICAL_SECTION(self);
        ret = invert_index(self, i);
        Py_END_CRITICAL_SECTION();

        if (ret < 0)
            return NULL;
    }
    else if (PySlice_Check(arg)) {
        Py_ssize_t start, stop, step;

        if (PySlice_Unpack(arg, &start, &stop, &step) < 0)
            return NULL;

        Py_BEGIN_CRITICAL_SECTION(self);
        invert_range(self, start, stop, step);
        Py_END_CRITICAL_SECTION();
    }
    else if (arg == Py_None) {
        Py_BEGIN_CRITICAL_SECTION(self);
        invert_span(self, 0, self->nbits);
        Py_END_CRITICAL_SECTION();
    }
    else {
        return PyErr_Format(PyExc_TypeError,
                            "index expected, not '%s' object",
                            Py_TYPE(arg)->tp_name);
    }
    Py_RETURN_NONE;
}

PyDoc_STRVAR(invert_doc,
"invert(index=<all bits>, /)\n\
\n\
Invert bits in-place.  When `index` is omitted, invert all bits.\n\
When `index` is an integer, invert the single bit at index.\n\
When `index` is a slice, invert the selected bits.");


static PyObject *
bitarray_reduce(bitarrayobject *self)
{
    PyObject *reconstructor;
    PyObject *dict, *bytes, *res;
    int padbits;

    reconstructor = bitarray_module_attr("_bitarray_reconstructor");
    if (reconstructor == NULL)
        return NULL;

    dict = PyObject_GetAttrString((PyObject *) self, "__dict__");
    if (dict == NULL) {
        PyErr_Clear();
        dict = Py_None;
        Py_INCREF(dict);
    }

    Py_BEGIN_CRITICAL_SECTION(self);
    set_padbits(self);
    padbits = (int) PADBITS(self);
    bytes = PyBytes_FromStringAndSize(self->ob_item, Py_SIZE(self));
    Py_END_CRITICAL_SECTION();

    if (bytes == NULL) {
        Py_DECREF(dict);
        Py_DECREF(reconstructor);
        return NULL;
    }

    res = Py_BuildValue("O(OOsii)O", reconstructor, Py_TYPE(self), bytes,
                        ENDIAN_STR(self->endian), padbits,
                        self->readonly, dict);
    Py_DECREF(dict);
    Py_DECREF(reconstructor);
    Py_DECREF(bytes);
    return res;
}

PyDoc_STRVAR(reduce_doc, "Internal. Used for pickling support.");


static PyObject *
repr_lock_held(bitarrayobject *self)
{
    PyObject *res;
    Py_ssize_t nbits, strsize;
    char *str;

    nbits = self->nbits;

    if (nbits == 0)
        return PyUnicode_FromString("bitarray()");

    if (nbits > PY_SSIZE_T_MAX - 12) {
        PyErr_SetString(PyExc_OverflowError, "representation too large");
        return NULL;
    }

    strsize = nbits + 12;  /* 12 is length of "bitarray('')" */
    str = PyMem_New(char, strsize);
    if (str == NULL)
        return PyErr_NoMemory();

    strcpy(str, "bitarray('");  /* has length 10 */
    unpack_bits(self, str + 10, '0', '1');
    str[strsize - 2] = '\'';
    str[strsize - 1] = ')';
    /* we know the string length beforehand - not null-terminated */
    res = PyUnicode_FromStringAndSize(str, strsize);
    PyMem_Free((void *) str);
    return res;
}

static PyObject *
bitarray_repr(bitarrayobject *self)
{
    PyObject *res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = repr_lock_held(self);
    Py_END_CRITICAL_SECTION();

    return res;
}


static void
reverse_lock_held(bitarrayobject *self)
{
    const Py_ssize_t nbits = self->nbits;
    const Py_ssize_t p = PADBITS(self);  /* number of pad bits */
    char *buff = self->ob_item;

    swap_bytes(buff, Py_SIZE(self));
    bytereverse(buff, Py_SIZE(self));

    if (p) {
        /* Remove the p pad bits at the end of the original bitarray that
           are now the leading p bits. */

        const char tail = buff[Py_SIZE(self) - 1];
        /* number of bits that remain after shifting left by p positions */
        const Py_ssize_t n = Py_MAX(0, nbits - p);
        Py_ssize_t i;

        if (n)
            copy_n(self, 0, self, p, n);

        /* Copy source bits beyond the logical length from saved tail. */
        for (i = n; i < nbits; i++)
            setbit(self, i, tail & BITMASK(self, i + p));
    }
}

static PyObject *
bitarray_reverse(bitarrayobject *self)
{
    RAISE_IF_READONLY(self, NULL);

    Py_BEGIN_CRITICAL_SECTION(self);
    reverse_lock_held(self);
    Py_END_CRITICAL_SECTION();

    Py_RETURN_NONE;
}

PyDoc_STRVAR(reverse_doc,
"reverse()\n\
\n\
Reverse all bits in bitarray (in-place).");


static PyObject *
bitarray_setall(bitarrayobject *self, PyObject *value)
{
    int vi;

    RAISE_IF_READONLY(self, NULL);
    if (!conv_pybit(value, &vi))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    if (self->nbits)
        memset(self->ob_item, vi ? 0xff : 0x00, (size_t) Py_SIZE(self));
    Py_END_CRITICAL_SECTION();

    Py_RETURN_NONE;
}

PyDoc_STRVAR(setall_doc,
"setall(value, /)\n\
\n\
Set all elements in bitarray to `value`.\n\
Note that `a.setall(value)` is equivalent to `a[:] = value`.");


static void
sort_lock_held(bitarrayobject *self, int reverse)
{
    Py_ssize_t nbits = self->nbits, cnt1;

    cnt1 = count_span(self, 0, nbits);
    if (reverse) {
        set_span(self, 0, cnt1, 1);
        set_span(self, cnt1, nbits, 0);
    }
    else {
        Py_ssize_t cnt0 = nbits - cnt1;
        set_span(self, 0, cnt0, 0);
        set_span(self, cnt0, nbits, 1);
    }
}

static PyObject *
bitarray_sort(bitarrayobject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"reverse", NULL};
    int reverse = 0;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|i:sort", kwlist, &reverse))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    sort_lock_held(self, reverse);
    Py_END_CRITICAL_SECTION();

    Py_RETURN_NONE;
}

PyDoc_STRVAR(sort_doc,
"sort(reverse=False)\n\
\n\
Sort all bits in bitarray (in-place).");


static PyObject *
tolist_lock_held(bitarrayobject *self, PyObject *zero, PyObject *one)
{
    PyObject *list;
    Py_ssize_t nbits = self->nbits, i;

    list = PyList_New(nbits);
    if (list == NULL)
        return NULL;

    for (i = 0; i < nbits; i++)
        PyList_SET_ITEM(list, i, Py_NewRef(getbit(self, i) ? one : zero));

    return list;
}

static PyObject *
bitarray_tolist(bitarrayobject *self)
{
    PyObject *zero = PyLong_FromLong(0);
    PyObject *one = PyLong_FromLong(1);
    PyObject *res = NULL;

    if (zero == NULL || one == NULL)
        goto done;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = tolist_lock_held(self, zero, one);
    Py_END_CRITICAL_SECTION();

 done:
    Py_XDECREF(zero);
    Py_XDECREF(one);
    return res;
}

PyDoc_STRVAR(tolist_doc,
"tolist() -> list\n\
\n\
Return bitarray as list of integers.\n\
`a.tolist()` equals `list(a)`.");


static int
frombytes_lock_held(bitarrayobject *self, const Py_buffer *view)
{
    const Py_ssize_t nbytes = Py_SIZE(self);
    const int padbits = PADBITS(self);
    Py_ssize_t new_nbits;

    if (view->len > PY_SSIZE_T_MAX - nbytes) {
        PyErr_Format(PyExc_OverflowError, "cannot extend bitarray of length "
                     "%zd with %zd bytes", self->nbits, view->len);
        return -1;
    }
    new_nbits = bytes2bits(nbytes + view->len, 0);
    if (new_nbits < 0)
        return -1;

    if (resize(self, new_nbits) < 0)
        return -1;

    if (view->len)
        memcpy(self->ob_item + nbytes, (char *) view->buf, (size_t) view->len);

    /* remove pad bits starting at previous bit length */
    return delete_n(self, 8 * nbytes - padbits, padbits);
}

static PyObject *
bitarray_frombytes(bitarrayobject *self, PyObject *buffer)
{
    Py_buffer view;
    int ret;

    RAISE_IF_READONLY(self, NULL);
    if (PyObject_GetBuffer(buffer, &view, PyBUF_SIMPLE) < 0)
        return NULL;

    Py_BEGIN_CRITICAL_SECTION2(self, view.obj);
    ret = frombytes_lock_held(self, &view);
    Py_END_CRITICAL_SECTION2();

    PyBuffer_Release(&view);

    if (ret < 0)
        return NULL;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(frombytes_doc,
"frombytes(bytes, /)\n\
\n\
Extend bitarray with raw bytes from a bytes-like object.\n\
Each added byte will add eight bits to the bitarray.");


static PyObject *
bitarray_tobytes(bitarrayobject *self)
{
    PyObject *res;

    Py_BEGIN_CRITICAL_SECTION(self);
    set_padbits(self);
    res = PyBytes_FromStringAndSize(self->ob_item, Py_SIZE(self));
    Py_END_CRITICAL_SECTION();

    return res;
}

PyDoc_STRVAR(tobytes_doc,
"tobytes() -> bytes\n\
\n\
Return the bitarray buffer (pad bits are set to zero).\n\
`a.tobytes()` is equivalent to `bytes(a)`");


/* Extend self with bytes from f.read(n).  Return number of bytes actually
   read and extended, or -1 on failure (after setting exception). */
static Py_ssize_t
extend_fread(bitarrayobject *self, PyObject *f, Py_ssize_t n)
{
    PyObject *bytes, *ret;
    Py_ssize_t res;             /* result (size or -1) */

    bytes = PyObject_CallMethod(f, "read", "n", n);
    if (bytes == NULL)
        return -1;
    if (!PyBytes_Check(bytes)) {
        PyErr_Format(PyExc_TypeError, ".read() did not return 'bytes', "
                     "got '%s'", Py_TYPE(bytes)->tp_name);
        Py_DECREF(bytes);
        return -1;
    }
    res = PyBytes_GET_SIZE(bytes);
    if (res < 0 || res > n) {
        PyErr_Format(PyExc_ValueError, "expected no more than %zd bytes "
                     "from .read(), got %zd", n, res);
        Py_DECREF(bytes);
        return -1;
    }
    ret = bitarray_frombytes(self, bytes);
    Py_DECREF(bytes);
    if (ret == NULL)
        return -1;

    Py_DECREF(ret);
    return res;
}

static PyObject *
bitarray_fromfile(bitarrayobject *self, PyObject *args)
{
    PyObject *f;
    Py_ssize_t nread = 0, n = -1;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTuple(args, "O|n:fromfile", &f, &n))
        return NULL;

    if (n < 0)  /* read till EOF */
        n = PY_SSIZE_T_MAX;

    while (nread < n) {
        Py_ssize_t nblock = Py_MIN(n - nread, BLOCKSIZE), size;

        size = extend_fread(self, f, nblock);
        if (size < 0)
            return NULL;

        nread += size;
        assert(size <= nblock && nread <= n);

        if (size < nblock) {
            if (n == PY_SSIZE_T_MAX)  /* read till EOF */
                break;
            PyErr_SetString(PyExc_EOFError, "not enough bytes to read");
            return NULL;
        }
    }
    Py_RETURN_NONE;
}

PyDoc_STRVAR(fromfile_doc,
"fromfile(f, n=-1, /)\n\
\n\
Extend bitarray with up to `n` bytes read from file object `f` (or any\n\
other binary stream that supports a `.read()` method, e.g. `io.BytesIO`).\n\
Each read byte will add eight bits to the bitarray.  When `n` is omitted\n\
or negative, reads and extends all data until EOF.\n\
When `n` is non-negative but exceeds the available data, `EOFError` is\n\
raised.  However, the available data is still read and extended.");


static int
write_block(PyObject *f, PyObject *block)
{
    Py_ssize_t size, nwritten;
    PyObject *ret;

    assert(PyBytes_Check(block));

    ret = PyObject_CallMethod(f, "write", "O", block);
    if (ret == NULL)
        return -1;

    nwritten = PyLong_AsSsize_t(ret);
    Py_DECREF(ret);
    if (nwritten == -1 && PyErr_Occurred())
        return -1;

    size = PyBytes_GET_SIZE(block);
    if (nwritten != size) {
        PyErr_Format(PyExc_ValueError, "expected to write %zd bytes, "
                     "got %zd", size, nwritten);
        return -1;
    }
    return 0;
}

static PyObject *
bitarray_tofile(bitarrayobject *self, PyObject *f)
{
    Py_ssize_t nbits, nbytes, offset;

    Py_BEGIN_CRITICAL_SECTION(self);
    nbits = self->nbits;
    nbytes = Py_SIZE(self);
    set_padbits(self);
    Py_END_CRITICAL_SECTION();

    for (offset = 0; offset < nbytes; offset += BLOCKSIZE) {
        Py_ssize_t size = Py_MIN(nbytes - offset, BLOCKSIZE);
        PyObject *block;
        int err = 1;

        assert(size > 0);

        /* allocate before locking self - block object will stay private */
        block = PyBytes_FromStringAndSize(NULL, size);
        if (block == NULL)
            return NULL;

        Py_BEGIN_CRITICAL_SECTION(self);
        if (self->nbits == nbits) {
            memcpy(PyBytes_AS_STRING(block),
                   self->ob_item + offset, (size_t) size);
            err = 0;
        }
        Py_END_CRITICAL_SECTION();

        if (err) {
            Py_DECREF(block);
            PyErr_SetString(PyExc_RuntimeError,
                            "bitarray changed size during .tofile()");
            return NULL;
        }

        if (write_block(f, block) < 0) {
            Py_DECREF(block);
            return NULL;
        }
        Py_DECREF(block);
    }

    Py_RETURN_NONE;
}

PyDoc_STRVAR(tofile_doc,
"tofile(f, /)\n\
\n\
Write bitarray buffer to file object `f`.");


static PyObject *
to01_lock_held(bitarrayobject *self, Py_ssize_t group, const char *sep)
{
    PyObject *res;
    Py_ssize_t strsize, nbits = self->nbits, i;
    size_t nsep, j;
    char *str;

    strsize = strsize_with_sep(nbits, group, sep, &nsep);
    if (strsize < 0)
        return NULL;

    str = PyMem_New(char, strsize);
    if (str == NULL)
        return PyErr_NoMemory();

    if (nsep == 0) {
        unpack_bits(self, str, '0', '1');
    }
    else {
        for (i = j = 0; i < nbits; i++) {
            if (i && i % group == 0) {
                memcpy(str + j, sep, nsep);
                j += nsep;
            }
            str[j++] = getbit(self, i) + '0';
        }
        assert(j == (size_t) strsize);
    }

    res = PyUnicode_FromStringAndSize(str, strsize);
    PyMem_Free((void *) str);
    return res;
}

static PyObject *
bitarray_to01(bitarrayobject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"group", "sep", NULL};
    Py_ssize_t group = 0;
    PyObject *res;
    char *sep = " ";

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|ns:to01", kwlist,
                                     &group, &sep))
        return NULL;

    if (group < 0)
        return PyErr_Format(PyExc_ValueError, "non-negative integer "
                            "expected, got: %zd", group);

    Py_BEGIN_CRITICAL_SECTION(self);
    res = to01_lock_held(self, group, sep);
    Py_END_CRITICAL_SECTION();

    return res;
}

PyDoc_STRVAR(to01_doc,
"to01(group=0, sep=' ') -> str\n\
\n\
Return bitarray as (Unicode) string of `0`s and `1`s.\n\
The bits are grouped into `group` bits (default is no grouping).\n\
When grouped, the string `sep` is inserted between groups\n\
of `group` characters, default is a space.");


static PyObject *
bitarray_unpack(bitarrayobject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"zero", "one", NULL};
    PyObject *res;
    char zero = 0x00, one = 0x01;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|cc:unpack", kwlist,
                                     &zero, &one))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = PyBytes_FromStringAndSize(NULL, self->nbits);
    if (res)
        unpack_bits(self, PyBytes_AS_STRING(res), zero, one);
    Py_END_CRITICAL_SECTION();

    return res;
}

PyDoc_STRVAR(unpack_doc,
"unpack(zero=b'\\x00', one=b'\\x01') -> bytes\n\
\n\
Return bytes that contain one byte for each bit in the bitarray,\n\
using the specified mapping.");


static int
pack_lock_held(bitarrayobject *self, Py_buffer view)
{
    const int big_endian = IS_BE(self);
    const char *src = view.buf;
    const Py_ssize_t nbits = self->nbits;
    uint64_t w;          /* bit accumulator */
    int k = nbits % 64;  /* number of bits in current output word */
    Py_ssize_t i;

    if (view.len > PY_SSIZE_T_MAX - nbits) {
        PyErr_Format(PyExc_OverflowError, "cannot extend bitarray of length "
                     "%zd with %zd bits", nbits, view.len);
        return -1;
    }

    /* preserve existing bits in an initial partial word */
    w = zlw(self);
    if (big_endian != PY_BIG_ENDIAN)
        w = swap_uint64_bytes(w);

    if (resize(self, nbits + view.len) < 0)
        return -1;

    for (i = 0; i < view.len; i++) {
        w |= ((uint64_t) (src[i] != 0)) << (big_endian ? 63 - k : k);
        if (++k == 64) {  /* write complete word and reset */
            store_word(self, nbits + i + 1 - 64, w, 8);
            w = k = 0;
        }
    }

    if (k && view.len)  /* flush partial word when bits were appended */
        store_word(self, nbits + view.len - k, w, BYTES(k));

    return 0;
}

static PyObject *
bitarray_pack(bitarrayobject *self, PyObject *buffer)
{
    Py_buffer view;
    int ret;

    RAISE_IF_READONLY(self, NULL);
    if (PyObject_GetBuffer(buffer, &view, PyBUF_SIMPLE) < 0)
        return NULL;

    Py_BEGIN_CRITICAL_SECTION2(self, view.obj);
    ret = pack_lock_held(self, view);
    Py_END_CRITICAL_SECTION2();

    PyBuffer_Release(&view);
    if (ret < 0)
        return NULL;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(pack_doc,
"pack(bytes, /)\n\
\n\
Extend bitarray from a bytes-like object, where each byte corresponds\n\
to a single bit.  The byte `b'\\x00'` maps to bit 0 and all other bytes\n\
map to bit 1.");


/* Pop and return bit 0 or 1 while self is locked; return -1 on error. */
static int
pop_lock_held(bitarrayobject *self, Py_ssize_t i)
{
    Py_ssize_t n = self->nbits;
    int vi;

    if (n == 0) {
        /* special case -- most common failure cause */
        PyErr_SetString(PyExc_IndexError, "pop from empty bitarray");
        return -1;
    }

    if (i < 0)
        i += n;

    if (i < 0 || i >= n) {
        PyErr_SetString(PyExc_IndexError, "pop index out of range");
        return -1;
    }

    vi = getbit(self, i);
    if (delete_n(self, i, 1) < 0)
        return -1;

    return vi;
}

static PyObject *
bitarray_pop(bitarrayobject *self, PyObject *args)
{
    Py_ssize_t i = -1;
    int vi;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTuple(args, "|n:pop", &i))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    vi = pop_lock_held(self, i);
    Py_END_CRITICAL_SECTION();

    if (vi < 0)
        return NULL;
    return PyLong_FromLong(vi);
}

PyDoc_STRVAR(pop_doc,
"pop(index=-1, /) -> item\n\
\n\
Remove and return item at `index` (default last).\n\
Raises `IndexError` if index is out of range.");


static PyObject *
bitarray_remove(bitarrayobject *self, PyObject *value)
{
    Py_ssize_t i;
    int ret = -1, vi;

    RAISE_IF_READONLY(self, NULL);
    if (!conv_pybit(value, &vi))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    i = find_bit(self, vi, 0, self->nbits, 0);
    if (i < 0) {
        PyErr_Format(PyExc_ValueError, "%d not in bitarray", vi);
    }
    else {
        ret = delete_n(self, i, 1);
    }
    Py_END_CRITICAL_SECTION();

    if (ret < 0)
        return NULL;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(remove_doc,
"remove(value, /)\n\
\n\
Remove the first occurrence of `value`.\n\
Raises `ValueError` if value is not present.");


static int
rotate_lock_held(bitarrayobject *self, Py_ssize_t k)
{
    const Py_ssize_t n = self->nbits;
    bitarrayobject *tmp;

    if (n < 2)
        return 0;

    k %= n;  /* C remainder may be negative, as it preserves the sign of k */
    if (k < 0)
        k += n;  /* make it equivalent to Python's k %= n */
    if (k == 0)
        return 0;

    assert(0 < k && k < n);

    /* temporary bitarray to store head or tail (whichever is smaller) */
    tmp = newbitarrayobject(&Bitarray_Type, Py_MIN(k, n - k), self->endian);
    if (tmp == NULL)
        return -1;

    assert(tmp->nbits <= n / 2);  /* at most half size */
    if (tmp->nbits == k) {  /* tail is smaller */
        copy_n(tmp, 0, self, n - k, k);   /* save tail */
        copy_n(self, k, self, 0, n - k);  /* shift array right by k */
        copy_n(self, 0, tmp, 0, k);       /* copy stored tail at front */
    }
    else {                  /* head is smaller */
        assert(tmp->nbits == n - k);
        copy_n(tmp, 0, self, 0, n - k);   /* save head */
        copy_n(self, 0, self, n - k, k);  /* shift array left by n-k */
        copy_n(self, k, tmp, 0, n - k);   /* copy stored head at end */
    }

    /* tmp is a private exact bitarray; deallocation cannot run Python */
    Py_DECREF(tmp);

    return 0;
}

static PyObject *
bitarray_rotate(bitarrayobject *self, PyObject *args)
{
    Py_ssize_t k = 1;
    int ret;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTuple(args, "|n:rotate", &k))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    ret = rotate_lock_held(self, k);
    Py_END_CRITICAL_SECTION();

    if (ret < 0)
        return NULL;
    Py_RETURN_NONE;
}

PyDoc_STRVAR(rotate_doc,
"rotate(k=1, /)\n\
\n\
Rotate bitarray in-place by `k` positions.\n\
Positive `k` rotates right, negative `k` rotates left.");


static PyObject *
bitarray_sizeof(bitarrayobject *self)
{
    Py_ssize_t res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = sizeof(bitarrayobject) + self->allocated;
    if (self->buffer)
        res += sizeof(Py_buffer);
    Py_END_CRITICAL_SECTION();

    return PyLong_FromSsize_t(res);
}

PyDoc_STRVAR(sizeof_doc, "Return size of bitarray object in bytes.");


/* private method - called only when frozenbitarray is initialized to
   disallow memoryviews to change the buffer */
static PyObject *
bitarray_freeze(bitarrayobject *self)
{
    if (self->buffer) {
        assert(self->buffer->readonly == self->readonly);
        if (self->readonly == 0) {
            PyErr_SetString(PyExc_TypeError, "cannot import writable "
                            "buffer into frozenbitarray");
            return NULL;
        }
    }
    set_padbits(self);
    self->readonly = 1;
    Py_RETURN_NONE;
}

/* private method - release imported buffer and clear bitarray */
static PyObject *
bitarray_release(bitarrayobject *self)
{
    Py_buffer *buffer = NULL;
    int error = 0;

    Py_BEGIN_CRITICAL_SECTION(self);
    if (self->buffer) {
        if (self->ob_exports > 0) {
            PyErr_SetString(PyExc_BufferError, "cannot release imported "
                            "buffer when also exporting buffers");
            error = 1;
        }
        else {
            buffer = self->buffer;
            self->buffer = NULL;
            self->ob_item = NULL;
            Py_SET_SIZE(self, 0);
            self->allocated = 0;
            self->nbits = 0;
        }
    }
    Py_END_CRITICAL_SECTION();

    if (error)
        return NULL;
    if (buffer) {
        PyBuffer_Release(buffer);
        PyMem_Free(buffer);
    }
    Py_RETURN_NONE;
}

/* -------- bitarray methods exposed in debug mode for testing ---------- */

#ifndef NDEBUG

static PyObject *
bitarray_shift_r8(bitarrayobject *self, PyObject *args)
{
    Py_ssize_t a, b;
    int n;

    if (!PyArg_ParseTuple(args, "nni", &a, &b, &n))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    shift_r8(self, a, b, n);
    Py_END_CRITICAL_SECTION();

    Py_RETURN_NONE;
}

static PyObject *
bitarray_copy_n(bitarrayobject *self, PyObject *args)
{
    PyObject *other;
    Py_ssize_t a, b, n;

    if (!PyArg_ParseTuple(args, "nO!nn", &a, &Bitarray_Type, &other, &b, &n))
        return NULL;

    Py_BEGIN_CRITICAL_SECTION2(self, other);
    copy_n(self, a, (bitarrayobject *) other, b, n);
    Py_END_CRITICAL_SECTION2();

    Py_RETURN_NONE;
}

static PyObject *
bitarray_overlap(bitarrayobject *self, PyObject *other)
{
    int res;

    assert(bitarray_Check(other));

    Py_BEGIN_CRITICAL_SECTION2(self, other);
    res = buffers_overlap(self, (bitarrayobject *) other);
    Py_END_CRITICAL_SECTION2();

    return PyBool_FromLong(res);
}

#endif  /* NDEBUG */

/* ---------------------- bitarray getset members ---------------------- */

static PyObject *
bitarray_get_endian(bitarrayobject *self, void *Py_UNUSED(ignored))
{
    /* .endian is immutable - no need to lock */
    return PyUnicode_FromString(ENDIAN_STR(self->endian));
}

static PyObject *
bitarray_get_nbytes(bitarrayobject *self, void *Py_UNUSED(ignored))
{
    Py_ssize_t nbytes;

    Py_BEGIN_CRITICAL_SECTION(self);
    nbytes = Py_SIZE(self);
    Py_END_CRITICAL_SECTION();

    return PyLong_FromSsize_t(nbytes);
}

static PyObject *
bitarray_get_padbits(bitarrayobject *self, void *Py_UNUSED(ignored))
{
    Py_ssize_t padbits;

    Py_BEGIN_CRITICAL_SECTION(self);
    padbits = PADBITS(self);
    Py_END_CRITICAL_SECTION();

    return PyLong_FromSsize_t(padbits);
}

static PyObject *
bitarray_get_readonly(bitarrayobject *self, void *Py_UNUSED(ignored))
{
    /* .readonly is immutable (except for ._freeze()) - no need to lock */
    return PyBool_FromLong(self->readonly);
}

static PyGetSetDef bitarray_getset[] = {
    {"endian",      (getter) bitarray_get_endian,       NULL,
     PyDoc_STR("bit-endianness as Unicode string")},
    {"nbytes",      (getter) bitarray_get_nbytes,       NULL,
     PyDoc_STR("buffer size in bytes")},
    {"padbits",     (getter) bitarray_get_padbits,      NULL,
     PyDoc_STR("number of pad bits")},
    {"readonly",    (getter) bitarray_get_readonly,     NULL,
     PyDoc_STR("bool indicating whether buffer is read-only")},
    {NULL, NULL, NULL, NULL}
};

/* ----------------------- bitarray_as_sequence ------------------------ */

static Py_ssize_t
bitarray_len(bitarrayobject *self)
{
    Py_ssize_t res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = self->nbits;
    Py_END_CRITICAL_SECTION();

    return res;
}

static PyObject *
bitarray_concat(bitarrayobject *self, PyObject *other)
{
    bitarrayobject *res;
    int ret;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = bitarray_cp(self);
    Py_END_CRITICAL_SECTION();

    if (res == NULL)
        return NULL;

    if (bitarray_Check(other)) {
        Py_BEGIN_CRITICAL_SECTION(other);
        ret = extend_bitarray(res, (bitarrayobject *) other);
        Py_END_CRITICAL_SECTION();
    }
    else {
        ret = extend_dispatch(res, other);
    }

    if (ret < 0) {
        Py_DECREF(res);
        return NULL;
    }
    return freeze_if_frozen(res);
}

static PyObject *
bitarray_repeat(bitarrayobject *self, Py_ssize_t n)
{
    bitarrayobject *res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = bitarray_cp(self);
    Py_END_CRITICAL_SECTION();

    if (res == NULL)
        return NULL;

    if (repeat(res, n) < 0) {
        Py_DECREF(res);
        return NULL;
    }
    return freeze_if_frozen(res);
}

static PyObject *
bitarray_item_lock_held(bitarrayobject *self, Py_ssize_t i)
{
    if (i < 0 || i >= self->nbits) {
        PyErr_SetString(PyExc_IndexError, "bitarray index out of range");
        return NULL;
    }
    return PyLong_FromLong(getbit(self, i));
}

static PyObject *
bitarray_item(bitarrayobject *self, Py_ssize_t i)
{
    PyObject *res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = bitarray_item_lock_held(self, i);
    Py_END_CRITICAL_SECTION();

    return res;
}

/* vi is 0 or 1 for assignment, and 2 for deletion. */
static int
bitarray_ass_item_lock_held(bitarrayobject *self, Py_ssize_t i, int vi)
{
    assert(0 <= vi && vi <= 2);

    if (i < 0 || i >= self->nbits) {
        PyErr_SetString(PyExc_IndexError,
                        "bitarray assignment index out of range");
        return -1;
    }

    if (vi == 2) {
        return delete_n(self, i, 1);
    }

    setbit(self, i, vi);
    return 0;
}

static int
bitarray_ass_item(bitarrayobject *self, Py_ssize_t i, PyObject *value)
{
    int vi, res;

    RAISE_IF_READONLY(self, -1);

    if (value == NULL)
        vi = 2;  /* delete item */
    else if (!conv_pybit(value, &vi))
        return -1;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = bitarray_ass_item_lock_held(self, i, vi);
    Py_END_CRITICAL_SECTION();

    return res;
}

/* return 1 if value (which can be an int or bitarray) is in self,
   0 otherwise, and -1 on error */
static int
bitarray_contains(bitarrayobject *self, PyObject *value)
{
    Py_ssize_t pos;

    if (PyIndex_Check(value)) {
        int vi;

        if (!conv_pybit(value, &vi))
            return -1;

        Py_BEGIN_CRITICAL_SECTION(self);
        pos = find_bit(self, vi, 0, self->nbits, 0);
        Py_END_CRITICAL_SECTION();
    }
    else if (bitarray_Check(value)) {
        findstate *state = NULL;

        Py_BEGIN_CRITICAL_SECTION2(self, value);
        pos = find_sub(self, (bitarrayobject *) value,
                       0, self->nbits, 0, &state);
        Py_END_CRITICAL_SECTION2();
        PyMem_Free(state);
        if (pos == -2)
            return -1;
    }
    else {
        PyErr_Format(PyExc_TypeError, "sub_bitarray must be bitarray or "
                     "int, not '%s'", Py_TYPE(value)->tp_name);
        return -1;
    }
    return pos >= 0;
}

static PyObject *
bitarray_inplace_concat(bitarrayobject *self, PyObject *other)
{
    RAISE_IF_READONLY(self, NULL);
    if (extend_thread_safe(self, other) < 0)
        return NULL;
    Py_INCREF(self);
    return (PyObject *) self;
}

static PyObject *
bitarray_inplace_repeat(bitarrayobject *self, Py_ssize_t n)
{
    int ret;

    RAISE_IF_READONLY(self, NULL);
    Py_BEGIN_CRITICAL_SECTION(self);
    ret = repeat(self, n);
    Py_END_CRITICAL_SECTION();

    if (ret < 0)
        return NULL;
    Py_INCREF(self);
    return (PyObject *) self;
}

static PySequenceMethods bitarray_as_sequence = {
    (lenfunc) bitarray_len,                     /* sq_length */
    (binaryfunc) bitarray_concat,               /* sq_concat */
    (ssizeargfunc) bitarray_repeat,             /* sq_repeat */
    (ssizeargfunc) bitarray_item,               /* sq_item */
    0,                                          /* sq_slice */
    (ssizeobjargproc) bitarray_ass_item,        /* sq_ass_item */
    0,                                          /* sq_ass_slice */
    (objobjproc) bitarray_contains,             /* sq_contains */
    (binaryfunc) bitarray_inplace_concat,       /* sq_inplace_concat */
    (ssizeargfunc) bitarray_inplace_repeat,     /* sq_inplace_repeat */
};

/* ----------------------- bitarray_as_mapping ------------------------- */

/* return new bitarray with item in self, specified by slice indices */
static PyObject *
getslice_lock_held(bitarrayobject *self,
                   Py_ssize_t start, Py_ssize_t stop, Py_ssize_t step)
{
    bitarrayobject *res;
    Py_ssize_t slicelength;

    slicelength = PySlice_AdjustIndices(self->nbits, &start, &stop, step);

    res = newbitarrayobject(Py_TYPE(self), slicelength, self->endian);
    if (res == NULL)
        return NULL;

    if (step == 1) {
        copy_n(res, 0, self, start, slicelength);
    }
    else {
        Py_ssize_t i, j;

        for (i = 0, j = start; i < slicelength; i++, j += step)
            setbit(res, i, getbit(self, j));
    }
    return freeze_if_frozen(res);
}

/* return new bitarray with item in self, specified by slice */
static PyObject *
getslice(bitarrayobject *self, PyObject *slice)
{
    PyObject *res;
    Py_ssize_t start, stop, step;

    assert(PySlice_Check(slice));
    if (PySlice_Unpack(slice, &start, &stop, &step) < 0)
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = getslice_lock_held(self, start, stop, step);
    Py_END_CRITICAL_SECTION();

    return res;
}

static int
ensure_mask_size(bitarrayobject *self, bitarrayobject *mask)
{
    if (self->nbits != mask->nbits) {
        PyErr_Format(PyExc_IndexError, "bitarray length is %zd, but "
                     "mask has length %zd", self->nbits, mask->nbits);
        return -1;
    }
    return 0;
}

static PyObject *
getmask_lock_held(bitarrayobject *self, bitarrayobject *mask)
{
    bitarrayobject *res;
    Py_ssize_t nbits = self->nbits;
    Py_ssize_t i = 0, j = 0, k;

    if (ensure_mask_size(self, mask) < 0)
        return NULL;

    k = count_span(mask, 0, nbits);
    res = newbitarrayobject(Py_TYPE(self), k, self->endian);
    if (res == NULL)
        return NULL;

    if (k == 0)
        return (PyObject *) res;

    if (k == nbits) {
        copy_n(res, 0, self, 0, nbits);
        return (PyObject *) res;
    }

    if (k <= nbits / 64) {
        /* sparse mask - find set bits directly */
        while ((i = find_bit(mask, 1, i, nbits, 0)) >= 0)
            setbit(res, j++, getbit(self, i++));
    }
    else if (nbits - k <= nbits / 64) {
        /* dense mask - copy runs between unset mask bits */
        Py_ssize_t start = 0;

        while ((i = find_bit(mask, 0, start, nbits, 0)) >= 0) {
            Py_ssize_t len = i - start;
            copy_n(res, j, self, start, len);
            j += len;
            start = i + 1;
        }
        copy_n(res, j, self, start, nbits - start);
        j += nbits - start;
    }
    else {
        /* otherwise step through mask bit by bit */
        for (; i < nbits; i++) {
            if (getbit(mask, i))
                setbit(res, j++, getbit(self, i));
        }
    }
    assert(j == k);
    return (PyObject *) res;
}

/* return a new bitarray with items from 'self' masked by bitarray 'mask' */
static PyObject *
getmask(bitarrayobject *self, bitarrayobject *mask)
{
    PyObject *res = NULL;

    Py_BEGIN_CRITICAL_SECTION2(self, mask);
    res = getmask_lock_held(self, mask);
    Py_END_CRITICAL_SECTION2();

    if (res == NULL)
        return NULL;
    return freeze_if_frozen((bitarrayobject *) res);
}

/* Return j-th item from sequence.  The item is considered an index into
   an array with given length, and is normalized pythonically.
   On failure, an exception is set and -1 is returned. */
static Py_ssize_t
index_from_seq(PyObject *sequence, Py_ssize_t j, Py_ssize_t length)
{
    PyObject *item;
    Py_ssize_t i;

    item = PySequence_GetItem(sequence, j);
    if (item == NULL)
        return -1;

    i = PyNumber_AsSsize_t(item, PyExc_IndexError);
    Py_DECREF(item);
    if (i == -1 && PyErr_Occurred())
        return -1;
    if (i < 0)
        i += length;
    if (i < 0 || i >= length) {
        PyErr_SetString(PyExc_IndexError, "bitarray index out of range");
        return -1;
    }
    return i;
}

/* Convert 'seq' to an array of indices normalized to 'length'.
   On success, store the allocated array in '*indices', its number of
   elements in '*size', and return 0.  The array may be NULL when
   '*size' is zero and must be freed with PyMem_Free().
   On error, leave the output arguments unchanged and return -1 with
   an exception set. */
static int
sequence_as_array(PyObject *seq, Py_ssize_t length,
                  Py_ssize_t **indices, Py_ssize_t *size)
{
    Py_ssize_t *p = NULL;
    Py_ssize_t n, j;

    n = PySequence_Size(seq);  /* may execute arbitrary Python code */
    if (n < 0)
        return -1;

    if (n != 0) {
        p = PyMem_New(Py_ssize_t, n);
        if (p == NULL) {
            PyErr_NoMemory();
            return -1;
        }
    }

    for (j = 0; j < n; j++) {
        Py_ssize_t i = index_from_seq(seq, j, length);
        if (i < 0) {
            PyMem_Free(p);
            return -1;
        }
        p[j] = i;
    }

    *indices = p;
    *size = n;
    return 0;
}

/* return a new bitarray with items from 'self' listed by
   sequence (of indices) 'seq' */
static PyObject *
getsequence(bitarrayobject *self, PyObject *seq)
{
    bitarrayobject *res;
    Py_ssize_t *indices = NULL;
    Py_ssize_t nbits, n, j;
    int err = 1;

    Py_BEGIN_CRITICAL_SECTION(self);
    nbits = self->nbits;
    Py_END_CRITICAL_SECTION();

    if (sequence_as_array(seq, nbits, &indices, &n) < 0)
        return NULL;

    res = newbitarrayobject(Py_TYPE(self), n, self->endian);
    if (res == NULL)
        goto error;

    Py_BEGIN_CRITICAL_SECTION(self);
    if (self->nbits == nbits) {
        for (j = 0; j < n; j++)
            setbit(res, j, getbit(self, indices[j]));
        err = 0;
    }
    Py_END_CRITICAL_SECTION();

    PyMem_Free(indices);

    if (err) {
        Py_DECREF(res);
        PyErr_SetString(PyExc_RuntimeError,
                        "bitarray changed size during sequence indexing");
        return NULL;
    }
    return freeze_if_frozen(res);

 error:
    PyMem_Free(indices);
    return NULL;
}

static int
subscr_seq_check(PyObject *item)
{
    if (PyTuple_Check(item)) {
        PyErr_SetString(PyExc_TypeError, "multiple dimensions not supported");
        return -1;
    }
    if (PySequence_Check(item))
        return 0;

    PyErr_Format(PyExc_TypeError, "bitarray subscript must be an index, "
                 "slice or sequence, not '%s'",
                 Py_TYPE(item)->tp_name);
    return -1;
}

static PyObject *
bitarray_subscr(bitarrayobject *self, PyObject *item)
{
    if (PyIndex_Check(item)) {
        PyObject *res;
        Py_ssize_t i;

        i = PyNumber_AsSsize_t(item, PyExc_IndexError);
        if (i == -1 && PyErr_Occurred())
            return NULL;

        Py_BEGIN_CRITICAL_SECTION(self);
        if (i < 0)
            i += self->nbits;
        res = bitarray_item_lock_held(self, i);
        Py_END_CRITICAL_SECTION();

        return res;
    }

    if (PySlice_Check(item))
        return getslice(self, item);

    if (bitarray_Check(item))
        return getmask(self, (bitarrayobject *) item);

    if (subscr_seq_check(item) < 0)
        return NULL;

    return getsequence(self, item);
}

/* The following functions are called from assign_slice(). */

static int
setslice_lock_held(bitarrayobject *self, bitarrayobject *other,
                   Py_ssize_t start, Py_ssize_t stop, Py_ssize_t step)
{
    Py_ssize_t slicelength, increase;

    slicelength = PySlice_AdjustIndices(self->nbits, &start, &stop, step);

    /* number of bits by which self has to be increased (decreased) */
    increase = other->nbits - slicelength;

    if (step == 1) {
        if (increase > 0) {        /* increase self */
            if (insert_n(self, start + slicelength, increase) < 0)
                return -1;
        }
        if (increase < 0) {        /* decrease self */
            if (delete_n(self, start + other->nbits, -increase) < 0)
                return -1;
        }
        /* copy new values into self */
        copy_n(self, start, other, 0, other->nbits);
    }
    else {
        Py_ssize_t i, j;

        if (increase != 0) {
            PyErr_Format(PyExc_ValueError, "attempt to assign sequence of "
                         "size %zd to extended slice of size %zd",
                         other->nbits, slicelength);
            return -1;
        }
        for (i = 0, j = start; i < slicelength; i++, j += step)
            setbit(self, j, getbit(other, i));
    }
    return 0;
}

/* set items in self, specified by slice, to other bitarray */
static int
setslice_bitarray(bitarrayobject *self, PyObject *slice,
                  bitarrayobject *other)
{
    bitarrayobject *copy = NULL;
    bitarrayobject *src = other;
    Py_ssize_t start, stop, step;
    int res;

    assert(PySlice_Check(slice));
    if (PySlice_Unpack(slice, &start, &stop, &step) < 0)
        return -1;

    Py_BEGIN_CRITICAL_SECTION2(self, other);
    /* Make a copy of other, in case the buffers overlap.  This is obviously
       the case when self and other are the same object, but can also happen
       when the two bitarrays share memory. */
    if (buffers_overlap(self, other)) {
        copy = bitarray_cp(other);
        src = copy;
    }
    if (src == NULL)
        res = -1;  /* bitarray_cp() failed */
    else
        res = setslice_lock_held(self, src, start, stop, step);
    Py_END_CRITICAL_SECTION2();

    Py_XDECREF(copy);
    return res;
}

/* set items in self, specified by slice, to value */
static int
setslice_bool(bitarrayobject *self, PyObject *slice, PyObject *value)
{
    Py_ssize_t start, stop, step;
    int vi;

    assert(PySlice_Check(slice) && PyIndex_Check(value));

    if (!conv_pybit(value, &vi))
        return -1;

    if (PySlice_Unpack(slice, &start, &stop, &step) < 0)
        return -1;

    Py_BEGIN_CRITICAL_SECTION(self);
    set_range(self, start, stop, step, vi);
    Py_END_CRITICAL_SECTION();

    return 0;
}

static int
delslice_lock_held(bitarrayobject *self,
                   Py_ssize_t start, Py_ssize_t stop, Py_ssize_t step)
{
    Py_ssize_t slicelength = adjust_slice(self->nbits, &start, &stop, &step);

    if (step > 1) {
        /* set items not to be removed (up to stop) */
        Py_ssize_t i = start + 1, j = start;

        if (step >= 4) {
            for (; i < stop; i += step) {
                Py_ssize_t length = Py_MIN(step - 1, stop - i);
                copy_n(self, j, self, i, length);
                j += length;
            }
        }
        else {
            for (; i < stop; i++) {
                if ((i - start) % step != 0)
                    setbit(self, j++, getbit(self, i));
            }
        }
        assert(slicelength == 0 || j == stop - slicelength);
    }
    return delete_n(self, stop - slicelength, slicelength);
}

/* delete items in self, specified by slice */
static int
delslice(bitarrayobject *self, PyObject *slice)
{
    Py_ssize_t start, stop, step;
    int ret;

    if (PySlice_Unpack(slice, &start, &stop, &step) < 0)
        return -1;

    Py_BEGIN_CRITICAL_SECTION(self);
    ret = delslice_lock_held(self, start, stop, step);
    Py_END_CRITICAL_SECTION();

    return ret;
}

/* assign slice of bitarray self to value */
static int
assign_slice(bitarrayobject *self, PyObject *slice, PyObject *value)
{
    if (value == NULL)
        return delslice(self, slice);

    if (bitarray_Check(value))
        return setslice_bitarray(self, slice, (bitarrayobject *) value);

    if (PyIndex_Check(value))
        return setslice_bool(self, slice, value);

    PyErr_Format(PyExc_TypeError, "bitarray or int expected for slice "
                 "assignment, not '%s'", Py_TYPE(value)->tp_name);
    return -1;
}

/* The following functions are called from assign_mask(). */

/* assign mask of bitarray self to bitarray other */
static int
setmask_bitarray_lock_held(bitarrayobject *self, bitarrayobject *mask,
                           bitarrayobject *other)
{
    const Py_ssize_t nbits = self->nbits;
    Py_ssize_t i = 0, j = 0, k;

    assert(!buffers_overlap(self, other));
    assert(nbits == mask->nbits);

    k = count_span(mask, 0, nbits);  /* active mask size */
    if (k != other->nbits) {
        PyErr_Format(PyExc_IndexError, "attempt to assign mask of size %zd "
                     "to bitarray of size %zd", k, other->nbits);
        return -1;
    }

    if (k == 0)  /* shortcut */
        /* avoid calling find_bit() only to discover no bits set */
        return 0;

    if (k == nbits) {  /* shortcut */
        copy_n(self, 0, other, 0, nbits);
        return 0;
    }

    if (k <= nbits / 64) {
        /* sparse mask - find set bits directly */
        while ((i = find_bit(mask, 1, i, nbits, 0)) >= 0)
            setbit(self, i++, getbit(other, j++));
    }
    else if (nbits - k <= nbits / 64) {
        /* dense mask - copy runs between unset mask bits */
        Py_ssize_t start = 0;

        while ((i = find_bit(mask, 0, start, nbits, 0)) >= 0) {
            Py_ssize_t len = i - start;
            copy_n(self, start, other, j, len);
            j += len;
            start = i + 1;
        }
        copy_n(self, start, other, j, nbits - start);
        j += nbits - start;
    }
    else {
        /* otherwise step through mask bit by bit */
        for (; i < nbits; i++) {
            if (getbit(mask, i))
                setbit(self, i, getbit(other, j++));
        }
    }
    assert(j == k);
    return 0;
}

static int
setmask_bitarray(bitarrayobject *self, bitarrayobject *mask,
                 bitarrayobject *other)
{
    bitarrayobject *src;
    int res = -1;

#ifdef Py_GIL_DISABLED
    /* copy other so the operation below only needs to lock self and mask */
    Py_BEGIN_CRITICAL_SECTION(other);
    src = bitarray_cp(other);
    Py_END_CRITICAL_SECTION();
#else
    if (buffers_overlap(self, other))
        src = bitarray_cp(other);
    else
        src = (bitarrayobject *) Py_NewRef(other);
#endif

    if (src == NULL)
        return -1;

    Py_BEGIN_CRITICAL_SECTION2(self, mask);
    if (ensure_mask_size(self, mask) == 0)
        res = setmask_bitarray_lock_held(self, mask, src);
    Py_END_CRITICAL_SECTION2();

    Py_DECREF(src);
    return res;
}

/* assign mask of bitarray self to boolean value */
static int
setmask_bool(bitarrayobject *self, bitarrayobject *mask, PyObject *value)
{
    static char *expr[] = {"a &= ~mask",  /* a[mask] = 0 */
                           "a |= mask"};  /* a[mask] = 1 */
    int vi;

    if (!conv_pybit(value, &vi))
        return -1;

    PyErr_Format(PyExc_NotImplementedError, "mask assignment to bool not "
                 "implemented;\n`a[mask] = %d` equivalent to `%s`",
                 vi, expr[vi]);
    return -1;
}

/* delete items in self, specified by mask */
static int
delmask_lock_held(bitarrayobject *self, bitarrayobject *mask)
{
    Py_ssize_t nbits = self->nbits;
    Py_ssize_t i = 0, j = 0, k;

    assert(nbits == mask->nbits);

    k = count_span(mask, 0, nbits);
    if (k == 0)      /* no bits in mask are 1 - do nothing */
        return resize(self, nbits);  /* check for BufferError */

    if (k == nbits)  /* all bits in mask are 1 - remove everything */
        return resize(self, 0);      /* clear */

    if (k <= nbits / 64) {
        /* sparse mask - copy runs between set mask bits */
        Py_ssize_t start = 0;

        while ((i = find_bit(mask, 1, start, nbits, 0)) >= 0) {
            Py_ssize_t len = i - start;
            copy_n(self, j, self, start, len);
            j += len;
            start = i + 1;
        }
        copy_n(self, j, self, start, nbits - start);
        j += nbits - start;
    }
    else if (nbits - k <= nbits / 64) {
        /* dense mask - copy unset bits directly */
        while ((i = find_bit(mask, 0, i, nbits, 0)) >= 0)
            setbit(self, j++, getbit(self, i++));
    }
    else {
        for (; i < nbits; i++) {
            if (getbit(mask, i) == 0)  /* set items we want to keep */
                setbit(self, j++, getbit(self, i));
        }
    }
    assert(j == nbits - k);
    return resize(self, j);
}

static int
delmask(bitarrayobject *self, bitarrayobject *mask)
{
    int res = -1;

    Py_BEGIN_CRITICAL_SECTION2(self, mask);
    if (ensure_mask_size(self, mask) == 0)
        res = delmask_lock_held(self, mask);
    Py_END_CRITICAL_SECTION2();

    return res;
}

/* assign mask of bitarray self to value */
static int
assign_mask(bitarrayobject *self, bitarrayobject *mask, PyObject *value)
{
    if (value == NULL)
        return delmask(self, mask);

    if (bitarray_Check(value))
        return setmask_bitarray(self, mask, (bitarrayobject *) value);

    if (PyIndex_Check(value))
        return setmask_bool(self, mask, value);

    PyErr_Format(PyExc_TypeError, "bitarray or int expected for mask "
                 "assignment, not '%s'", Py_TYPE(value)->tp_name);
    return -1;
}

/* The following functions are called from assign_sequence(). */

/* assign sequence (of indices) of bitarray self to bitarray */
static int
setseq_bitarray(bitarrayobject *self, PyObject *seq, bitarrayobject *other)
{
    bitarrayobject *copy = NULL;
    Py_ssize_t *indices = NULL;
    Py_ssize_t nbits, n, j;
    int res = -1;

    Py_BEGIN_CRITICAL_SECTION(self);
    nbits = self->nbits;
    Py_END_CRITICAL_SECTION();

    if (sequence_as_array(seq, nbits, &indices, &n) < 0)
        return -1;

    Py_BEGIN_CRITICAL_SECTION(other);
    copy = bitarray_cp(other);
    Py_END_CRITICAL_SECTION();

    if (copy == NULL)
        goto done;

    if (n != copy->nbits) {
        PyErr_Format(PyExc_ValueError, "attempt to assign sequence of "
                     "size %zd to bitarray of size %zd", n, copy->nbits);
        goto done;
    }

    Py_BEGIN_CRITICAL_SECTION(self);
    if (self->nbits == nbits) {
        for (j = 0; j < n; j++)
            setbit(self, indices[j], getbit(copy, j));
        res = 0;
    }
    Py_END_CRITICAL_SECTION();

    if (res < 0)
        PyErr_SetString(PyExc_RuntimeError,
                        "bitarray changed size during sequence indexing");
 done:
    PyMem_Free(indices);
    Py_XDECREF(copy);
    return res;
}

/* assign sequence (of indices) of bitarray self to Boolean value */
static int
setseq_bool(bitarrayobject *self, PyObject *seq, PyObject *value)
{
    Py_ssize_t *indices = NULL;
    Py_ssize_t nbits, n;
    int res = -1, vi;

    if (!conv_pybit(value, &vi))
        return -1;

    Py_BEGIN_CRITICAL_SECTION(self);
    nbits = self->nbits;
    Py_END_CRITICAL_SECTION();

    if (sequence_as_array(seq, nbits, &indices, &n) < 0)
        return -1;

    Py_BEGIN_CRITICAL_SECTION(self);
    if (self->nbits == nbits) {
        Py_ssize_t j;
        for (j = 0; j < n; j++)
            setbit(self, indices[j], vi);
        res = 0;
    }
    Py_END_CRITICAL_SECTION();

    if (res < 0)
        PyErr_SetString(PyExc_RuntimeError,
                        "bitarray changed size during sequence indexing");

    PyMem_Free(indices);
    return res;
}

/* Materialize 'seq' into indices normalized to 'length' as
   a bitarray of 'length'. */
static bitarrayobject *
sequence_as_bitarray(PyObject *seq, Py_ssize_t length)
{
    bitarrayobject *res;
    Py_ssize_t n, j;

    n = PySequence_Size(seq);  /* may execute arbitrary Python code */
    if (n < 0)
        return NULL;

    res = newbitarrayobject(&Bitarray_Type, length, ENDIAN_DEFAULT);
    if (res == NULL)
        return NULL;

    if (res->ob_item)
        memset(res->ob_item, 0x00, (size_t) Py_SIZE(res));

    /* set indices from sequence */
    for (j = 0; j < n; j++) {
        Py_ssize_t i = index_from_seq(seq, j, length);
        if (i < 0) {
            Py_DECREF(res);
            return NULL;
        }
        setbit(res, i, 1);
    }
    return res;
}

/* delete items in self, specified by sequence of indices */
static int
delsequence(bitarrayobject *self, PyObject *seq)
{
    Py_ssize_t nbits;
    bitarrayobject *mask;  /* temporary bitarray masking items to remove */
    int res = -1;

    Py_BEGIN_CRITICAL_SECTION(self);
    nbits = self->nbits;
    Py_END_CRITICAL_SECTION();

    mask = sequence_as_bitarray(seq, nbits);
    if (mask == NULL)
        return -1;

    Py_BEGIN_CRITICAL_SECTION(self);
    if (self->nbits == nbits) {
        res = delmask_lock_held(self, mask);  /* do actual work here */
    }
    else {
        PyErr_SetString(PyExc_RuntimeError,
                        "bitarray changed size during sequence indexing");
    }
    Py_END_CRITICAL_SECTION();

    Py_DECREF(mask);
    return res;
}

/* assign sequence (of indices) of bitarray self to value */
static int
assign_sequence(bitarrayobject *self, PyObject *seq, PyObject *value)
{
    assert(PySequence_Check(seq));

    if (value == NULL)
        return delsequence(self, seq);

    if (bitarray_Check(value))
        return setseq_bitarray(self, seq, (bitarrayobject *) value);

    if (PyIndex_Check(value))
        return setseq_bool(self, seq, value);

    PyErr_Format(PyExc_TypeError, "bitarray or int expected for sequence "
                 "assignment, not '%s'", Py_TYPE(value)->tp_name);
    return -1;
}

static int
bitarray_ass_subscr(bitarrayobject *self, PyObject *item, PyObject *value)
{
    RAISE_IF_READONLY(self, -1);

    if (PyIndex_Check(item)) {
        Py_ssize_t i;
        int vi, res;

        i = PyNumber_AsSsize_t(item, PyExc_IndexError);
        if (i == -1 && PyErr_Occurred())
            return -1;

        if (value == NULL)
            vi = 2;  /* delete item */
        else if (!conv_pybit(value, &vi))
            return -1;

        Py_BEGIN_CRITICAL_SECTION(self);
        if (i < 0)
            i += self->nbits;
        res = bitarray_ass_item_lock_held(self, i, vi);
        Py_END_CRITICAL_SECTION();

        return res;
    }

    if (PySlice_Check(item))
        return assign_slice(self, item, value);

    if (bitarray_Check(item))
        return assign_mask(self, (bitarrayobject *) item, value);

    if (subscr_seq_check(item) < 0)
        return -1;

    return assign_sequence(self, item, value);
}

static PyMappingMethods bitarray_as_mapping = {
    (lenfunc) bitarray_len,
    (binaryfunc) bitarray_subscr,
    (objobjargproc) bitarray_ass_subscr,
};

/* --------------------------- bitarray_as_number ---------------------- */

static PyObject *
bitarray_cpinvert(bitarrayobject *self)
{
    bitarrayobject *res;

    Py_BEGIN_CRITICAL_SECTION(self);
    res = bitarray_cp(self);
    Py_END_CRITICAL_SECTION();

    if (res == NULL)
        return NULL;

    invert_span(res, 0, res->nbits);
    return freeze_if_frozen(res);
}

/* Perform bitwise in-place operation specified by 'oper'. */
static void
bitwise_lock_held(bitarrayobject *self,
                  bitarrayobject *other, const char oper)
{
    const Py_ssize_t nbytes = Py_SIZE(self);
    Py_ssize_t cwords = 0, i;
    char *buff_s = self->ob_item;
    char *buff_o = other->ob_item;
    uint64_t *wbuff_s, *wbuff_o;

    assert(self->nbits == other->nbits);
    assert(self->endian == other->endian);
    assert(self->readonly == 0);

    if (((uintptr_t) buff_s) % 8 == 0 &&
        ((uintptr_t) buff_o) % 8 == 0) {
        cwords = nbytes / 8;      /* complete aligned 64-bit words */
        wbuff_s = WBUFF(self);
        wbuff_o = WBUFF(other);
    }

    switch (oper) {
    case '&':
        for (i = 0; i < cwords; i++)
            wbuff_s[i] &= wbuff_o[i];
        for (i = 8 * cwords; i < nbytes; i++)
            buff_s[i] &= buff_o[i];
        break;

    case '|':
        for (i = 0; i < cwords; i++)
            wbuff_s[i] |= wbuff_o[i];
        for (i = 8 * cwords; i < nbytes; i++)
            buff_s[i] |= buff_o[i];
        break;

    case '^':
        for (i = 0; i < cwords; i++)
            wbuff_s[i] ^= wbuff_o[i];
        for (i = 8 * cwords; i < nbytes; i++)
            buff_s[i] ^= buff_o[i];
        break;

    default:
        Py_UNREACHABLE();
    }
}

/* Return 0 if both a and b are bitarray objects with same length and
   bit-endianness.  Otherwise, set exception and return -1. */
static int
bitwise_check(PyObject *a, PyObject *b, const char *ostr)
{
    if (!bitarray_Check(a) || !bitarray_Check(b)) {
        PyErr_Format(PyExc_TypeError,
                     "unsupported operand type(s) for %s: '%s' and '%s'",
                     ostr, Py_TYPE(a)->tp_name, Py_TYPE(b)->tp_name);
        return -1;
    }
    return ensure_eq_size_endian((bitarrayobject *) a, (bitarrayobject *) b);
}

#define BITWISE_FUNC(name, inplace, ostr)                   \
static PyObject *                                           \
bitarray_ ## name (PyObject *self, PyObject *other)         \
{                                                           \
    bitarrayobject *res = NULL;                             \
                                                            \
    if (inplace)                                            \
        RAISE_IF_READONLY(self, NULL);                      \
                                                            \
    Py_BEGIN_CRITICAL_SECTION2(self, other);                \
    if (bitwise_check(self, other, ostr) == 0) {            \
        if (inplace)                                        \
            res = (bitarrayobject *) Py_NewRef(self);       \
        else                                                \
            res = bitarray_cp((bitarrayobject *) self);     \
                                                            \
        if (res)                                            \
            bitwise_lock_held(res,                          \
                              (bitarrayobject *) other,     \
                              *ostr);                       \
    }                                                       \
    Py_END_CRITICAL_SECTION2();                             \
                                                            \
    if (res == NULL)                                        \
        return NULL;                                        \
    if (!inplace)                                           \
        return freeze_if_frozen(res);                       \
    return (PyObject *) res;                                \
}

BITWISE_FUNC(and,  0, "&")   /* bitarray_and */
BITWISE_FUNC(or,   0, "|")   /* bitarray_or  */
BITWISE_FUNC(xor,  0, "^")   /* bitarray_xor */
BITWISE_FUNC(iand, 1, "&=")  /* bitarray_iand */
BITWISE_FUNC(ior,  1, "|=")  /* bitarray_ior  */
BITWISE_FUNC(ixor, 1, "^=")  /* bitarray_ixor */


/* shift bitarray k positions to left (right=0) or right (right=1) */
static void
shift_lock_held(bitarrayobject *self, Py_ssize_t k, int right)
{
    const Py_ssize_t n = self->nbits;

    assert(k >= 0 && self->readonly == 0);
    if (k > n)
        k = n;

    assert(k <= n);
    if (right) {                /* rshift */
        copy_n(self, k, self, 0, n - k);
        set_span(self, 0, k, 0);
    }
    else {                      /* lshift */
        copy_n(self, 0, self, k, n - k);
        set_span(self, n - k, n, 0);
    }
}

/* check shift arguments and return shift count, -1 on error */
static Py_ssize_t
shift_check(PyObject *self, PyObject *other, const char *ostr)
{
    Py_ssize_t k;

    if (!bitarray_Check(self) || !PyIndex_Check(other)) {
        PyErr_Format(PyExc_TypeError,
                     "unsupported operand type(s) for %s: '%s' and '%s'",
                     ostr, Py_TYPE(self)->tp_name, Py_TYPE(other)->tp_name);
        return -1;
    }
    k = PyNumber_AsSsize_t(other, PyExc_OverflowError);
    if (k == -1 && PyErr_Occurred())
        return -1;

    if (k < 0) {
        PyErr_SetString(PyExc_ValueError, "negative shift count");
        return -1;
    }
    return k;
}

#define SHIFT_FUNC(name, inplace, ostr)                     \
static PyObject *                                           \
bitarray_ ## name (PyObject *self, PyObject *other)         \
{                                                           \
    bitarrayobject *res = NULL;                             \
    Py_ssize_t k;                                           \
                                                            \
    if ((k = shift_check(self, other, ostr)) < 0)           \
        return NULL;                                        \
                                                            \
    if (inplace)                                            \
        RAISE_IF_READONLY(self, NULL);                      \
                                                            \
    Py_BEGIN_CRITICAL_SECTION(self);                        \
    if (inplace)                                            \
        res = (bitarrayobject *) Py_NewRef(self);           \
    else                                                    \
        res = bitarray_cp((bitarrayobject *) self);         \
                                                            \
    if (res)                                                \
        shift_lock_held(res, k, *ostr == '>');              \
    Py_END_CRITICAL_SECTION();                              \
                                                            \
    if (res == NULL)                                        \
        return NULL;                                        \
    if (!inplace)                                           \
        return freeze_if_frozen(res);                       \
    return (PyObject *) res;                                \
}

SHIFT_FUNC(lshift,  0, "<<")  /* bitarray_lshift */
SHIFT_FUNC(rshift,  0, ">>")  /* bitarray_rshift */
SHIFT_FUNC(ilshift, 1, "<<=") /* bitarray_ilshift */
SHIFT_FUNC(irshift, 1, ">>=") /* bitarray_irshift */


static PyNumberMethods bitarray_as_number = {
    0,                                   /* nb_add */
    0,                                   /* nb_subtract */
    0,                                   /* nb_multiply */
    0,                                   /* nb_remainder */
    0,                                   /* nb_divmod */
    0,                                   /* nb_power */
    0,                                   /* nb_negative */
    0,                                   /* nb_positive */
    0,                                   /* nb_absolute */
    0,                                   /* nb_bool (was nb_nonzero) */
    (unaryfunc) bitarray_cpinvert,       /* nb_invert */
    (binaryfunc) bitarray_lshift,        /* nb_lshift */
    (binaryfunc) bitarray_rshift,        /* nb_rshift */
    (binaryfunc) bitarray_and,           /* nb_and */
    (binaryfunc) bitarray_xor,           /* nb_xor */
    (binaryfunc) bitarray_or,            /* nb_or */
    0,                                   /* nb_int */
    0,                                   /* nb_reserved (was nb_long) */
    0,                                   /* nb_float */
    0,                                   /* nb_inplace_add */
    0,                                   /* nb_inplace_subtract */
    0,                                   /* nb_inplace_multiply */
    0,                                   /* nb_inplace_remainder */
    0,                                   /* nb_inplace_power */
    (binaryfunc) bitarray_ilshift,       /* nb_inplace_lshift */
    (binaryfunc) bitarray_irshift,       /* nb_inplace_rshift */
    (binaryfunc) bitarray_iand,          /* nb_inplace_and */
    (binaryfunc) bitarray_ixor,          /* nb_inplace_xor */
    (binaryfunc) bitarray_ior,           /* nb_inplace_or */
    0,                                   /* nb_floor_divide */
    0,                                   /* nb_true_divide */
    0,                                   /* nb_inplace_floor_divide */
    0,                                   /* nb_inplace_true_divide */
    0,                                   /* nb_index */
};

/**************************************************************************
                    variable length encoding and decoding
 **************************************************************************/

/* Prefix-code trees are traversed and destroyed recursively.
   Limit their depth to avoid overflowing the C stack. */
#define MAX_CODE_LENGTH  256

static int
check_codedict(PyObject *codedict)
{
#if PY_VERSION_HEX >= 0x030F0000
    if (!PyAnyDict_Check(codedict)) {
#else
    if (!PyDict_Check(codedict)) {
#endif
        PyErr_Format(PyExc_TypeError, "dict expected, got '%s'",
                     Py_TYPE(codedict)->tp_name);
        return -1;
    }
    if (PyDict_Size(codedict) == 0) {
        PyErr_SetString(PyExc_ValueError, "non-empty dict expected");
        return -1;
    }
    return 0;
}

static int
check_value(PyObject *value)
{
    if (!bitarray_Check(value)) {
        PyErr_SetString(PyExc_TypeError, "bitarray expected for dict value");
        return -1;
    }
    if (((bitarrayobject *) value)->nbits == 0) {
        PyErr_SetString(PyExc_ValueError, "non-empty bitarray expected");
        return -1;
    }
    return 0;
}

static PyObject *
bitarray_encode(bitarrayobject *self, PyObject *args)
{
    PyObject *codedict, *iterable, *iter, *symbol, *value;

    RAISE_IF_READONLY(self, NULL);
    if (!PyArg_ParseTuple(args, "OO:encode", &codedict, &iterable))
        return NULL;

    if (check_codedict(codedict) < 0)
        return NULL;

    iter = PyObject_GetIter(iterable);
    if (iter == NULL)
        return PyErr_Format(PyExc_TypeError, "'%s' object is not iterable",
                            Py_TYPE(iterable)->tp_name);

    /* extend self with the bitarrays from codedict */
    while ((symbol = PyIter_Next(iter))) {
        int ret;

        if (PyDict_GetItemRef(codedict, symbol, &value) < 0)
            goto error;

        if (value == NULL) {
            PyErr_Format(PyExc_ValueError,
                         "symbol not defined in prefix code: %A", symbol);
            goto error;
        }
        Py_BEGIN_CRITICAL_SECTION2(self, value);
        ret = check_value(value);
        if (ret == 0)
            ret = extend_bitarray(self, (bitarrayobject *) value);
        Py_END_CRITICAL_SECTION2();
        if (ret < 0)
            goto error;

        Py_DECREF(symbol);
        Py_DECREF(value);
    }
    Py_DECREF(iter);
    if (PyErr_Occurred())       /* from PyIter_Next() */
        return NULL;
    Py_RETURN_NONE;

 error:
    Py_DECREF(iter);
    Py_DECREF(symbol);
    Py_XDECREF(value);
    return NULL;
}

PyDoc_STRVAR(encode_doc,
"encode(code, iterable, /)\n\
\n\
Given a prefix code (a dict mapping symbols to bitarrays),\n\
iterate over the iterable object with symbols, and extend bitarray\n\
with corresponding bitarray for each symbol.");

/* ----------------------- binary tree (C-level) ----------------------- */

/* a node has either children or a symbol, NEVER both */
typedef struct _bin_node
{
    struct _bin_node *child[2];
    PyObject *symbol;
} binode;


static binode *
binode_new(void)
{
    binode *nd;

    nd = PyMem_New(binode, 1);
    if (nd == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    nd->child[0] = NULL;
    nd->child[1] = NULL;
    nd->symbol = NULL;
    return nd;
}

static void
binode_delete(binode *nd)
{
    if (nd == NULL)
        return;

    binode_delete(nd->child[0]);
    binode_delete(nd->child[1]);
    Py_XDECREF(nd->symbol);
    PyMem_Free((void *) nd);
}

/* Insert symbol into tree using bitarray a.  The caller must lock a. */
static int
binode_insert_symbol(binode *tree, bitarrayobject *a, PyObject *symbol)
{
    binode *nd = tree;
    Py_ssize_t i;

    if (a->nbits > MAX_CODE_LENGTH) {
        PyErr_Format(PyExc_ValueError, "bitarray length %zd exceeds maximum "
                     "prefix code length of %d", a->nbits, MAX_CODE_LENGTH);
        return -1;
    }

    for (i = 0; i < a->nbits; i++) {
        int k = getbit(a, i);
        binode *next = nd->child[k];

        if (next) {
            if (next->symbol)  /* an existing code ends here */
                goto ambiguity;
            /* existing node without a symbol must be an internal node */
            assert(next->child[0] || next->child[1]);
        }
        else {            /* if node does not exist, create new one */
            next = binode_new();
            if (next == NULL)
                return -1;
            nd->child[k] = next;
        }
        nd = next;  /* descend to the selected child */
    }
    /* the new leaf node cannot already have a symbol or children */
    if (nd->symbol || nd->child[0] || nd->child[1])
        goto ambiguity;

    nd->symbol = symbol;
    Py_INCREF(symbol);
    return 0;

 ambiguity:
    PyErr_Format(PyExc_ValueError, "prefix code ambiguous: %A", symbol);
    return -1;
}

/* return a binary tree from a codedict, which is created by inserting
   all symbols mapping to bitarrays */
static binode *
binode_make_tree(PyObject *codedict)
{
    binode *tree;
    PyObject *symbol, *value;
    Py_ssize_t pos = 0;
    int ret = 0;

    tree = binode_new();
    if (tree == NULL)
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(codedict);
    while (PyDict_Next(codedict, &pos, &symbol, &value)) {
        /* Keep the current borrowed references alive if a helper suspends
         * the critical section. */
        Py_INCREF(symbol);
        Py_INCREF(value);
        Py_BEGIN_CRITICAL_SECTION(value);
        ret = check_value(value);
        if (ret == 0) {
            ret = binode_insert_symbol(tree, (bitarrayobject *) value,
                                       symbol);
        }
        Py_END_CRITICAL_SECTION();
        Py_DECREF(value);
        Py_DECREF(symbol);

        if (ret < 0)
            break;
    }
    Py_END_CRITICAL_SECTION();

    if (ret == 0 && tree->symbol == NULL &&
            tree->child[0] == NULL && tree->child[1] == NULL) {
        /* This happens when check_codedict() observes a non-empty dict,
           but another thread clears it. */
        PyErr_SetString(PyExc_ValueError, "non-empty dict expected");
        ret = -1;
    }

    if (ret < 0) {
        binode_delete(tree);
        return NULL;
    }

    return tree;
}

/* Starting at *index, follow bits from a through tree until reaching a leaf.
   Advance *index as valid tree edges are traversed, including when traversal
   ultimately fails, and return the leaf's symbol as a borrowed reference.
   Return NULL without an exception when called at the end of a; return NULL
   with an exception for an invalid or incomplete code.
*/
static PyObject *
binode_traverse(binode *tree, bitarrayobject *a, Py_ssize_t *index)
{
    binode *nd = tree;
    Py_ssize_t start = *index;

    while (*index < a->nbits) {
        assert(nd);
        nd = nd->child[getbit(a, *index)];
        if (nd == NULL)
            return PyErr_Format(PyExc_ValueError,
                                "prefix code unrecognized in bitarray at "
                                "position %zd .. %zd", start, *index);
        (*index)++;
        if (nd->symbol) {  /* leaf */
            assert(nd->child[0] == NULL && nd->child[1] == NULL);
            return nd->symbol;
        }
    }

    if (*index == start)
        return NULL;  /* stop iteration */

    return PyErr_Format(PyExc_ValueError,
                        "incomplete prefix code at position %zd", start);
}

/* add the node's symbol to given dict */
static int
binode_to_dict(binode *nd, PyObject *dict, bitarrayobject *prefix)
{
    int k;

    if (nd == NULL)
        return 0;

    if (nd->symbol) {
        assert(nd->child[0] == NULL && nd->child[1] == NULL);
        return PyDict_SetItem(dict, nd->symbol, (PyObject *) prefix);
    }

    for (k = 0; k < 2; k++) {
        bitarrayobject *t;      /* prefix of the two child nodes */
        int ret;

        t = bitarray_cp(prefix);
        if (t == NULL)
            return -1;
        if (resize(t, t->nbits + 1) < 0) {
            Py_DECREF(t);
            return -1;
        }
        setbit(t, t->nbits - 1, k);
        ret = binode_to_dict(nd->child[k], dict, t);
        Py_DECREF(t);
        if (ret < 0)
            return -1;
    }
    return 0;
}

static void
binode_nodes(binode *nd, Py_ssize_t *n1, Py_ssize_t *n2, Py_ssize_t *ns)
{
    if (nd == NULL)
        return;

    if (nd->symbol) { /* leaf node - pointing to symbol */
        (*ns)++;
        assert(!nd->child[0] && !nd->child[1]);  /* no children */
    }
    else if (nd->child[0] && nd->child[1]) {  /* two child node */
        (*n2)++;
        assert(!nd->symbol);  /* no symbol */
    }
    else {  /* one child */
        (*n1)++;
        assert(!nd->symbol);                    /* no symbol */
        assert(!nd->child[0] ^ !nd->child[1]);  /* one child */
    }

    binode_nodes(nd->child[0], n1, n2, ns);
    binode_nodes(nd->child[1], n1, n2, ns);
}

static PyObject *
binode_tuple_nodes(binode *nd)
{
    Py_ssize_t n1 = 0, n2 = 0, ns = 0;

    binode_nodes(nd, &n1, &n2, &ns);
    return Py_BuildValue("nnn", n1, n2, ns);
}

#ifndef NDEBUG
static binode *
binode_getnode(binode *tree, bitarrayobject *a)
{
    binode *nd = tree;
    Py_ssize_t i;

    for (i = 0; i < a->nbits; i++) {
        nd = nd->child[getbit(a, i)];
        if (nd == NULL)
            return NULL;
    }
    return nd;
}
#endif  /* NDEBUG */

/******************************** decodetree ******************************/

typedef struct {
    PyObject_HEAD
    binode *tree;
} decodetreeobject;


static PyObject *
decodetree_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    binode *tree;
    PyObject *codedict, *obj;

    if (!PyArg_ParseTuple(args, "O:decodetree", &codedict))
        return NULL;

    if (check_codedict(codedict) < 0)
        return NULL;

    tree = binode_make_tree(codedict);
    if (tree == NULL)
        return NULL;

    obj = type->tp_alloc(type, 0);
    if (obj == NULL) {
        binode_delete(tree);
        return NULL;
    }
    ((decodetreeobject *) obj)->tree = tree;

    return obj;
}

/* Return an empty, writable object of frozenbitarray type. */
static bitarrayobject *
new_empty_frozen(void)
{
    PyTypeObject *frozen;
    bitarrayobject *res;

    frozen = import_frozen_type();
    if (frozen == NULL)
        return NULL;

    res = newbitarrayobject(frozen, 0, ENDIAN_DEFAULT);
    Py_DECREF(frozen);
    return res;
}

static PyObject *
decodetree_todict(decodetreeobject *self)
{
    PyObject *dict, *key, *value;
    bitarrayobject *prefix = NULL;
    Py_ssize_t pos = 0;

    dict = PyDict_New();
    if (dict == NULL)
        return NULL;

    prefix = new_empty_frozen();
    if (prefix == NULL)
        goto error;

    if (binode_to_dict(self->tree, dict, prefix) < 0)
        goto error;

    Py_DECREF(prefix);

    /* freeze all bitarray values in dict */
    while (PyDict_Next(dict, &pos, &key, &value)) {
        bitarrayobject *a;
        assert(bitarray_Check(value));
        a = (bitarrayobject *) value;
        set_padbits(a);
        a->readonly = 1;
    }
    return dict;
 error:
    Py_DECREF(dict);
    Py_XDECREF(prefix);
    return NULL;
}

PyDoc_STRVAR(todict_doc,
"todict() -> dict\n\
\n\
Return a dict mapping the symbols to frozenbitarrays.  This dict is a\n\
reconstruction of the code dict which the object was created with.");


static PyObject *
decodetree_nodes(decodetreeobject *self)
{
    return binode_tuple_nodes(self->tree);
}

PyDoc_STRVAR(nodes_doc,
"nodes() -> tuple\n\
\n\
Return tuple with number of:\n\n\
0. incomplete nodes (pointing to a single child node)\n\
1. complete nodes (pointing to two child nodes)\n\
2. leaf nodes (pointing to a symbol)\n");


#ifndef NDEBUG
static PyObject *
make_node_dict(binode *nd)
{
    const char *keys[] = {"left", "right"};
    PyObject *dict;
    int k;

    assert(nd->symbol == NULL);

    dict = PyDict_New();
    if (dict == NULL)
        return NULL;

    for (k = 0; k < 2; k++) {
        binode *child = nd->child[k];

        if (child) {
            PyObject *nodes = binode_tuple_nodes(child);

            if (!nodes || PyDict_SetItemString(dict, keys[k], nodes) < 0) {
                Py_DECREF(dict);
                Py_XDECREF(nodes);
                return NULL;
            }
            Py_DECREF(nodes);
        }
    }
    return dict;
}

static PyObject *
decodetree_getnode(decodetreeobject *self, PyObject *obj)
{
    binode *nd;

    assert(bitarray_Check(obj));

    Py_BEGIN_CRITICAL_SECTION(obj);
    nd = binode_getnode(self->tree, (bitarrayobject *) obj);
    Py_END_CRITICAL_SECTION();

    if (nd == NULL) {
        PyErr_SetString(PyExc_ValueError, "node does not exist");
        return NULL;
    }

    if (nd->symbol) {
        assert(nd->child[0] == NULL && nd->child[1] == NULL);
        return Py_NewRef(nd->symbol);
    }
    else {
        return make_node_dict(nd);
    }
}
#endif  /* NDEBUG */


static PyObject *
decodetree_repr(decodetreeobject *self)
{
    Py_ssize_t ni = 0, ns = 0;  /* internal, leaf nodes */

    binode_nodes(self->tree, &ni, &ni, &ns);
    return PyUnicode_FromFormat(
        "<bitarray.decodetree (%zd nodes, %zd symbols)>", ni + ns, ns);
}


static PyObject *
decodetree_sizeof(decodetreeobject *self)
{
    Py_ssize_t res, nodes = 0;

    binode_nodes(self->tree, &nodes, &nodes, &nodes);
    res = sizeof(decodetreeobject);
    res += sizeof(binode) * nodes;
    return PyLong_FromSsize_t(res);
}

static void
decodetree_dealloc(decodetreeobject *self)
{
    binode_delete(self->tree);
    Py_TYPE(self)->tp_free((PyObject *) self);
}

static PyMethodDef decodetree_methods[] = {
    {"nodes",      (PyCFunction) decodetree_nodes,   METH_NOARGS, nodes_doc},
    {"todict",     (PyCFunction) decodetree_todict,  METH_NOARGS, todict_doc},
    {"__sizeof__", (PyCFunction) decodetree_sizeof,  METH_NOARGS, 0},
#ifndef NDEBUG
    {"_getnode",   (PyCFunction) decodetree_getnode, METH_O,      0},
#endif
    {NULL}  /* sentinel */
};

PyDoc_STRVAR(decodetree_doc,
"decodetree(code, /) -> decodetree\n\
\n\
Given a prefix code (a dict mapping symbols to bitarrays),\n\
create a binary tree object to be passed to `.decode()`.\n\
The prefix code length cannot exceed 256 bits.");

static PyTypeObject DecodeTree_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "bitarray.decodetree",                    /* tp_name */
    sizeof(decodetreeobject),                 /* tp_basicsize */
    0,                                        /* tp_itemsize */
    /* methods */
    (destructor) decodetree_dealloc,          /* tp_dealloc */
    0,                                        /* tp_print */
    0,                                        /* tp_getattr */
    0,                                        /* tp_setattr */
    0,                                        /* tp_compare */
    (reprfunc) decodetree_repr,               /* tp_repr */
    0,                                        /* tp_as_number */
    0,                                        /* tp_as_sequence */
    0,                                        /* tp_as_mapping */
    PyObject_HashNotImplemented,              /* tp_hash */
    0,                                        /* tp_call */
    0,                                        /* tp_str */
    PyObject_GenericGetAttr,                  /* tp_getattro */
    0,                                        /* tp_setattro */
    0,                                        /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT,                       /* tp_flags */
    decodetree_doc,                           /* tp_doc */
    0,                                        /* tp_traverse */
    0,                                        /* tp_clear */
    0,                                        /* tp_richcompare */
    0,                                        /* tp_weaklistoffset */
    0,                                        /* tp_iter */
    0,                                        /* tp_iternext */
    decodetree_methods,                       /* tp_methods */
    0,                                        /* tp_members */
    0,                                        /* tp_getset */
    0,                                        /* tp_base */
    0,                                        /* tp_dict */
    0,                                        /* tp_descr_get */
    0,                                        /* tp_descr_set */
    0,                                        /* tp_dictoffset */
    0,                                        /* tp_init */
    PyType_GenericAlloc,                      /* tp_alloc */
    decodetree_new,                           /* tp_new */
    PyObject_Del,                             /* tp_free */
};

#define DecodeTree_Check(op)  PyObject_TypeCheck(op, &DecodeTree_Type)

/* -------------------------- END decodetree --------------------------- */

/* return a binary tree from a decodetree or codedict */
static binode *
get_tree(PyObject *obj)
{
    if (DecodeTree_Check(obj))
        return ((decodetreeobject *) obj)->tree;

    if (check_codedict(obj) < 0)
        return NULL;

    return binode_make_tree(obj);
}

/*********************** (bitarray) Decode Iterator ***********************/

typedef struct {
    PyObject_HEAD
    bitarrayobject *self;       /* bitarray we're decoding */
    binode *tree;               /* prefix tree containing symbols */
    Py_ssize_t index;           /* current index in bitarray */
    PyObject *decodetree;       /* decodetree or NULL */
} decodeiterobject;

static PyTypeObject DecodeIter_Type;

/* create a new initialized bitarray decode iterator object */
static PyObject *
bitarray_decode(bitarrayobject *self, PyObject *obj)
{
    decodeiterobject *it;       /* iterator to be returned */
    binode *tree;

    tree = get_tree(obj);
    if (tree == NULL)
        return NULL;

    it = PyObject_GC_New(decodeiterobject, &DecodeIter_Type);
    if (it == NULL) {
        if (!DecodeTree_Check(obj))
            binode_delete(tree);
        return NULL;
    }

    Py_INCREF(self);
    it->self = self;
    it->tree = tree;
    it->index = 0;
    it->decodetree = DecodeTree_Check(obj) ? obj : NULL;
    Py_XINCREF(it->decodetree);
    PyObject_GC_Track(it);
    return (PyObject *) it;
}

PyDoc_STRVAR(decode_doc,
"decode(code, /) -> decodeiterator\n\
\n\
Given a prefix code (a dict mapping symbols to bitarrays, or `decodetree`\n\
object), decode content of bitarray and return an iterator over\n\
corresponding symbols.\n\
The prefix code length cannot exceed 256 bits.");


static PyObject *
decodeiter_next(decodeiterobject *it)
{
    PyObject *symbol;

    Py_BEGIN_CRITICAL_SECTION2(it, it->self);
    /* may be NULL when stop iteration OR error occurred */
    symbol = binode_traverse(it->tree, it->self, &(it->index));
    Py_END_CRITICAL_SECTION2();

    Py_XINCREF(symbol);
    return symbol;
}

static void
decodeiter_dealloc(decodeiterobject *it)
{
    PyObject_GC_UnTrack(it);
    if (it->decodetree)
        Py_DECREF(it->decodetree);
    else       /* when decodeiter was created from dict - free tree */
        binode_delete(it->tree);

    Py_DECREF(it->self);
    PyObject_GC_Del(it);
}

static int
decodeiter_traverse(decodeiterobject *it, visitproc visit, void *arg)
{
    Py_VISIT(it->self);
    Py_VISIT(it->decodetree);
    return 0;
}

static PyObject *
decodeiter_skipbits(decodeiterobject *it, PyObject *args)
{
    PyObject *res = NULL;
    Py_ssize_t i, n;  /* n is number of bits to skip */

    if (!PyArg_ParseTuple(args, "n:skipbits", &n))
        return NULL;

    if (n < 0)
        return PyErr_Format(PyExc_ValueError,
                            "skip count cannot be negative, got %zd", n);

    Py_BEGIN_CRITICAL_SECTION2(it, it->self);
    i = it->index;
    if (n <= it->self->nbits - i) {
        res = getslice_lock_held(it->self, i, i + n, 1);
        if (res)
            it->index += n;
    }
    else {
        PyErr_Format(PyExc_ValueError, "skip count %zd cannot be larger "
                     "than remaining bits %zd", n, it->self->nbits - i);
    }
    Py_END_CRITICAL_SECTION2();

    return res;
}

PyDoc_STRVAR(decodeiter_skipbits_doc,
"skipbits(n, /) -> bitarray\n\
\n\
Skip over the next `n` bits and return them.\n\
Raises `ValueError` if count is out of range.");


static PyMethodDef decodeiter_methods[] = {
    {"skipbits",    (PyCFunction) decodeiter_skipbits, METH_VARARGS,
     decodeiter_skipbits_doc},
    {NULL}  /* sentinel */
};


static PyObject *
decodeiter_index(decodeiterobject *it, void *Py_UNUSED(ignored))
{
    Py_ssize_t index;

    Py_BEGIN_CRITICAL_SECTION(it);
    index = it->index;
    Py_END_CRITICAL_SECTION();

    return PyLong_FromSsize_t(index);
}

static PyGetSetDef decodeiter_getset[] = {
    {"index",       (getter) decodeiter_index,         NULL,
     PyDoc_STR("current bit position to be decoded by subsequent `next`")},
    {NULL, NULL, NULL, NULL}
};

static PyTypeObject DecodeIter_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "bitarray.decodeiterator",                /* tp_name */
    sizeof(decodeiterobject),                 /* tp_basicsize */
    0,                                        /* tp_itemsize */
    /* methods */
    (destructor) decodeiter_dealloc,          /* tp_dealloc */
    0,                                        /* tp_print */
    0,                                        /* tp_getattr */
    0,                                        /* tp_setattr */
    0,                                        /* tp_compare */
    0,                                        /* tp_repr */
    0,                                        /* tp_as_number */
    0,                                        /* tp_as_sequence */
    0,                                        /* tp_as_mapping */
    0,                                        /* tp_hash */
    0,                                        /* tp_call */
    0,                                        /* tp_str */
    PyObject_GenericGetAttr,                  /* tp_getattro */
    0,                                        /* tp_setattro */
    0,                                        /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,  /* tp_flags */
    0,                                        /* tp_doc */
    (traverseproc) decodeiter_traverse,       /* tp_traverse */
    0,                                        /* tp_clear */
    0,                                        /* tp_richcompare */
    0,                                        /* tp_weaklistoffset */
    PyObject_SelfIter,                        /* tp_iter */
    (iternextfunc) decodeiter_next,           /* tp_iternext */
    decodeiter_methods,                       /* tp_methods */
    0,                                        /* tp_members */
    decodeiter_getset,                        /* tp_getset */

};

/*********************** (Bitarray) Search Iterator ***********************/

/* Note: when .sub is NULL search for single bit value in member .vi */
typedef struct {
    PyObject_HEAD
    bitarrayobject *self;   /* bitarray we're searching in */
    bitarrayobject *sub;    /* bitarray being searched for */
    int vi;                 /* single bit being searched for */
    Py_ssize_t start;
    Py_ssize_t stop;
    int right;
    findstate *findstate;
#ifdef Py_GIL_DISABLED
    PyMutex findstate_mutex;  /* protects findstate during table searches */
#endif
} searchiterobject;

static PyTypeObject SearchIter_Type;

/* create a new initialized bitarray search iterator object */
static PyObject *
searchiter_new(bitarrayobject *self, bitarrayobject *sub, int vi,
               Py_ssize_t start, Py_ssize_t stop, int right)
{
    findstate *state = NULL;
    searchiterobject *it;  /* iterator to be returned */

    if (sub) {
        int ret;

        Py_BEGIN_CRITICAL_SECTION2(self, sub);
        PySlice_AdjustIndices(self->nbits, &start, &stop, 1);
        ret = findstate_prepare(&state, sub, self->endian, stop - start);
        Py_END_CRITICAL_SECTION2();

        if (ret < 0)
            return NULL;
    }
    else {
        Py_BEGIN_CRITICAL_SECTION(self);
        PySlice_AdjustIndices(self->nbits, &start, &stop, 1);
        Py_END_CRITICAL_SECTION();
    }

    it = PyObject_GC_New(searchiterobject, &SearchIter_Type);
    if (it == NULL) {
        PyMem_Free(state);
        return NULL;
    }

    Py_INCREF(self);
    it->self = self;
    it->sub = sub;
    it->vi = vi;
    it->start = start;
    it->stop = stop;
    it->right = right;
    it->findstate = state;
#ifdef Py_GIL_DISABLED
    it->findstate_mutex = (PyMutex) {0};
#endif

    if (sub)
        Py_INCREF(sub);
    PyObject_GC_Track(it);
    return (PyObject *) it;
}

static PyObject *
bitarray_search(bitarrayobject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"", "", "", "right", NULL};
    Py_ssize_t start = 0, stop = PY_SSIZE_T_MAX;
    int vi = -1, right = 0;
    bitarrayobject *sub = NULL;
    PyObject *obj;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|nni", kwlist,
                                     &obj, &start, &stop, &right))
        return NULL;

    if (PyIndex_Check(obj)) {
        if (!conv_pybit(obj, &vi))
            return NULL;
    }
    else if (bitarray_Check(obj)) {
        sub = (bitarrayobject *) obj;
    }
    else {
        return PyErr_Format(PyExc_TypeError, "sub_bitarray must be bitarray "
                            "or int, not '%s'", Py_TYPE(obj)->tp_name);
    }

    return searchiter_new(self, sub, vi, start, stop, right);
}

PyDoc_STRVAR(search_doc,
"search(sub_bitarray, start=0, stop=<end>, /, right=False) -> iterator\n\
\n\
Return iterator over indices where sub_bitarray is found, such that\n\
sub_bitarray is contained within `[start:stop]`.\n\
The indices are iterated in ascending order (from lowest to highest),\n\
unless `right=True`, which will iterate in descending order (starting with\n\
rightmost match).");


/* Find the next match in the iterator's current range.  For a sub-bitarray
   search, set *width to its current length; leave it unchanged when searching
   for a single bit.  Return the match position, -1 if exhausted, or -2 on
   error. */
static Py_ssize_t
searchiter_find(searchiterobject *it, Py_ssize_t *width)
{
    bitarrayobject *self = it->self;
    Py_ssize_t start, stop, pos;
    int right;

    Py_BEGIN_CRITICAL_SECTION(it);
    start = it->start;
    stop = it->stop;
    right = it->right;
    Py_END_CRITICAL_SECTION();

    assert(start >= 0);

    if (it->sub) {
#ifdef Py_GIL_DISABLED
        PyMutex_Lock(&it->findstate_mutex);
#endif
        Py_BEGIN_CRITICAL_SECTION2(self, it->sub);
        if (start > self->nbits || stop < 0 || stop > self->nbits) {
            pos = -1;
        }
        else {
            *width = it->sub->nbits;
            pos = find_sub(self, it->sub, start, stop, right, &it->findstate);
        }
        Py_END_CRITICAL_SECTION2();
#ifdef Py_GIL_DISABLED
        PyMutex_Unlock(&it->findstate_mutex);
#endif
    }
    else {
        Py_BEGIN_CRITICAL_SECTION(self);
        if (start > self->nbits || stop < 0 || stop > self->nbits)
            pos = -1;
        else
            pos = find_bit(self, it->vi, start, stop, right);
        Py_END_CRITICAL_SECTION();
    }

    return pos;
}

static PyObject *
searchiter_next(searchiterobject *it)
{
    Py_ssize_t pos, width = 1;

    pos = searchiter_find(it, &width);
    if (pos < 0)  /* exhausted (-1) or error already set (-2) */
        return NULL;

    /* update start / stop for next iteration */
    Py_BEGIN_CRITICAL_SECTION(it);
    if (it->right)
        it->stop = pos + width - 1;
    else
        it->start = pos + 1;
    Py_END_CRITICAL_SECTION();

    return PyLong_FromSsize_t(pos);
}

static void
searchiter_dealloc(searchiterobject *it)
{
    PyObject_GC_UnTrack(it);
    Py_DECREF(it->self);
    Py_XDECREF(it->sub);
    PyMem_Free(it->findstate);
    PyObject_GC_Del(it);
}

static int
searchiter_traverse(searchiterobject *it, visitproc visit, void *arg)
{
    Py_VISIT(it->self);
    Py_VISIT(it->sub);
    return 0;
}

static PyTypeObject SearchIter_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "bitarray.searchiterator",                /* tp_name */
    sizeof(searchiterobject),                 /* tp_basicsize */
    0,                                        /* tp_itemsize */
    /* methods */
    (destructor) searchiter_dealloc,          /* tp_dealloc */
    0,                                        /* tp_print */
    0,                                        /* tp_getattr */
    0,                                        /* tp_setattr */
    0,                                        /* tp_compare */
    0,                                        /* tp_repr */
    0,                                        /* tp_as_number */
    0,                                        /* tp_as_sequence */
    0,                                        /* tp_as_mapping */
    0,                                        /* tp_hash */
    0,                                        /* tp_call */
    0,                                        /* tp_str */
    PyObject_GenericGetAttr,                  /* tp_getattro */
    0,                                        /* tp_setattro */
    0,                                        /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,  /* tp_flags */
    0,                                        /* tp_doc */
    (traverseproc) searchiter_traverse,       /* tp_traverse */
    0,                                        /* tp_clear */
    0,                                        /* tp_richcompare */
    0,                                        /* tp_weaklistoffset */
    PyObject_SelfIter,                        /* tp_iter */
    (iternextfunc) searchiter_next,           /* tp_iternext */
    0,                                        /* tp_methods */
};

/*********************** bitarray method definitions **********************/

static PyMethodDef bitarray_methods[] = {
    {"all",          (PyCFunction) bitarray_all,         METH_NOARGS,
     all_doc},
    {"any",          (PyCFunction) bitarray_any,         METH_NOARGS,
     any_doc},
    {"append",       (PyCFunction) bitarray_append,      METH_O,
     append_doc},
    {"buffer_info",  (PyCFunction) bitarray_buffer_info, METH_NOARGS,
     buffer_info_doc},
    {"bytereverse",  (PyCFunction) bitarray_bytereverse, METH_VARARGS,
     bytereverse_doc},
    {"clear",        (PyCFunction) bitarray_clear,       METH_NOARGS,
     clear_doc},
    {"copy",         (PyCFunction) bitarray_copy,        METH_NOARGS,
     copy_doc},
    {"count",        (PyCFunction) bitarray_count,       METH_VARARGS,
     count_doc},
    {"decode",       (PyCFunction) bitarray_decode,      METH_O,
     decode_doc},
    {"encode",       (PyCFunction) bitarray_encode,      METH_VARARGS,
     encode_doc},
    {"extend",       (PyCFunction) bitarray_extend,      METH_O,
     extend_doc},
    {"fill",         (PyCFunction) bitarray_fill,        METH_VARARGS,
     fill_doc},
    {"find",         (PyCFunction) bitarray_find,        METH_VARARGS |
                                                         METH_KEYWORDS,
     find_doc},
    {"frombytes",    (PyCFunction) bitarray_frombytes,   METH_O,
     frombytes_doc},
    {"fromfile",     (PyCFunction) bitarray_fromfile,    METH_VARARGS,
     fromfile_doc},
    {"index",        (PyCFunction) bitarray_index,       METH_VARARGS |
                                                         METH_KEYWORDS,
     index_doc},
    {"insert",       (PyCFunction) bitarray_insert,      METH_VARARGS,
     insert_doc},
    {"invert",       (PyCFunction) bitarray_invert,      METH_VARARGS,
     invert_doc},
    {"pack",         (PyCFunction) bitarray_pack,        METH_O,
     pack_doc},
    {"pop",          (PyCFunction) bitarray_pop,         METH_VARARGS,
     pop_doc},
    {"remove",       (PyCFunction) bitarray_remove,      METH_O,
     remove_doc},
    {"reverse",      (PyCFunction) bitarray_reverse,     METH_NOARGS,
     reverse_doc},
    {"rotate",       (PyCFunction) bitarray_rotate,      METH_VARARGS,
     rotate_doc},
    {"search",       (PyCFunction) bitarray_search,      METH_VARARGS |
                                                         METH_KEYWORDS,
     search_doc},
    {"setall",       (PyCFunction) bitarray_setall,      METH_O,
     setall_doc},
    {"sort",         (PyCFunction) bitarray_sort,        METH_VARARGS |
                                                         METH_KEYWORDS,
     sort_doc},
    {"to01",         (PyCFunction) bitarray_to01,        METH_VARARGS |
                                                         METH_KEYWORDS,
     to01_doc},
    {"tobytes",      (PyCFunction) bitarray_tobytes,     METH_NOARGS,
     tobytes_doc},
    {"__bytes__",    (PyCFunction) bitarray_tobytes,     METH_NOARGS,
     tobytes_doc},
    {"tofile",       (PyCFunction) bitarray_tofile,      METH_O,
     tofile_doc},
    {"tolist",       (PyCFunction) bitarray_tolist,      METH_NOARGS,
     tolist_doc},
    {"unpack",       (PyCFunction) bitarray_unpack,      METH_VARARGS |
                                                         METH_KEYWORDS,
     unpack_doc},

    {"__copy__",     (PyCFunction) bitarray_copy,        METH_NOARGS,
     copy_doc},
    {"__deepcopy__", (PyCFunction) bitarray_copy,        METH_O,
     copy_doc},
    {"__reduce__",   (PyCFunction) bitarray_reduce,      METH_NOARGS,
     reduce_doc},
    {"__sizeof__",   (PyCFunction) bitarray_sizeof,      METH_NOARGS,
     sizeof_doc},
    {"_freeze",      (PyCFunction) bitarray_freeze,      METH_NOARGS,  0},
    {"_release",     (PyCFunction) bitarray_release,     METH_NOARGS,  0},

#ifndef NDEBUG
    /* functionality exposed in debug mode for testing */
    {"_shift_r8",    (PyCFunction) bitarray_shift_r8,    METH_VARARGS, 0},
    {"_copy_n",      (PyCFunction) bitarray_copy_n,      METH_VARARGS, 0},
    {"_overlap",     (PyCFunction) bitarray_overlap,     METH_O,       0},
#endif

    {NULL}  /* sentinel */
};

/* ------------------------ bitarray initialization -------------------- */

/* create a new bitarray object whose buffer is imported from another object
   which exposes the buffer protocol */
static PyObject *
newbitarray_from_buffer(PyTypeObject *type, PyObject *buffer, int endian)
{
    Py_buffer view;
    bitarrayobject *obj;

    if (PyObject_GetBuffer(buffer, &view, PyBUF_SIMPLE) < 0)
        return NULL;

    obj = (bitarrayobject *) type->tp_alloc(type, 0);
    if (obj == NULL) {
        PyBuffer_Release(&view);
        return NULL;
    }
    if (bytes2bits(view.len, 0) < 0)
        goto error;

    Py_SET_SIZE(obj, view.len);
    obj->ob_item = (char *) view.buf;
    obj->allocated = 0;       /* no buffer allocated (in this object) */
    obj->nbits = 8 * view.len;
    obj->endian = endian;
    obj->ob_exports = 0;
    obj->weakreflist = NULL;
    obj->readonly = view.readonly;

    obj->buffer = PyMem_New(Py_buffer, 1);
    if (obj->buffer == NULL) {
        PyErr_NoMemory();
        goto error;
    }
    memcpy(obj->buffer, &view, sizeof(Py_buffer));

    return (PyObject *) obj;

 error:
    PyObject_Del(obj);
    PyBuffer_Release(&view);
    return NULL;
}

/* return new bitarray of length 'index', 'endian', and
   'init_zero' (initialize buffer with zeros) */
static PyObject *
newbitarray_from_index(PyTypeObject *type, PyObject *index,
                       int endian, int init_zero)
{
    bitarrayobject *res;
    Py_ssize_t nbits;

    assert(PyIndex_Check(index));
    nbits = PyNumber_AsSsize_t(index, PyExc_OverflowError);
    if (nbits == -1 && PyErr_Occurred())
        return NULL;

    if (nbits < 0) {
        PyErr_SetString(PyExc_ValueError, "bitarray length must be >= 0");
        return NULL;
    }

    res = newbitarrayobject(type, nbits, endian);
    if (res == NULL)
        return NULL;

    if (init_zero && nbits)
        memset(res->ob_item, 0x00, (size_t) Py_SIZE(res));

    return (PyObject *) res;
}

/* return new bitarray from bytes-like object */
static PyObject *
newbitarray_from_bytes(PyTypeObject *type, PyObject *buffer, int endian)
{
    bitarrayobject *res = NULL;
    Py_buffer view;

    if (PyObject_GetBuffer(buffer, &view, PyBUF_SIMPLE) < 0)
        return NULL;

    if (bytes2bits(view.len, 0) < 0)
        goto finish;

    res = newbitarrayobject(type, 8 * view.len, endian);
    if (res == NULL)
        goto finish;

    assert(Py_SIZE(res) == view.len);
    if (view.len) {
        Py_BEGIN_CRITICAL_SECTION(buffer);
        memcpy(res->ob_item, (char *) view.buf, (size_t) view.len);
        Py_END_CRITICAL_SECTION();
    }
 finish:
    PyBuffer_Release(&view);
    return (PyObject *) res;
}

/* As of bitarray version 2.9.0, "bitarray(nbits)" will initialize all items
   to 0 (previously, the buffer was uninitialized).
   However, for speed, one might want to create an uninitialized bitarray.
   In 2.9.1, we added the ability to create uninitialized bitarrays again,
   using "bitarray(nbits, endian, Ellipsis)".
*/
static PyObject *
bitarray_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"", "endian", "buffer", NULL};
    PyObject *initializer = Py_None, *buffer = Py_None;
    bitarrayobject *res;
    char *endian_str = NULL;
    int endian, ret;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|OzO:bitarray", kwlist,
                                     &initializer, &endian_str, &buffer))
        return NULL;

    if ((endian = endian_from_string(endian_str)) < 0)
        return NULL;

    /* import buffer */
    if (buffer != Py_None && buffer != Py_Ellipsis) {
        if (initializer != Py_None) {
            PyErr_SetString(PyExc_TypeError,
                            "buffer requires no initializer argument");
            return NULL;
        }
        return newbitarray_from_buffer(type, buffer, endian);
    }

    /* no arg / None */
    if (initializer == Py_None)
        return (PyObject *) newbitarrayobject(type, 0, endian);

    /* bool */
    if (PyBool_Check(initializer)) {
        PyErr_SetString(PyExc_TypeError,
                        "cannot create bitarray from 'bool' object");
        return NULL;
    }

    /* index (a number) */
    if (PyIndex_Check(initializer))
        return newbitarray_from_index(type, initializer, endian,
                                      buffer == Py_None);

    /* bytes or bytearray */
    if (PyBytes_Check(initializer) || PyByteArray_Check(initializer))
        return newbitarray_from_bytes(type, initializer, endian);

    /* bitarray: use its bit-endianness when endian argument is None */
    if (bitarray_Check(initializer) && endian_str == NULL)
        endian = ((bitarrayobject *) initializer)->endian;

    /* empty bitarray to be extended below */
    if ((res = newbitarrayobject(type, 0, endian)) == NULL)
        return NULL;

    if (bitarray_Check(initializer)) {
        Py_BEGIN_CRITICAL_SECTION(initializer);
        ret = extend_bitarray(res, (bitarrayobject *) initializer);
        Py_END_CRITICAL_SECTION();
    }
    else {  /* leave remaining type dispatch to extend method */
        ret = extend_dispatch(res, initializer);
    }

    if (ret < 0) {
        Py_DECREF(res);
        return NULL;
    }
    return (PyObject *) res;
}


static PyObject *
richcompare_lock_held(bitarrayobject *va, bitarrayobject *wa, int op)
{
    Py_ssize_t vs = va->nbits, ws = wa->nbits, i, c;
    char *vb = va->ob_item, *wb = wa->ob_item;

    if (op == Py_EQ || op == Py_NE) {
        /* shortcuts for EQ/NE */
        if (vs != ws) {
            /* if sizes differ, the bitarrays differ */
            return PyBool_FromLong(op == Py_NE);
        }
        else if (va->endian == wa->endian) {
            /* sizes and endianness are the same - use memcmp() */
            int cmp = (vs >= 8) ? memcmp(vb, wb, (size_t) vs / 8) : 0;

            if (cmp == 0 && vs % 8)  /* if equal, compare remaining bits */
                cmp = zlc(va) != zlc(wa);

            return PyBool_FromLong((cmp == 0) ^ (op == Py_NE));
        }
    }

    /* search for the first index where items are different */
    c = Py_MIN(vs, ws) / 8;  /* common buffer size */
    i = 0;                   /* byte index */
    if (va->endian == wa->endian) {
        /* equal endianness - skip ahead by comparing bytes directly */
        while (i < c && vb[i] == wb[i])
            i++;
    }
    else {
        /* opposite endianness - compare with reversed byte */
        while (i < c && vb[i] == reverse_trans[(unsigned char) wb[i]])
            i++;
    }
    i *= 8;  /* i is now the bit index up to which we compared bytes */

    for (; i < vs && i < ws; i++) {
        int vi = getbit(va, i);
        int wi = getbit(wa, i);

        if (vi != wi)
            /* we have an item that differs */
            Py_RETURN_RICHCOMPARE(vi, wi, op);
    }

    /* no more items to compare -- compare sizes */
    Py_RETURN_RICHCOMPARE(vs, ws, op);
}

static PyObject *
richcompare(PyObject *v, PyObject *w, int op)
{
    PyObject *res;

    if (!bitarray_Check(v) || !bitarray_Check(w))
        return Py_NewRef(Py_NotImplemented);

    Py_BEGIN_CRITICAL_SECTION2(v, w);
    res = richcompare_lock_held((bitarrayobject *) v,
                                (bitarrayobject *) w, op);
    Py_END_CRITICAL_SECTION2();

    return res;
}

/***************************** bitarray iterator **************************/

typedef struct {
    PyObject_HEAD
    bitarrayobject *self;            /* bitarray we're iterating over */
    Py_ssize_t index;                /* current index in bitarray */
} bitarrayiterobject;

static PyTypeObject BitarrayIter_Type;

/* create a new initialized bitarray iterator object, this object is
   returned when calling iter(a) */
static PyObject *
bitarray_iter(bitarrayobject *self)
{
    bitarrayiterobject *it;

    it = PyObject_GC_New(bitarrayiterobject, &BitarrayIter_Type);
    if (it == NULL)
        return NULL;

    Py_INCREF(self);
    it->self = self;
    it->index = 0;
    PyObject_GC_Track(it);
    return (PyObject *) it;
}

static PyObject *
bitarrayiter_next(bitarrayiterobject *it)
{
    int vi;

    Py_BEGIN_CRITICAL_SECTION2(it, it->self);
    if (it->index < it->self->nbits) {
        vi = getbit(it->self, it->index++);
    }
    else {
        vi = -1;  /* stop iteration */
    }
    Py_END_CRITICAL_SECTION2();

    return (vi < 0) ? NULL : PyLong_FromLong(vi);
}

static void
bitarrayiter_dealloc(bitarrayiterobject *it)
{
    PyObject_GC_UnTrack(it);
    Py_DECREF(it->self);
    PyObject_GC_Del(it);
}

static int
bitarrayiter_traverse(bitarrayiterobject *it, visitproc visit, void *arg)
{
    Py_VISIT(it->self);
    return 0;
}

static PyTypeObject BitarrayIter_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "bitarray.bitarrayiterator",              /* tp_name */
    sizeof(bitarrayiterobject),               /* tp_basicsize */
    0,                                        /* tp_itemsize */
    /* methods */
    (destructor) bitarrayiter_dealloc,        /* tp_dealloc */
    0,                                        /* tp_print */
    0,                                        /* tp_getattr */
    0,                                        /* tp_setattr */
    0,                                        /* tp_compare */
    0,                                        /* tp_repr */
    0,                                        /* tp_as_number */
    0,                                        /* tp_as_sequence */
    0,                                        /* tp_as_mapping */
    0,                                        /* tp_hash */
    0,                                        /* tp_call */
    0,                                        /* tp_str */
    PyObject_GenericGetAttr,                  /* tp_getattro */
    0,                                        /* tp_setattro */
    0,                                        /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,  /* tp_flags */
    0,                                        /* tp_doc */
    (traverseproc) bitarrayiter_traverse,     /* tp_traverse */
    0,                                        /* tp_clear */
    0,                                        /* tp_richcompare */
    0,                                        /* tp_weaklistoffset */
    PyObject_SelfIter,                        /* tp_iter */
    (iternextfunc) bitarrayiter_next,         /* tp_iternext */
    0,                                        /* tp_methods */
};

/******************** bitarray buffer export interface ********************/
/*
   Here we create bitarray_as_buffer for exporting bitarray buffers.
   Buffer imports are handled in newbitarray_from_buffer().
*/

static int
bitarray_getbuffer(bitarrayobject *self, Py_buffer *view, int flags)
{
    int ret;

    if (view == NULL) {
        Py_BEGIN_CRITICAL_SECTION(self);
        self->ob_exports++;
        Py_END_CRITICAL_SECTION();
        return 0;
    }

    Py_BEGIN_CRITICAL_SECTION(self);
    ret = PyBuffer_FillInfo(view,
                            (PyObject *) self,  /* exporter */
                            (void *) self->ob_item,
                            Py_SIZE(self),
                            self->readonly,
                            flags);
    if (ret >= 0)
        self->ob_exports++;

    Py_END_CRITICAL_SECTION();

    return ret;
}

static void
bitarray_releasebuffer(bitarrayobject *self, Py_buffer *view)
{
    Py_BEGIN_CRITICAL_SECTION(self);
    self->ob_exports--;
    Py_END_CRITICAL_SECTION();
}

static PyBufferProcs bitarray_as_buffer = {
    (getbufferproc) bitarray_getbuffer,
    (releasebufferproc) bitarray_releasebuffer,
};

/***************************** Bitarray Type ******************************/

PyDoc_STRVAR(bitarraytype_doc,
"bitarray(initializer=0, /, endian='big', buffer=None) -> bitarray\n\
\n\
Return a new bitarray object whose items are bits initialized from\n\
the optional initializer, and bit-endianness.\n\
The initializer may be one of the following types:\n\
a.) `int` bitarray, initialized to zeros, of given length\n\
b.) `bytes` or `bytearray` to initialize buffer directly\n\
c.) `str` of 0s and 1s, ignoring whitespace and \"_\"\n\
d.) iterable of integers 0 or 1.\n\
\n\
Optional keyword arguments:\n\
\n\
`endian`: Specifies the bit-endianness of the created bitarray object.\n\
Allowed values are `big` and `little` (the default is `big`).\n\
The bit-endianness affects the buffer representation of the bitarray.\n\
\n\
`buffer`: Any object which exposes a buffer.  When provided, `initializer`\n\
cannot be present (or has to be `None`).  The imported buffer may be\n\
read-only or writable, depending on the object type.");


static PyTypeObject Bitarray_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "bitarray.bitarray",                      /* tp_name */
    sizeof(bitarrayobject),                   /* tp_basicsize */
    0,                                        /* tp_itemsize */
    /* methods */
    (destructor) bitarray_dealloc,            /* tp_dealloc */
    0,                                        /* tp_print */
    0,                                        /* tp_getattr */
    0,                                        /* tp_setattr */
    0,                                        /* tp_compare */
    (reprfunc) bitarray_repr,                 /* tp_repr */
    &bitarray_as_number,                      /* tp_as_number */
    &bitarray_as_sequence,                    /* tp_as_sequence */
    &bitarray_as_mapping,                     /* tp_as_mapping */
    0,                                        /* tp_hash */
    0,                                        /* tp_call */
    0,                                        /* tp_str */
    PyObject_GenericGetAttr,                  /* tp_getattro */
    0,                                        /* tp_setattro */
    &bitarray_as_buffer,                      /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE, /* tp_flags */
    bitarraytype_doc,                         /* tp_doc */
    0,                                        /* tp_traverse */
    0,                                        /* tp_clear */
    richcompare,                              /* tp_richcompare */
    offsetof(bitarrayobject, weakreflist),    /* tp_weaklistoffset */
    (getiterfunc) bitarray_iter,              /* tp_iter */
    0,                                        /* tp_iternext */
    bitarray_methods,                         /* tp_methods */
    0,                                        /* tp_members */
    bitarray_getset,                          /* tp_getset */
    0,                                        /* tp_base */
    0,                                        /* tp_dict */
    0,                                        /* tp_descr_get */
    0,                                        /* tp_descr_set */
    0,                                        /* tp_dictoffset */
    0,                                        /* tp_init */
    PyType_GenericAlloc,                      /* tp_alloc */
    bitarray_new,                             /* tp_new */
    PyObject_Del,                             /* tp_free */
};

/***************************** Module functions ***************************/

static PyObject *
bits2bytes(PyObject *module, PyObject *n)
{
    PyObject *zero, *seven, *eight, *a, *b;
    int cmp_res;

    if (!PyLong_Check(n))
        return PyErr_Format(PyExc_TypeError, "'int' object expected, "
                            "got '%s'", Py_TYPE(n)->tp_name);

    if ((zero = PyLong_FromLong(0)) == NULL)
        return NULL;
    cmp_res = PyObject_RichCompareBool(n, zero, Py_LT);
    Py_DECREF(zero);

    if (cmp_res < 0)
        return NULL;
    if (cmp_res) {
        PyErr_SetString(PyExc_ValueError, "non-negative int expected");
        return NULL;
    }

    if ((seven = PyLong_FromLong(7)) == NULL)
        return NULL;
    a = PyNumber_Add(n, seven);          /* a = n + 7 */
    Py_DECREF(seven);
    if (a == NULL)
        return NULL;

    if ((eight = PyLong_FromLong(8)) == NULL) {
        Py_DECREF(a);
        return NULL;
    }
    b = PyNumber_FloorDivide(a, eight);  /* b = a // 8 */
    Py_DECREF(eight);
    Py_DECREF(a);

    return b;
}

PyDoc_STRVAR(bits2bytes_doc,
"bits2bytes(n, /) -> int\n\
\n\
Return the number of bytes necessary to store n bits.");


static PyObject *
reconstructor(PyObject *module, PyObject *args)
{
    PyTypeObject *type;
    Py_ssize_t nbytes, nbits;
    PyObject *bytes;
    bitarrayobject *res;
    char *endian_str;
    int endian, padbits, readonly;

    if (!PyArg_ParseTuple(args, "OOsii:_bitarray_reconstructor",
                          &type, &bytes, &endian_str, &padbits, &readonly))
        return NULL;

    if (!PyType_Check(type))
        return PyErr_Format(PyExc_TypeError, "first argument must be a type "
                            "object, got '%s'", Py_TYPE(type)->tp_name);

    if (!PyType_IsSubtype(type, &Bitarray_Type))
        return PyErr_Format(PyExc_TypeError, "'%s' is not a subtype of "
                            "bitarray", type->tp_name);

    if (!PyBytes_Check(bytes))
        return PyErr_Format(PyExc_TypeError, "second argument must be bytes, "
                            "got '%s'", Py_TYPE(bytes)->tp_name);

    if ((endian = endian_from_string(endian_str)) < 0)
        return NULL;

    nbytes = PyBytes_GET_SIZE(bytes);
    if (padbits < 0 || padbits > 7 || (nbytes == 0 && padbits))
        return PyErr_Format(PyExc_ValueError,
                            "invalid number of pad bits: %d", padbits);

    nbits = bytes2bits(nbytes, padbits);
    if (nbits < 0)
        return NULL;

    res = newbitarrayobject(type, nbits, endian);
    if (res == NULL)
        return NULL;
    assert(Py_SIZE(res) == nbytes);
    if (nbytes)
        memcpy(res->ob_item, PyBytes_AS_STRING(bytes), (size_t) nbytes);
    if (readonly) {
        set_padbits(res);
        res->readonly = 1;
    }
    return (PyObject *) res;
}


static PyObject *
get_default_endian(PyObject *module)
{
    return PyUnicode_FromString(ENDIAN_STR(ENDIAN_DEFAULT));
}

PyDoc_STRVAR(get_default_endian_doc,
"get_default_endian() -> str\n\
\n\
Return the default bit-endianness for new bitarray objects being created.");


static PyObject *
sysinfo(PyObject *module, PyObject *args)
{
    char *key;

    if (!PyArg_ParseTuple(args, "s:sysinfo", &key))
        return NULL;

#define R(k, v)                             \
    if (strcmp(key, k) == 0)                \
        return PyLong_FromLong((long) (v))

    R("void*", SIZEOF_VOID_P);
    R("size_t", sizeof(size_t));
    R("bitarrayobject", sizeof(bitarrayobject));
    R("decodetreeobject", sizeof(decodetreeobject));
    R("binode", sizeof(binode));
    R("PY_LITTLE_ENDIAN", PY_LITTLE_ENDIAN);
    R("PY_BIG_ENDIAN", PY_BIG_ENDIAN);
    R("HAVE_BUILTIN_BSWAP64", HAVE_BUILTIN_BSWAP64);
#ifdef Py_GIL_DISABLED   /* Python configured using --disable-gil */
    R("Py_GIL_DISABLED", 1);
#else
    R("Py_GIL_DISABLED", 0);
#endif
#ifdef Py_DEBUG          /* Python configured using --with-pydebug  */
    R("Py_DEBUG", 1);
#else
    R("Py_DEBUG", 0);
#endif
#ifndef NDEBUG           /* bitarray compiled without -DNDEBUG */
    R("DEBUG", 1);
#else
    R("DEBUG", 0);
#endif

    PyErr_SetString(PyExc_KeyError, key);
    return NULL;
#undef R
}

PyDoc_STRVAR(sysinfo_doc,
"sysinfo(key) -> int\n\
\n\
Return system- and compile-specific information given a key.");


#ifndef NDEBUG
static PyObject *
mod_findstate(PyObject *module, PyObject *args)
{
    bitarrayobject *a;
    int endian, ret;
    findstate *state = NULL;
    char *endian_str;
    PyObject *res;

    if (!PyArg_ParseTuple(args, "O!s", &Bitarray_Type, (PyObject *) &a,
                          &endian_str))
        return NULL;
    if ((endian = endian_from_string(endian_str)) < 0)
        return NULL;

    Py_BEGIN_CRITICAL_SECTION(a);
    ret = findstate_update(&state, a, endian);
    Py_END_CRITICAL_SECTION();

    if (ret < 0)
        return NULL;

    res = Py_BuildValue("iiy#y#",
                        state->abits, (int) state->pattern,
                        state->prefix, (Py_ssize_t) 256,
                        state->suffix, (Py_ssize_t) 256);
    PyMem_Free(state);
    return res;
}
#endif


static PyMethodDef module_functions[] = {
    {"bits2bytes",         (PyCFunction) bits2bytes,         METH_O,
     bits2bytes_doc},
    {"_bitarray_reconstructor",
                           (PyCFunction) reconstructor,      METH_VARARGS,
     reduce_doc},
    {"get_default_endian", (PyCFunction) get_default_endian, METH_NOARGS,
     get_default_endian_doc},
    {"sysinfo",            (PyCFunction) sysinfo,            METH_VARARGS,
     sysinfo_doc},

#ifndef NDEBUG
    {"_findstate",         (PyCFunction) mod_findstate,      METH_VARARGS, 0},
#endif

    {NULL}  /* sentinel */
};

/******************************* Install Module ***************************/

/* Provide the exact Bitarray_Type pointer using a PyCapsule. */
static int
add_capsule(PyObject *module)
{
    PyObject *capsule;

    capsule = PyCapsule_New((void *) &Bitarray_Type,
                            "bitarray._bitarray._C_API", NULL);
    if (capsule == NULL)
        return -1;

    if (PyModule_AddObject(module, "_C_API", capsule) < 0) {
        Py_DECREF(capsule);
        return -1;
    }
    return 0;
}

/* register bitarray as collections.abc.MutableSequence */
static int
register_abc(void)
{
    PyObject *abc_module, *mutablesequence, *res;

    abc_module = PyImport_ImportModule("collections.abc");
    if (abc_module == NULL)
        return -1;

    mutablesequence = PyObject_GetAttrString(abc_module, "MutableSequence");
    Py_DECREF(abc_module);
    if (mutablesequence == NULL)
        return -1;

    res = PyObject_CallMethod(mutablesequence, "register", "O",
                              (PyObject *) &Bitarray_Type);
    Py_DECREF(mutablesequence);
    if (res == NULL)
        return -1;

    Py_DECREF(res);
    return 0;
}

static int
add_type(PyObject *module, const char *name, PyTypeObject *type)
{
    if (PyType_Ready(type) < 0)
        return -1;

    Py_INCREF(type);
    if (PyModule_AddObject(module, name, (PyObject *) type) < 0) {
        Py_DECREF(type);
        return -1;
    }
    return 0;
}

static PyModuleDef moduledef = {
    PyModuleDef_HEAD_INIT, "_bitarray", 0, -1, module_functions,
};

PyMODINIT_FUNC
PyInit__bitarray(void)
{
    PyObject *module;

    /* setup translation table, which maps each byte to its reversed:
       reverse_trans = {0x00, 0x80, 0x40, 0xc0, 0x20, 0xa0, ..., 0xff} */
    setup_table(reverse_trans, 'r');

    module = PyModule_Create(&moduledef);
    if (module == NULL)
        return NULL;

#ifdef Py_GIL_DISABLED
    if (PyUnstable_Module_SetGIL(module, Py_MOD_GIL_NOT_USED) < 0)
        goto error;
#endif

    if (add_type(module, "bitarray", &Bitarray_Type) < 0 ||
        add_type(module, "decodetree", &DecodeTree_Type) < 0 ||
        add_type(module, "decodeiterator", &DecodeIter_Type) < 0)
        goto error;

    if (PyType_Ready(&BitarrayIter_Type) < 0 ||
        PyType_Ready(&SearchIter_Type) < 0)
        goto error;

    if (add_capsule(module) < 0)
        goto error;

    if (register_abc() < 0)
        goto error;

    if (PyModule_AddStringMacro(module, BITARRAY_VERSION) < 0)
        goto error;

    return module;
 error:
    Py_DECREF(module);
    return NULL;
}
