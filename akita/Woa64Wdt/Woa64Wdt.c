/** @file
  Woa64Wdt: keeps the Google Pixel 8a's (Tensor G3) APC watchdogs fed while Windows runs.

  The bootloader leaves the two cluster watchdogs (CL0 at 0x10060000, CL1 at 0x10070000; Samsung S3C2410-style:
  WTCON +0, WTDAT +4, WTCNT +8) counting with their reset output on, and nothing else in Windows knows them. This
  driver reloads each armed one (WTCON enable and reset bits both set) from a 1 s periodic timer DPC: WTCNT = WTDAT.
  The watchdogs keep their meaning: if the kernel stops running DPCs -- a hang with interrupts off, or a bugcheck --
  the kicks stop and the watchdog restarts the phone, which keeps the console/pmsg logs in pstore for Android.

  A plain (non-PnP) boot-start service: the registers are fixed, and loading this early also covers boots that stop
  before PnP starts devices. Optional Parameters value MonitorHandoff (DWORD, default 0): when 1, after the first kick
  the driver tells the bring-up EL2 monitor (HVC #0x4159) that it has taken over, so the monitor stops its own kicks.
  Never set it without that monitor: HVC is undefined at EL1 when nothing runs at EL2.

  With MonitorHandoff, each kick also asks the monitor whether it wants Windows to restart (HVC #0x415B, x0 = 1:
  yes) -- its planned reset. Then a system thread restarts Windows the orderly way (NtShutdownSystem: drivers get
  their shutdown IRPs, the registry hives and file systems are flushed), instead of the monitor resetting a running
  system under it, which left hives half written. The monitor still resets by force if Windows does not restart soon.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <ntddk.h>

#define WDT_COUNT       2
#define WDT_SIZE        0x1000
#define WTCON           0x0
#define WTDAT           0x4
#define WTCNT           0x8
#define WTCON_ENABLE    (1u << 5)
#define WTCON_RESET     (1u << 0)
#define KICK_PERIOD_MS  1000
#define KICK_TOLERANCE  100                      // coalescing allowed per kick (ms); far below the watchdog period
#define RESTART_DEADLINE_100NS  (120LL * 10000000)  // an orderly restart that takes longer: stop kicking

static const ULONGLONG  gWdtBase[WDT_COUNT] = { 0x10060000ULL, 0x10070000ULL };   // CL0, CL1

static volatile UCHAR  *gWdt[WDT_COUNT];
static KTIMER          gTimer;
static KDPC            gDpc;
static BOOLEAN         gHandoff;
static BOOLEAN         gHandedOff;
static BOOLEAN         gRestarting;
static ULONGLONG       gRestartAt;               // interrupt time of the restart request
static KEVENT          gRestart;                 // set by the DPC when the monitor asks for a restart

typedef enum { Woa64ShutdownNoReboot, Woa64ShutdownReboot, Woa64ShutdownPowerOff } WOA64_SHUTDOWN_ACTION;
typedef NTSTATUS (NTAPI *NT_SHUTDOWN_SYSTEM)(WOA64_SHUTDOWN_ACTION Action);

DRIVER_INITIALIZE       DriverEntry;
KDEFERRED_ROUTINE       Woa64WdtKick;
KSTART_ROUTINE          Woa64WdtRestartThread;

extern void Woa64WdtHvcHandoff (ULONG Armed);    // Woa64WdtHvc.asm: hvc #0x4159 with x0 = bitmap of armed watchdogs
extern ULONG Woa64WdtHvcRestartPoll (VOID);      // hvc #0x415B: 1 when the monitor wants Windows to restart
extern void Woa64WdtHvcTrace (ULONG Tag, ULONG64 A, ULONG64 B);  // hvc #0x415A: a trace line in the monitor's log

static PDEVICE_OBJECT  gShutdownDevice;          // gets IRP_MJ_SHUTDOWN and the last-chance one (traces only)
static LONG            gShutdownCalls;

#define TAG4(a, b, c, d)  ((ULONG)(a) | ((ULONG)(b) << 8) | ((ULONG)(c) << 16) | ((ULONG)(d) << 24))

DRIVER_DISPATCH Woa64WdtShutdown;

// Windows is shutting down: the first call is the shutdown notification (user mode and the services are done),
// the second the last-chance one (file systems flushed; next the HAL turns the phone off or resets it)
_Use_decl_annotations_
NTSTATUS
Woa64WdtShutdown (
  PDEVICE_OBJECT  DeviceObject,
  PIRP            Irp
  )
{
  LONG  N = InterlockedIncrement (&gShutdownCalls);

  UNREFERENCED_PARAMETER (DeviceObject);
  if (gHandoff) {
    Woa64WdtHvcTrace (N == 1 ? TAG4 ('S', 'D', 'N', '1') : TAG4 ('S', 'D', 'N', '2'), (ULONG64)N, gRestarting);
  }

  Irp->IoStatus.Status = STATUS_SUCCESS;
  Irp->IoStatus.Information = 0;
  IoCompleteRequest (Irp, IO_NO_INCREMENT);
  return STATUS_SUCCESS;
}

static ULONG
KickAll (
  VOID
  )
{
  ULONG  Armed = 0;
  ULONG  Index;

  for (Index = 0; Index < WDT_COUNT; Index++) {
    ULONG  Con;

    if (gWdt[Index] == NULL) {
      continue;
    }

    Con = READ_REGISTER_ULONG ((volatile ULONG *)(gWdt[Index] + WTCON));
    if ((Con & (WTCON_ENABLE | WTCON_RESET)) == (WTCON_ENABLE | WTCON_RESET)) {
      WRITE_REGISTER_ULONG ((volatile ULONG *)(gWdt[Index] + WTCNT),
                            READ_REGISTER_ULONG ((volatile ULONG *)(gWdt[Index] + WTDAT)));
      Armed |= 1u << Index;
    }
  }

  return Armed;
}

_Use_decl_annotations_
VOID
Woa64WdtKick (
  PKDPC  Dpc,
  PVOID  Context,
  PVOID  Arg1,
  PVOID  Arg2
  )
{
  ULONG  Armed;

  UNREFERENCED_PARAMETER (Dpc);
  UNREFERENCED_PARAMETER (Context);
  UNREFERENCED_PARAMETER (Arg1);
  UNREFERENCED_PARAMETER (Arg2);

  // a restart that hangs (a driver stuck in its shutdown) must still end: the watchdogs then reset the phone
  if (gRestarting && (gRestartAt != 0) && (KeQueryInterruptTime () - gRestartAt > RESTART_DEADLINE_100NS)) {
    return;
  }

  Armed = KickAll ();
  if (gHandoff && !gHandedOff) {
    gHandedOff = TRUE;
    Woa64WdtHvcHandoff (Armed);
  }

  if (gHandedOff && !gRestarting && (Woa64WdtHvcRestartPoll () == 1)) {
    gRestarting = TRUE;                          // the kicks go on: the restart itself must not trip the watchdogs
    gRestartAt  = KeQueryInterruptTime ();       // .. for RESTART_DEADLINE_100NS
    KeSetEvent (&gRestart, IO_NO_INCREMENT, FALSE);
  }
}

// the orderly restart, at PASSIVE_LEVEL in a system thread (PreviousMode KernelMode: no privilege check)
_Use_decl_annotations_
VOID
Woa64WdtRestartThread (
  PVOID  Context
  )
{
  UNICODE_STRING      Name;
  NT_SHUTDOWN_SYSTEM  Shutdown;

  UNREFERENCED_PARAMETER (Context);

  KeWaitForSingleObject (&gRestart, Executive, KernelMode, FALSE, NULL);
  RtlInitUnicodeString (&Name, L"NtShutdownSystem");
  Shutdown = (NT_SHUTDOWN_SYSTEM)MmGetSystemRoutineAddress (&Name);
  if (Shutdown != NULL) {
    Shutdown (Woa64ShutdownReboot);              // returns only if it failed; the monitor then resets by force
  }

  PsTerminateSystemThread (STATUS_SUCCESS);
}

static BOOLEAN
ReadHandoff (
  PUNICODE_STRING  RegistryPath
  )
{
  OBJECT_ATTRIBUTES               Oa;
  UNICODE_STRING                  Name;
  HANDLE                          Service;
  HANDLE                          Params;
  UCHAR                           Buffer[sizeof (KEY_VALUE_PARTIAL_INFORMATION) + sizeof (ULONG)];
  PKEY_VALUE_PARTIAL_INFORMATION  Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
  ULONG                           Length;
  BOOLEAN                         Value = FALSE;

  InitializeObjectAttributes (&Oa, RegistryPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
  if (!NT_SUCCESS (ZwOpenKey (&Service, KEY_READ, &Oa))) {
    return FALSE;
  }

  RtlInitUnicodeString (&Name, L"Parameters");
  InitializeObjectAttributes (&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, Service, NULL);
  if (NT_SUCCESS (ZwOpenKey (&Params, KEY_READ, &Oa))) {
    RtlInitUnicodeString (&Name, L"MonitorHandoff");
    if (NT_SUCCESS (ZwQueryValueKey (Params, &Name, KeyValuePartialInformation, Info, sizeof (Buffer), &Length)) &&
        (Info->Type == REG_DWORD) && (Info->DataLength == sizeof (ULONG)))
    {
      Value = (*(ULONG *)Info->Data != 0);
    }

    ZwClose (Params);
  }

  ZwClose (Service);
  return Value;
}

_Use_decl_annotations_
NTSTATUS
DriverEntry (
  PDRIVER_OBJECT   DriverObject,
  PUNICODE_STRING  RegistryPath
  )
{
  LARGE_INTEGER     Due;
  PHYSICAL_ADDRESS  Pa;
  ULONG             Index;
  ULONG             Mapped = 0;

  // no unload: the watchdogs need feeding for as long as Windows runs

  for (Index = 0; Index < WDT_COUNT; Index++) {
    Pa.QuadPart  = (LONGLONG)gWdtBase[Index];
    gWdt[Index] = (volatile UCHAR *)MmMapIoSpace (Pa, WDT_SIZE, MmNonCached);
    if (gWdt[Index] != NULL) {
      Mapped++;
    }
  }

  if (Mapped == 0) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  gHandoff = ReadHandoff (RegistryPath);
  KickAll ();                                    // at once: the boot may have used most of the period already

  if (gHandoff) {                                // the restart thread waits from now on (only with the monitor)
    HANDLE  Thread;

    KeInitializeEvent (&gRestart, NotificationEvent, FALSE);
    if (NT_SUCCESS (PsCreateSystemThread (&Thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, Woa64WdtRestartThread, NULL))) {
      ZwClose (Thread);
    } else {
      gRestarting = TRUE;                        // no thread: never ask (the monitor's forced reset stays)
    }
  }

  // the shutdown phases, traced (an unnamed device object only for the two notifications)
  DriverObject->MajorFunction[IRP_MJ_SHUTDOWN] = Woa64WdtShutdown;
  if (gHandoff && NT_SUCCESS (IoCreateDevice (DriverObject, 0, NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &gShutdownDevice))) {
    (void)IoRegisterShutdownNotification (gShutdownDevice);
    (void)IoRegisterLastChanceShutdownNotification (gShutdownDevice);
    gShutdownDevice->Flags &= ~DO_DEVICE_INITIALIZING;
  }

  KeInitializeDpc (&gDpc, Woa64WdtKick, NULL);
  KeInitializeTimerEx (&gTimer, NotificationTimer);
  Due.QuadPart = -(LONGLONG)KICK_PERIOD_MS * 10000;
  KeSetCoalescableTimer (&gTimer, Due, KICK_PERIOD_MS, KICK_TOLERANCE, &gDpc);
  return STATUS_SUCCESS;
}
