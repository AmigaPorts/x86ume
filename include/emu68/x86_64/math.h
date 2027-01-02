/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

static inline double mathSqrt(double value)
{
    __asm__ volatile("sqrtsd %0, %0" : "+x"(value));
    return value;
}

static inline double mathFabs(double value)
{
    union { double value; uint64_t bits; } result = { value };
    result.bits &= UINT64_C(0x7fffffffffffffff);
    return result.value;
}
