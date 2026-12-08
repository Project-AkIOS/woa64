/*
 * Woa64Buttons: the Pixel 8a's (akita) three keys -- power, volume up, volume down -- as a HID device for Windows.
 *
 * All three are pins of zuma's always-on pin controller (pinctrl@154D0000; Android's tree: gpio_keys, button@1..3),
 * active low, read through their bank's DAT register (ACPI\AKWP0005's one memory resource is that controller):
 *
 *   power        gpa4-0   +0x84 bit 0
 *   volume down  gpa4-1   +0x84 bit 1
 *   volume up    gpa6-2   +0xa4 bit 2
 *
 * This driver only reads: nothing of the pin controller is written. Before it believes a pin it checks that the pin is
 * an input (CON 0) or an interrupt pin (CON 0xf); a key whose pin is something else is left alone. A press is a pin read
 * low twice in a row, 60 times a second; a key read as held before it has ever been seen released is not believed
 * (the same rules as AkIOS' hakios.akita_keys.c, which works on this phone). "Seen released" is any stable released
 * read: an earlier version set it only on a held-to-released change, which a never-held key cannot make, so no key
 * was ever reported.
 *
 * Windows gets the keys through the Virtual HID Framework (vhf.sys, this device's lower filter) as one top-level
 * collection laid out as Windows' own button driver (hidinterrupt.sys, ACPI generic buttons) reports them: Portable
 * Device Control (Generic Desktop 0x0D) with System Power Down (Generic Desktop 0x81), Volume Increment and Volume
 * Decrement (Consumer 0xE9, 0xEA).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <wdf.h>
#include <vhf.h>

#define POLL_MS         30              /* two equal samples in a row = stable: 30-60 ms to a key change */
#define PINCTRL_SIZE    0x1000
#define BANK_GPA4       0x80
#define BANK_GPA6       0xa0
#define BANK_CON        0x0
#define BANK_DAT        0x4

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 each step is reported to the EL2 monitor (HVC #0x415A). Never set
 * it without that monitor: HVC is undefined at EL1 when nothing runs at EL2.
 */
extern void Woa64ButtonsHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
static BOOLEAN gTrace;
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace) Woa64ButtonsHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)

/*
 * Diagnostics block, always kept (no HVC needed): the bring-up monitor finds it in the loaded image by its magic
 * "W64DIAG1" and prints it at its planned reset. Words: polls, last gpa4 DAT, last gpa6 DAT, key state (bits 0-2 read
 * down, 8-10 seen released, 16-18 held), reports submitted, last VhfReadReportSubmit status, key changes.
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0, 0 };

/* report 1: bit 0 power, bit 1 volume up, bit 2 volume down, 5 bits padding */
static const UCHAR gReportDescriptor[] = {
    0x05, 0x01,         /* Usage Page (Generic Desktop) */
    0x09, 0x0D,         /* Usage (Portable Device Control) */
    0xA1, 0x01,         /* Collection (Application) */
    0x85, 0x01,         /*   Report ID (1) */
    0x15, 0x00,         /*   Logical Minimum (0) */
    0x25, 0x01,         /*   Logical Maximum (1) */
    0x75, 0x01,         /*   Report Size (1) */
    0x95, 0x01,         /*   Report Count (1) */
    0x09, 0x81,         /*   Usage (System Power Down) */
    0x81, 0x02,         /*   Input (Data, Variable, Absolute) */
    0x05, 0x0C,         /*   Usage Page (Consumer) */
    0x09, 0xE9,         /*   Usage (Volume Increment) */
    0x09, 0xEA,         /*   Usage (Volume Decrement) */
    0x95, 0x02,         /*   Report Count (2) */
    0x81, 0x02,         /*   Input (Data, Variable, Absolute) */
    0x95, 0x05,         /*   Report Count (5) */
    0x81, 0x03,         /*   Input (Constant) */
    0xC0                /* End Collection */
};

typedef struct _KEY {
    const char *Name;
    ULONG       Bank, Pin, Bit;     /* Bit: in the report */
    BOOLEAN     Usable, SeenReleased, Held, Last;
} KEY;

typedef struct _DEVICE_CONTEXT {
    volatile UCHAR *Pinctrl;
    VHFHANDLE       Vhf;
    WDFTIMER        Timer;
    KEY             Keys[3];
    UCHAR           Report[2];
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ButtonsDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ButtonsPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ButtonsReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ButtonsD0Entry;
EVT_WDF_DEVICE_D0_EXIT ButtonsD0Exit;
EVT_WDF_OBJECT_CONTEXT_CLEANUP ButtonsCleanup;
EVT_WDF_TIMER ButtonsTick;

static ULONG Reg(PDEVICE_CONTEXT Ctx, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Pinctrl + Offset));
}

VOID ButtonsTick(WDFTIMER Timer)
{
    PDEVICE_CONTEXT Ctx = GetContext(WdfTimerGetParentObject(Timer));
    BOOLEAN Changed = FALSE;
    ULONG i;

    ULONG64 State = 0;

    gDiag[1]++;
    gDiag[2] = Reg(Ctx, BANK_GPA4 + BANK_DAT);
    gDiag[3] = Reg(Ctx, BANK_GPA6 + BANK_DAT);
    for (i = 0; i < ARRAYSIZE(Ctx->Keys); i++) {
        KEY *K = &Ctx->Keys[i];
        BOOLEAN Down;

        if (!K->Usable) {
            continue;
        }
        Down = (Reg(Ctx, K->Bank + BANK_DAT) & (1u << K->Pin)) == 0;     /* active low */
        if (Down == K->Last) {                                         /* the same twice in a row: stable */
            if (!Down) {
                K->SeenReleased = TRUE;     /* any stable release, not only one after a press (that never came) */
            }
            if (K->SeenReleased && Down != K->Held) {
                K->Held = Down;
                Changed = TRUE;
                gDiag[7]++;
                TRACE("BKEY", i, Down);
            }
        }
        K->Last = Down;
        State |= ((ULONG64)Down << i) | ((ULONG64)K->SeenReleased << (8 + i)) | ((ULONG64)K->Held << (16 + i));
    }
    gDiag[4] = State;
    if (Changed && Ctx->Vhf != NULL) {
        HID_XFER_PACKET Packet;
        UCHAR Bits = 0;

        for (i = 0; i < ARRAYSIZE(Ctx->Keys); i++) {
            if (Ctx->Keys[i].Held) {
                Bits |= (UCHAR)(1u << Ctx->Keys[i].Bit);
            }
        }
        Ctx->Report[0] = 1;
        Ctx->Report[1] = Bits;
        Packet.reportBuffer = Ctx->Report;
        Packet.reportBufferLen = sizeof(Ctx->Report);
        Packet.reportId = 1;
        gDiag[6] = (ULONG)VhfReadReportSubmit(Ctx->Vhf, &Packet);   /* VHF copies the report */
        gDiag[5]++;
    }
}

NTSTATUS ButtonsPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    ULONG i, Count = WdfCmResourceListGetCount(Translated);

    UNREFERENCED_PARAMETER(Raw);
    for (i = 0; i < Count && Ctx->Pinctrl == NULL; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR D = WdfCmResourceListGetDescriptor(Translated, i);

        if (D != NULL && D->Type == CmResourceTypeMemory && D->u.Memory.Length >= PINCTRL_SIZE) {
            Ctx->Pinctrl = (volatile UCHAR *)MmMapIoSpace(D->u.Memory.Start, PINCTRL_SIZE, MmNonCached);
            TRACE("BMAP", D->u.Memory.Start.QuadPart, Ctx->Pinctrl != NULL);
        }
    }
    if (Ctx->Pinctrl == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (i = 0; i < ARRAYSIZE(Ctx->Keys); i++) {
        KEY *K = &Ctx->Keys[i];
        ULONG Function = (Reg(Ctx, K->Bank + BANK_CON) >> (4 * K->Pin)) & 0xf;

        K->Usable = Function == 0x0 || Function == 0xf;
        TRACE("BPIN", ((ULONG64)i << 32) | Function, K->Usable);
    }
    return STATUS_SUCCESS;
}

NTSTATUS ButtonsReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    if (Ctx->Pinctrl != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Pinctrl, PINCTRL_SIZE);
        Ctx->Pinctrl = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS ButtonsD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    UNREFERENCED_PARAMETER(Previous);
    WdfTimerStart(GetContext(Device)->Timer, WDF_REL_TIMEOUT_IN_MS(POLL_MS));
    TRACE("BD0 ", 0, 0);
    return STATUS_SUCCESS;
}

NTSTATUS ButtonsD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    WdfTimerStop(GetContext(Device)->Timer, TRUE);
    return STATUS_SUCCESS;
}

VOID ButtonsCleanup(WDFOBJECT Object)
{
    PDEVICE_CONTEXT Ctx = GetContext((WDFDEVICE)Object);

    if (Ctx->Vhf != NULL) {
        VhfDelete(Ctx->Vhf, TRUE);
        Ctx->Vhf = NULL;
    }
}

NTSTATUS ButtonsDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_TIMER_CONFIG TimerConfig;
    VHF_CONFIG Config;
    WDFDEVICE Device;
    PDEVICE_CONTEXT Ctx;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = ButtonsPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = ButtonsReleaseHardware;
    Pnp.EvtDeviceD0Entry = ButtonsD0Entry;
    Pnp.EvtDeviceD0Exit = ButtonsD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, DEVICE_CONTEXT);
    Attributes.EvtCleanupCallback = ButtonsCleanup;
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Ctx = GetContext(Device);
    Ctx->Keys[0] = (KEY){ "power", BANK_GPA4, 0, 0 };
    Ctx->Keys[1] = (KEY){ "volume up", BANK_GPA6, 2, 1 };
    Ctx->Keys[2] = (KEY){ "volume down", BANK_GPA4, 1, 2 };

    WDF_TIMER_CONFIG_INIT_PERIODIC(&TimerConfig, ButtonsTick, POLL_MS);
    TimerConfig.TolerableDelay = 10;    /* coalescable: the CPU may wake for it together with other timers */
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Status = WdfTimerCreate(&TimerConfig, &Attributes, &Ctx->Timer);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    VHF_CONFIG_INIT(&Config, WdfDeviceWdmGetDeviceObject(Device), sizeof(gReportDescriptor),
                    (PUCHAR)gReportDescriptor);
    Config.VendorID = 0x18D1;       /* Google */
    Config.ProductID = 0x4B01;
    Status = VhfCreate(&Config, &Ctx->Vhf);
    TRACE("BVHF", Status, 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = VhfStart(Ctx->Vhf);
    TRACE("BVST", Status, 0);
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

    WDF_DRIVER_CONFIG_INIT(&Config, ButtonsDeviceAdd);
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
    TRACE("BDRV", 0, 0);
    return STATUS_SUCCESS;
}
