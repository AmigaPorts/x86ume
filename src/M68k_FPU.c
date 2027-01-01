/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "M68k_FPU.h"
#include "support.h"
#include "math/libm.h"

double PackedToDouble(packed_t value)
{
    double ret = 0.0;
    int exp = 0;
    uint64_t integer = 0;

    /* Packed infinities and NaNs have the same representation as extended ones. */
    if ((value.c[0] & 0x7f) == 0x7f && value.c[1] == 0xff)
    {
        union {
            uint64_t u64;
            double d;
        } u;

        u.u64 = Load96bit(0, (uintptr_t)&value);
        return u.d;
    }

    for (int i=4; i < 12; i++)
    {
        integer = integer * 10 + (value.c[i] >> 4);
        integer = integer * 10 + (value.c[i] & 0x0f);
    }

    exp = 100 * (value.c[0] & 0x0f) + 10 * (value.c[1] >> 4) + (value.c[1] & 0x0f);

    /* Keep integral packed values exact until the conversion to double.
       For instance, rounding 1.15 before scaling by 100 makes FINTRZ return 114. */
    if (!(value.c[0] & 0x40) && exp > 0 && exp <= 16)
    {
        uint64_t digits = (value.c[3] & 0x0f) * 10000000000000000ULL + integer;
        uint64_t scale = 1;

        for (int i = exp; i < 16; i++)
            scale *= 10;

        if (digits && digits % scale == 0)
        {
            int64_t n = digits / scale;
            return (double)((value.c[0] & 0x80) ? -n : n);
        }
    }

    ret = (double)(value.c[3] & 0x0f) + (double)integer / 1e16;

    if (value.c[0] & 0x80)
        ret = -ret;
    if (value.c[0] & 0x40)
        exp = -exp;

    /* Zero stays zero. With a large exponent it would be multiplied by infinity */
    if (ret == 0.0)
        return ret;

    ret = ret * exp10(exp);

    return ret;
}

/*
    Large integers for the conversion of double to packed decimal, least significant word first. The largest one
    is ten times 2^1074, the scale of the smallest double.
*/
#define BIG_WORDS   36

struct BigInt {
    int32_t     len;
    uint32_t    word[BIG_WORDS];
};

/* v = m * 2^shift */
static void Big_Set(struct BigInt *v, uint64_t m, int shift)
{
    v->len = shift / 32;
    for (int i=0; i < v->len; i++)
        v->word[i] = 0;

    shift &= 31;
    v->word[v->len++] = (uint32_t)(m << shift);
    v->word[v->len++] = (uint32_t)((m << shift) >> 32);
    v->word[v->len++] = shift ? (uint32_t)(m >> (64 - shift)) : 0;

    while (v->len > 0 && v->word[v->len - 1] == 0)
        v->len--;
}

static void Big_Mul(struct BigInt *v, uint32_t m)
{
    uint64_t carry = 0;

    for (int i=0; i < v->len; i++)
    {
        carry += (uint64_t)v->word[i] * m;
        v->word[i] = (uint32_t)carry;
        carry >>= 32;
    }
    if (carry)
        v->word[v->len++] = (uint32_t)carry;
}

static void Big_MulPow10(struct BigInt *v, int exp)
{
    for (; exp >= 9; exp -= 9)
        Big_Mul(v, 1000000000);
    for (; exp > 0; exp--)
        Big_Mul(v, 10);
}

static int Big_Cmp(const struct BigInt *a, const struct BigInt *b)
{
    if (a->len != b->len)
        return a->len < b->len ? -1 : 1;

    for (int i=a->len - 1; i >= 0; i--)
        if (a->word[i] != b->word[i])
            return a->word[i] < b->word[i] ? -1 : 1;

    return 0;
}

/* a -= b, a must not be smaller than b */
static void Big_Sub(struct BigInt *a, const struct BigInt *b)
{
    int64_t borrow = 0;

    for (int i=0; i < a->len; i++)
    {
        borrow += (int64_t)a->word[i] - (i < b->len ? b->word[i] : 0);
        a->word[i] = (uint32_t)borrow;
        borrow >>= 32;
    }
    while (a->len > 0 && a->word[a->len - 1] == 0)
        a->len--;
}

/*
    Convert to packed decimal. With k > 0 the result has k significant digits, otherwise -k digits right of the
    decimal point; always at least one and at most 17 digits. The digits are exact, the last one is rounded
    according to the rounding mode of FPCR.
*/
packed_t DoubleToPacked(double value, int k)
{
    union {
        double d;
        uint64_t u64;
    } u;
    packed_t ret;
    struct BigInt num, den;
    uint8_t digit[17];

    /* The packed-decimal k-factor is a signed seven-bit field. */
    k = (k & 0x3f) - (k & 0x40);

    u.d = value;

    const int negative = u.u64 >> 63;
    int exp2 = (u.u64 >> 52) & 0x7ff;
    uint64_t mant = u.u64 & 0x000fffffffffffffULL;

    ret.i[0] = 0;
    ret.i[1] = 0;
    ret.i[2] = 0;

    if (negative)
        ret.c[0] |= 0x80;

    /* Infinity and NaN: all bits of the exponent set, mantissa as in extended format */
    if (exp2 == 0x7ff)
    {
        ret.c[0] |= 0x7f;
        ret.c[1] = 0xff;
        if (mant)
        {
            /* A signalling NaN is stored quiet, below the explicit integer bit. */
            ret.i[1] = BE32(0xc0000000 | (uint32_t)(mant >> 21));
            ret.i[2] = BE32((uint32_t)(mant << 11));
        }
        return ret;
    }

    if (exp2 == 0 && mant == 0)
        return ret;

    /* |value| = mant * 2^exp2 */
    if (exp2)
        mant |= 0x0010000000000000ULL;
    else
        exp2 = 1;
    exp2 -= 0x3ff + 52;

    /* Decimal exponent, estimated from the binary one: log10(2) * 2^18 = 78913. It may be too small by one */
    int exp = ((63 - __builtin_clzll(mant) + exp2) * 78913) >> 18;

    /* |value| = num / den * 10^exp */
    Big_Set(&num, mant, exp2 > 0 ? exp2 : 0);
    Big_Set(&den, 1, exp2 < 0 ? -exp2 : 0);
    if (exp > 0)
        Big_MulPow10(&den, exp);
    else
        Big_MulPow10(&num, -exp);

    struct BigInt den10 = den;
    Big_Mul(&den10, 10);
    if (Big_Cmp(&num, &den10) >= 0)
    {
        den = den10;
        exp++;
    }

    int count = k > 0 ? k : exp + 1 - k;
    if (count > 17)
        count = 17;
    if (count < 1)
        count = 1;

    for (int i=0; i < count; i++)
    {
        if (i > 0)
            Big_Mul(&num, 10);

        digit[i] = 0;
        while (Big_Cmp(&num, &den) >= 0)
        {
            Big_Sub(&num, &den);
            digit[i]++;
        }
    }

    /* The rest is in num. Rounding modes: 0 nearest, 1 plus, 2 minus, 3 zero */
    if (num.len != 0)
    {
        int up = 0;

#if defined(__x86_64__)
        /* MXCSR encodes down and up in the opposite order to FPCR. */
        static const uint8_t modes[] = { 0, 2, 1, 3 };
        uint32_t mxcsr;
        __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
        unsigned rounding = modes[(mxcsr >> 13) & 3];
#else
        uint64_t fpcr;
        __asm__ volatile("mrs %0, FPCR":"=r"(fpcr));
        unsigned rounding = (fpcr >> 22) & 3;
#endif

        switch (rounding)
        {
            case 0:
                Big_Mul(&num, 2);
                int cmp = Big_Cmp(&num, &den);
                up = cmp > 0 || (cmp == 0 && (digit[count - 1] & 1));
                break;
            case 1:
                up = !negative;
                break;
            case 2:
                up = negative;
                break;
        }

        if (up)
        {
            int i = count - 1;

            while (i >= 0 && digit[i] == 9)
                digit[i--] = 0;

            if (i >= 0)
                digit[i]++;
            else
            {
                /* All digits were 9 */
                digit[0] = 1;
                exp++;
            }
        }
    }

    ret.c[3] = digit[0];
    for (int i=1; i < count; i++)
        ret.c[4 + ((i - 1) >> 1)] |= (i & 1) ? digit[i] << 4 : digit[i];

    if (exp < 0)
    {
        exp = -exp;
        ret.c[0] |= 0x40;
    }

    ret.c[0] |= exp / 100;
    ret.c[1] = ((exp / 10) % 10) << 4 | (exp % 10);

    return ret;
}

/*
    Returns reminder of absolute double number divided by 2, i.e. for any number it calculates result
    of number mod 2. Used by trigonometric functions
*/
double TrimDoubleRange(double a)
{
    union {
        uint64_t i;
        uint32_t i32[2];
        double d;
    } n, out;

    n.d = a;

    uint32_t exp = (n.i >> 52) & 0x7ff;
    uint64_t man = n.i & 0x000fffffffffffffULL;

    if (man && exp > 0x3ff && exp < (0x3ff + 52))
    {
        man = (man << (exp - 0x3ff)) & 0x001fffffffffffffULL;
        exp = 0x3ff;

        if (man) {
            int d = __builtin_clzll(man) - 11;

            if (d) {
                man = (man << (d)) & 0x000fffffffffffffULL;
                exp = exp - d;
            }
        }
        else
        {
            exp=0;
        }
    }
    else if (!man && exp > 0x3ff)
    {
        exp = 0;
    }

    out.i = man & ~0x0010000000000000ULL;
    out.i |= (uint64_t)exp << 52;

    return out.d;
}
