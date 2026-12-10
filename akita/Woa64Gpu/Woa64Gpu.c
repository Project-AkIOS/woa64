/*
 * Woa64Gpu: the Pixel 8a's (akita) GPU, zuma's Mali-G715 (arch 11.8, r1p2, 7 shader cores, command-stream front end),
 * looked at from Windows for the first time. Stage 1 of the GPU bring-up: a probe, not a display or render driver.
 * Nothing in Windows uses the GPU through it.
 *
 * A port of the first steps of AkIOS' hakios.akita_mali.c (mali_run, its steps 1 to 3, and its probe_page), which
 * work on this phone. Each step says what it is about to touch before it does and what it found after; a step that
 * does not find what it needs ends the sequence. Parameters\Steps (the INF sets 1) is the last step taken:
 *
 *   1  reads   the power domains' status in the PMU (0x15461a84 G3D, 0x15461c84 embedded G3D; bit 0 = on). Only when
 *              both are on: the GPU's identity (GPU_ID, CSF_ID, the feature and present registers), its state (ready,
 *              status, faults, the job and MMU blocks' raw interrupt status, the MCU's and address space 0's status)
 *              and its clock (the cycle counter over a millisecond). Reads only.
 *   2  writes  a soft reset of the GPU, waited for; coherency "none"; the L2's slice hash (zuma's values, without
 *              which four pages in five are a bus fault for the GPU) and its enable bit in L2_CONFIG
 *   3  writes  the L2 cache's power on, waited for
 *   4  writes  can the GPU read our memory? A zeroed page of ours is made address space 0's level-0 table and the MCU
 *              started with no firmware: a readable table ends in a translation fault at level 0 (0xc0), one the bus
 *              refuses (the S2MPU in front of the GPU's memory accesses) in a GPU bus fault (0x80) at its address. One
 *              page below 4 GiB and one above. This is the GPU's own MMU and job/MCU front end answering.
 * From step 2 on the GPU is stopped and reset again at the end: nothing outlives the run.
 *
 * Power: AkIOS does not switch the GPU's power domains or clocks on. Google's bootloader leaves both domains on and
 * the clocks running, and its driver only checks the PMU's status before the first read (a read of the GPU with its
 * domain off does not return). This driver does the same, and does not go on if GPU_ID is not a Mali of
 * architecture 11. It does not use ACPM: Woa64Thermal's DVFS governor owns ACPM's channel 0 (the GPU's clocks are its
 * domains 8 and 7) and the two drivers share no lock for that channel; the clock is read from the cycle counter.
 *
 * Never touched: the S2MPU at 0x1ee70000 (the secure world's: reads of most of it end in an SError), the display's
 * SysMMU at 0x19840000 (a read restarts the phone), and any GPU register AkIOS does not read itself.
 *
 * Traces (Parameters\MonitorTrace = 1, to the EL2 monitor, at most 40): GDRV steps; GADD; GPMU about to read the
 * PMU, GPWR its two status words; GOFF a domain off (the end); GMAP about to read the GPU; GID0 GPU_ID, CSF_ID <<
 * 32 | L2_FEATURES; GID1 CORE_FEATURES << 32 | MMU_FEATURES, AS_PRESENT << 32 | COHERENCY_FEATURES; GPRS shaders <<
 * 32 | tiler present, L2 present << 32 | L2_CONFIG; GRDY the same three ready, COHERENCY_ENABLE; GSTA GPU_STATUS <<
 * 32 | GPU_IRQ_RAWSTAT, GPU_FAULTSTATUS << 32 | MCU_STATUS; GIRQ MMU << 32 | JOB raw interrupt status, AS0's status <<
 * 32 | fault status; GCLK the clock in kHz, microseconds measured over; GNOT not the GPU expected (the end); GRST /
 * GRSD the reset; GL2O / GL2R the L2; GPRB a probed page's address, result (1 read, 0 refused, 2 neither, negative: a
 * step of the probe did not complete) << 32 | AS0's fault status, GPRF the GPU's fault status and address after it;
 * GSTP stopped; GEND the last step done, 0 or the line that gave up.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <wdf.h>

/* the PMU (the power domains' status, read only): hakios.akita_mali.c PMU_G3D_STATUS, PMU_EMBEDDED_G3D_STATUS */
#define PMU_PAGE_PHYS           0x15461000ULL
#define PMU_G3D_STATUS          0xa84
#define PMU_EMBEDDED_G3D_STATUS 0xc84

/* the GPU's registers (0x1f000000; control, job and MMU blocks are all below 0x10000) */
#define GPU_PHYS                0x1f000000ULL
#define GPU_SIZE                0x10000
#define GPU_ID                  0x000
#define L2_FEATURES             0x004
#define CORE_FEATURES           0x008
#define MMU_FEATURES            0x014
#define AS_PRESENT              0x018
#define CSF_ID                  0x01c
#define GPU_IRQ_RAWSTAT         0x020
#define GPU_IRQ_CLEAR           0x024
#define GPU_IRQ_MASK            0x028
#define GPU_COMMAND             0x030
#define GPU_STATUS              0x034
#define GPU_FAULTSTATUS         0x03c
#define GPU_FAULTADDRESS        0x040           /* 64 bits */
#define L2_CONFIG               0x048
#define CYCLE_COUNT             0x090
#define SHADER_PRESENT          0x100
#define TILER_PRESENT           0x110
#define L2_PRESENT              0x120
#define SHADER_READY            0x140
#define TILER_READY             0x150
#define L2_READY                0x160
#define L2_PWRON                0x1a0
#define L2_PWRTRANS             0x220
#define ASN_HASH(n)             (0x2c0 + 4 * (n))
#define COHERENCY_FEATURES      0x300
#define COHERENCY_ENABLE        0x304
#define MCU_CONTROL             0x700
#define MCU_STATUS              0x704
#define JOB_IRQ_RAWSTAT         0x1000
#define MMU_IRQ_RAWSTAT         0x2000
#define MMU_IRQ_CLEAR           0x2004
#define AS0                     0x2400          /* address space 0: the MCU's */
#define AS_TRANSTAB             0x00            /* 64 bits */
#define AS_MEMATTR              0x08            /* 64 bits */
#define AS_COMMAND              0x18
#define AS_FAULTSTATUS          0x1c
#define AS_STATUS               0x28
#define AS_TRANSCFG             0x30            /* 64 bits */

#define GPU_ID_EXPECTED         0xb8a21020u     /* arch 11.8, product 2, r1p2: this phone's */
#define L2_HASH_ENABLE          (1u << 24)
#define CMD_SOFT_RESET          0x101
#define IRQ_RESET_COMPLETED     (1u << 8)
#define COHERENCY_NONE          31
#define AS_CMD_UPDATE           1
#define AS_STATUS_ACTIVE        1u
#define MCU_REQ_DISABLE         0
#define MCU_REQ_AUTO            2
#define MEMATTR_TABLE           0x00084c8d888d8f88ULL
#define TRANSCFG_VALUE          (6ULL | 2ULL << 24 | 1ULL << 30)
#define WAIT_US                 100000

static const ULONG gL2Hash[3] = { 0x36db6d, 0x5b6db6, 0x0 };

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 steps are reported to the EL2 monitor (HVC #0x415A). Never set
 * it without that monitor: HVC is undefined at EL1 when nothing runs at EL2. gTraceLeft caps this driver's share of
 * the monitor's per-boot trace budget (200 for all drivers).
 */
extern void Woa64GpuHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
static BOOLEAN gTrace;
static LONG gTraceLeft = 40;
static ULONG gSteps = 1;
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace && InterlockedDecrement(&gTraceLeft) >= 0) \
                                Woa64GpuHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)
#define PACK(hi, lo) (((ULONG64)(ULONG)(hi) << 32) | (ULONG)(lo))

/*
 * Diagnostics block, always kept: the monitor finds it in the loaded image by its magic "W64DIAG1" and prints it at its
 * planned reset. Words: the last step done, the PMU's G3D << 32 | embedded G3D status, GPU_ID, CSF_ID << 32 | the
 * clock in kHz, the line that gave up (0: none), the probes' results (low page | high page << 8; 0xff: not run),
 * shaders << 32 | L2 present.
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0xffff, 0 };

typedef struct _DEVICE_CONTEXT {
    volatile UCHAR *Pmu, *Gpu;
    BOOLEAN         Ran;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD GpuDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE GpuPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE GpuReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY GpuD0Entry;

static ULONG Rd(PDEVICE_CONTEXT Ctx, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpu + Off));
}

static VOID Wr(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpu + Off), V);
    __dsb(_ARM64_BARRIER_SY);
}

static ULONG64 Rd64(PDEVICE_CONTEXT Ctx, ULONG Off)
{
    return (ULONG64)Rd(Ctx, Off) | ((ULONG64)Rd(Ctx, Off + 4) << 32);
}

static VOID Wr64(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG64 V)
{
    Wr(Ctx, Off, (ULONG)V);
    Wr(Ctx, Off + 4, (ULONG)(V >> 32));
}

/* waits up to MaxUs for (register & Mask) == Want; TRUE if it came */
static BOOLEAN WaitFor(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG Mask, ULONG Want, ULONG MaxUs)
{
    ULONG T;

    for (T = 0; T < MaxUs; T += 10) {
        if ((Rd(Ctx, Off) & Mask) == Want) {
            return TRUE;
        }
        KeStallExecutionProcessor(10);
    }
    return (Rd(Ctx, Off) & Mask) == Want;
}

/* after a reset, before the L2's power: coherency none, and the L2's slice hash (hakios.akita_mali.c configure) */
static VOID Configure(PDEVICE_CONTEXT Ctx)
{
    ULONG i;

    Wr(Ctx, COHERENCY_ENABLE, COHERENCY_NONE);
    for (i = 0; i < 3; i++) {
        Wr(Ctx, ASN_HASH(i), gL2Hash[i]);
    }
    Wr(Ctx, L2_CONFIG, Rd(Ctx, L2_CONFIG) | L2_HASH_ENABLE);
}

static BOOLEAN SoftReset(PDEVICE_CONTEXT Ctx)
{
    BOOLEAN Done;

    Wr(Ctx, GPU_IRQ_CLEAR, 0xffffffff);
    Wr(Ctx, GPU_COMMAND, CMD_SOFT_RESET);
    Done = WaitFor(Ctx, GPU_IRQ_RAWSTAT, IRQ_RESET_COMPLETED, IRQ_RESET_COMPLETED, WAIT_US);
    Wr(Ctx, GPU_IRQ_CLEAR, 0xffffffff);
    return Done;
}

/* the MCU off if it runs, the GPU reset: as AkIOS leaves it after its steps (stop) */
static VOID Stop(PDEVICE_CONTEXT Ctx)
{
    BOOLEAN McuOff = TRUE, Reset;

    if (Rd(Ctx, MCU_STATUS) != 0) {
        Wr(Ctx, MCU_CONTROL, MCU_REQ_DISABLE);
        McuOff = WaitFor(Ctx, MCU_STATUS, 3, 0, WAIT_US);
    }
    Reset = SoftReset(Ctx);
    TRACE("GSTP", PACK(McuOff, Reset), Rd(Ctx, GPU_STATUS));
}

/*
 * Can the GPU read the page at Phys (zeroed, ours)? hakios.akita_mali.c probe_page: reset, the L2 on, the page as
 * address space 0's level-0 table, the MCU started with no firmware. 1: read (a translation fault at level 0: its
 * entry is invalid), 0: refused (a GPU bus fault at the page), 2: neither; negative: a step did not complete.
 */
static LONG ProbePage(PDEVICE_CONTEXT Ctx, ULONG64 Phys)
{
    LONG Result;
    ULONG T, L2;

    if (Rd(Ctx, MCU_STATUS) != 0) {
        Wr(Ctx, MCU_CONTROL, MCU_REQ_DISABLE);
    }
    if (!SoftReset(Ctx)) {
        return -1;
    }
    Configure(Ctx);
    L2 = (ULONG)Rd64(Ctx, L2_PRESENT);
    Wr64(Ctx, L2_PWRON, L2);
    if (!WaitFor(Ctx, L2_READY, L2, L2, WAIT_US)) {
        return -2;
    }
    Wr64(Ctx, AS0 + AS_TRANSCFG, TRANSCFG_VALUE);
    Wr64(Ctx, AS0 + AS_TRANSTAB, Phys);
    Wr64(Ctx, AS0 + AS_MEMATTR, MEMATTR_TABLE);
    Wr(Ctx, AS0 + AS_COMMAND, AS_CMD_UPDATE);
    if (!WaitFor(Ctx, AS0 + AS_STATUS, AS_STATUS_ACTIVE, 0, WAIT_US)) {
        return -3;
    }
    Wr(Ctx, MMU_IRQ_CLEAR, 0xffffffff);
    Wr(Ctx, MCU_CONTROL, MCU_REQ_AUTO);
    for (T = 0; T < 200 && Rd(Ctx, MMU_IRQ_RAWSTAT) == 0 && !(Rd(Ctx, GPU_IRQ_RAWSTAT) & 1); T++) {
        KeStallExecutionProcessor(10);
    }
    if ((Rd(Ctx, GPU_FAULTSTATUS) & 0xff) == 0x80 && (Rd64(Ctx, GPU_FAULTADDRESS) & ~0xfffULL) == Phys) {
        Result = 0;
    } else if ((Rd(Ctx, AS0 + AS_FAULTSTATUS) & 0xff) == 0xc0) {
        Result = 1;
    } else {
        Result = 2;
    }
    Wr(Ctx, MCU_CONTROL, MCU_REQ_DISABLE);
    return Result;
}

/* one page of ours between Lowest and Highest, mapped uncached (the GPU does not snoop the processors' caches) and
 * zeroed, probed and given back; 0xff: none to be had there */
static UCHAR ProbeIn(PDEVICE_CONTEXT Ctx, ULONG64 Lowest, ULONG64 Highest)
{
    PHYSICAL_ADDRESS Lo, Hi, Boundary;
    volatile ULONG64 *Page;
    LONG Result;
    ULONG64 Phys;
    ULONG i;

    Lo.QuadPart = (LONGLONG)Lowest;
    Hi.QuadPart = (LONGLONG)Highest;
    Boundary.QuadPart = 0;
    Page = (volatile ULONG64 *)MmAllocateContiguousMemorySpecifyCache(PAGE_SIZE, Lo, Hi, Boundary, MmNonCached);
    if (Page == NULL) {
        TRACE("GPRB", Lowest, PACK(0xff, 0));
        return 0xff;
    }
    for (i = 0; i < PAGE_SIZE / sizeof(ULONG64); i++) {
        Page[i] = 0;
    }
    __dsb(_ARM64_BARRIER_SY);
    Phys = (ULONG64)MmGetPhysicalAddress((PVOID)Page).QuadPart;
    Result = ProbePage(Ctx, Phys);
    TRACE("GPRB", Phys, PACK(Result, Rd(Ctx, AS0 + AS_FAULTSTATUS)));
    if (Result != 1) {
        TRACE("GPRF", PACK(Rd(Ctx, GPU_FAULTSTATUS), Rd(Ctx, MMU_IRQ_RAWSTAT)), Rd64(Ctx, GPU_FAULTADDRESS));
    }
    Stop(Ctx);                          /* the GPU no longer reads the page */
    MmFreeContiguousMemorySpecifyCache((PVOID)Page, PAGE_SIZE, MmNonCached);
    return (UCHAR)Result;
}

#define GIVE_UP() do { gDiag[5] = __LINE__; goto Out; } while (0)

static VOID GpuRun(PDEVICE_CONTEXT Ctx)
{
    volatile ULONG *Pmu = (volatile ULONG *)Ctx->Pmu;
    ULONG G3d, Embedded, Id, Step = 0, C0, C1, L2, Us;
    LARGE_INTEGER Freq, T0, T1;
    PHYSICAL_ADDRESS Pa;

    /* step 1: the power domains, then the GPU: reads only */
    TRACE("GPMU", PMU_PAGE_PHYS + PMU_G3D_STATUS, PMU_PAGE_PHYS + PMU_EMBEDDED_G3D_STATUS);
    G3d = READ_REGISTER_ULONG(Pmu + PMU_G3D_STATUS / 4);
    Embedded = READ_REGISTER_ULONG(Pmu + PMU_EMBEDDED_G3D_STATUS / 4);
    gDiag[2] = PACK(G3d, Embedded);
    TRACE("GPWR", G3d, Embedded);
    if (!(G3d & 1) || !(Embedded & 1)) {
        TRACE("GOFF", G3d, Embedded);   /* the GPU's power is off: not reading it */
        GIVE_UP();
    }
    TRACE("GMAP", GPU_PHYS, GPU_SIZE);
    Pa.QuadPart = GPU_PHYS;
    Ctx->Gpu = (volatile UCHAR *)MmMapIoSpace(Pa, GPU_SIZE, MmNonCached);
    if (Ctx->Gpu == NULL) {
        GIVE_UP();
    }
    Id = Rd(Ctx, GPU_ID);
    gDiag[3] = Id;
    TRACE("GID0", Id, PACK(Rd(Ctx, CSF_ID), Rd(Ctx, L2_FEATURES)));
    TRACE("GID1", PACK(Rd(Ctx, CORE_FEATURES), Rd(Ctx, MMU_FEATURES)),
          PACK(Rd(Ctx, AS_PRESENT), Rd(Ctx, COHERENCY_FEATURES)));
    L2 = (ULONG)Rd64(Ctx, L2_PRESENT);
    gDiag[7] = PACK(Rd64(Ctx, SHADER_PRESENT), L2);
    TRACE("GPRS", PACK(Rd64(Ctx, SHADER_PRESENT), Rd64(Ctx, TILER_PRESENT)), PACK(L2, Rd(Ctx, L2_CONFIG)));
    TRACE("GRDY", PACK(Rd64(Ctx, SHADER_READY), Rd64(Ctx, TILER_READY)),
          PACK(Rd64(Ctx, L2_READY), Rd(Ctx, COHERENCY_ENABLE)));
    TRACE("GSTA", PACK(Rd(Ctx, GPU_STATUS), Rd(Ctx, GPU_IRQ_RAWSTAT)),
          PACK(Rd(Ctx, GPU_FAULTSTATUS), Rd(Ctx, MCU_STATUS)));
    TRACE("GIRQ", PACK(Rd(Ctx, MMU_IRQ_RAWSTAT), Rd(Ctx, JOB_IRQ_RAWSTAT)),
          PACK(Rd(Ctx, AS0 + AS_STATUS), Rd(Ctx, AS0 + AS_FAULTSTATUS)));
    /* the cycle counter over about a millisecond: the GPU's clock (0: the counter does not run, or no clock) */
    T0 = KeQueryPerformanceCounter(&Freq);
    C0 = Rd(Ctx, CYCLE_COUNT);
    KeStallExecutionProcessor(1000);
    C1 = Rd(Ctx, CYCLE_COUNT);
    T1 = KeQueryPerformanceCounter(NULL);
    Us = Freq.QuadPart != 0 ? (ULONG)((T1.QuadPart - T0.QuadPart) * 1000000 / Freq.QuadPart) : 0;
    gDiag[4] = PACK(Rd(Ctx, CSF_ID), Us != 0 ? (ULONG)((ULONG64)(C1 - C0) * 1000 / Us) : 0);
    TRACE("GCLK", (ULONG)gDiag[4], Us);
    Step = 1;
    gDiag[1] = Step;
    if (Id != GPU_ID_EXPECTED) {
        TRACE("GNOT", Id, GPU_ID_EXPECTED);
    }
    if ((Id >> 28) != 11 || L2 == 0 || !(Rd(Ctx, AS_PRESENT) & 1)) {
        GIVE_UP();                      /* not a Mali of architecture 11 with an L2 and address space 0: no writes */
    }
    if (gSteps < 2) {
        goto Out;
    }

    /* step 2: a soft reset; coherency none, the L2's slice hash */
    TRACE("GRST", Rd(Ctx, GPU_IRQ_RAWSTAT), Rd(Ctx, GPU_STATUS));
    Wr(Ctx, GPU_IRQ_MASK, 0);
    if (!SoftReset(Ctx)) {
        TRACE("GRSD", PACK(0, Rd(Ctx, GPU_IRQ_RAWSTAT)), PACK(Rd(Ctx, GPU_STATUS), Rd(Ctx, GPU_FAULTSTATUS)));
        Step = 2;                       /* (written to: stopped below) */
        GIVE_UP();
    }
    Configure(Ctx);
    Step = 2;
    gDiag[1] = Step;
    TRACE("GRSD", PACK(1, Rd(Ctx, GPU_ID)), PACK(Rd(Ctx, COHERENCY_ENABLE), Rd(Ctx, L2_CONFIG)));
    TRACE("GHSH", PACK(Rd(Ctx, ASN_HASH(0)), Rd(Ctx, ASN_HASH(1))), Rd(Ctx, ASN_HASH(2)));
    if (gSteps < 3) {
        goto Out;
    }

    /* step 3: the L2 cache's power */
    TRACE("GL2O", L2, Rd64(Ctx, L2_READY));
    Wr64(Ctx, L2_PWRON, L2);
    if (!WaitFor(Ctx, L2_READY, L2, L2, WAIT_US)) {
        TRACE("GL2R", PACK(0, Rd64(Ctx, L2_READY)), PACK(Rd64(Ctx, L2_PWRTRANS), Rd(Ctx, GPU_FAULTSTATUS)));
        GIVE_UP();
    }
    Step = 3;
    gDiag[1] = Step;
    TRACE("GL2R", PACK(1, Rd64(Ctx, L2_READY)), Rd(Ctx, GPU_STATUS));
    if (gSteps < 4) {
        goto Out;
    }

    /* step 4: can the GPU read our memory (below 4 GiB, and above)? */
    gDiag[6] = ProbeIn(Ctx, 0, 0xffffffffULL);
    gDiag[6] |= (ULONG64)ProbeIn(Ctx, 0x100000000ULL, 0xffffffffffULL) << 8;
    Step = 4;
    gDiag[1] = Step;

Out:
    if (Step >= 2 && Ctx->Gpu != NULL) {
        Stop(Ctx);
    }
    TRACE("GEND", Step, gDiag[5]);
}

NTSTATUS GpuPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    PHYSICAL_ADDRESS Pa;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    /* only the PMU's page here: the GPU is mapped once its power domains were seen on */
    Pa.QuadPart = PMU_PAGE_PHYS;
    Ctx->Pmu = (volatile UCHAR *)MmMapIoSpace(Pa, PAGE_SIZE, MmNonCached);
    return Ctx->Pmu != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

NTSTATUS GpuReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    if (Ctx->Gpu != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Gpu, GPU_SIZE);
        Ctx->Gpu = NULL;
    }
    if (Ctx->Pmu != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Pmu, PAGE_SIZE);
        Ctx->Pmu = NULL;
    }
    return STATUS_SUCCESS;
}

/* the probe, once, at PASSIVE_LEVEL: a few milliseconds when all goes well, 100 ms a wait that does not come */
NTSTATUS GpuD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Previous);
    if (!Ctx->Ran && gSteps >= 1) {
        Ctx->Ran = TRUE;
        GpuRun(Ctx);
    }
    return STATUS_SUCCESS;
}

NTSTATUS GpuDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDFDEVICE Device;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = GpuPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = GpuReleaseHardware;
    Pnp.EvtDeviceD0Entry = GpuD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, DEVICE_CONTEXT);
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    TRACE("GADD", Status, 0);
    return Status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDFDRIVER Driver;
    WDFKEY Key;
    ULONG Value = 0;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(TraceName, L"MonitorTrace");
    DECLARE_CONST_UNICODE_STRING(StepsName, L"Steps");

    WDF_DRIVER_CONFIG_INIT(&Config, GpuDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &TraceName, &Value))) {
            gTrace = Value == 1;
        }
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &StepsName, &Value))) {
            gSteps = Value > 4 ? 4 : Value;
        }
        WdfRegistryClose(Key);
    }
    TRACE("GDRV", gSteps, 0);
    return STATUS_SUCCESS;
}
