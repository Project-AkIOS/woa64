/* The host floating-point environment while guest code runs. Licence: MIT.
 *
 * Scalar VFP instructions are done with the host's FPU in the guest's mode: FPSCR's control bits (AHP, DN, FZ,
 * RMode: 26..22) go to the host, and the host's cumulative exception flags (IOC DZC OFC UFC IXC, IDC: bits 0..4, 7)
 * are FPSCR's. On AArch64 FPCR and FPSR use exactly those bit positions and meanings, so the device gets the
 * architected rounding, flush-to-zero, default-NaN and NaN propagation for free. The x86-64 test build maps the
 * rounding mode and the five IEEE flags through <fenv.h> (no FZ / DN / IDC there).
 * Advanced SIMD instructions use the "standard FPSCR value" instead (round to nearest, FZ, DN): neon.c flushes and
 * replaces NaNs in software and switches the host to round-to-nearest around them when the guest asked otherwise.
 */
#ifndef FPENV_H
#define FPENV_H
#include <stdint.h>

#define FPSCR_CTRL   0x07c00000u    /* AHP DN FZ RMode */
#define FPSCR_RMODE  0x00c00000u
#define FPSCR_CUMUL  0x0000009fu    /* IDC IXC UFC OFC DZC IOC */
#define FPSCR_IDC    0x80u
#define FPSCR_UFC    0x08u

#if defined(__aarch64__)
static inline void host_fp_mode(uint32_t fpscr)
{
    uint64_t v = fpscr & FPSCR_CTRL;                 /* never the trap enables: a trap would fault in the backend */
    __asm__ volatile("msr fpcr, %0" : : "r"(v) : "memory");
}
static inline uint32_t host_fp_flags(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, fpsr" : "=r"(v) : : "memory");
    return (uint32_t)v & FPSCR_CUMUL;
}
static inline void host_fp_clear(void) { __asm__ volatile("msr fpsr, xzr" : : : "memory"); }
#else
#include <fenv.h>
static inline void host_fp_mode(uint32_t fpscr)
{
    static const int m[4] = { FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO };
    fesetround(m[(fpscr >> 22) & 3]);
}
static inline uint32_t host_fp_flags(void)
{
    int f = fetestexcept(FE_ALL_EXCEPT);
    return (f & FE_INVALID ? 1u : 0) | (f & FE_DIVBYZERO ? 2u : 0) | (f & FE_OVERFLOW ? 4u : 0) |
           (f & FE_UNDERFLOW ? 8u : 0) | (f & FE_INEXACT ? 16u : 0);
}
static inline void host_fp_clear(void) { feclearexcept(FE_ALL_EXCEPT); }
#endif

#endif
