/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MADEINHEAVEN_RATE_MATH_H
#define MADEINHEAVEN_RATE_MATH_H

static u64 cm_magnitude(s64 value)
{
    return value < 0 ? 0ULL - (u64)value : (u64)value;
}

/* Avoid compiler runtime helpers for 128-bit division in a kernel module. */
static bool cm_divide_wide(unsigned __int128 value, u64 divisor, u64 *result)
{
    u64 high, low, quotient = 0;
    unsigned int bit;

    if (!divisor)
        return false;
    high = value >> 64;
    low = value;
    if (!high) {
        *result = low / divisor;
        return true;
    }
    if (high >= divisor)
        return false;
    for (bit = 64; bit--;) {
        bool carry = high >> 63;

        high = (high << 1) | ((low >> bit) & 1);
        if (carry || high >= divisor) {
            high -= divisor;
            quotient |= 1ULL << bit;
        }
    }
    *result = quotient;
    return true;
}

static bool cm_signed_scale(s64 value, u64 multiplier, u64 divisor,
                            bool reverse, s64 *result)
{
    u64 magnitude;
    bool negative = (value < 0) != reverse;

    if (!cm_divide_wide((unsigned __int128)cm_magnitude(value) * multiplier,
                        divisor, &magnitude) ||
        magnitude > (negative ? 1ULL << 63 : (1ULL << 63) - 1))
        return false;
    *result = negative ? (s64)(0ULL - magnitude) : (s64)magnitude;
    return true;
}

static bool cm_rate_is_one(s64 numerator, u64 denominator)
{
    return numerator > 0 && (u64)numerator == denominator;
}

static bool cm_forward_delta(s64 value, s64 numerator, u64 denominator,
                             s64 *result)
{
    return cm_signed_scale(value, cm_magnitude(numerator), denominator,
                            numerator < 0, result);
}

#endif
