/*
 * a32hello.exe: the first ARM32 program for the software WoW64 backend. Thumb-2, no CRT, imports ntdll only.
 * It computes a few things that need different parts of the interpreter (integer divide, long multiply, VFP, NEON
 * through ntdll's memcpy/memset), writes them to C:\Data\a32hello.txt and also opens a file whose name carries the
 * result, so the EL2 monitor's file-open trace shows it without reading the phone's disk: \??\C:\Data\A32-<x>-<y>.
 * Exit code 0x32 when every check passed. Licence: MIT.
 */
typedef long NTSTATUS;
typedef void *HANDLE;
typedef unsigned short WCHAR;
typedef unsigned long ULONG;

typedef struct { unsigned short Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING;
typedef struct { ULONG Length; HANDLE RootDirectory; UNICODE_STRING *ObjectName; ULONG Attributes;
                 void *SecurityDescriptor, *SecurityQualityOfService; } OBJECT_ATTRIBUTES;
typedef struct { union { NTSTATUS Status; void *Pointer; }; ULONG Information; } IO_STATUS_BLOCK;

__declspec(dllimport) NTSTATUS __stdcall NtCreateFile(HANDLE *, ULONG, OBJECT_ATTRIBUTES *, IO_STATUS_BLOCK *, void *,
                                                      ULONG, ULONG, ULONG, ULONG, void *, ULONG);
__declspec(dllimport) NTSTATUS __stdcall NtWriteFile(HANDLE, HANDLE, void *, void *, IO_STATUS_BLOCK *, void *, ULONG,
                                                     void *, ULONG *);
__declspec(dllimport) NTSTATUS __stdcall NtClose(HANDLE);
__declspec(dllimport) int __stdcall RtlQueryPerformanceCounter(long long *);
__declspec(dllimport) NTSTATUS __stdcall NtTerminateProcess(HANDLE, NTSTATUS);
__declspec(dllimport) void *__cdecl memcpy(void *, const void *, unsigned int);
__declspec(dllimport) void *__cdecl memset(void *, int, unsigned int);

#define FILE_GENERIC_WRITE        0x120116
#define SYNCHRONIZE               0x100000
#define FILE_OVERWRITE_IF         5
#define FILE_SYNCHRONOUS_IO_NONALERT 0x20
#define FILE_NON_DIRECTORY_FILE   0x40
#define OBJ_CASE_INSENSITIVE      0x40

int _fltused;

static unsigned wlen(const WCHAR *s) { unsigned n = 0; while (s[n]) n++; return n; }

static HANDLE create(WCHAR *path)
{
    UNICODE_STRING u = { (unsigned short)(wlen(path) * 2), (unsigned short)(wlen(path) * 2 + 2), path };
    OBJECT_ATTRIBUTES oa = { sizeof(oa), 0, &u, OBJ_CASE_INSENSITIVE, 0, 0 };
    IO_STATUS_BLOCK io;
    HANDLE h = 0;
    if (NtCreateFile(&h, FILE_GENERIC_WRITE | SYNCHRONIZE, &oa, &io, 0, 0x80, 0, FILE_OVERWRITE_IF,
                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, 0, 0) < 0)
        return 0;
    return h;
}

static WCHAR *hex(WCHAR *p, unsigned v)
{
    for (int i = 28; i >= 0; i -= 4) *p++ = L"0123456789ABCDEF"[(v >> i) & 15];
    return p;
}

static char *hexa(char *p, const char *label, unsigned v)
{
    while (*label) *p++ = *label++;
    for (int i = 28; i >= 0; i -= 4) *p++ = "0123456789ABCDEF"[(v >> i) & 15];
    *p++ = '\r'; *p++ = '\n';
    return p;
}

static volatile unsigned vin[4] = { 1000000007u, 97u, 0x12345678u, 3u };
static volatile double din[2] = { 2.0, 0.1 };

void __stdcall a32_main(void)
{
    unsigned ok = 0, failed = 0;
    /* integer divide (SDIV/UDIV or ntdll's helpers) */
    unsigned q = vin[0] / vin[1], r = vin[0] % vin[1];
    if (q == 10309278u && r == 41u) ok |= 1; else failed |= 1;
    /* 64-bit multiply */
    unsigned long long m = (unsigned long long)vin[2] * vin[2];
    if (m == 0x14B66DC1DF4D840ull) ok |= 2; else failed |= 2;
    /* VFP: sqrt(2) * 10 + 0.1, truncated */
    double s, x = din[0];
    __asm__("vsqrt.f64 %P0, %P1" : "=w"(s) : "w"(x));
    s = s * 10.0 + din[1];
    if ((int)(s * 1000.0) == 14242) ok |= 4; else failed |= 4;
    /* NEON paths of ntdll's memset/memcpy over an unaligned 300-byte block */
    static unsigned char a[512], b[512];
    unsigned sum = 0;
    memset(a + 3, 0x5A, 300);
    memcpy(b + 1, a + 3, 300);
    for (int i = 0; i < 512; i++) sum += b[i];
    if (sum == 0x5A * 300) ok |= 8; else failed |= 8;
    /* RtlQueryPerformanceCounter: ARM32 ntdll reads CNTVCT (MRRC p15, 1, c14) itself when SharedUserData allows */
    long long c1 = 0, c2 = 0;
    RtlQueryPerformanceCounter(&c1);
    for (volatile int i = 0; i < 1000; i++) ;
    RtlQueryPerformanceCounter(&c2);
    if (c1 > 0 && c2 > c1) ok |= 16; else failed |= 16;
    /* ARMv8 CRC32B (PF_ARM_V8_CRC32 is reported to ARM32 code), as .inst so the v7 target assembles it */
    {
        register unsigned a0 __asm__("r0") = 0xffffffffu, a1 __asm__("r1") = 0x61, a2 __asm__("r2");
        __asm__ volatile(".inst.w 0xfac0f281" : "=r"(a2) : "r"(a0), "r"(a1));   /* crc32b r2, r0, r1 */
        if (a2 == 0x174841bcu) ok |= 32; else failed |= 32;
    }
    /* VPMIN.F32 (NEON with bits 11:8 = 1111 under U = 1) and CNTFRQ */
    {
        float pm[2];
        __asm__ volatile("vmov.f32 d16, #1.0\n\tvmov.f32 d17, #-2.0\n\tvpmin.f32 d18, d16, d17\n\tvst1.32 {d18}, [%0]"
                         : : "r"(pm) : "d16", "d17", "d18", "memory");
        unsigned frq;
        __asm__ volatile("mrc p15, #0, %0, c14, c0, #0" : "=r"(frq));
        if (pm[0] == 1.0f && pm[1] == -2.0f && frq) ok |= 64; else failed |= 64;
    }
    /* The FP environment: FPSCR's RMode / FZ reach the host FPU and its cumulative flags come back (VFP); Advanced
     * SIMD ignores them (FZ, DN, round to nearest) and VRECPE gives the hardware's 8-bit estimate */
    {
        static volatile unsigned fv[4] = { 0x3f800000u, 0x40400000u, 0x00000001u, 0x40800000u };   /* 1, 3, denormal, 4 */
        unsigned save, rz, fz, q, z, nz[2], re;
        __asm__ volatile(
            "vmrs %[save], fpscr\n\t"
            "vmov s0, %[one]\n\tvmov s1, %[three]\n\tvmov s2, %[den]\n\tvmov s3, %[four]\n\t"
            "mov r12, #0x00c00000\n\tvmsr fpscr, r12\n\t"                 /* round towards zero, flags clear */
            "vdiv.f32 s4, s0, s1\n\t"
            "vmrs %[rz], fpscr\n\tvmov %[q], s4\n\t"
            "mov r12, #0x01000000\n\tvmsr fpscr, r12\n\t"                 /* FZ */
            "vadd.f32 s5, s2, s2\n\t"                                     /* 2 * denormal: 0 under FZ, IDC */
            "vmrs %[fz], fpscr\n\tvmov %[z], s5\n\t"
            "mov r12, #0\n\tvmsr fpscr, r12\n\t"                          /* back to IEEE defaults: NEON still flushes */
            "vdup.32 d16, %[den]\n\tvmov.i32 d17, #0\n\tvadd.f32 d18, d16, d17\n\tvmov %[n0], %[n1], d18\n\t"
            "vdup.32 d19, %[four]\n\tvrecpe.f32 d20, d19\n\tvmov.32 %[re], d20[0]\n\t"
            "vmsr fpscr, %[save]"
            : [save] "=&r"(save), [rz] "=&r"(rz), [fz] "=&r"(fz), [q] "=&r"(q), [z] "=&r"(z),
              [n0] "=&r"(nz[0]), [n1] "=&r"(nz[1]), [re] "=&r"(re)
            : [one] "r"(fv[0]), [three] "r"(fv[1]), [den] "r"(fv[2]), [four] "r"(fv[3])
            : "r12", "s0", "s1", "s2", "s3", "s4", "s5", "d16", "d17", "d18", "d19", "d20", "memory");
        if (q == 0x3eaaaaaau && (rz & 0x10) && z == 0 && (fz & 0x80) && nz[0] == 0 && nz[1] == 0 && re == 0x3e7f8000u)
            ok |= 128;
        else failed |= 128;
    }

    char text[256], *t = text;
    const char *hdr = "a32hello: ARM32 code ran on the software WoW64 backend\r\n";
    while (*hdr) *t++ = *hdr++;
    t = hexa(t, "passed  ", ok);
    t = hexa(t, "failed  ", failed);
    t = hexa(t, "quot    ", q);
    t = hexa(t, "mul hi  ", (unsigned)(m >> 32));
    t = hexa(t, "vfp     ", (unsigned)(s * 1000.0));
    t = hexa(t, "sum     ", sum);

    HANDLE h = create(L"\\??\\C:\\Data\\a32hello.txt");
    if (h) {
        IO_STATUS_BLOCK io;
        NtWriteFile(h, 0, 0, 0, &io, text, (ULONG)(t - text), 0, 0);
        NtClose(h);
    }
    WCHAR name[64] = L"\\??\\C:\\Data\\A32-", *p = name + wlen(name);
    p = hex(p, ok); *p++ = L'-'; p = hex(p, failed); *p = 0;
    h = create(name);
    if (h) NtClose(h);
    NtTerminateProcess((HANDLE)-1, failed ? 0xA32F0000 | failed : 0x32);
}
