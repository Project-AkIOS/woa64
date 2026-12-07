/*
 * The Windows ARM32 division helpers the compiler calls for "/" and "%" (thumbv7 without hardware divide).
 * They come with the C runtime on Windows, not ntdll: the 15254 ARM32 ntdll does not export them, and importing
 * __rt_udiv from it made the guest loader fail with STATUS_ENTRYPOINT_NOT_FOUND (boot r16).
 *
 * ABI: divisor in r0, dividend in r1; quotient back in r0, remainder in r1 - a 64-bit return value (r0 low, r1 high).
 * Division by zero gives 0 / the dividend (the CRT raises an exception instead).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

typedef unsigned int       u32;
typedef unsigned long long u64;

static u64 udivmod (u32 n, u32 d)
{
    u32 q = 0, r = 0;
    int i;

    if (d == 0) {
        return (u64)n << 32;
    }

    for (i = 31; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1);
        if (r >= d) {
            r -= d;
            q |= 1u << i;
        }
    }

    return q | ((u64)r << 32);
}

u64 __rt_udiv (u32 divisor, u32 dividend)
{
    return udivmod (dividend, divisor);
}

u64 __rt_sdiv (int divisor, int dividend)
{
    u32 n = (dividend < 0) ? 0u - (u32)dividend : (u32)dividend;
    u32 d = (divisor < 0) ? 0u - (u32)divisor : (u32)divisor;
    u64 v = udivmod (n, d);
    u32 q = (u32)v, r = (u32)(v >> 32);

    if ((dividend < 0) != (divisor < 0)) {
        q = 0u - q;
    }

    if (dividend < 0) {
        r = 0u - r;                                     /* the remainder takes the dividend sign */
    }

    return q | ((u64)r << 32);
}
