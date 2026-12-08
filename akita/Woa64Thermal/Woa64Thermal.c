/*
 * Woa64Thermal: the Pixel 8a's (akita) SoC temperatures, watched, and an orderly power-off for a phone getting too hot.
 *
 * Windows has nothing else that would: no thermal zone, no throttling (the processors run at the clocks Google's
 * bootloader left, 1328/1065/1164 MHz, nothing scales them). A port of AkIOS' hakios.akita_thermal.c, which works on
 * this phone:
 *
 *   - the sensors: zuma's TMU blocks (BIG 0, MID 1, LITTLE 2, G3D 3, ISP 4, TPU 5, AUR 6), read by ACPM, Google's power
 *     firmware on the APM core, and asked over its IPC: channel 9, a request's word 1 = 0x02 | id << 16 (read the
 *     temperature); the answer's word 1 = type, result (0: good), id, whole degrees in the top byte. Nothing is
 *     written to the firmware: no threshold set, nothing throttled.
 *   - every 2 s all seven are read; the hottest, each sensor's last value and the counts are kept in the diagnostics
 *     block, and the monitor gets a trace when the hottest first crosses a multiple of 5 from 60 C upwards.
 *   - the stop: the hottest at or above 100 C three readings in a row (Google slows the big cores at 90 and calls 115
 *     "hot") -> Windows is shut down and powered off the orderly way (NtShutdownSystem(ShutdownPowerOff): services,
 *     hives and volumes flushed), as Woa64Wdt restarts it.
 *
 * ACPM's IPC (hakios.akita_acpm.c, as Woa64Touch has it): a request of four words into the channel's queue in the APM's
 * SRAM (0x15700000), the mailbox's doorbell (0x15110000, INTGR1), the answer of the same sequence number polled for in
 * the other queue. Woa64Touch owns those two ranges as ACPI resources (it switches the touch chip's supplies through
 * ACPM's PMIC channel, 2); this driver maps them by their fixed addresses instead of claiming them a second time, and
 * uses only the TMU channel, 9: each channel has its own queues and doorbell bit, so the two drivers never share one.
 * (Not yet here, because it needs channel 2 next to Woa64Touch: the board's thermistors and Android's skin estimate.)
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <wdf.h>

#define ACPM_MBOX_PHYS      0x15110000ULL
#define ACPM_MBOX_SIZE      0x1000
#define ACPM_SRAM_PHYS      0x15700000ULL
#define ACPM_SRAM_SIZE      0x58000
#define ACPM_INITDATA       0xa000
#define MBOX_INTGR1         0x40
#define SHMEM_CHANS         0x08
#define SHMEM_NUM_CHANS     0x18
#define CHAN_RX_REAR        0x10
#define CHAN_RX_FRONT       0x14
#define CHAN_RX_BASE        0x18
#define CHAN_TX_REAR        0x28
#define CHAN_TX_FRONT       0x2c
#define CHAN_TX_BASE        0x30
#define CHAN_QLEN           0x34
#define CHAN_MLEN           0x38
#define CHAN_SIZE           0x48
#define SEQNUM_SHIFT        16
#define SEQNUM_MASK         (0x3fu << SEQNUM_SHIFT)
#define ACPM_POLL_US        100000

#define TMU_CHANNEL         9
#define TMU_READ_TEMP       0x02
#define NSENSORS            7
#define POLL_MS             2000
#define STOP_C              100
#define STOP_READS          3

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 steps are reported to the EL2 monitor (HVC #0x415A). Never set
 * it without that monitor: HVC is undefined at EL1 when nothing runs at EL2. gTraceLeft caps this driver's share of the
 * monitor's per-boot trace budget.
 */
extern void Woa64ThermalHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
static BOOLEAN gTrace;
static LONG gTraceLeft = 24;
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace && InterlockedDecrement(&gTraceLeft) >= 0) \
                                Woa64ThermalHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)

/*
 * Diagnostics block, always kept: the monitor finds it in the loaded image by its magic "W64DIAG1" and prints it at its
 * planned reset. Words: reads, hottest now (degrees), hottest since boot, BIG..LITTLE (bytes 0-2) | G3D..AUR (3-6)
 * last values, failed reads, last failure (status << 32 | answer word 1), hot readings in a row.
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0, 0 };

typedef enum { Woa64ShutdownNoReboot, Woa64ShutdownReboot, Woa64ShutdownPowerOff } WOA64_SHUTDOWN_ACTION;
typedef NTSTATUS (NTAPI *NT_SHUTDOWN_SYSTEM)(WOA64_SHUTDOWN_ACTION Action);

typedef struct _DEVICE_CONTEXT {
    volatile UCHAR *Mbox, *Sram;
    WDFTIMER        Timer;
    ULONG           Seqnum;
    ULONG           HotInARow, Band;
    BOOLEAN         Stopping;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ThermDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ThermPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ThermReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ThermD0Entry;
EVT_WDF_DEVICE_D0_EXIT ThermD0Exit;
EVT_WDF_TIMER ThermTick;
KSTART_ROUTINE ThermPowerOffThread;

static ULONG SramRd(PDEVICE_CONTEXT Ctx, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Sram + Off));
}

static VOID SramWr(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Sram + Off), V);
}

/* the offsets the shared memory holds are offsets into the SRAM: checked before they are used */
static BOOLEAN InSram(ULONG Offset, ULONG Size)
{
    return Offset < ACPM_SRAM_SIZE && Size <= ACPM_SRAM_SIZE - Offset;
}

/* a request of four words into the channel's queue, the doorbell, the answer of the same sequence number polled for */
static NTSTATUS AcpmXfer(PDEVICE_CONTEXT Ctx, ULONG Channel, ULONG Cmd[4])
{
    ULONG Head = ACPM_INITDATA, N, Ch, Qlen, Mlen, TxBase, RxBase, Front, Next, Rear, RFront, Mine, Waited, i;

    N = SramRd(Ctx, Head + SHMEM_NUM_CHANS);
    if (Channel >= N || N > 64 || !InSram(SramRd(Ctx, Head + SHMEM_CHANS) + Channel * CHAN_SIZE, CHAN_SIZE)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Ch = SramRd(Ctx, Head + SHMEM_CHANS) + Channel * CHAN_SIZE;
    Qlen = SramRd(Ctx, Ch + CHAN_QLEN);
    Mlen = SramRd(Ctx, Ch + CHAN_MLEN);
    if (Qlen == 0 || Qlen > 1024 || Mlen < 16 || Mlen > 256 || !InSram(SramRd(Ctx, Ch + CHAN_RX_BASE), Qlen * Mlen) ||
        !InSram(SramRd(Ctx, Ch + CHAN_TX_BASE), Qlen * Mlen) || !InSram(SramRd(Ctx, Ch + CHAN_RX_FRONT), 4) ||
        !InSram(SramRd(Ctx, Ch + CHAN_RX_REAR), 4) || !InSram(SramRd(Ctx, Ch + CHAN_TX_FRONT), 4) ||
        !InSram(SramRd(Ctx, Ch + CHAN_TX_REAR), 4)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    TxBase = SramRd(Ctx, Ch + CHAN_RX_BASE);        /* the APM's rx is our tx */
    RxBase = SramRd(Ctx, Ch + CHAN_TX_BASE);

    /* answers nobody read (an earlier request that timed out): marked read */
    SramWr(Ctx, SramRd(Ctx, Ch + CHAN_TX_REAR), SramRd(Ctx, SramRd(Ctx, Ch + CHAN_TX_FRONT)));

    Ctx->Seqnum = Ctx->Seqnum % 63 + 1;
    Mine = Ctx->Seqnum;
    Cmd[0] = (Cmd[0] & ~SEQNUM_MASK) | (Mine << SEQNUM_SHIFT);
    Front = SramRd(Ctx, SramRd(Ctx, Ch + CHAN_RX_FRONT)) % Qlen;
    Next = (Front + 1) % Qlen;
    for (Waited = 0; SramRd(Ctx, SramRd(Ctx, Ch + CHAN_RX_REAR)) == Next; Waited += 20) {
        if (Waited > ACPM_POLL_US) {
            return STATUS_DEVICE_BUSY;
        }
        KeStallExecutionProcessor(20);
    }
    for (i = 0; i < 4; i++) {
        SramWr(Ctx, TxBase + Mlen * Front + 4 * i, Cmd[i]);
    }
    __dsb(_ARM64_BARRIER_SY);
    SramWr(Ctx, SramRd(Ctx, Ch + CHAN_RX_FRONT), Next);
    __dsb(_ARM64_BARRIER_SY);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Mbox + MBOX_INTGR1), 1u << Channel);

    for (Waited = 0;; Waited += 20) {
        Rear = SramRd(Ctx, SramRd(Ctx, Ch + CHAN_TX_REAR)) % Qlen;
        RFront = SramRd(Ctx, SramRd(Ctx, Ch + CHAN_TX_FRONT)) % Qlen;
        while (Rear != RFront) {
            ULONG M = RxBase + Mlen * Rear;

            Rear = (Rear + 1) % Qlen;
            if (((SramRd(Ctx, M) & SEQNUM_MASK) >> SEQNUM_SHIFT) == Mine) {
                for (i = 0; i < 4; i++) {
                    Cmd[i] = SramRd(Ctx, M + 4 * i);
                }
                SramWr(Ctx, SramRd(Ctx, Ch + CHAN_TX_REAR), Rear);
                return STATUS_SUCCESS;
            }
        }
        SramWr(Ctx, SramRd(Ctx, Ch + CHAN_TX_REAR), Rear);
        if (Waited > ACPM_POLL_US) {
            return STATUS_IO_TIMEOUT;
        }
        KeStallExecutionProcessor(20);
    }
}

/* one sensor in whole degrees, or FALSE */
static BOOLEAN ReadSensor(PDEVICE_CONTEXT Ctx, ULONG Id, PLONG Celsius)
{
    ULONG Cmd[4];
    NTSTATUS Status;

    Cmd[0] = 0;
    Cmd[1] = TMU_READ_TEMP | (Id << 16);
    Cmd[2] = 0;
    Cmd[3] = 0;
    Status = AcpmXfer(Ctx, TMU_CHANNEL, Cmd);
    if (!NT_SUCCESS(Status) || (Cmd[1] & 0xff) != TMU_READ_TEMP || ((Cmd[1] >> 8) & 0xff) != 0 ||
        ((Cmd[1] >> 16) & 0xff) != Id) {
        gDiag[5]++;
        gDiag[6] = ((ULONG64)(ULONG)Status << 32) | Cmd[1];
        return FALSE;
    }
    *Celsius = (LONG)(Cmd[1] >> 24);
    return *Celsius > 0 && *Celsius < 160;
}

/* the orderly power-off, at PASSIVE_LEVEL in a system thread (PreviousMode KernelMode: no privilege check) */
VOID ThermPowerOffThread(PVOID Context)
{
    UNICODE_STRING Name;
    NT_SHUTDOWN_SYSTEM Shutdown;

    UNREFERENCED_PARAMETER(Context);
    RtlInitUnicodeString(&Name, L"NtShutdownSystem");
    Shutdown = (NT_SHUTDOWN_SYSTEM)MmGetSystemRoutineAddress(&Name);
    if (Shutdown != NULL) {
        Shutdown(Woa64ShutdownPowerOff);            /* returns only if it failed */
    }
    TRACE("TOFF", 0xdead, Shutdown != NULL);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID ThermTick(WDFTIMER Timer)
{
    PDEVICE_CONTEXT Ctx = GetContext(WdfTimerGetParentObject(Timer));
    LONG Hottest = -273, T;
    ULONG i, Which = 0;
    ULONG64 Packed = 0;

    for (i = 0; i < NSENSORS; i++) {
        if (ReadSensor(Ctx, i, &T)) {
            Packed |= (ULONG64)(UCHAR)T << (8 * i);
            if (T > Hottest) {
                Hottest = T;
                Which = i;
            }
        }
    }
    if (Hottest > -273) {
        gDiag[1]++;
        gDiag[2] = (ULONG64)Hottest;
        if ((ULONG64)Hottest > gDiag[3] || gDiag[1] == 1) {
            gDiag[3] = (ULONG64)Hottest;
        }
        gDiag[4] = Packed;
        if (gDiag[1] == 1) {
            TRACE("TFST", Packed, Hottest);                         /* the first reading */
        }
        if (Hottest >= 60 && (ULONG)Hottest / 5 > Ctx->Band) {
            Ctx->Band = (ULONG)Hottest / 5;
            TRACE("THOT", ((ULONG64)Which << 32) | (ULONG)Hottest, Packed);
        }
        Ctx->HotInARow = Hottest >= STOP_C ? Ctx->HotInARow + 1 : 0;
        gDiag[7] = Ctx->HotInARow;
        if (Ctx->HotInARow >= STOP_READS && !Ctx->Stopping) {
            HANDLE Thread;
            OBJECT_ATTRIBUTES Oa;

            Ctx->Stopping = TRUE;
            TRACE("TSTP", ((ULONG64)Which << 32) | (ULONG)Hottest, Packed);
            InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
            if (NT_SUCCESS(PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, ThermPowerOffThread,
                                                NULL))) {
                ZwClose(Thread);
            }
        }
    }
    if (!Ctx->Stopping) {
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(POLL_MS));
    }
}

NTSTATUS ThermPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    PHYSICAL_ADDRESS Pa;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    Pa.QuadPart = ACPM_MBOX_PHYS;
    Ctx->Mbox = (volatile UCHAR *)MmMapIoSpace(Pa, ACPM_MBOX_SIZE, MmNonCached);
    Pa.QuadPart = ACPM_SRAM_PHYS;
    Ctx->Sram = (volatile UCHAR *)MmMapIoSpace(Pa, ACPM_SRAM_SIZE, MmNonCached);
    TRACE("TMAP", Ctx->Mbox != NULL, Ctx->Sram != NULL);
    if (Ctx->Mbox == NULL || Ctx->Sram == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    TRACE("TCHN", SramRd(Ctx, ACPM_INITDATA + SHMEM_NUM_CHANS), SramRd(Ctx, ACPM_INITDATA + SHMEM_CHANS));
    return STATUS_SUCCESS;
}

NTSTATUS ThermReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    if (Ctx->Mbox != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Mbox, ACPM_MBOX_SIZE);
        Ctx->Mbox = NULL;
    }
    if (Ctx->Sram != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Sram, ACPM_SRAM_SIZE);
        Ctx->Sram = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS ThermD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    UNREFERENCED_PARAMETER(Previous);
    WdfTimerStart(GetContext(Device)->Timer, WDF_REL_TIMEOUT_IN_MS(POLL_MS));
    return STATUS_SUCCESS;
}

NTSTATUS ThermD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    WdfTimerStop(GetContext(Device)->Timer, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS ThermDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_TIMER_CONFIG TimerConfig;
    WDFDEVICE Device;
    PDEVICE_CONTEXT Ctx;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = ThermPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = ThermReleaseHardware;
    Pnp.EvtDeviceD0Entry = ThermD0Entry;
    Pnp.EvtDeviceD0Exit = ThermD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, DEVICE_CONTEXT);
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Ctx = GetContext(Device);

    /* one-shot, re-armed by each tick; passive level (ACPM's polling stalls for up to 100 ms) */
    WDF_TIMER_CONFIG_INIT(&TimerConfig, ThermTick);
    TimerConfig.TolerableDelay = 200;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Status = WdfTimerCreate(&TimerConfig, &Attributes, &Ctx->Timer);
    TRACE("TADD", Status, 0);
    return Status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDFDRIVER Driver;
    WDFKEY Key;
    ULONG Value = 0;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(Name, L"MonitorTrace");

    WDF_DRIVER_CONFIG_INIT(&Config, ThermDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &Name, &Value))) {
            gTrace = Value == 1;
        }
        WdfRegistryClose(Key);
    }
    TRACE("TDRV", 0, 0);
    return STATUS_SUCCESS;
}
