/** @file
  Woa64Ril: the RIL driver of akita (Pixel 8a), on top of the modem's kernel driver Woa64Modem (stage B).

  Windows 10 Mobile's cellular stack ends in RILAdaptationService.exe (RAS), which loads the modem vendor's RIL driver,
  a DLL named by Services\RILAdaptation\Parameters\0000\RILPath, and hands it every request for the modem. The service
  is a critical process and takes a missing driver as fatal. Notes: docs/w10m-ril-reference.md (sections 1-4).

  Stage A (still the answer whenever the modem is not online, a request to it fails or is not answered in time): the
  answers of a phone whose radio is present but off and whose SIM slot is empty, so that the cellular clients (WwanSvc,
  UtkService, the SMS transport) see "nothing to do" and go idle instead of retrying.

  Stage B: a session with the modem through \\.\Woa64Modem. A worker thread (started by RIL_Init) opens the device
  (again every few seconds until it exists), waits for it to be online (IOCTL GET_STATE), keeps one RECEIVE pending,
  sends the queued frames of the modem's command protocol ("SIT", SIM 1's channel 245) and fails what is not answered
  in time. Requests that need the modem get a SIT token each and a pending transaction {client, TID, RIL command};
  the RIL response is built when the modem's answers are in (or from the stage-A state after a timeout). Indications
  update a cache (radio, SIM, registration, signal) and become RIL notifications when what RIL sees changes.
    SIT frame: request { u16 0, u16 id, u16 length, u16 token, u32 0 } + parameters; answer { u16 1, u16 id,
    u16 length, u16 token, u16 0, u16 error } + values; indication { u16 2, u16 id, u16 length, u16 0 } + values.
  RIL mapping (layouts as the AkIOS driver reads them, see the SIT section below):
    SETEQUIPMENTSTATE FULL/MINIMUM, SETEXECUTORRFSTATE  SET_RADIO_POWER 0x0800 (the radio is wanted on when the
                                                        equipment is FULL and the RF state is not off)
    radio state                                         GET_RADIO_POWER 0x0801, indications 0x0802/0x0803
    GETDEVICEINFO REVISION                              GET_BASEBAND_VERSION 0x0901
    ENUMERATESLOTS, GETCARDINFO, SLOTINFOCHANGED        GET_SIM_STATUS 0x0200, indication 0x0210
    GETCURRENTREGSTATUS, REGSTATUSCHANGED               GET_CS/PS_REG_STATE 0x0700/0x0701, GET_OPERATOR 0x0702,
                                                        indication 0x070e
    GETSIGNALQUALITY, SIGNALQUALITY                     GET_SIGNAL_STRENGTH 0x0900, indication 0x0906
  The phone's identity (IMEI, ICCID, IMSI, phone number) is never asked for, logged or kept by this driver.

  The interface, as RILAdaptationService.exe 10.0.15254 uses it:
    RIL_Version (Min, Max)   the interface version: 1 (v1 RILDRVNOTIFICATION layout; RAS insists on exactly 1)
    RIL_Init (Index)         Parameters\0000\RILInitIndex; a non-zero handle; must return quickly
    RIL_Open (Init, 0, 0)    a non-zero client handle for RIL_IOControl and RIL_Close
    RIL_Close (Open)
    RIL_IOControl            FALSE is fatal to the service, except for an empty queue on code 2.
      code 1 (once per client, after RIL_Open): in, the service's cancel event (never set here); out, the client's
        manual-reset event (8 bytes), signaled exactly while the client's queue is not empty.
      code 2: pops one RILDRVNOTIFICATION (a response or a notification) into the caller's buffer.
      any other code is a request (RILCOMMANDS): Out holds the 4-byte transaction id (TID). Every request is
        accepted (TID left as it is, 4 bytes returned) and answered exactly once: inline (queued before RIL_IOControl
        returns) or later by the worker thread (one response with hrCmdID = TID). Only a request that cannot be
        accepted (bad TID, TID still pending or queued, unknown client, no memory) is failed synchronously, by writing
        the HRESULT over the TID; such a TID is never answered. RIL_IOControl never waits for the modem.
    Side-effect notifications (RADIOEQUIPMENTSTATECHANGED, EXECUTORRFSTATE, ...) go to every open client, queued before
    the response that caused them. RADIOEQUIPMENTSTATECHANGED(MINIMUM) is sent once, after the first RIL_Open.

  Log: every request (code, TID, first parameter DWORDs, answer), every SIT frame (id, token, length, error and the
  decoded fields that carry no identity; never payload bytes), every notification and every pop goes to an in-memory
  ring (gRing) and to C:\Data\Users\Public\Documents\Woa64Ril\Woa64Ril.log (Device Portal: PublicDocuments)
  (fallback \SystemRoot\Temp\Woa64Ril.log), appended, rate-limited, restarted when over 4 MiB. Times are UTC.

  No C runtime; ntdll imports only: the phone image has no kernel32.dll. Structures and constants come from the SDK's
  rilapitypes.h (10.0.16299, IHVRIL 50, pshpack4); the C_ASSERTs pin the wire offsets this file relies on.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <windows.h>
#include <winioctl.h>
#include <winternl.h>
#include <rilapitypes.h>

// ---------------------------------------------------------------------------------------------------------------------
// ntdll (the ones winternl.h does not declare)

NTSYSAPI LONG NTAPI NtCreateEvent (PHANDLE Event, ACCESS_MASK Access, PVOID Attributes, ULONG Type, BOOLEAN State);
NTSYSAPI LONG NTAPI NtDuplicateObject (HANDLE SourceProcess, HANDLE Source, HANDLE TargetProcess, PHANDLE Target,
                                       ACCESS_MASK Access, ULONG Attributes, ULONG Options);
NTSYSAPI LONG NTAPI NtSetEvent (HANDLE Event, PLONG PreviousState);
NTSYSAPI LONG NTAPI NtResetEvent (HANDLE Event, PLONG PreviousState);
NTSYSAPI LONG NTAPI NtDelayExecution (BOOLEAN Alertable, PLARGE_INTEGER Interval);
NTSYSAPI LONG NTAPI NtWriteFile (HANDLE File, HANDLE Event, PVOID ApcRoutine, PVOID ApcContext,
                                 PIO_STATUS_BLOCK IoStatus, PVOID Buffer, ULONG Length, PLARGE_INTEGER ByteOffset,
                                 PULONG Key);
NTSYSAPI LONG NTAPI NtQueryInformationFile (HANDLE File, PIO_STATUS_BLOCK IoStatus, PVOID Information, ULONG Length,
                                            ULONG InformationClass);
NTSYSAPI PVOID NTAPI RtlCreateHeap (ULONG Flags, PVOID Base, SIZE_T Reserve, SIZE_T Commit, PVOID Lock,
                                    PVOID Parameters);
NTSYSAPI PVOID NTAPI RtlAllocateHeap (PVOID Heap, ULONG Flags, SIZE_T Size);
NTSYSAPI BOOLEAN NTAPI RtlFreeHeap (PVOID Heap, ULONG Flags, PVOID Base);
NTSYSAPI VOID NTAPI RtlAcquireSRWLockExclusive (PRTL_SRWLOCK Lock);
NTSYSAPI VOID NTAPI RtlReleaseSRWLockExclusive (PRTL_SRWLOCK Lock);
NTSYSAPI LONG NTAPI NtWaitForMultipleObjects (ULONG Count, HANDLE *Handles, ULONG WaitType, BOOLEAN Alertable,
                                              PLARGE_INTEGER Timeout);
NTSYSAPI LONG NTAPI NtCancelIoFile (HANDLE File, PIO_STATUS_BLOCK IoStatus);

typedef LONG (NTAPI *W64_THREAD_START) (PVOID Parameter);

NTSYSAPI LONG NTAPI RtlCreateUserThread (HANDLE Process, PVOID SecurityDescriptor, BOOLEAN Suspended, ULONG ZeroBits,
                                         SIZE_T MaximumStack, SIZE_T CommittedStack, W64_THREAD_START Start,
                                         PVOID Parameter, PHANDLE Thread, CLIENT_ID *ClientId);

typedef struct {
  SHORT  Year;
  SHORT  Month;
  SHORT  Day;
  SHORT  Hour;
  SHORT  Minute;
  SHORT  Second;
  SHORT  Milliseconds;
  SHORT  Weekday;
} W64_TIME_FIELDS;

NTSYSAPI VOID NTAPI RtlTimeToTimeFields (PLARGE_INTEGER Time, W64_TIME_FIELDS *Fields);

typedef struct {
  LARGE_INTEGER  AllocationSize;
  LARGE_INTEGER  EndOfFile;
  ULONG          NumberOfLinks;
  BOOLEAN        DeletePending;
  BOOLEAN        Directory;
} W64_FILE_STANDARD_INFORMATION;

#define W64_FILE_STANDARD_INFORMATION_CLASS  5
#define W64_HEAP_GROWABLE                    0x00000002
#define W64_FILE_OVERWRITE_IF                0x00000005
#define W64_FILE_WRITE_TO_END_OF_FILE        0xffffffff
#define W64_NOTIFICATION_EVENT               0
#define W64_SYNCHRONIZATION_EVENT            1
#define W64_WAIT_ANY                         1
#define W64_STATUS_PENDING                   ((LONG)0x00000103)
#define W64_STATUS_TIMEOUT                   ((LONG)0x00000102)
#define W64_STATUS_DEVICE_NOT_READY          ((LONG)0xc00000a3)
#define W64_STATUS_DEVICE_BUSY               ((LONG)0x80000011)

// ---------------------------------------------------------------------------------------------------------------------
// the modem's kernel driver: Woa64Modem.h's interface, mirrored (this file is also built alone, by the PC test)

#define W64M_DEVICE           L"\\??\\Woa64Modem"
#define W64M_VERSION          1u
#define W64M_CH_SIM1          245u                   // SIM 1's command protocol
#define W64M_DATA_MOST        0xf00u                 // a frame's payload at most
#define W64M_FRAME_HEAD       8u                     // { u8 channel, u8 reserved[3], u32 length } + data
#define W64M_IDLE             0u
#define W64M_STARTING         1u
#define W64M_ONLINE           2u
#define W64M_STOPPED          3u
#define W64M_CRASHED          4u
#define IOCTL_W64M_GET_STATE  CTL_CODE (FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_W64M_SEND       CTL_CODE (FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_W64M_RECEIVE    CTL_CODE (FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct {
  ULONG  Version;
  ULONG  State;
  ULONG  Steps;
  ULONG  Step;
  ULONG  Failure;
  ULONG  BootStage;
  ULONG  LinkStatus;
  ULONG  Endpoint;
  ULONG  CpCapabilities;
  ULONG  CpMessage;
  ULONG  CpStatus;
  ULONG  RxFrames;
  ULONG  TxFrames;
  ULONG  RxDropped;
  ULONG  NvSaved[2];
} W64M_STATE;

C_ASSERT (sizeof (W64M_STATE) == 64);
C_ASSERT (IOCTL_W64M_GET_STATE == 0x00222000);
C_ASSERT (IOCTL_W64M_SEND == 0x00222004 + 0x8000);
C_ASSERT (IOCTL_W64M_RECEIVE == 0x00222008 + 0x4000);

// ---------------------------------------------------------------------------------------------------------------------
// the wire layouts relied on (rilapitypes.h 10.0.16299 is compiled under pshpack4)

#define W64_HDR  ((DWORD)FIELD_OFFSET (RILDRVNOTIFICATION, pbData))

C_ASSERT (FIELD_OFFSET (RILDRVNOTIFICATION, cbSize) == 0);
C_ASSERT (FIELD_OFFSET (RILDRVNOTIFICATION, cbSizeNeeded) == 4);
C_ASSERT (FIELD_OFFSET (RILDRVNOTIFICATION, dwCode) == 8);
C_ASSERT (FIELD_OFFSET (RILDRVNOTIFICATION, hrCmdID) == 12);
C_ASSERT (FIELD_OFFSET (RILDRVNOTIFICATION, dwDataSize) == 16);
C_ASSERT (FIELD_OFFSET (RILDRVNOTIFICATION, pbData) == 20);
C_ASSERT (sizeof (RILDRVNOTIFICATION) == 24);
C_ASSERT (sizeof (RILERRORDETAILS) == 16);
C_ASSERT (FIELD_OFFSET (RILERRORDETAILS, hResult) == 8);
C_ASSERT (sizeof (RILGETDRIVERVERSIONPARAMS) == 8);
C_ASSERT (sizeof (RILGETDEVICEINFOPARAMS) == 8);
C_ASSERT (FIELD_OFFSET (RILUICCSLOTINFO, dwSlotState) == 12);
C_ASSERT (sizeof (RILUICCSLOTINFO) == 16);
C_ASSERT (sizeof (RILEMERGENCYNUMBER) == 36);
C_ASSERT (FIELD_OFFSET (RILEMERGENCYNUMBER, wszEmergencyNumber) == 20);
C_ASSERT (FIELD_OFFSET (RILEMERGENCYNUMBERSLIST, RilEN) == 8);
C_ASSERT (sizeof (RILRADIOCONFIGURATION) == 16);
C_ASSERT (FIELD_OFFSET (RILRADIOCONFIGURATIONS, stConfigurations) == 4);
C_ASSERT (sizeof (RILEXECUTORCONFIG) == 20);
C_ASSERT (FIELD_OFFSET (RILEXECUTORCONFIG, dwNumApps) == 8);
C_ASSERT (FIELD_OFFSET (RILEXECUTORCONFIG, lphUiccApps) == 12);
C_ASSERT (sizeof (RILSETEXECUTORCONFIGPARAMS) == 24);
C_ASSERT (FIELD_OFFSET (RILSETEXECUTORCONFIGPARAMS, rilExecutorConfig) == 4);
C_ASSERT (sizeof (RILACCESSTECHNOLOGY) == 16);
C_ASSERT (FIELD_OFFSET (RILACCESSTECHNOLOGY, dwSystemType) == 8);
C_ASSERT (sizeof (RILOPERATORNAMES) == 156);
C_ASSERT (FIELD_OFFSET (RILOPERATORNAMES, wszLongName) == 12);
C_ASSERT (FIELD_OFFSET (RILOPERATORNAMES, wszShortName) == 76);
C_ASSERT (FIELD_OFFSET (RILOPERATORNAMES, wszNumName) == 108);
C_ASSERT (FIELD_OFFSET (RILOPERATORNAMES, wszCountryCode) == 140);
C_ASSERT (sizeof (RILNETWORKCODE) == 32);
C_ASSERT (FIELD_OFFSET (RILNETWORKCODE, dwMCC) == 12);
C_ASSERT (FIELD_OFFSET (RILNETWORKCODE, dwMNC) == 16);
C_ASSERT (FIELD_OFFSET (RILREGSTATUSINFO, dwRegStatus) == 16);
C_ASSERT (FIELD_OFFSET (RILREGSTATUSINFO, ratAccessTechnology) == 20);
C_ASSERT (FIELD_OFFSET (RILREGSTATUSINFO, dwRegRejectReason) == 40);
C_ASSERT (FIELD_OFFSET (RILREGSTATUSINFO, ronCurrentOperator) == 44);
C_ASSERT (FIELD_OFFSET (RILREGSTATUSINFO, rncNetworkCode) == 204);
C_ASSERT (sizeof (RILREGSTATUSINFO) == 236);
C_ASSERT (FIELD_OFFSET (RILSYSTEMSELECTIONPREFS_V2, plmnInfo) == 20);
C_ASSERT (FIELD_OFFSET (RILSYSTEMSELECTIONPREFS_V2, dwRoamingMode) == 176);
C_ASSERT (FIELD_OFFSET (RILSYSTEMSELECTIONPREFS_V2, dwAcquisitionOrderSize) == 180);
C_ASSERT (sizeof (RILSYSTEMSELECTIONPREFS_V2) == 248);
C_ASSERT (sizeof (RILSYSTEMSELECTIONPREFS_V1) == 180);
C_ASSERT (FIELD_OFFSET (RILSETSYSTEMSELECTIONPREFSPARAMS_V2, rilSystemSelectionPrefs) == 4);
C_ASSERT (FIELD_OFFSET (RILCALLLIST, rciCallInfo) == 4);
C_ASSERT (sizeof (RILEXECUTORFOCUSSTATE) == 20);
C_ASSERT (sizeof (RILEXECUTORRFSTATE) == 16);
C_ASSERT (sizeof (RILSETEXECUTORRFSTATEPARAMS) == 8);
C_ASSERT (sizeof (RILSIGNALQUALITY) == 28);
C_ASSERT (FIELD_OFFSET (RILSIGNALQUALITY, nNumSignalBars) == 16);
C_ASSERT (FIELD_OFFSET (RILSIGNALQUALITY, nSignalStrength) == 20);
C_ASSERT (sizeof (RILUICCAPPINFO) == 324);
C_ASSERT (FIELD_OFFSET (RILUICCAPPINFO, dwUiccAppType) == 12);
C_ASSERT (FIELD_OFFSET (RILUICCAPPINFO, dwAppIdLength) == 16);
C_ASSERT (FIELD_OFFSET (RILUICCAPPINFO, bAppId) == 20);
C_ASSERT (FIELD_OFFSET (RILUICCAPPINFO, dwAppNameLength) == 52);
C_ASSERT (FIELD_OFFSET (RILUICCAPPINFO, dwNumPins) == 312);
C_ASSERT (FIELD_OFFSET (RILUICCCARDINFO, IccId) == 12);
C_ASSERT (FIELD_OFFSET (RILUICCCARDINFO, dwNumApps) == 24);
C_ASSERT (FIELD_OFFSET (RILUICCCARDINFO, AppInfo) == 28);
C_ASSERT (FIELD_OFFSET (RILUICCSUBSCRIBERNUMBERS, dwNumSubscribers) == 4);
C_ASSERT (FIELD_OFFSET (RILUICCSUBSCRIBERNUMBERS, rsiInfo) == 8);
C_ASSERT (sizeof (HUICCAPP) == 4);
C_ASSERT (RIL_CURRENT_MAJOR_VERSION == 50);
C_ASSERT ((DWORD)RIL_E_TIMEDOUT == 0x81000048u);

// ---------------------------------------------------------------------------------------------------------------------
// state

#define WOA64RIL_INIT        0x52363457u             // "W46R", RIL_Init's handle
#define WOA64RIL_OPEN_TAG    0x52490000u             // client handle: tag | sequence << 8 | slot + 1
#define MAX_CLIENTS          8
#define MAX_QUEUE            1024                    // notifications beyond this are dropped; responses never
#define MAX_PAYLOAD          1024
#define MAX_APPS             3                       // UICC applications reported (RILUICCCARDINFO in MAX_PAYLOAD)
#define REVISION             L"Woa64Ril stage B"

#ifndef SIT_TIMEOUT_MS                               // overridable for the PC test
#define SIT_TIMEOUT_MS       8000                    // a request to the modem not answered by then: stage-A answer
#define SIT_RADIO_TIMEOUT_MS 15000                   // the same for the radio's power
#define MODEM_RETRY_MS       3000                    // the device opened / its state asked again after this
#define RADIO_GRACE_MS       10000                   // "radio off" reports ignored this long after it was turned on
#endif

typedef struct ITEM {
  struct ITEM  *Next;
  DWORD        Size;                                 // bytes of the v1 RILDRVNOTIFICATION that follows the ITEM
  DWORD        Code;                                 // its dwCode
  HRESULT      Tid;                                  // its hrCmdID
} ITEM;

typedef struct {
  DWORD   Handle;                                    // 0: free
  HANDLE  Event;                                     // manual reset, signaled while Head != NULL
  ITEM    *Head;
  ITEM    *Tail;
  DWORD   Count;
} CLIENT;

typedef struct {
  DWORD    Code;                                     // RIL_RESULT_OK or RIL_RESULT_ERROR
  HRESULT  Error;                                    // for RIL_RESULT_ERROR
  DWORD    Size;                                     // payload bytes
  DWORD    Data[MAX_PAYLOAD / sizeof (DWORD)];
} ANSWER;

typedef struct {
  DWORD  Code;                                       // RIL_NOTIFY_*
  DWORD  Size;
  DWORD  Data[96];
} NOTE;

#define OUT_NOTES  6
#define OUT_DONE   8

typedef struct {                                     // a finished transaction, for the log
  DWORD    Client;
  LONG     Tid;
  DWORD    Command;
  DWORD    How;                                      // HOW_*
  USHORT   SitError;
  DWORD    Code;                                     // RIL_RESULT_*
  HRESULT  Error;
  DWORD    Size;
  DWORD    First[4];
} DONE;

typedef struct {                                     // what one locked step produced: notifications, responses
  DWORD  Count;                                      // notes recorded
  DWORD  Sent;                                       // notes broadcast so far
  DWORD  Lost;                                       // notes that did not fit
  NOTE   Note[OUT_NOTES];
  DWORD  Reached[OUT_NOTES];
  DWORD  Done;
  DONE   Finished[OUT_DONE];
} OUTBOX;

C_ASSERT (sizeof (RILREGSTATUSINFO) <= MAX_PAYLOAD);
C_ASSERT (sizeof (RILSYSTEMSELECTIONPREFS_V2) <= MAX_PAYLOAD);
C_ASSERT (FIELD_OFFSET (RILUICCCARDINFO, AppInfo) + MAX_APPS * sizeof (RILUICCAPPINFO) <= MAX_PAYLOAD);
C_ASSERT (sizeof (RILREGSTATUSINFO) <= sizeof (((NOTE *)0)->Data));
C_ASSERT (sizeof (RILEXECUTORRFSTATE) <= sizeof (((NOTE *)0)->Data));

static RTL_SRWLOCK                 gLock;            // clients, queues, device state, session, cache
static PVOID                       gHeap;
static CLIENT                      gClients[MAX_CLIENTS];
static DWORD                       gSequence;
static BOOL                        gInitialSent;
static DWORD                       gEqState = RIL_EQSTATE_MINIMUM;
static BOOL                        gRfState;
static BOOL                        gRfSet;           // SETEXECUTORRFSTATE seen (before it, RF does not hold the radio off)
static RILSYSTEMSELECTIONPREFS_V2  gPrefs;
static BOOL                        gPrefsValid;
static DWORD                       gBoundApps;       // SETEXECUTORCONFIG: the apps bound to executor 0
static HUICCAPP                    gBound[2];

// ---------------------------------------------------------------------------------------------------------------------
// no CRT: byte loops (volatile, so the compiler does not turn them into memset/memcpy calls)

static void
Zero (
  void   *Buffer,
  SIZE_T Length
  )
{
  volatile BYTE  *B = (volatile BYTE *)Buffer;

  while (Length-- != 0) {
    *B++ = 0;
  }
}

static void
Copy (
  void        *Target,
  const void  *Source,
  SIZE_T      Length
  )
{
  volatile BYTE  *T = (volatile BYTE *)Target;
  const BYTE     *S = (const BYTE *)Source;

  while (Length-- != 0) {
    *T++ = *S++;
  }
}

static void
CopyString (
  WCHAR        *Target,
  const WCHAR  *Source,
  SIZE_T       Capacity                              // in WCHARs, NUL included
  )
{
  SIZE_T  N = 0;

  while ((N + 1 < Capacity) && (Source[N] != 0)) {
    Target[N] = Source[N];
    N++;
  }

  Target[N] = 0;
}

static DWORD
StringBytes (
  const WCHAR  *S                                    // bytes with the NUL
  )
{
  DWORD  N = 0;

  while (S[N] != 0) {
    N++;
  }

  return (N + 1) * sizeof (WCHAR);
}

static BOOL
InDword (
  const BYTE  *In,
  DWORD       InLength,
  DWORD       Index,
  DWORD       *Value
  )
{
  if ((In == NULL) || (InLength < (Index + 1) * sizeof (DWORD))) {
    return FALSE;
  }

  Copy (Value, In + Index * sizeof (DWORD), sizeof (DWORD));
  return TRUE;
}

static void
EnsureHeap (
  void
  )
{
  if (gHeap == NULL) {
    PVOID  Heap = RtlCreateHeap (W64_HEAP_GROWABLE, NULL, 0, 0, NULL, NULL);

    if (Heap != NULL) {
      // should another thread win, its heap is used and this one stays unused (harmless)
      InterlockedCompareExchangePointer (&gHeap, Heap, NULL);
    }
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// log: ring + rate-limited text file

#ifndef LOG_PARENT                                   // overridable for a PC test build
#define LOG_PARENT       L"\\??\\C:\\Data\\Users\\Public\\Documents"
#define LOG_DIRECTORY    LOG_PARENT                  // the folder itself: Device Portal reads no subfolder RAS made
#define LOG_FALLBACK     L"\\SystemRoot\\Temp\\Woa64Ril.log"
#endif

#define RING_SIZE        32768
#define LOG_FILE_MAX     (4 * 1024 * 1024)           // restart the file when larger than this at load
#define LOG_LOAD_BUDGET  (2 * 1024 * 1024)           // bytes written per load at most
#define LOG_BURST        400                         // lines
#define LOG_PER_SECOND   40                          // lines

static RTL_SRWLOCK  gLogLock;
static char         gRing[RING_SIZE];                // the last 32 KiB of log text, for a dump
static DWORD        gRingPos;
static HANDLE       gLogFile;                      // not NULL: a log file to write (closed between writes)
static const WCHAR  *gLogPath;
static BOOL         gLogTried;
static DWORD        gLogBytes;
static LONG         gLogTokens = LOG_BURST;
static LONGLONG     gLogRefill;
static DWORD        gLogDropped;
static LONGLONG     gStart;

typedef struct {
  DWORD  N;
  char   B[480];
} LINE;

static void
LStr (
  LINE        *L,
  const char  *S
  )
{
  while ((*S != 0) && (L->N < sizeof (L->B) - 3)) {
    L->B[L->N++] = *S++;
  }
}

static void
LHex (
  LINE   *L,
  DWORD  V,
  DWORD  Digits                                      // at least
  )
{
  volatile char  T[8];                               // volatile: the fill loop would become a memset call
  DWORD  N = 0;

  do {
    T[N++] = "0123456789abcdef"[V & 0xf];
    V >>= 4;
  } while ((V != 0) && (N < 8));

  while (N < Digits) {
    T[N++] = '0';
  }

  while ((N != 0) && (L->N < sizeof (L->B) - 3)) {
    L->B[L->N++] = T[--N];
  }
}

static void
LDec (
  LINE      *L,
  ULONGLONG V
  )
{
  char   T[20];
  DWORD  N = 0;

  do {
    T[N++] = (char)('0' + (V % 10));
    V /= 10;
  } while ((V != 0) && (N < 20));

  while ((N != 0) && (L->N < sizeof (L->B) - 3)) {
    L->B[L->N++] = T[--N];
  }
}

static void
LDec2 (
  LINE   *L,
  DWORD  V,
  DWORD  Digits
  )
{
  DWORD  D = 1;
  DWORD  I;

  for (I = 1; I < Digits; I++) {
    D *= 10;
  }

  for ( ; D != 0; D /= 10) {
    char  C[2];

    C[0] = (char)('0' + ((V / D) % 10));
    C[1] = 0;
    LStr (L, C);
  }
}

static void
LDwords (
  LINE        *L,
  const void  *P,
  DWORD       Length,
  DWORD       Max                                    // DWORDs shown at most
  )
{
  DWORD  I;
  DWORD  V;

  LStr (L, " [");
  for (I = 0; (I < Max) && ((I + 1) * sizeof (DWORD) <= Length); I++) {
    Copy (&V, (const BYTE *)P + I * sizeof (DWORD), sizeof (DWORD));
    if (I != 0) {
      LStr (L, " ");
    }

    LHex (L, V, 8);
  }

  if (Length > Max * sizeof (DWORD)) {
    LStr (L, " ..");
  }

  LStr (L, "]");
}

static HANDLE
LogCreate (
  const WCHAR  *Path,
  BOOL         Directory,
  ULONG        Disposition
  )
{
  UNICODE_STRING     Name;
  OBJECT_ATTRIBUTES  Attributes;
  IO_STATUS_BLOCK    Io;
  HANDLE             File = NULL;
  LONG               Status;

  RtlInitUnicodeString (&Name, Path);
  InitializeObjectAttributes (&Attributes, &Name, OBJ_CASE_INSENSITIVE, NULL, NULL);
  Status = NtCreateFile (
             &File,
             Directory ? (FILE_LIST_DIRECTORY | SYNCHRONIZE)
                       : (FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE),
             &Attributes,
             &Io,
             NULL,
             FILE_ATTRIBUTE_NORMAL,
             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
             Disposition,
             FILE_SYNCHRONOUS_IO_NONALERT | (Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE),
             NULL,
             0
             );
  return (Status < 0) ? NULL : File;
}

static HANDLE
LogOpenFile (
  const WCHAR  *Path
  )
{
  HANDLE                         File = LogCreate (Path, FALSE, FILE_OPEN_IF);
  W64_FILE_STANDARD_INFORMATION  Info;
  IO_STATUS_BLOCK                Io;

  if ((File != NULL) &&
      (NtQueryInformationFile (File, &Io, &Info, sizeof (Info), W64_FILE_STANDARD_INFORMATION_CLASS) >= 0) &&
      (Info.EndOfFile.QuadPart > LOG_FILE_MAX)) {
    NtClose (File);
    File = LogCreate (Path, FALSE, W64_FILE_OVERWRITE_IF);
  }

  return File;
}

static void
LogOpen (
  void                                               // gLogLock held
  )
{
  HANDLE  Directory;

  gLogTried = TRUE;
  Directory = LogCreate (LOG_PARENT, TRUE, FILE_OPEN_IF);
  if (Directory != NULL) {
    NtClose (Directory);
  }

  Directory = LogCreate (LOG_DIRECTORY, TRUE, FILE_OPEN_IF);
  if (Directory != NULL) {
    NtClose (Directory);
  }

  gLogPath = LOG_DIRECTORY L"\\Woa64Ril.log";
  gLogFile = LogOpenFile (gLogPath);
  if (gLogFile == NULL) {
    gLogPath = LOG_FALLBACK;
    gLogFile = LogOpenFile (gLogPath);
  }

  // not kept open: Device Portal's file reader shares reading only, so an open writer makes it answer 404
  if (gLogFile != NULL) {
    NtClose (gLogFile);
    gLogFile = (HANDLE)(ULONG_PTR)1;
  }
}

static void
LogWrite (
  const char  *Text,
  DWORD       Length                                 // gLogLock held
  )
{
  IO_STATUS_BLOCK  Io;
  LARGE_INTEGER    End;
  DWORD            I;

  for (I = 0; I < Length; I++) {
    gRing[gRingPos] = Text[I];
    gRingPos = (gRingPos + 1) % RING_SIZE;
  }

  if ((gLogFile != NULL) && (gLogBytes < LOG_LOAD_BUDGET)) {
    End.LowPart = W64_FILE_WRITE_TO_END_OF_FILE;
    End.HighPart = -1;
    HANDLE  File = LogCreate (gLogPath, FALSE, FILE_OPEN_IF);

    if (File != NULL) {
      if (NtWriteFile (File, NULL, NULL, NULL, &Io, (PVOID)Text, Length, &End, NULL) >= 0) {
        gLogBytes += Length;
      }

      NtClose (File);
    }
  }
}

static void
Log (
  LINE  *L
  )
{
  LARGE_INTEGER    Now;
  W64_TIME_FIELDS  T;
  LINE             P;
  BOOL             ToFile;

  NtQuerySystemTime (&Now);
  RtlTimeToTimeFields (&Now, &T);
  P.N = 0;
  LDec2 (&P, (DWORD)T.Hour, 2);
  LStr (&P, ":");
  LDec2 (&P, (DWORD)T.Minute, 2);
  LStr (&P, ":");
  LDec2 (&P, (DWORD)T.Second, 2);
  LStr (&P, ".");
  LDec2 (&P, (DWORD)T.Milliseconds, 3);
  LStr (&P, " +");
  LDec (&P, (gStart == 0) ? 0 : (ULONGLONG)(Now.QuadPart - gStart) / 10000);
  LStr (&P, " ");
  L->B[L->N++] = '\r';
  L->B[L->N++] = '\n';

  RtlAcquireSRWLockExclusive (&gLogLock);
  if (!gLogTried) {
    LogOpen ();
  }

  // token bucket for the file; the ring takes everything
  if (gLogRefill == 0) {
    gLogRefill = Now.QuadPart;
  }

  while ((Now.QuadPart - gLogRefill >= 10000000 / LOG_PER_SECOND) && (gLogTokens < LOG_BURST)) {
    gLogRefill += 10000000 / LOG_PER_SECOND;
    gLogTokens++;
  }

  if (gLogTokens >= LOG_BURST) {
    gLogRefill = Now.QuadPart;
  }

  ToFile = (gLogTokens > 0);
  if (ToFile) {
    gLogTokens--;
    if (gLogDropped != 0) {
      LINE  D;

      D.N = 0;
      LStr (&D, "(");
      LDec (&D, gLogDropped);
      LStr (&D, " lines not written to the file: rate limit)\r\n");
      LogWrite (P.B, P.N);
      LogWrite (D.B, D.N);
      gLogDropped = 0;
    }

    LogWrite (P.B, P.N);
    LogWrite (L->B, L->N);
    if ((gLogFile != NULL) && (gLogBytes >= LOG_LOAD_BUDGET)) {
      // one last line, outside the budget
      static const char  Full[] = "(log budget for this load used up; the ring keeps going)\r\n";

      gLogBytes = 0;
      LogWrite (Full, sizeof (Full) - 1);
      gLogBytes = LOG_LOAD_BUDGET;
    }
  } else {
    HANDLE  File = gLogFile;

    gLogDropped++;
    gLogFile = NULL;                                 // ring only
    LogWrite (P.B, P.N);
    LogWrite (L->B, L->N);
    gLogFile = File;
  }

  RtlReleaseSRWLockExclusive (&gLogLock);
}

static const char *const  gCommandNames[] = {
  "?", "INITNOTIFICATIONS", "GETNEXTNOTIFICATION", "ENABLENOTIFICATIONS", "DISABLENOTIFICATIONS",
  "GETDRIVERVERSION", "GETDEVCAPS", "GETDEVICEINFO", "GETEQUIPMENTSTATE", "SETEQUIPMENTSTATE",
  "SETNOTIFICATIONFILTERSTATE", "GETNOTIFICATIONFILTERSTATE", "ENUMERATESLOTS", "GETCARDINFO", "SETSLOTPOWER",
  "GETUICCRECORDSTATUS", "SENDRESTRICTEDUICCCMD", "WATCHUICCFILECHANGE", "GETUICCPRLID", "GETIMSI",
  "GETSUBSCRIBERNUMBERS", "GETUICCLOCKSTATE", "GETUICCSERVICELOCK", "VERIFYUICCLOCK", "SETUICCLOCKENABLED",
  "UNBLOCKUICCLOCK", "CHANGEUICCLOCKPASSWORD", "GETUICCAPPPERSOCHECKSTATE", "GETPERSODEACTIVATIONSTATE",
  "DEACTIVATEPERSO", "READPHONEBOOKENTRIES", "WRITEPHONEBOOKENTRY", "DELETEPHONEBOOKENTRY", "GETPHONEBOOKOPTIONS",
  "GETALLADDITIONALNUMBERSTRINGS", "GETALLEMERGENCYNUMBERS", "SETRADIOCONFIGURATION", "GETRADIOCONFIGURATION",
  "SETEXECUTORCONFIG", "GETEXECUTORCONFIG", "SETSYSTEMSELECTIONPREFS", "GETSYSTEMSELECTIONPREFS", "GETOPERATORLIST",
  "GETPREFERREDOPERATORLIST", "GETCURRENTREGSTATUS", "GETSIGNALQUALITY", "?", "SENDUICCTOOLKITCMDRESPONSE",
  "SENDUICCTOOLKITENVELOPE", "DIAL", "MANAGECALLS", "EMERGENCYMODECONTROL", "GETCALLFORWARDINGSETTINGS",
  "SETCALLFORWARDINGSTATUS", "ADDCALLFORWARDING", "REMOVECALLFORWARDING", "GETCALLBARRINGSTATUS",
  "SETCALLBARRINGSTATUS", "CHANGECALLBARRINGPASSWORD", "GETCALLWAITINGSETTINGS", "SETCALLWAITINGSTATUS",
  "GETCALLERIDSETTINGS", "GETDIALEDIDSETTINGS", "GETHIDECONNECTEDIDSETTINGS", "GETHIDEIDSETTINGS", "SENDFLASH",
  "SENDSUPSERVICEDATA", "SENDDTMF", "STARTDTMF", "STOPDTMF", "GETMSGSERVICEOPTIONS", "READMSG", "WRITEMSG",
  "DELETEMSG", "GETCELLBROADCASTMSGCONFIG", "SETCELLBROADCASTMSGCONFIG", "GETMSGINUICCSTATUS", "SETMSGINUICCSTATUS",
  "SETMSGMEMORYSTATUS", "SENDMSG", "GETSMSC", "SETSMSC", "GETIMSSTATUS", "GETPOSITIONINFO", "GETRADIOSTATEGROUPS",
  "GETRADIOSTATEDETAILS", "SETRADIOSTATEDETAILS", "RADIOSTATEPASSWORDCOMPARE", "RADIOSTATEGETPASSWORDRETRYCOUNT",
  "DEVSPECIFIC", "SETRFSTATE", "GETRFSTATE", "GETDMPROFILECONFIGINFO", "SETDMPROFILECONFIGINFO",
  "WRITEADDITIONALNUMBERSTRING", "DELETEADDITIONALNUMBERSTRING", "GETUICCATR", "OPENUICCLOGICALCHANNEL",
  "CLOSEUICCLOGICALCHANNEL", "EXCHANGEUICCAPDU", "SENDSUPSERVICEDATARESPONSE", "CANCELSUPSERVICEDATASESSION",
  "SETUICCTOOLKITPROFILE", "GETUICCTOOLKITPROFILE", "REGISTERUICCTOOLKITSERVICE", "SENDMSGACK",
  "CLOSEUICCLOGICALCHANNELGROUP", "SETPREFERREDOPERATORLIST", "GETUICCSERVICESTATE", "SETUICCSERVICESTATE",
  "GETCALLLIST", "GETEXECUTORFOCUS", "SETEXECUTORFOCUS", "GETEMERGENCYMODE", "GETEXECUTORRFSTATE",
  "SETEXECUTORRFSTATE", "RESETMODEM", "CANCELGETOPERATORLIST", "AVOIDCDMASYSTEM", "SETPSMEDIACONFIGURATION",
  "GETPSMEDIACONFIGURATION", "SETGEOLOCATIONDATA", "SETTERMINALCAPABILITY", "GETTERMINALCAPABILITY", "SENDRTT"
};

C_ASSERT (sizeof (gCommandNames) / sizeof (gCommandNames[0]) == RIL_COMMAND_SENDRTT + 1);

static const char *
CommandName (
  DWORD  Code
  )
{
  if (Code < sizeof (gCommandNames) / sizeof (gCommandNames[0])) {
    return gCommandNames[Code];
  }

  return ((Code >= RIL_COMMAND_ENABLEMODEMFILTERS) && (Code <= RIL_COMMAND_DRAINMODEMLOGS)) ? "MODEMLOGS" : "?";
}

static const char *
NotifyName (
  DWORD  Code
  )
{
  switch (Code) {
    case RIL_NOTIFY_RADIOEQUIPMENTSTATECHANGED:
      return "RADIOEQUIPMENTSTATECHANGED";
    case RIL_NOTIFY_EXECUTORRFSTATE:
      return "EXECUTORRFSTATE";
    case RIL_NOTIFY_SLOTINFOCHANGED:
      return "SLOTINFOCHANGED";
    case RIL_NOTIFY_REGSTATUSCHANGED:
      return "REGSTATUSCHANGED";
    case RIL_NOTIFY_SIGNALQUALITY:
      return "SIGNALQUALITY";
    case RIL_RESULT_OK:
      return "OK";
    case RIL_RESULT_ERROR:
      return "ERROR";
    default:
      return "?";
  }
}

// the command protocol's messages used here (the names are those of the protocol's own message table)
#define SIT_GET_SIM_STATUS              0x0200
#define SIT_IND_SIM_STATUS_CHANGED      0x0210
#define SIT_SET_SGC                     0x0404
#define SIT_GET_CS_REG_STATE            0x0700
#define SIT_GET_PS_REG_STATE            0x0701
#define SIT_GET_OPERATOR                0x0702
#define SIT_IND_NTW_STATE_CHANGED       0x070e
#define SIT_SET_PREFERRED_DATA_MODEM    0x0740
#define SIT_SET_ALLOW_NETWORK           0x074f
#define SIT_SET_RADIO_POWER             0x0800
#define SIT_GET_RADIO_POWER             0x0801
#define SIT_IND_RADIO_STATE_CHANGED     0x0802
#define SIT_IND_RADIO_READY             0x0803
#define SIT_GET_SIGNAL_STRENGTH         0x0900
#define SIT_SET_SCREEN_STATE            0x0902
#define SIT_GET_BASEBAND_VERSION        0x0901
#define SIT_IND_SIGNAL_STRENGTH         0x0906
#define SIT_SET_DEBUG_TRACE             0x090b
#define SIT_SET_DEVICE_INFO             0x0922
#define SIT_SET_IND_CMD_FILTER          0x0928
#define SIT_SET_MODEM_CONFIG            0x093f
#define SIT_SET_AP_SYSTEM_TIME          0x0949
#define SIT_SET_NULL_CIPHER_INTEGRITY   0x096d
#define SIT_OEM_IND_CARRIER_INFO        0x4602       // carries the card's numbers: never decoded, never logged

static const char *
SitName (
  DWORD  Id
  )
{
  switch (Id) {
    case SIT_GET_SIM_STATUS:            return "GET_SIM_STATUS";
    case SIT_IND_SIM_STATUS_CHANGED:    return "IND_SIM_STATUS_CHANGED";
    case SIT_SET_SGC:                   return "SET_SGC";
    case SIT_GET_CS_REG_STATE:          return "GET_CS_REG_STATE";
    case SIT_GET_PS_REG_STATE:          return "GET_PS_REG_STATE";
    case SIT_GET_OPERATOR:              return "GET_OPERATOR";
    case SIT_IND_NTW_STATE_CHANGED:     return "IND_NTW_STATE_CHANGED";
    case SIT_SET_PREFERRED_DATA_MODEM:  return "SET_PREFERRED_DATA_MODEM";
    case SIT_SET_ALLOW_NETWORK:         return "SET_ALLOW_NETWORK";
    case SIT_SET_RADIO_POWER:           return "SET_RADIO_POWER";
    case SIT_GET_RADIO_POWER:           return "GET_RADIO_POWER";
    case SIT_IND_RADIO_STATE_CHANGED:   return "IND_RADIO_STATE_CHANGED";
    case SIT_IND_RADIO_READY:           return "IND_RADIO_READY";
    case SIT_GET_SIGNAL_STRENGTH:       return "GET_SIGNAL_STRENGTH";
    case SIT_SET_SCREEN_STATE:          return "SET_SCREEN_STATE";
    case SIT_GET_BASEBAND_VERSION:      return "GET_BASEBAND_VERSION";
    case SIT_IND_SIGNAL_STRENGTH:       return "IND_SIGNAL_STRENGTH";
    case SIT_SET_DEBUG_TRACE:           return "SET_DEBUG_TRACE";
    case SIT_SET_DEVICE_INFO:           return "SET_DEVICE_INFO";
    case SIT_SET_IND_CMD_FILTER:        return "SET_IND_CMD_FILTER";
    case SIT_SET_MODEM_CONFIG:          return "SET_MODEM_CONFIG";
    case SIT_SET_AP_SYSTEM_TIME:        return "SET_AP_SYSTEM_TIME";
    case SIT_SET_NULL_CIPHER_INTEGRITY: return "SET_NULL_CIPHER_INTEGRITY_ENABLE";
    case SIT_OEM_IND_CARRIER_INFO:      return "OEM_IND_CARRIER_INFO";
    default:                            return "?";
  }
}

static DWORD
ClientIndex (
  DWORD  Handle
  )
{
  return (Handle & 0xff);                            // 1-based, for the log
}

static LONGLONG
Now (
  void
  )
{
  LARGE_INTEGER  T;

  NtQuerySystemTime (&T);
  return T.QuadPart;
}

// ---------------------------------------------------------------------------------------------------------------------
// queues (gLock held)

static CLIENT *
FindClient (
  DWORD  Handle
  )
{
  DWORD  Slot = (Handle & 0xff) - 1;

  if (((Handle & 0xffff0000u) == WOA64RIL_OPEN_TAG) && (Slot < MAX_CLIENTS) && (gClients[Slot].Handle == Handle)) {
    return &gClients[Slot];
  }

  return NULL;
}

static ITEM *
NewItem (
  DWORD       Code,
  HRESULT     Tid,
  const void  *Data,
  DWORD       Size
  )
{
  ITEM                *I;
  RILDRVNOTIFICATION  *N;

  if (gHeap == NULL) {
    return NULL;
  }

  I = (ITEM *)RtlAllocateHeap (gHeap, 0, sizeof (ITEM) + W64_HDR + Size);
  if (I == NULL) {
    return NULL;
  }

  I->Next = NULL;
  I->Size = W64_HDR + Size;
  I->Code = Code;
  I->Tid = Tid;
  N = (RILDRVNOTIFICATION *)(I + 1);
  N->cbSize = W64_HDR + Size;
  N->cbSizeNeeded = W64_HDR + Size;
  N->dwCode = Code;
  N->hrCmdID = Tid;
  N->dwDataSize = Size;
  Copy (N->pbData, Data, Size);
  return I;
}

static void
Enqueue (
  CLIENT  *C,
  ITEM    *I
  )
{
  if (C->Tail == NULL) {
    C->Head = I;
  } else {
    C->Tail->Next = I;
  }

  C->Tail = I;
  C->Count++;
  if (C->Event != NULL) {
    NtSetEvent (C->Event, NULL);
  }
}

static BOOL
TidQueued (
  const CLIENT  *C,
  HRESULT       Tid
  )
{
  const ITEM  *I;

  for (I = C->Head; I != NULL; I = I->Next) {
    if (((I->Code & RIL_NCLASS_NOTIFICATIONS) == 0) && (I->Tid == Tid)) {
      return TRUE;
    }
  }

  return FALSE;
}

static DWORD
Broadcast (
  DWORD       Code,
  const void  *Data,
  DWORD       Size                                   // returns the number of clients it reached
  )
{
  DWORD  S;
  DWORD  Reached = 0;

  for (S = 0; S < MAX_CLIENTS; S++) {
    CLIENT  *C = &gClients[S];
    ITEM    *I;

    if ((C->Handle == 0) || (C->Count >= MAX_QUEUE)) {
      continue;
    }

    I = NewItem (Code, S_OK, Data, Size);
    if (I != NULL) {
      Enqueue (C, I);
      Reached++;
    }
  }

  return Reached;
}

static void
FreeQueue (
  CLIENT  *C
  )
{
  while (C->Head != NULL) {
    ITEM  *I = C->Head;

    C->Head = I->Next;
    RtlFreeHeap (gHeap, 0, I);
  }

  C->Tail = NULL;
  C->Count = 0;
}

// a notification: broadcast at once (so it is queued before the response that caused it), kept for the log
static void
Note (
  OUTBOX      *Out,
  DWORD       Code,
  const void  *Data,
  DWORD       Size
  )
{
  DWORD  Reached = Broadcast (Code, Data, Size);

  if ((Out->Count < OUT_NOTES) && (Size <= sizeof (Out->Note[0].Data))) {
    NOTE  *N = &Out->Note[Out->Count];

    N->Code = Code;
    N->Size = Size;
    Copy (N->Data, Data, Size);
    Out->Reached[Out->Count] = Reached;
    Out->Count++;
  } else {
    Out->Lost++;
  }
}

static void
OutReset (
  OUTBOX  *Out
  )
{
  Out->Count = 0;
  Out->Sent = 0;
  Out->Lost = 0;
  Out->Done = 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// what the modem said (gLock held). Before the session is up, after it ended, and for what was never answered, these
// stay "not known", which the answers below turn into stage A's.

typedef struct {
  LONG  State;                                       // -1: not known
  LONG  Cause;
  LONG  Rat;
} REG;

typedef struct {
  BYTE  Type;
  BYTE  State;
  BYTE  AidLength;
  BYTE  Aid[16];
} APP;

static BOOL      gOnline;                            // the session is up: requests may go to the modem
static LONG      gRadio = -1;                        // GET_RADIO_POWER: 0 off, 1 unavailable, 3 no SIM, 4 SIM ready, 10 on
static LONGLONG  gRadioGrace;                        // "off" reports before this are ignored (the radio was just turned on)
static char      gBaseband[64];                      // "": not known
static LONG      gSimCard = -1;                      // 0 absent, 1 present, 2 error; -1: not known
static DWORD     gAppCount;
static APP       gApps[MAX_APPS];
static REG       gCsReg = { -1, 0, 0 };
static REG       gPsReg = { -1, 0, 0 };
static char      gOpNumeric[8];
static char      gOpShort[33];
static char      gOpLong[65];
static BOOL      gSigValid;
static DWORD     gSigSystem;                         // RIL_SYSTEMTYPE_*
static LONG      gSigDbm;
static LONG      gSigBars;
static DWORD     gSlotNotified = RIL_UICCSLOT_EMPTY; // what the clients were last told (stage A's at first)
static DWORD     gRegNotified[3] = { RIL_REGSTAT_UNREGISTERED, RIL_SYSTEMTYPE_NONE, 0 };
static DWORD     gSigNotified[2] = { RIL_SYSTEMTYPE_NONE, 0 };

static void
CacheReset (
  void
  )
{
  gRadio = -1;
  gBaseband[0] = 0;
  gSimCard = -1;
  gAppCount = 0;
  gCsReg.State = -1;
  gPsReg.State = -1;
  gOpNumeric[0] = 0;
  gOpShort[0] = 0;
  gOpLong[0] = 0;
  gSigValid = FALSE;
  gSigSystem = RIL_SYSTEMTYPE_NONE;
  gSigDbm = 0;
  gSigBars = 0;
}

static BOOL
Wanted (
  DWORD  Eq,
  BOOL   Rf,
  BOOL   RfSet                                       // is the radio wanted on?
  )
{
  return (Eq == RIL_EQSTATE_FULL) && (Rf || !RfSet);
}

static BOOL
RadioOn (
  LONG  V
  )
{
  return (V == 3) || (V == 4) || (V == 10);
}

static DWORD
SlotState (
  void
  )
{
  DWORD  I;

  if (!gOnline || (gSimCard < 0) || (gSimCard == 0)) {
    return RIL_UICCSLOT_EMPTY;
  }

  if (gSimCard == 2) {
    return RIL_UICCSLOT_ERROR;
  }

  for (I = 0; I < gAppCount; I++) {
    if (gApps[I].State == 5) {                       // an application ready
      return RIL_UICCSLOT_ACTIVE;
    }
  }

  return RIL_UICCSLOT_NOT_READY;                     // present, nothing ready yet (or it waits for its PIN)
}

static BOOL
CardPresent (
  void
  )
{
  DWORD  S = SlotState ();

  return (S == RIL_UICCSLOT_ACTIVE) || (S == RIL_UICCSLOT_NOT_READY);
}

static DWORD
AppType (
  BYTE  T                                            // the protocol's application type (Android's numbering)
  )
{
  switch (T) {
    case 1:  return RIL_UICCAPPTYPE_MF_SIM;
    case 2:  return RIL_UICCAPPTYPE_USIM;
    case 3:  return RIL_UICCAPPTYPE_MF_RUIM;
    case 4:  return RIL_UICCAPPTYPE_CSIM;
    case 5:  return RIL_UICCAPPTYPE_ISIM;
    default: return RIL_UICCAPPTYPE_UNKNOWN;
  }
}

static DWORD
RegStatus (
  LONG  S
  )
{
  switch (S) {
    case 1:  return RIL_REGSTAT_HOME;
    case 5:  return RIL_REGSTAT_ROAMING;
    case 2:  return RIL_REGSTAT_ATTEMPTING;
    case 3:  return RIL_REGSTAT_DENIED;
    case 4:  return RIL_REGSTAT_UNKNOWN;
    default: return RIL_REGSTAT_UNREGISTERED;        // 0, and the "not registered, emergency calls only" ones
  }
}

static DWORD
SystemOfRat (
  LONG  Rat                                          // the protocol's radio technology (Android's numbering)
  )
{
  switch (Rat) {
    case 1: case 2: case 16:
      return RIL_SYSTEMTYPE_GSM;
    case 3: case 9: case 10: case 11: case 15:
      return RIL_SYSTEMTYPE_UMTS;
    case 17:
      return RIL_SYSTEMTYPE_TDSCDMA;
    case 14: case 19: case 20: case 21:              // LTE, LTE-CA and NR: RS3's RIL has no NR, LTE is reported
      return RIL_SYSTEMTYPE_LTE;
    default:
      return RIL_SYSTEMTYPE_NONE;
  }
}

static BOOL
Registered (
  const REG  *R
  )
{
  return (R->State == 1) || (R->State == 5);
}

static void
AsciiToWide (
  WCHAR       *Target,
  const char  *Source,
  DWORD       Capacity                               // in WCHARs, NUL included
  )
{
  DWORD  N = 0;

  while ((N + 1 < Capacity) && (Source[N] != 0)) {
    Target[N] = (WCHAR)(BYTE)Source[N];
    N++;
  }

  Target[N] = 0;
}

static DWORD
Digits (
  const char  *S,
  DWORD       From,
  DWORD       Count
  )
{
  DWORD  V = 0;
  DWORD  I;

  for (I = From; I < From + Count; I++) {
    V = V * 10 + (DWORD)(S[I] - '0');
  }

  return V;
}

static void
BuildReg (
  RILREGSTATUSINFO  *R
  )
{
  const REG  *G = NULL;
  DWORD      Status = RIL_REGSTAT_UNREGISTERED;
  DWORD      System = RIL_SYSTEMTYPE_NONE;
  DWORD      N;

  Zero (R, sizeof (*R));
  R->cbSize = sizeof (RILREGSTATUSINFO);
  R->dwParams = RIL_PARAM_REGSI_EXECUTOR | RIL_PARAM_REGSI_REGSTATUS | RIL_PARAM_REGSI_ACCESSTECHNOLOGY;
  R->dwExecutor = 0;
  R->ronCurrentOperator.cbSize = sizeof (RILOPERATORNAMES);
  R->rncNetworkCode.cbSize = sizeof (RILNETWORKCODE);
  if (gOnline) {
    // the packet registration if it is one, else the circuit one (calls, SMS), else whichever is known
    G = Registered (&gPsReg) ? &gPsReg : Registered (&gCsReg) ? &gCsReg : (gPsReg.State >= 0) ? &gPsReg :
        (gCsReg.State >= 0) ? &gCsReg : NULL;
  }

  if (G != NULL) {
    Status = RegStatus (G->State);
    if (Registered (G)) {
      System = SystemOfRat (G->Rat);
    }
  }

  R->dwRegStatus = Status;
  R->ratAccessTechnology.cbSize = sizeof (RILACCESSTECHNOLOGY);
  R->ratAccessTechnology.dwParams = RIL_PARAM_ACCTECH_SYSTEMTYPE;
  R->ratAccessTechnology.dwSystemType = System;
  if ((G != NULL) && Registered (G)) {
    RILOPERATORNAMES  *O = &R->ronCurrentOperator;

    O->dwParams = RIL_PARAM_ON_SYSTEMTYPE;
    O->dwSystemType = System;
    if (gOpLong[0] != 0) {
      AsciiToWide (O->wszLongName, gOpLong, sizeof (O->wszLongName) / sizeof (WCHAR));
      O->dwParams |= RIL_PARAM_ON_LONGNAME;
    }

    if (gOpShort[0] != 0) {
      AsciiToWide (O->wszShortName, gOpShort, sizeof (O->wszShortName) / sizeof (WCHAR));
      O->dwParams |= RIL_PARAM_ON_SHORTNAME;
    }

    N = 0;
    while ((gOpNumeric[N] >= '0') && (gOpNumeric[N] <= '9')) {
      N++;
    }

    if ((gOpNumeric[N] == 0) && ((N == 5) || (N == 6))) {
      AsciiToWide (O->wszNumName, gOpNumeric, sizeof (O->wszNumName) / sizeof (WCHAR));
      O->dwParams |= RIL_PARAM_ON_NUMNAME;
      R->rncNetworkCode.dwParams = RIL_PARAM_NETWORKCODE_EXECUTOR | RIL_PARAM_NETWORKCODE_MCC |
                                   RIL_PARAM_NETWORKCODE_MNC;
      R->rncNetworkCode.dwExecutor = 0;
      R->rncNetworkCode.dwMCC = Digits (gOpNumeric, 0, 3);
      R->rncNetworkCode.dwMNC = Digits (gOpNumeric, 3, N - 3);
      R->dwParams |= RIL_PARAM_REGSI_NETWORKCODE;
    }

    R->dwParams |= RIL_PARAM_REGSI_CURRENTOPERATOR;
  }
}

static BOOL
BuildSignal (
  RILSIGNALQUALITY  *S                               // FALSE: no system heard
  )
{
  Zero (S, sizeof (*S));
  S->cbSize = sizeof (RILSIGNALQUALITY);
  S->dwParams = RIL_PARAM_SQ_EXECUTOR | RIL_PARAM_SQ_SYSTEMTYPE | RIL_PARAM_SQ_NUMSIGNALBARS;
  S->dwExecutor = 0;
  S->dwSystemType = RIL_SYSTEMTYPE_NONE;
  if (!gOnline || !gSigValid || (gSigSystem == RIL_SYSTEMTYPE_NONE)) {
    return FALSE;
  }

  S->dwParams |= RIL_PARAM_SQ_SIGNALSTRENGTH;
  S->dwSystemType = gSigSystem;
  S->nNumSignalBars = gSigBars;
  S->nSignalStrength = gSigDbm;
  return TRUE;
}

static void
BuildSlotInfo (
  RILUICCSLOTINFO  *S
  )
{
  S->cbSize = (DWORD)FIELD_OFFSET (RILUICCSLOTINFO, dwSlotState) + sizeof (RILUICCSLOTSTATE);
  S->dwParams = RIL_PARAM_SLOTINFO_NUMSLOTS | RIL_PARAM_SLOTINFO_SLOTSTATE;
  S->dwNumOfUiccSlots = 1;
  S->dwSlotState[0] = (RILUICCSLOTSTATE)SlotState ();
}

// notifications when what RIL sees changed
static void
SlotCheck (
  OUTBOX  *Out
  )
{
  RILUICCSLOTINFO  S;

  BuildSlotInfo (&S);
  if ((DWORD)S.dwSlotState[0] != gSlotNotified) {
    gSlotNotified = (DWORD)S.dwSlotState[0];
    Note (Out, RIL_NOTIFY_SLOTINFOCHANGED, &S, S.cbSize);
  }
}

static void
RegCheck (
  OUTBOX  *Out
  )
{
  RILREGSTATUSINFO  R;
  DWORD             Hash = 0;
  DWORD             I;

  BuildReg (&R);
  for (I = 0; (I < sizeof (R.ronCurrentOperator.wszLongName) / sizeof (WCHAR)) && (R.ronCurrentOperator.wszLongName[I] != 0); I++) {
    Hash = Hash * 31 + R.ronCurrentOperator.wszLongName[I];
  }

  Hash = Hash * 31 + R.rncNetworkCode.dwMCC * 1000 + R.rncNetworkCode.dwMNC;
  if (((DWORD)R.dwRegStatus != gRegNotified[0]) || (R.ratAccessTechnology.dwSystemType != gRegNotified[1]) ||
      (Hash != gRegNotified[2])) {
    gRegNotified[0] = (DWORD)R.dwRegStatus;
    gRegNotified[1] = R.ratAccessTechnology.dwSystemType;
    gRegNotified[2] = Hash;
    Note (Out, RIL_NOTIFY_REGSTATUSCHANGED, &R, sizeof (R));
  }
}

static void
SignalCheck (
  OUTBOX  *Out
  )
{
  RILSIGNALQUALITY  S;

  (void)BuildSignal (&S);
  if ((S.dwSystemType != gSigNotified[0]) || ((DWORD)S.nNumSignalBars != gSigNotified[1])) {
    gSigNotified[0] = S.dwSystemType;
    gSigNotified[1] = (DWORD)S.nNumSignalBars;
    Note (Out, RIL_NOTIFY_SIGNALQUALITY, &S, sizeof (S));
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// answers (docs/w10m-ril-reference.md section 2.3; the modem's state where it is known)

static void
Ok (
  ANSWER  *A
  )
{
  A->Code = RIL_RESULT_OK;
  A->Size = 0;
}

static void *
OkPayload (
  ANSWER  *A,
  DWORD   Size
  )
{
  Zero (A->Data, Size);
  A->Code = RIL_RESULT_OK;
  A->Size = Size;
  return A->Data;
}

static void
OkDword (
  ANSWER  *A,
  DWORD   Value
  )
{
  *(DWORD *)OkPayload (A, sizeof (DWORD)) = Value;
}

static void
Err (
  ANSWER   *A,
  HRESULT  Error
  )
{
  RILERRORDETAILS  *E = (RILERRORDETAILS *)OkPayload (A, sizeof (RILERRORDETAILS));

  E->cbSize = sizeof (RILERRORDETAILS);
  E->dwParams = 0;                                   // no 3GPP cause
  E->hResult = Error;
  E->dw3gppCause = 0;
  A->Code = RIL_RESULT_ERROR;
  A->Error = Error;
}

static void
NoteRfState (
  OUTBOX  *Out
  )
{
  RILEXECUTORRFSTATE  S;

  S.cbSize = sizeof (S);
  S.dwParams = RIL_PARAM_GERFS_EXECUTOR | RIL_PARAM_GERFS_STATE;
  S.dwExecutor = 0;
  S.fExecutorRFState = gRfState;
  Note (Out, RIL_NOTIFY_EXECUTORRFSTATE, &S, sizeof (S));
}

static void
PrefsDefault (
  void
  )
{
  if (!gPrefsValid) {
    Zero (&gPrefs, sizeof (gPrefs));
    gPrefs.cbSize = sizeof (gPrefs);
    gPrefs.dwParams = RIL_PARAM_SSP_EXECUTOR | RIL_PARAM_SSP_SYSTEMTYPES | RIL_PARAM_SSP_MODE |
                      RIL_PARAM_SSP_ROAMINGMODE;
    gPrefs.dwExecutor = 0;
    gPrefs.dwSystemTypes = RIL_SYSTEMTYPE_GSM | RIL_SYSTEMTYPE_UMTS | RIL_SYSTEMTYPE_LTE;
    gPrefs.dwMode = RIL_OPSELMODE_AUTOMATIC;
    gPrefs.plmnInfo.cbSize = sizeof (gPrefs.plmnInfo);
    gPrefs.dwRoamingMode = RIL_ROAMMODE_AUTOMATIC;
    gPrefs.dwAcquisitionOrderSize = 0;
    gPrefsValid = TRUE;
  }
}

static void
PrefsSet (
  ANSWER      *A,
  const BYTE  *In,
  DWORD       InLength
  )
{
  RILSYSTEMSELECTIONPREFS_V2  P;
  DWORD                       Offset = (DWORD)FIELD_OFFSET (RILSETSYSTEMSELECTIONPREFSPARAMS_V2, rilSystemSelectionPrefs);
  DWORD                       Have;

  if ((In == NULL) || (InLength < Offset + (DWORD)FIELD_OFFSET (RILSYSTEMSELECTIONPREFS_V2, plmnInfo))) {
    Err (A, E_INVALIDARG);
    return;
  }

  Have = InLength - Offset;
  if (Have > sizeof (P)) {
    Have = sizeof (P);
  }

  Zero (&P, sizeof (P));
  Copy (&P, In + Offset, Have);
  if (((P.dwParams & RIL_PARAM_SSP_EXECUTOR) != 0) && (P.dwExecutor != 0)) {
    Err (A, E_INVALIDARG);
    return;
  }

  PrefsDefault ();
  if ((P.dwParams & RIL_PARAM_SSP_SYSTEMTYPES) != 0) {
    gPrefs.dwSystemTypes = P.dwSystemTypes;
  }

  if ((P.dwParams & RIL_PARAM_SSP_MODE) != 0) {
    gPrefs.dwMode = P.dwMode;
  }

  if (((P.dwParams & RIL_PARAM_SSP_PLMNINFO) != 0) && (Have >= (DWORD)FIELD_OFFSET (RILSYSTEMSELECTIONPREFS_V2, dwRoamingMode))) {
    Copy (&gPrefs.plmnInfo, &P.plmnInfo, sizeof (gPrefs.plmnInfo));
    gPrefs.dwParams |= RIL_PARAM_SSP_PLMNINFO;
  }

  if (((P.dwParams & RIL_PARAM_SSP_ROAMINGMODE) != 0) &&
      (Have >= (DWORD)FIELD_OFFSET (RILSYSTEMSELECTIONPREFS_V2, dwAcquisitionOrderSize))) {
    gPrefs.dwRoamingMode = P.dwRoamingMode;
  }

  if (((P.dwParams & RIL_PARAM_SSP_ACQUISITIONORDERSIZE) != 0) && (Have >= sizeof (P)) &&
      (P.dwAcquisitionOrderSize <= sizeof (P.AcquisitionOrder) / sizeof (P.AcquisitionOrder[0]))) {
    gPrefs.dwAcquisitionOrderSize = P.dwAcquisitionOrderSize;
    Copy (gPrefs.AcquisitionOrder, P.AcquisitionOrder, sizeof (P.AcquisitionOrder));
    gPrefs.dwParams |= RIL_PARAM_SSP_ACQUISITIONORDERSIZE | RIL_PARAM_SSP_ACQUISITIONORDER;
  }

  Ok (A);
}

static void
EmergencyNumber (
  RILEMERGENCYNUMBER  *E,
  const WCHAR         *Number
  )
{
  E->cbSize = sizeof (*E);
  E->dwParams = RIL_PARAM_ENUM_EXECUTOR | RIL_PARAM_ENUM_NUMBER;
  E->dwExecutor = 0;
  E->hUiccApp = 0;
  E->dwCategory = 0;
  CopyString (E->wszEmergencyNumber, Number, sizeof (E->wszEmergencyNumber) / sizeof (WCHAR));
}

static void
DevCaps (
  ANSWER  *A,
  DWORD   Type
  )
{
  switch (Type) {
    case RIL_CAPSTYPE_RADIOCONFIGURATIONS: {
      DWORD                   Size = (DWORD)FIELD_OFFSET (RILRADIOCONFIGURATIONS, stConfigurations) +
                                     sizeof (RILRADIOCONFIGURATION);
      RILRADIOCONFIGURATIONS  *R = (RILRADIOCONFIGURATIONS *)OkPayload (A, Size);

      R->dwNumberOfConfigurations = 1;
      R->stConfigurations[0].dwConfigId = 0;
      R->stConfigurations[0].dwRadioType = RIL_RADIOTYPE_SINGLE;
      R->stConfigurations[0].dwSystemTypes[0] = RIL_SYSTEMTYPE_GSM | RIL_SYSTEMTYPE_UMTS | RIL_SYSTEMTYPE_LTE;
      R->stConfigurations[0].dwSystemTypes[1] = 0;
      break;
    }

    case RIL_CAPSTYPE_SIGNALQUALITYIMPLEMENTATION:
      // notification only (section 2.5): the modem's signal indications become SIGNALQUALITY notifications
      OkDword (A, RIL_CAPS_SIGNALQUALITY_NOTIFICATION);
      break;

    case RIL_CAPSTYPE_NITZNOTIFICATION:
      OkDword (A, RIL_CAPS_NITZ_DISABLED);
      break;

    case RIL_CAPSTYPE_CALLSUPPORT:
    case RIL_CAPSTYPE_SMSSUPPORT:
    case RIL_CAPSTYPE_PERSOLOCKSUPPORT:
    case RIL_CAPSTYPE_PBSTORELOCATIONS:
    case RIL_CAPSTYPE_PBMAXREAD:
      OkDword (A, 0);
      break;

    default:
      Err (A, E_NOTIMPL);
      break;
  }
}

static void
CardInfo (
  ANSWER  *A
  )
{
  DWORD            N = (gAppCount < MAX_APPS) ? gAppCount : MAX_APPS;
  DWORD            Size = (DWORD)FIELD_OFFSET (RILUICCCARDINFO, AppInfo) + N * sizeof (RILUICCAPPINFO);
  RILUICCCARDINFO  *C = (RILUICCCARDINFO *)OkPayload (A, Size);
  DWORD            I;

  // no ICCID: the card's number is never asked for
  C->cbSize = Size;
  C->dwParams = RIL_PARAM_CARDINFO_ISVIRTUAL | RIL_PARAM_CARDINFO_NUMAPPS | ((N != 0) ? RIL_PARAM_CARDINFO_APPINFO : 0);
  C->fIsVirtualCard = FALSE;
  C->dwNumApps = N;
  for (I = 0; I < N; I++) {
    RILUICCAPPINFO  *P = (RILUICCAPPINFO *)((BYTE *)C->AppInfo + I * sizeof (RILUICCAPPINFO));

    P->cbSize = sizeof (RILUICCAPPINFO);
    P->dwParams = RIL_PARAM_UICCAPPINFO_HUICCAPP | RIL_PARAM_UICCAPPINFO_APPTYPE | RIL_PARAM_UICCAPPINFO_APPIDLENGTH |
                  RIL_PARAM_UICCAPPINFO_APPID;
    P->hUiccApp = I + 1;
    P->dwUiccAppType = (RILUICCAPPTYPE)AppType (gApps[I].Type);
    P->dwAppIdLength = gApps[I].AidLength;
    Copy (P->bAppId, gApps[I].Aid, gApps[I].AidLength);
  }
}

static void
ExecutorConfig (
  ANSWER      *A,
  DWORD       Code,
  const BYTE  *In,
  DWORD       InLength
  )
{
  RILEXECUTORCONFIG  *E;
  DWORD              I;

  if (!CardPresent ()) {
    gBoundApps = 0;
  }

  if ((Code == RIL_COMMAND_SETEXECUTORCONFIG) && CardPresent () && (InLength >= sizeof (RILSETEXECUTORCONFIGPARAMS))) {
    RILSETEXECUTORCONFIGPARAMS  P;

    // the apps asked for that exist are bound; the others are not (the answer says which)
    Copy (&P, In, sizeof (P));
    gBoundApps = 0;
    for (I = 0; (I < P.rilExecutorConfig.dwNumApps) && (I < 2); I++) {
      if ((P.rilExecutorConfig.lphUiccApps[I] >= 1) && (P.rilExecutorConfig.lphUiccApps[I] <= gAppCount) &&
          (P.rilExecutorConfig.lphUiccApps[I] <= MAX_APPS)) {
        gBound[gBoundApps++] = P.rilExecutorConfig.lphUiccApps[I];
      }
    }
  }

  // SET: success with what could be bound (nothing without a card); GET: what is bound
  E = (RILEXECUTORCONFIG *)OkPayload (A, sizeof (RILEXECUTORCONFIG));
  E->cbSize = sizeof (RILEXECUTORCONFIG);
  E->dwFlags = 0;
  E->dwNumApps = gBoundApps;
  E->lphUiccApps[0] = (gBoundApps >= 1) ? gBound[0] : 0;  // (not a loop: it would become a memcpy call)
  E->lphUiccApps[1] = (gBoundApps >= 2) ? gBound[1] : 0;
}

static void
Dispatch (
  DWORD       Code,
  const BYTE  *In,
  DWORD       InLength,
  ANSWER      *A,
  OUTBOX      *Out
  )
{
  DWORD  V = 0;
  DWORD  W = 0;

  switch (Code) {
    case RIL_COMMAND_GETDRIVERVERSION:
      if (!InDword (In, InLength, 0, &V) || !InDword (In, InLength, 1, &W)) {
        Err (A, E_INVALIDARG);
      } else {
        // the highest version both know: 15254's service offers 2..45, these headers' current one is 50; the
        // structures used here are the same from the Redstone base (40) on
        DWORD  Best = ((W >> 16) < RIL_CURRENT_MAJOR_VERSION) ? (W >> 16) : RIL_CURRENT_MAJOR_VERSION;

        if (((V >> 16) > Best) || (Best < RIL_MAJOR_VERSION_REDSTONE_BASE)) {
          Err (A, (HRESULT)RIL_E_INVALIDDRIVERVERSION);
        } else {
          OkDword (A, Best << 16);
        }
      }

      break;

    case RIL_COMMAND_GETDEVCAPS:
      if (!InDword (In, InLength, 0, &V)) {
        Err (A, E_INVALIDARG);
      } else {
        DevCaps (A, V);
      }

      break;

    case RIL_COMMAND_GETDEVICEINFO: {
      const WCHAR  *S = NULL;

      if (!InDword (In, InLength, 0, &V) || !InDword (In, InLength, 1, &W) || (V != 0)) {
        Err (A, E_INVALIDARG);
        break;
      }

      switch (W) {
        case RIL_DEVICEINFO_MANUFACTURER:
          S = L"Google";
          break;
        case RIL_DEVICEINFO_MODEL:
          S = L"Pixel 8a";
          break;
        case RIL_DEVICEINFO_REVISION:
          if (gOnline && (gBaseband[0] != 0)) {
            DWORD  N = 0;

            while (gBaseband[N] != 0) {
              N++;
            }

            AsciiToWide ((WCHAR *)OkPayload (A, (N + 1) * sizeof (WCHAR)), gBaseband, N + 1);
          } else {
            S = REVISION;
          }

          break;
        case RIL_DEVICEINFO_SERIALNUMBER_GW:            // IMEI: never asked of the modem (the phone's identity)
        case RIL_DEVICEINFO_SERIALNUMBER_CDMA:
          Err (A, (HRESULT)RIL_E_NOTFOUND);
          break;
        default:
          Err (A, E_INVALIDARG);
          break;
      }

      if (S != NULL) {
        DWORD  Size = StringBytes (S);

        Copy (OkPayload (A, Size), S, Size);
      }

      break;
    }

    case RIL_COMMAND_GETEQUIPMENTSTATE:
      OkDword (A, gEqState);
      break;

    case RIL_COMMAND_SETEQUIPMENTSTATE:
      if (!InDword (In, InLength, 0, &V)) {
        Err (A, E_INVALIDARG);
      } else if ((V == RIL_EQSTATE_MINIMUM) || (V == RIL_EQSTATE_FULL)) {
        // (the modem's radio was switched before, see Plan.) Notified only when it changes: a notification for
        // every set made the radio manager set it again (the airplane tile flickered)
        if (gEqState != V) {
          gEqState = V;
          Note (Out, RIL_NOTIFY_RADIOEQUIPMENTSTATECHANGED, &V, sizeof (V));
        }
        Ok (A);
      } else if (V == RIL_EQSTATE_SHUTDOWN) {
        gEqState = V;
        Note (Out, RIL_NOTIFY_RADIOEQUIPMENTSTATECHANGED, &V, sizeof (V));
        Err (A, (HRESULT)RIL_E_OPNOTSUPPORTED);
      } else {
        Err (A, E_INVALIDARG);
      }

      break;

    case RIL_COMMAND_SETNOTIFICATIONFILTERSTATE:
    case RIL_COMMAND_SETSLOTPOWER:
    case RIL_COMMAND_REGISTERUICCTOOLKITSERVICE:
    case RIL_COMMAND_SENDMSGACK:
    case RIL_COMMAND_SETEXECUTORFOCUS:
    case RIL_COMMAND_RESETMODEM:
    case RIL_COMMAND_SETMSGMEMORYSTATUS:               // not in the table: SMS storage status, nothing to refuse
      Ok (A);
      break;

    case RIL_COMMAND_ENUMERATESLOTS:
      BuildSlotInfo ((RILUICCSLOTINFO *)OkPayload (A, (DWORD)FIELD_OFFSET (RILUICCSLOTINFO, dwSlotState) +
                                                      sizeof (RILUICCSLOTSTATE)));
      break;

    case RIL_COMMAND_GETCARDINFO:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else if (CardPresent ()) {
        CardInfo (A);
      } else {
        Err (A, (HRESULT)RIL_E_UICCNOTINSERTED);
      }

      break;

    case RIL_COMMAND_GETALLEMERGENCYNUMBERS: {
      DWORD                    Size = (DWORD)FIELD_OFFSET (RILEMERGENCYNUMBERSLIST, RilEN) +
                                      2 * sizeof (RILEMERGENCYNUMBER);
      RILEMERGENCYNUMBERSLIST  *L = (RILEMERGENCYNUMBERSLIST *)OkPayload (A, Size);

      L->cbSize = Size;
      L->dwRilENSize = 2;
      EmergencyNumber (&L->RilEN[0], L"112");
      EmergencyNumber ((RILEMERGENCYNUMBER *)((BYTE *)L->RilEN + sizeof (RILEMERGENCYNUMBER)), L"911");
      break;
    }

    case RIL_COMMAND_SETRADIOCONFIGURATION:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        Ok (A);
      }

      break;

    case RIL_COMMAND_GETRADIOCONFIGURATION:
      OkDword (A, 0);
      break;

    case RIL_COMMAND_SETEXECUTORCONFIG:
    case RIL_COMMAND_GETEXECUTORCONFIG:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        ExecutorConfig (A, Code, In, InLength);
      }

      break;

    case RIL_COMMAND_SETSYSTEMSELECTIONPREFS:
      PrefsSet (A, In, InLength);
      break;

    case RIL_COMMAND_GETSYSTEMSELECTIONPREFS:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        PrefsDefault ();
        Copy (OkPayload (A, sizeof (gPrefs)), &gPrefs, sizeof (gPrefs));
      }

      break;

    case RIL_COMMAND_GETCURRENTREGSTATUS:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        BuildReg ((RILREGSTATUSINFO *)OkPayload (A, sizeof (RILREGSTATUSINFO)));
      }

      break;

    case RIL_COMMAND_GETSIGNALQUALITY:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        RILSIGNALQUALITY  S;

        if (BuildSignal (&S)) {
          Copy (OkPayload (A, sizeof (S)), &S, sizeof (S));
        } else {
          Ok (A);                                    // no RILSIGNALQUALITY entry: no system
        }
      }

      break;

    case RIL_COMMAND_DIAL:
      Err (A, (gEqState == RIL_EQSTATE_FULL) ? (HRESULT)RIL_E_PHONEFAILURE : (HRESULT)RIL_E_RADIOOFF);
      break;

    case RIL_COMMAND_GETIMSSTATUS:
    case RIL_COMMAND_GETPSMEDIACONFIGURATION:
      Err (A, (HRESULT)RIL_E_OPNOTSUPPORTED);
      break;

    case RIL_COMMAND_GETCALLLIST:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        OkDword (A, 0);                              // RILCALLLIST.dwNumberOfCalls, offsetof (rciCallInfo) == 4
      }

      break;

    case RIL_COMMAND_GETEXECUTORFOCUS: {
      RILEXECUTORFOCUSSTATE  *F = (RILEXECUTORFOCUSSTATE *)OkPayload (A, sizeof (RILEXECUTORFOCUSSTATE));

      F->cbSize = sizeof (RILEXECUTORFOCUSSTATE);
      F->dwParams = RIL_PARAM_EXECUTORFOCUSSTATE_NUMEXECUTORS | RIL_PARAM_EXECUTORFOCUSSTATE_STATE;
      F->dwNumberOfExecutors = 1;
      F->fFocusStates[0] = TRUE;
      F->fFocusStates[1] = FALSE;
      break;
    }

    case RIL_COMMAND_GETEMERGENCYMODE:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        OkDword (A, FALSE);
      }

      break;

    case RIL_COMMAND_GETEXECUTORRFSTATE: {
      RILEXECUTORRFSTATE  *S;

      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
        break;
      }

      S = (RILEXECUTORRFSTATE *)OkPayload (A, sizeof (RILEXECUTORRFSTATE));
      S->cbSize = sizeof (RILEXECUTORRFSTATE);
      S->dwParams = RIL_PARAM_GERFS_EXECUTOR | RIL_PARAM_GERFS_STATE;
      S->dwExecutor = 0;
      S->fExecutorRFState = gRfState;
      break;
    }

    case RIL_COMMAND_SETEXECUTORRFSTATE:
      if (!InDword (In, InLength, 0, &V) || !InDword (In, InLength, 1, &W) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        gRfSet = TRUE;
        if (gRfState != (W != FALSE)) {              // notified only when it changes (see SETEQUIPMENTSTATE)
          gRfState = (W != FALSE);
          NoteRfState (Out);
        }
        Ok (A);
      }

      break;

    case RIL_COMMAND_GETSUBSCRIBERNUMBERS: {
      // no number known (none is read from the card): OK with an empty list, so that nothing is shown for it
      RILUICCSUBSCRIBERNUMBERS  *S = (RILUICCSUBSCRIBERNUMBERS *)OkPayload (A, (DWORD)FIELD_OFFSET (RILUICCSUBSCRIBERNUMBERS, rsiInfo));

      S->cbSize = (DWORD)FIELD_OFFSET (RILUICCSUBSCRIBERNUMBERS, rsiInfo);
      S->dwNumSubscribers = 0;
      break;
    }

    // everything that needs a UICC application: no card, or the card's files are not reachable from here
    case RIL_COMMAND_GETUICCRECORDSTATUS:
    case RIL_COMMAND_SENDRESTRICTEDUICCCMD:
    case RIL_COMMAND_WATCHUICCFILECHANGE:
    case RIL_COMMAND_GETUICCPRLID:
    case RIL_COMMAND_GETIMSI:
    case RIL_COMMAND_GETUICCLOCKSTATE:
    case RIL_COMMAND_GETUICCSERVICELOCK:
    case RIL_COMMAND_VERIFYUICCLOCK:
    case RIL_COMMAND_SETUICCLOCKENABLED:
    case RIL_COMMAND_UNBLOCKUICCLOCK:
    case RIL_COMMAND_CHANGEUICCLOCKPASSWORD:
    case RIL_COMMAND_GETUICCAPPPERSOCHECKSTATE:
    case RIL_COMMAND_GETPERSODEACTIVATIONSTATE:
    case RIL_COMMAND_DEACTIVATEPERSO:
    case RIL_COMMAND_READPHONEBOOKENTRIES:
    case RIL_COMMAND_WRITEPHONEBOOKENTRY:
    case RIL_COMMAND_DELETEPHONEBOOKENTRY:
    case RIL_COMMAND_GETPHONEBOOKOPTIONS:
    case RIL_COMMAND_GETALLADDITIONALNUMBERSTRINGS:
    case RIL_COMMAND_GETPREFERREDOPERATORLIST:
    case RIL_COMMAND_SETPREFERREDOPERATORLIST:
    case RIL_COMMAND_SENDUICCTOOLKITCMDRESPONSE:
    case RIL_COMMAND_SENDUICCTOOLKITENVELOPE:
    case RIL_COMMAND_GETMSGSERVICEOPTIONS:
    case RIL_COMMAND_READMSG:
    case RIL_COMMAND_WRITEMSG:
    case RIL_COMMAND_DELETEMSG:
    case RIL_COMMAND_GETMSGINUICCSTATUS:
    case RIL_COMMAND_SETMSGINUICCSTATUS:
    case RIL_COMMAND_GETSMSC:
    case RIL_COMMAND_SETSMSC:
    case RIL_COMMAND_WRITEADDITIONALNUMBERSTRING:
    case RIL_COMMAND_DELETEADDITIONALNUMBERSTRING:
    case RIL_COMMAND_GETUICCATR:
    case RIL_COMMAND_OPENUICCLOGICALCHANNEL:
    case RIL_COMMAND_CLOSEUICCLOGICALCHANNEL:
    case RIL_COMMAND_EXCHANGEUICCAPDU:
    case RIL_COMMAND_CLOSEUICCLOGICALCHANNELGROUP:
    case RIL_COMMAND_GETUICCSERVICESTATE:
    case RIL_COMMAND_SETUICCSERVICESTATE:
      Err (A, CardPresent () ? (HRESULT)RIL_E_OPNOTSUPPORTED : (HRESULT)RIL_E_UICCNOTINSERTED);
      break;

    // everything that needs the network
    case RIL_COMMAND_GETOPERATORLIST:
    case RIL_COMMAND_CANCELGETOPERATORLIST:
    case RIL_COMMAND_MANAGECALLS:
    case RIL_COMMAND_EMERGENCYMODECONTROL:
    case RIL_COMMAND_GETCALLFORWARDINGSETTINGS:
    case RIL_COMMAND_SETCALLFORWARDINGSTATUS:
    case RIL_COMMAND_ADDCALLFORWARDING:
    case RIL_COMMAND_REMOVECALLFORWARDING:
    case RIL_COMMAND_GETCALLBARRINGSTATUS:
    case RIL_COMMAND_SETCALLBARRINGSTATUS:
    case RIL_COMMAND_CHANGECALLBARRINGPASSWORD:
    case RIL_COMMAND_GETCALLWAITINGSETTINGS:
    case RIL_COMMAND_SETCALLWAITINGSTATUS:
    case RIL_COMMAND_GETCALLERIDSETTINGS:
    case RIL_COMMAND_GETDIALEDIDSETTINGS:
    case RIL_COMMAND_GETHIDECONNECTEDIDSETTINGS:
    case RIL_COMMAND_GETHIDEIDSETTINGS:
    case RIL_COMMAND_SENDFLASH:
    case RIL_COMMAND_SENDSUPSERVICEDATA:
    case RIL_COMMAND_SENDSUPSERVICEDATARESPONSE:
    case RIL_COMMAND_CANCELSUPSERVICEDATASESSION:
    case RIL_COMMAND_SENDDTMF:
    case RIL_COMMAND_STARTDTMF:
    case RIL_COMMAND_STOPDTMF:
    case RIL_COMMAND_SENDMSG:
    case RIL_COMMAND_SENDRTT:
    case RIL_COMMAND_GETPOSITIONINFO:
      Err (A, (HRESULT)RIL_E_RADIOOFF);
      break;

    default:                                         // incl. GETNOTIFICATIONFILTERSTATE, DEVSPECIFIC, 0x400-0x404
      Err (A, E_NOTIMPL);
      break;
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// the session with the modem: SIT requests, their transactions, the modem's answers and indications (gLock held
// unless said otherwise)
//
// Layouts relied on (values after the header: 12 bytes of an answer, 8 of an indication), as the AkIOS driver reads
// them (bsd/dev/hakios.akita_modem.c, sit_understand):
//   GET_RADIO_POWER        s32 at 0: 0 off, 1 unavailable, 3 no SIM, 4 SIM ready, 10 on
//   SET_RADIO_POWER        request u8[6]: { 2, 0... } on (seen in Android's trace); { 0, 0... } off (assumed)
//   GET_BASEBAND_VERSION   request u8 0xff; answer: a NUL-terminated string at 1
//   GET_SIM_STATUS         u8 card state at 0 (0 absent, 1 present, 2 error; 3 taken as present), u8 count of
//                          applications at 2, then 63 bytes per application from 3: type +0, state +1 (5 ready,
//                          2 PIN, 3 PUK), identifier length +3, identifier +4
//   GET_CS/PS_REG_STATE    u8 state at 0 (0 none, 1 home, 2 searching, 3 denied, 5 roaming), reject cause at 1,
//                          radio technology at 3 (Android's numbering: 14 LTE, 3 UMTS, 16 GSM, ...)
//   GET_OPERATOR           numeric (6) at 0, short name (32) at 6, long name (64) at 38; '#': none
//   GET_SIGNAL_STRENGTH,   u16 mask at 0 (0x01 GSM, 0x02 WCDMA, 0x84 LTE, 0x40 NR), s32 values: GSM 0..31 at 2,
//   IND_SIGNAL_STRENGTH    WCDMA RSCP at 22, LTE RSRP at 66 (as -dBm), NR RSRP at 90; 102 bytes at least
// Indications other than the signal's are not decoded: they make the driver ask again (as AkIOS does).

#define MAX_TRANS   48
#define TRANS_SIT   3
#define HOW_MODEM   0                                // answered by the modem
#define HOW_TIMEOUT 1                                // not answered in time
#define HOW_DOWN    2                                // could not be sent, or the session ended

typedef struct {
  USHORT      Id;
  USHORT      Length;
  const BYTE  *Param;
} SITREQ;

typedef struct {
  BOOL      Used;
  DWORD     Client;                                  // 0: the driver's own request
  LONG      Tid;
  DWORD     Command;                                 // the RIL command (0: the driver's own)
  DWORD     In[2];                                   // its parameters (the commands sent to the modem have 8 at most)
  DWORD     InLength;
  DWORD     Count;                                   // SIT requests
  DWORD     Answered;                                // bit i: Token[i] answered
  USHORT    Token[TRANS_SIT];
  USHORT    Id[TRANS_SIT];
  USHORT    SitError;                                // the first error an answer had
  BOOL      RadioOn;                                 // a SET_RADIO_POWER(on)
  LONGLONG  Deadline;
} TRANS;

typedef struct SENDI {
  struct SENDI  *Next;
  USHORT        Id;
  USHORT        Token;
  DWORD         Bytes;                               // of the WOA64MODEM_FRAME that follows
} SENDI;

static TRANS    gTrans[MAX_TRANS];
static SENDI    *gSendHead;
static SENDI    *gSendTail;
static USHORT   gNextToken = 0x2000;                 // (the kernel driver's own requests use 0x101...)
static ANSWER   gFinishAnswer;
static LONG     gSigQuiet;                           // signal indications not logged (no change)
static HANDLE   gWake;                               // auto-reset: something for the worker thread to do

static const BYTE  gRadioOnParam[6] = { 2, 0, 0, 0, 0, 0 };
static const BYTE  gRadioOffParam[6] = { 0, 0, 0, 0, 0, 0 };
static const BYTE  gBasebandParam[1] = { 0xff };

static BOOL
TokenUsed (
  USHORT  Token
  )
{
  DWORD  T;
  DWORD  I;

  for (T = 0; T < MAX_TRANS; T++) {
    for (I = 0; gTrans[T].Used && (I < gTrans[T].Count); I++) {
      if (gTrans[T].Token[I] == Token) {
        return TRUE;
      }
    }
  }

  return FALSE;
}

static USHORT
NewToken (
  void
  )
{
  USHORT  T;

  do {
    T = gNextToken++;
    if (gNextToken >= 0xfff0) {
      gNextToken = 0x2000;
    }
  } while (TokenUsed (T));

  return T;
}

static TRANS *
FindToken (
  USHORT  Token,
  DWORD   *Index
  )
{
  DWORD  T;
  DWORD  I;

  for (T = 0; T < MAX_TRANS; T++) {
    for (I = 0; gTrans[T].Used && (I < gTrans[T].Count); I++) {
      if ((gTrans[T].Token[I] == Token) && ((gTrans[T].Answered & (1u << I)) == 0)) {
        *Index = I;
        return &gTrans[T];
      }
    }
  }

  return NULL;
}

static BOOL
Asked (
  USHORT  Id                                         // is a request with this id waiting for its answer?
  )
{
  DWORD  T;
  DWORD  I;

  for (T = 0; T < MAX_TRANS; T++) {
    for (I = 0; gTrans[T].Used && (I < gTrans[T].Count); I++) {
      if ((gTrans[T].Id[I] == Id) && ((gTrans[T].Answered & (1u << I)) == 0)) {
        return TRUE;
      }
    }
  }

  return FALSE;
}

static BOOL
TidPending (
  DWORD  Client,
  LONG   Tid
  )
{
  DWORD  T;

  for (T = 0; T < MAX_TRANS; T++) {
    if (gTrans[T].Used && (gTrans[T].Client == Client) && (gTrans[T].Tid == Tid)) {
      return TRUE;
    }
  }

  return FALSE;
}

static void
FreeSendQueue (
  void
  )
{
  while (gSendHead != NULL) {
    SENDI  *S = gSendHead;

    gSendHead = S->Next;
    RtlFreeHeap (gHeap, 0, S);
  }

  gSendTail = NULL;
}

// a transaction: one or more SIT requests queued for the worker thread; FALSE if it cannot be made
static TRANS *
Submit (
  DWORD         Client,
  LONG          Tid,
  DWORD         Command,
  const BYTE    *In,
  DWORD         InLength,
  const SITREQ  *Req,
  DWORD         Count,
  DWORD         TimeoutMs
  )
{
  TRANS  *T = NULL;
  SENDI  *S[TRANS_SIT];
  DWORD  K;
  DWORD  I;

  if (!gOnline || (gHeap == NULL) || (Count == 0) || (Count > TRANS_SIT)) {
    return NULL;
  }

  for (K = 0; K < MAX_TRANS; K++) {
    if (!gTrans[K].Used) {
      T = &gTrans[K];
      break;
    }
  }

  if (T == NULL) {
    return NULL;
  }

  for (I = 0; I < Count; I++) {
    DWORD  Length = 12 + Req[I].Length;
    BYTE   *F;

    S[I] = (SENDI *)RtlAllocateHeap (gHeap, 0, sizeof (SENDI) + W64M_FRAME_HEAD + Length);
    if (S[I] == NULL) {
      while (I-- != 0) {
        RtlFreeHeap (gHeap, 0, S[I]);
      }

      return NULL;
    }

    T->Token[I] = NewToken ();
    T->Id[I] = Req[I].Id;
    T->Count = I + 1;                                // (so that NewToken sees the tokens taken so far)
    T->Used = TRUE;
    S[I]->Next = NULL;
    S[I]->Id = Req[I].Id;
    S[I]->Token = T->Token[I];
    S[I]->Bytes = W64M_FRAME_HEAD + Length;
    F = (BYTE *)(S[I] + 1);
    Zero (F, W64M_FRAME_HEAD + 12);
    F[0] = (BYTE)W64M_CH_SIM1;
    F[4] = (BYTE)Length;
    F[5] = (BYTE)(Length >> 8);
    F += W64M_FRAME_HEAD;                            // the request: { u16 0, u16 id, u16 length, u16 token, u32 0 }
    F[2] = (BYTE)Req[I].Id;
    F[3] = (BYTE)(Req[I].Id >> 8);
    F[4] = (BYTE)Length;
    F[5] = (BYTE)(Length >> 8);
    F[6] = (BYTE)T->Token[I];
    F[7] = (BYTE)(T->Token[I] >> 8);
    Copy (F + 12, Req[I].Param, Req[I].Length);
  }

  T->Used = TRUE;
  T->Client = Client;
  T->Tid = Tid;
  T->Command = Command;
  T->In[0] = 0;
  T->In[1] = 0;
  T->InLength = (InLength < sizeof (T->In)) ? InLength : sizeof (T->In);
  if ((In != NULL) && (T->InLength != 0)) {
    Copy (T->In, In, T->InLength);
  }

  T->Count = Count;
  T->Answered = 0;
  T->SitError = 0;
  T->RadioOn = (Req[0].Id == SIT_SET_RADIO_POWER) && (Req[0].Param == gRadioOnParam);
  T->Deadline = Now () + (LONGLONG)TimeoutMs * 10000;
  for (I = 0; I < Count; I++) {
    if (gSendTail == NULL) {
      gSendHead = S[I];
    } else {
      gSendTail->Next = S[I];
    }

    gSendTail = S[I];
  }

  return T;
}

// one of the driver's own requests (no RIL client waits for it)
static void
Ask (
  USHORT      Id,
  USHORT      Length,
  const BYTE  *Param
  )
{
  SITREQ  R;

  R.Id = Id;
  R.Length = Length;
  R.Param = Param;
  (void)Submit (0, 0, 0, NULL, 0, &R, 1, (Id == SIT_SET_RADIO_POWER) ? SIT_RADIO_TIMEOUT_MS : SIT_TIMEOUT_MS);
}

static void
AskOnce (
  USHORT  Id                                         // a question without parameters, unless it is already asked
  )
{
  if (!Asked (Id)) {
    Ask (Id, 0, NULL);
  }
}

// the SIT requests a RIL request needs while the session is up (0: answered at once, from what is known)
static DWORD
Plan (
  DWORD       Code,
  const BYTE  *In,
  DWORD       InLength,
  SITREQ      *Req,
  DWORD       *TimeoutMs
  )
{
  DWORD  V = 0;
  DWORD  W = 0;
  BOOL   WantNow;
  BOOL   Then;

  *TimeoutMs = SIT_TIMEOUT_MS;
  Req[0].Length = 0;
  Req[0].Param = NULL;
  Req[1] = Req[0];
  Req[2] = Req[0];
  if (!gOnline) {
    return 0;
  }

  switch (Code) {
    case RIL_COMMAND_GETDEVICEINFO:
      if (InDword (In, InLength, 0, &V) && InDword (In, InLength, 1, &W) && (V == 0) &&
          (W == RIL_DEVICEINFO_REVISION) && (gBaseband[0] == 0)) {
        Req[0].Id = SIT_GET_BASEBAND_VERSION;
        Req[0].Length = sizeof (gBasebandParam);
        Req[0].Param = gBasebandParam;
        return 1;
      }

      return 0;

    case RIL_COMMAND_ENUMERATESLOTS:
    case RIL_COMMAND_GETCARDINFO:
      if ((gSimCard < 0) && ((Code == RIL_COMMAND_ENUMERATESLOTS) || (InDword (In, InLength, 0, &V) && (V == 0)))) {
        Req[0].Id = SIT_GET_SIM_STATUS;
        return 1;
      }

      return 0;

    case RIL_COMMAND_GETCURRENTREGSTATUS:
      if (InDword (In, InLength, 0, &V) && (V == 0)) {
        Req[0].Id = SIT_GET_CS_REG_STATE;
        Req[1].Id = SIT_GET_PS_REG_STATE;
        Req[2].Id = SIT_GET_OPERATOR;
        return 3;
      }

      return 0;

    case RIL_COMMAND_GETSIGNALQUALITY:
      if (InDword (In, InLength, 0, &V) && (V == 0)) {
        Req[0].Id = SIT_GET_SIGNAL_STRENGTH;
        return 1;
      }

      return 0;

    case RIL_COMMAND_SETEQUIPMENTSTATE:
    case RIL_COMMAND_SETEXECUTORRFSTATE:
      if (Code == RIL_COMMAND_SETEQUIPMENTSTATE) {
        if (!InDword (In, InLength, 0, &V) || ((V != RIL_EQSTATE_MINIMUM) && (V != RIL_EQSTATE_FULL))) {
          return 0;
        }

        Then = Wanted (V, gRfState, gRfSet);
      } else {
        if (!InDword (In, InLength, 0, &V) || !InDword (In, InLength, 1, &W) || (V != 0)) {
          return 0;
        }

        Then = Wanted (gEqState, W != FALSE, TRUE);
      }

      // the radio switched when what is wanted changes, or when the modem's radio is not as wanted
      WantNow = Wanted (gEqState, gRfState, gRfSet);
      if ((Then == WantNow) && ((gRadio < 0) || (gRadio == 1) || (RadioOn (gRadio) == Then))) {
        return 0;
      }

      Req[0].Id = SIT_SET_RADIO_POWER;
      Req[0].Length = sizeof (gRadioOnParam);
      Req[0].Param = Then ? gRadioOnParam : gRadioOffParam;
      *TimeoutMs = SIT_RADIO_TIMEOUT_MS;
      return 1;

    default:
      return 0;
  }
}

static LONG
S32 (
  const BYTE  *D,
  DWORD       Offset
  )
{
  LONG  V;

  Copy (&V, D + Offset, sizeof (V));
  return V;
}

static void
TakeString (
  char        *Target,
  DWORD       Capacity,
  const BYTE  *Source,
  DWORD       Length                                 // printable ASCII up to a NUL or '#'
  )
{
  DWORD  N = 0;
  DWORD  I;

  for (I = 0; (I < Length) && (Source[I] != 0) && (Source[I] != '#') && (N + 1 < Capacity); I++) {
    Target[N++] = ((Source[I] >= 0x20) && (Source[I] < 0x7f)) ? (char)Source[I] : '?';
  }

  Target[N] = 0;
}

static void
LSigned (
  LINE  *L,
  LONG  V
  )
{
  if (V < 0) {
    LStr (L, "-");
    LDec (L, (ULONGLONG)(-(LONGLONG)V));
  } else {
    LDec (L, (ULONGLONG)V);
  }
}

static void
RadioReport (
  LONG    V,
  OUTBOX  *Out
  )
{
  BOOL  Want = Wanted (gEqState, gRfState, gRfSet);

  gRadio = V;
  if (Asked (SIT_SET_RADIO_POWER)) {
    return;                                          // being switched: its answer decides
  }

  if ((V == 0) && Want && (Now () >= gRadioGrace)) {
    // the radio went off by itself: the equipment is MINIMUM now (the radio manager may ask for FULL again)
    DWORD  Eq = RIL_EQSTATE_MINIMUM;

    gEqState = Eq;
    Note (Out, RIL_NOTIFY_RADIOEQUIPMENTSTATECHANGED, &Eq, sizeof (Eq));
  } else if (RadioOn (V) && !Want) {
    Ask (SIT_SET_RADIO_POWER, sizeof (gRadioOffParam), gRadioOffParam);
  }
}

static void
Signal (
  const BYTE  *D,
  DWORD       N,
  LINE        *L,
  OUTBOX      *Out,
  BOOL        *Show
  )
{
  DWORD  Mask;
  LONG   Dbm = 0;
  LONG   V;
  DWORD  System = RIL_SYSTEMTYPE_NONE;
  LONG   Bars;

  if (N < 102) {
    LStr (L, " (short)");
    return;
  }

  Mask = D[0] | ((DWORD)D[1] << 8);
  if (((Mask & 0x40) != 0) && ((V = S32 (D, 90)) > 0) && (V < 200)) {
    Dbm = -V;
    System = RIL_SYSTEMTYPE_LTE;                     // NR: reported as LTE
  } else if (((Mask & 0x84) != 0) && ((V = S32 (D, 66)) > 0) && (V < 200)) {
    Dbm = -V;
    System = RIL_SYSTEMTYPE_LTE;
  } else if (((Mask & 0x02) != 0) && ((V = S32 (D, 22)) != 0) && (V != 0x7fffffff)) {
    Dbm = (V > 0) ? -V : V;
    System = RIL_SYSTEMTYPE_UMTS;
  } else if (((Mask & 0x01) != 0) && ((V = S32 (D, 2)) >= 0) && (V <= 31)) {
    Dbm = -113 + 2 * V;
    System = RIL_SYSTEMTYPE_GSM;
  }

  Bars = (System == RIL_SYSTEMTYPE_NONE) ? 0 : (Dbm >= -85) ? 5 : (Dbm >= -95) ? 4 : (Dbm >= -105) ? 3 :
         (Dbm >= -115) ? 2 : 1;
  *Show = !gSigValid || (System != gSigSystem) || (Bars != gSigBars) || (Dbm - gSigDbm > 5) || (gSigDbm - Dbm > 5);
  gSigValid = TRUE;
  gSigSystem = System;
  gSigBars = Bars;
  gSigDbm = Dbm;
  LStr (L, " mask=0x");
  LHex (L, Mask, 1);
  LStr (L, " dbm=");
  LSigned (L, Dbm);
  LStr (L, " bars=");
  LDec (L, (ULONGLONG)Bars);
  SignalCheck (Out);
}

// an answer's values taken into what is known (error 0 only); decoded fields carry no identity
static void
Understand (
  USHORT      Id,
  const BYTE  *D,
  DWORD       N,
  LINE        *L,
  OUTBOX      *Out
  )
{
  BOOL  Show = TRUE;
  DWORD I;

  switch (Id) {
    case SIT_GET_RADIO_POWER:
      if (N >= 4) {
        LStr (L, " radio=");
        LSigned (L, S32 (D, 0));
        RadioReport (S32 (D, 0), Out);
      }

      break;

    case SIT_GET_BASEBAND_VERSION:
      if (N >= 2) {
        TakeString (gBaseband, sizeof (gBaseband), D + 1, N - 1);
        LStr (L, " \"");
        LStr (L, gBaseband);
        LStr (L, "\"");
      }

      break;

    case SIT_GET_SIM_STATUS:
      if (N >= 3) {
        gSimCard = (D[0] == 3) ? 1 : D[0];
        gAppCount = 0;
        for (I = 0; (I < D[2]) && (I < MAX_APPS) && (3 + 63 * (I + 1) <= N); I++) {
          const BYTE  *P = D + 3 + 63 * I;

          gApps[I].Type = P[0];
          gApps[I].State = P[1];
          gApps[I].AidLength = (P[3] <= sizeof (gApps[I].Aid)) ? P[3] : 0;
          Copy (gApps[I].Aid, P + 4, gApps[I].AidLength);
          gAppCount = I + 1;
        }

        // (the applications' identifiers are not logged)
        LStr (L, " card=");
        LDec (L, D[0]);
        LStr (L, " apps=");
        LDec (L, D[2]);
        for (I = 0; I < gAppCount; I++) {
          LStr (L, " [type ");
          LDec (L, gApps[I].Type);
          LStr (L, " state ");
          LDec (L, gApps[I].State);
          LStr (L, "]");
        }

        if (!CardPresent ()) {
          gBoundApps = 0;
        }

        SlotCheck (Out);
      }

      break;

    case SIT_GET_CS_REG_STATE:
    case SIT_GET_PS_REG_STATE:
      if (N >= 4) {
        REG  *R = (Id == SIT_GET_CS_REG_STATE) ? &gCsReg : &gPsReg;

        R->State = D[0];
        R->Cause = D[1];
        R->Rat = D[3];
        LStr (L, " state=");
        LDec (L, D[0]);
        LStr (L, " cause=");
        LDec (L, D[1]);
        LStr (L, " rat=");
        LDec (L, D[3]);
      }

      break;

    case SIT_GET_OPERATOR:
      if (N >= 102) {
        TakeString (gOpNumeric, sizeof (gOpNumeric), D, 6);
        TakeString (gOpShort, sizeof (gOpShort), D + 6, 32);
        TakeString (gOpLong, sizeof (gOpLong), D + 38, 64);
        LStr (L, " \"");
        LStr (L, gOpNumeric);
        LStr (L, "\" \"");
        LStr (L, gOpShort);
        LStr (L, "\" \"");
        LStr (L, gOpLong);
        LStr (L, "\"");
      }

      break;

    case SIT_GET_SIGNAL_STRENGTH:
      Signal (D, N, L, Out, &Show);
      break;

    default:
      break;
  }

  if (((Id == SIT_GET_CS_REG_STATE) || (Id == SIT_GET_PS_REG_STATE) || (Id == SIT_GET_OPERATOR)) &&
      !Asked (SIT_GET_CS_REG_STATE) && !Asked (SIT_GET_PS_REG_STATE) && !Asked (SIT_GET_OPERATOR)) {
    RegCheck (Out);                                  // (once the three answers of a round are in)
  }
}

static void
Finish (
  TRANS   *T,
  DWORD   How,
  OUTBOX  *Out
  )
{
  ANSWER  *A = &gFinishAnswer;
  CLIENT  *C;
  ITEM    *I = NULL;
  DONE    *D = (Out->Done < OUT_DONE) ? &Out->Finished[Out->Done++] : NULL;

  if ((How == HOW_MODEM) && (T->SitError == 0) && T->RadioOn) {
    gRadioGrace = Now () + (LONGLONG)RADIO_GRACE_MS * 10000;
  }

  A->Code = 0;
  A->Error = S_OK;
  A->Size = 0;
  if (T->Client != 0) {
    // the answer from what is known now: the modem's values, or stage A's where the modem said nothing. For the radio's
    // power the state is taken over as stage A does, whatever the modem answered (logged)
    Dispatch (T->Command, (const BYTE *)T->In, T->InLength, A, Out);
    C = FindClient (T->Client);
    if (C != NULL) {
      I = NewItem (A->Code, T->Tid, A->Data, A->Size);
      if (I != NULL) {
        Enqueue (C, I);
      }
    }
  }

  if (D != NULL) {
    D->Client = T->Client;
    D->Tid = T->Tid;
    D->Command = (T->Client != 0) ? T->Command : (0x10000u | T->Id[0]);
    D->How = How;
    D->SitError = T->SitError;
    D->Code = (T->Client == 0) ? 0 : (I != NULL) ? A->Code : 0xffffffffu;
    D->Error = A->Error;
    D->Size = A->Size;
    Zero (D->First, sizeof (D->First));
    Copy (D->First, A->Data, (A->Size < sizeof (D->First)) ? A->Size : sizeof (D->First));
  }

  T->Used = FALSE;
}

static void
Expire (
  OUTBOX  *Out
  )
{
  LONGLONG  At = Now ();
  DWORD     K;

  for (K = 0; K < MAX_TRANS; K++) {
    if (gTrans[K].Used && (gTrans[K].Deadline <= At)) {
      Finish (&gTrans[K], HOW_TIMEOUT, Out);
    }
  }
}

static LONGLONG
NextDeadline (
  void
  )
{
  LONGLONG  At = 0;
  DWORD     K;

  for (K = 0; K < MAX_TRANS; K++) {
    if (gTrans[K].Used && ((At == 0) || (gTrans[K].Deadline < At))) {
      At = gTrans[K].Deadline;
    }
  }

  return At;
}

// a frame from the modem (the worker thread; gLock held); L gets its log line, *Show FALSE: not worth one
static void
Frame (
  const BYTE  *B,
  DWORD       N,
  LINE        *L,
  BOOL        *Show,
  OUTBOX      *Out
  )
{
  DWORD       Length;
  const BYTE  *P;
  DWORD       Type;
  USHORT      Id;
  TRANS       *T;
  DWORD       Index = 0;

  *Show = TRUE;
  if (N < W64M_FRAME_HEAD) {
    LStr (L, "SIT< short frame");
    return;
  }

  Copy (&Length, B + 4, sizeof (Length));
  if (Length > N - W64M_FRAME_HEAD) {
    Length = N - W64M_FRAME_HEAD;
  }

  P = B + W64M_FRAME_HEAD;
  if ((B[0] != W64M_CH_SIM1) || (Length < 8)) {
    LStr (L, "SIT< channel ");
    LDec (L, B[0]);
    LStr (L, " len=");
    LDec (L, Length);
    LStr (L, " (not SIM 1's command protocol: dropped)");
    return;
  }

  Type = P[0] | ((DWORD)P[1] << 8);
  Id = (USHORT)(P[2] | (P[3] << 8));
  if ((Type == 1) && (Length >= 12)) {
    USHORT  Token = (USHORT)(P[6] | (P[7] << 8));
    USHORT  Error = (USHORT)(P[10] | (P[11] << 8));

    LStr (L, "SIT< ans 0x");
    LHex (L, Id, 4);
    LStr (L, " ");
    LStr (L, SitName (Id));
    LStr (L, " tok=0x");
    LHex (L, Token, 1);
    LStr (L, " len=");
    LDec (L, Length);
    LStr (L, " err=");
    LDec (L, Error);
    T = FindToken (Token, &Index);
    if ((T != NULL) && (T->Id[Index] == Id)) {
      T->Answered |= 1u << Index;
      if ((Error != 0) && (T->SitError == 0)) {
        T->SitError = Error;
      }
    } else {
      T = NULL;
      LStr (L, " (no request waits for it)");
    }

    if (Error == 0) {
      Understand (Id, P + 12, Length - 12, L, Out);
    }

    if ((T != NULL) && (T->Answered == (1u << T->Count) - 1)) {
      Finish (T, HOW_MODEM, Out);
    }
  } else if (Type == 2) {
    const BYTE  *D = P + 8;
    DWORD       Dn = Length - 8;

    LStr (L, "SIT< ind 0x");
    LHex (L, Id, 4);
    LStr (L, " ");
    LStr (L, SitName (Id));
    LStr (L, " len=");
    LDec (L, Length);
    switch (Id) {
      case SIT_IND_SIM_STATUS_CHANGED:
        AskOnce (SIT_GET_SIM_STATUS);
        break;
      case SIT_IND_NTW_STATE_CHANGED:
        AskOnce (SIT_GET_CS_REG_STATE);
        AskOnce (SIT_GET_PS_REG_STATE);
        AskOnce (SIT_GET_OPERATOR);
        AskOnce (SIT_GET_SIGNAL_STRENGTH);
        break;
      case SIT_IND_RADIO_STATE_CHANGED:
      case SIT_IND_RADIO_READY:
        AskOnce (SIT_GET_RADIO_POWER);
        break;
      case SIT_IND_SIGNAL_STRENGTH:
        Signal (D, Dn, L, Out, Show);
        if (!*Show) {
          gSigQuiet++;
        } else if (gSigQuiet != 0) {
          LStr (L, " (");
          LDec (L, (DWORD)gSigQuiet);
          LStr (L, " unchanged before)");
          gSigQuiet = 0;
        }

        break;
      default:
        break;                                       // (0x4602, the card's numbers among them: neither read nor shown)
    }
  } else {
    LStr (L, "SIT< type ");
    LDec (L, Type);
    LStr (L, " id 0x");
    LHex (L, Id, 4);
    LStr (L, " len=");
    LDec (L, Length);
  }
}

static void
SessionStart (
  void
  )
{
  static BYTE      When[6];
  static BYTE      Info[128];
  static const BYTE  Zero1[1] = { 0 };
  static const BYTE  One1[1] = { 1 };
  static const BYTE  Sgc[12] = { 1, 1 };
  static const BYTE  Cipher[] = "{\"enabled\":1}";
  static const BYTE  Filter[4] = { 0x7f, 0, 0, 0 };
  static const BYTE  ScreenOn[4] = { 1, 0, 0, 0 };
  static const BYTE  Networks[4] = { 0xfe, 0x03, 0x04, 0x00 };   // GSM to LTE and NR, as Android says it
  LARGE_INTEGER    T;
  W64_TIME_FIELDS  F;

  CacheReset ();
  gOnline = TRUE;

  // the start the modem expects (its indications begin only once SET_DEVICE_INFO is answered): the time (UTC: year -
  // 1900, month from 0, day, hour, minute, second), who we are (four 32-byte names: model, build, device, version)
  NtQuerySystemTime (&T);
  RtlTimeToTimeFields (&T, &F);
  When[0] = (BYTE)(F.Year - 1900);
  When[1] = (BYTE)(F.Month - 1);
  When[2] = (BYTE)F.Day;
  When[3] = (BYTE)F.Hour;
  When[4] = (BYTE)F.Minute;
  When[5] = (BYTE)F.Second;
  Zero (Info, sizeof (Info));
  Copy (Info, "Pixel 8a", 8);
  Copy (Info + 32, "CP1A.260505.005.A1", 18);
  Copy (Info + 64, "akita", 5);
  Copy (Info + 96, "16", 2);
  Ask (SIT_SET_AP_SYSTEM_TIME, sizeof (When), When);
  Ask (SIT_SET_DEVICE_INFO, sizeof (Info), Info);
  Ask (SIT_SET_DEBUG_TRACE, sizeof (Zero1), Zero1);
  Ask (SIT_SET_MODEM_CONFIG, sizeof (One1), One1);
  Ask (SIT_SET_SGC, sizeof (Sgc), Sgc);
  Ask (SIT_SET_PREFERRED_DATA_MODEM, sizeof (Zero1), Zero1);
  Ask (SIT_SET_NULL_CIPHER_INTEGRITY, sizeof (Cipher), Cipher);
  Ask (SIT_SET_IND_CMD_FILTER, sizeof (Filter), Filter);
  Ask (SIT_SET_SCREEN_STATE, sizeof (ScreenOn), ScreenOn);
  Ask (SIT_SET_ALLOW_NETWORK, sizeof (Networks), Networks);
  if (Wanted (gEqState, gRfState, gRfSet)) {
    Ask (SIT_SET_RADIO_POWER, sizeof (gRadioOnParam), gRadioOnParam);
  }

  Ask (SIT_GET_RADIO_POWER, 0, NULL);
  Ask (SIT_GET_BASEBAND_VERSION, sizeof (gBasebandParam), gBasebandParam);
  Ask (SIT_GET_SIM_STATUS, 0, NULL);
  Ask (SIT_GET_CS_REG_STATE, 0, NULL);
  Ask (SIT_GET_PS_REG_STATE, 0, NULL);
  Ask (SIT_GET_OPERATOR, 0, NULL);
  Ask (SIT_GET_SIGNAL_STRENGTH, 0, NULL);
}

static void
SessionEnd (
  OUTBOX  *Out
  )
{
  DWORD  K;

  // back to stage A: what the modem said is forgotten, what waits is answered from stage A's state
  gOnline = FALSE;
  FreeSendQueue ();
  CacheReset ();
  for (K = 0; K < MAX_TRANS; K++) {
    if (gTrans[K].Used) {
      Finish (&gTrans[K], HOW_DOWN, Out);
    }
  }

  SlotCheck (Out);
  RegCheck (Out);
  SignalCheck (Out);
}

// ---------------------------------------------------------------------------------------------------------------------
// the device (the worker thread only). The PC test supplies its own (a fake modem) with WOA64RIL_FAKE_TRANSPORT.

#ifndef WOA64RIL_FAKE_TRANSPORT

static LONG
XOpen (
  HANDLE  *Device
  )
{
  UNICODE_STRING     Name;
  OBJECT_ATTRIBUTES  Attributes;
  IO_STATUS_BLOCK    Io;

  *Device = NULL;
  RtlInitUnicodeString (&Name, W64M_DEVICE);
  InitializeObjectAttributes (&Attributes, &Name, OBJ_CASE_INSENSITIVE, NULL, NULL);
  return NtCreateFile (Device, FILE_READ_DATA | FILE_WRITE_DATA, &Attributes, &Io, NULL, 0,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_NON_DIRECTORY_FILE, NULL, 0);
}

static LONG
XControl (
  HANDLE      Device,
  HANDLE      Event,
  ULONG       Code,
  const void  *In,
  ULONG       InLength,
  void        *Out,
  ULONG       OutLength
  )
{
  IO_STATUS_BLOCK  Io;
  LARGE_INTEGER    Timeout;
  LONG             Status;

  Io.Status = W64_STATUS_PENDING;
  Io.Information = 0;
  Status = NtDeviceIoControlFile (Device, Event, NULL, NULL, &Io, Code, (PVOID)In, InLength, Out, OutLength);
  if (Status == W64_STATUS_PENDING) {
    Timeout.QuadPart = -2000LL * 10000;
    if (NtWaitForSingleObject (Event, FALSE, &Timeout) == W64_STATUS_TIMEOUT) {
      IO_STATUS_BLOCK  Cancel;

      NtCancelIoFile (Device, &Cancel);
      NtWaitForSingleObject (Event, FALSE, NULL);
    }

    Status = Io.Status;
  }

  return Status;
}

static LONG
XReceive (
  HANDLE           Device,
  HANDLE           Event,
  IO_STATUS_BLOCK  *Io,
  void             *Out,
  ULONG            OutLength                         // completion: Event set, *Io filled
  )
{
  Io->Status = W64_STATUS_PENDING;
  Io->Information = 0;
  return NtDeviceIoControlFile (Device, Event, NULL, NULL, Io, IOCTL_W64M_RECEIVE, NULL, 0, Out, OutLength);
}

static void
XCancel (
  HANDLE  Device,
  HANDLE  Event
  )
{
  IO_STATUS_BLOCK  Io;
  LARGE_INTEGER    Timeout;

  NtCancelIoFile (Device, &Io);
  Timeout.QuadPart = -1000LL * 10000;
  NtWaitForSingleObject (Event, FALSE, &Timeout);
}

static void
XClose (
  HANDLE  Device
  )
{
  NtClose (Device);
}

#endif

// ---------------------------------------------------------------------------------------------------------------------
// log lines

static void
LogNote (
  DWORD       Client,                                // 0: all
  const NOTE  *N,
  DWORD       Reached
  )
{
  LINE  L;

  L.N = 0;
  LStr (&L, "NTF ");
  if (Client == 0) {
    LStr (&L, "all(");
    LDec (&L, Reached);
    LStr (&L, ")");
  } else {
    LStr (&L, "c");
    LDec (&L, Client);
  }

  LStr (&L, " 0x");
  LHex (&L, N->Code, 8);
  LStr (&L, " ");
  LStr (&L, NotifyName (N->Code));
  LStr (&L, " len=");
  LDec (&L, N->Size);
  LDwords (&L, N->Data, N->Size, 6);
  Log (&L);
}

static const char *const  gHow[] = { "modem", "TIMEOUT", "modem down" };

static void
LogOut (
  OUTBOX  *Out                                       // (no lock held)
  )
{
  DWORD  K;
  LINE   L;

  for (K = 0; K < Out->Count; K++) {
    LogNote (0, &Out->Note[K], Out->Reached[K]);
  }

  for (K = 0; K < Out->Done; K++) {
    const DONE  *D = &Out->Finished[K];

    if ((D->Client == 0) && (D->How == HOW_MODEM)) {
      continue;                                      // (its answer was logged)
    }

    L.N = 0;
    if (D->Client == 0) {
      LStr (&L, "SIT  0x");
      LHex (&L, D->Command & 0xffff, 4);
      LStr (&L, " ");
      LStr (&L, SitName (D->Command & 0xffff));
      LStr (&L, " (driver's own) ");
      LStr (&L, gHow[D->How]);
    } else {
      LStr (&L, "c");
      LDec (&L, ClientIndex (D->Client));
      LStr (&L, " RSP 0x");
      LHex (&L, D->Command, 2);
      LStr (&L, " ");
      LStr (&L, CommandName (D->Command));
      LStr (&L, " tid=");
      LDec (&L, (DWORD)D->Tid);
      LStr (&L, " (");
      LStr (&L, gHow[D->How]);
      if (D->SitError != 0) {
        LStr (&L, ", modem error ");
        LDec (&L, D->SitError);
        LStr (&L, ": stage-A answer");
      } else if (D->How != HOW_MODEM) {
        LStr (&L, ": stage-A answer");
      }

      LStr (&L, ")");
      if (D->Code == 0xffffffffu) {
        LStr (&L, " -> NOT QUEUED (client gone or no memory)");
      } else if (D->Code == RIL_RESULT_OK) {
        LStr (&L, " -> OK len=");
        LDec (&L, D->Size);
        if (D->Size != 0) {
          LDwords (&L, D->First, D->Size, 4);
        }
      } else {
        LStr (&L, " -> ERR 0x");
        LHex (&L, (DWORD)D->Error, 8);
      }
    }

    Log (&L);
  }

  if (Out->Lost != 0) {
    L.N = 0;
    LStr (&L, "(");
    LDec (&L, Out->Lost);
    LStr (&L, " notifications sent but not logged)");
    Log (&L);
  }

  OutReset (Out);
}

// ---------------------------------------------------------------------------------------------------------------------
// the worker thread: the device opened, its state followed, frames sent and received, timeouts

static HANDLE           gDevice;
static HANDLE           gRxEvent;                    // manual reset, the pending RECEIVE's
static HANDLE           gIoEvent;                    // the other requests'
static IO_STATUS_BLOCK  gRxIo;
static BOOL             gRxPending;
static DWORD            gRxBuffer[(W64M_FRAME_HEAD + W64M_DATA_MOST) / sizeof (DWORD) + 1];
static OUTBOX           gWorkerOut;

static void
Idle (
  DWORD  Ms                                          // or until woken
  )
{
  LARGE_INTEGER  Timeout;

  Timeout.QuadPart = -(LONGLONG)Ms * 10000;
  NtWaitForSingleObject (gWake, FALSE, &Timeout);
}

static void
LogStatus (
  const char  *What,
  LONG        Status
  )
{
  LINE  L;

  L.N = 0;
  LStr (&L, "modem: ");
  LStr (&L, What);
  LStr (&L, " status=0x");
  LHex (&L, (DWORD)Status, 8);
  Log (&L);
}

static void
EndSession (
  const char  *Why,
  LONG        Status
  )
{
  RtlAcquireSRWLockExclusive (&gLock);
  SessionEnd (&gWorkerOut);
  RtlReleaseSRWLockExclusive (&gLock);
  LogStatus (Why, Status);
  LogOut (&gWorkerOut);
}

static void
SendQueued (
  void
  )
{
  for (;;) {
    SENDI   *S;
    TRANS   *T;
    DWORD   Index;
    LONG    Status;
    LINE    L;
    const BYTE *F;
    DWORD   Tries;

    RtlAcquireSRWLockExclusive (&gLock);
    S = gSendHead;
    if (S != NULL) {
      gSendHead = S->Next;
      if (gSendHead == NULL) {
        gSendTail = NULL;
      }
    }

    RtlReleaseSRWLockExclusive (&gLock);
    if (S == NULL) {
      return;
    }

    F = (const BYTE *)(S + 1);
    Status = XControl (gDevice, gIoEvent, IOCTL_W64M_SEND, F, S->Bytes, NULL, 0);
    for (Tries = 0; (Status == W64_STATUS_DEVICE_BUSY) && (Tries < 100); Tries++) {
      LARGE_INTEGER  Wait;                           // the modem driver's queue full: it drains every 10 ms

      Wait.QuadPart = -10 * 10000;
      NtDelayExecution (FALSE, &Wait);
      Status = XControl (gDevice, gIoEvent, IOCTL_W64M_SEND, F, S->Bytes, NULL, 0);
    }
    L.N = 0;
    LStr (&L, "SIT> 0x");
    LHex (&L, S->Id, 4);
    LStr (&L, " ");
    LStr (&L, SitName (S->Id));
    LStr (&L, " tok=0x");
    LHex (&L, S->Token, 1);
    LStr (&L, " len=");
    LDec (&L, S->Bytes - W64M_FRAME_HEAD);
    if (Status < 0) {
      LStr (&L, " SEND FAILED status=0x");
      LHex (&L, (DWORD)Status, 8);
    }

    Log (&L);
    if (Status < 0) {
      RtlAcquireSRWLockExclusive (&gLock);
      T = FindToken (S->Token, &Index);
      if (T != NULL) {
        Finish (T, HOW_DOWN, &gWorkerOut);
      }

      RtlReleaseSRWLockExclusive (&gLock);
      LogOut (&gWorkerOut);
      if (Status == W64_STATUS_DEVICE_NOT_READY) {
        RtlFreeHeap (gHeap, 0, S);
        EndSession ("not online any more (send)", Status);
        return;
      }
    }

    RtlFreeHeap (gHeap, 0, S);
  }
}

static LONG NTAPI
Worker (
  PVOID  Parameter
  )
{
  LONG        OpenStatus = 1;                        // (not a status: the first result is logged)
  ULONG       LastState = 0xffffffffu;
  W64M_STATE  State;
  LONG        Status;

  UNREFERENCED_PARAMETER (Parameter);
  NtCreateEvent (&gRxEvent, EVENT_ALL_ACCESS, NULL, W64_NOTIFICATION_EVENT, FALSE);
  NtCreateEvent (&gIoEvent, EVENT_ALL_ACCESS, NULL, W64_NOTIFICATION_EVENT, FALSE);
  OutReset (&gWorkerOut);
  for (;;) {
    HANDLE         Handles[2];
    LARGE_INTEGER  Timeout;
    LONGLONG       Deadline;
    LONGLONG       Wait;
    LONG           W;

    if (!gOnline && gRxPending) {
      XCancel (gDevice, gRxEvent);
      gRxPending = FALSE;
    }

    if (gDevice == NULL) {
      HANDLE  Device = NULL;

      Status = XOpen (&Device);
      if (Status != OpenStatus) {
        OpenStatus = Status;
        LogStatus ("open \\\\.\\Woa64Modem", Status);
      }

      if (Status < 0) {
        Idle (MODEM_RETRY_MS);
        continue;
      }

      gDevice = Device;
    }

    if (!gOnline) {
      Zero (&State, sizeof (State));
      Status = XControl (gDevice, gIoEvent, IOCTL_W64M_GET_STATE, NULL, 0, &State, sizeof (State));
      if (Status < 0) {
        LogStatus ("GET_STATE failed, device closed", Status);
        XClose (gDevice);
        gDevice = NULL;
        OpenStatus = 1;
        LastState = 0xffffffffu;
        Idle (MODEM_RETRY_MS);
        continue;
      }

      if (State.State != LastState) {
        LINE  L;

        LastState = State.State;
        L.N = 0;
        LStr (&L, "modem: state ");
        LDec (&L, State.State);
        LStr (&L, (State.State == W64M_ONLINE) ? " (online)" : (State.State == W64M_CRASHED) ? " (crashed)" :
                  (State.State == W64M_STOPPED) ? " (stopped)" : (State.State == W64M_STARTING) ? " (starting)" :
                  " (idle)");
        LStr (&L, " step ");
        LDec (&L, State.Step);
        LStr (&L, " failure ");
        LDec (&L, State.Failure);
        LStr (&L, " rx ");
        LDec (&L, State.RxFrames);
        LStr (&L, " tx ");
        LDec (&L, State.TxFrames);
        LStr (&L, " rx dropped ");
        LDec (&L, State.RxDropped);
        Log (&L);
      }

      if (State.State != W64M_ONLINE) {
        Idle (MODEM_RETRY_MS);
        continue;
      }

      RtlAcquireSRWLockExclusive (&gLock);
      SessionStart ();
      RtlReleaseSRWLockExclusive (&gLock);
      LogStatus ("session up (stage B answers)", 0);
    }

    if (!gRxPending) {
      Status = XReceive (gDevice, gRxEvent, &gRxIo, gRxBuffer, sizeof (gRxBuffer));
      if ((Status < 0) && (Status != W64_STATUS_PENDING)) {
        LastState = 0xffffffffu;
        EndSession ("not online any more (receive)", Status);
        Idle (MODEM_RETRY_MS);
        continue;
      }

      gRxPending = TRUE;
    }

    SendQueued ();
    if (!gOnline) {
      LastState = 0xffffffffu;
      continue;
    }

    RtlAcquireSRWLockExclusive (&gLock);
    Deadline = NextDeadline ();
    RtlReleaseSRWLockExclusive (&gLock);
    Wait = 1000LL * 10000;
    if (Deadline != 0) {
      LONGLONG  Left = Deadline - Now ();

      Wait = (Left < 0) ? 0 : (Left < Wait) ? Left + 10000 : Wait;
    }

    Timeout.QuadPart = -Wait;
    Handles[0] = gRxEvent;
    Handles[1] = gWake;
    W = NtWaitForMultipleObjects (2, Handles, W64_WAIT_ANY, FALSE, &Timeout);
    if (W == 0) {
      gRxPending = FALSE;
      if (gRxIo.Status >= 0) {
        LINE  L;
        BOOL  Show;

        L.N = 0;
        RtlAcquireSRWLockExclusive (&gLock);
        Frame ((const BYTE *)gRxBuffer, (DWORD)gRxIo.Information, &L, &Show, &gWorkerOut);
        RtlReleaseSRWLockExclusive (&gLock);
        if (Show) {
          Log (&L);
        }

        LogOut (&gWorkerOut);
      } else {
        LastState = 0xffffffffu;
        EndSession ("not online any more (receive ended)", gRxIo.Status);
        continue;
      }
    }

    RtlAcquireSRWLockExclusive (&gLock);
    Expire (&gWorkerOut);
    RtlReleaseSRWLockExclusive (&gLock);
    LogOut (&gWorkerOut);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// exports

__declspec(dllexport)
DWORD
RIL_Version (
  DWORD  Min,
  DWORD  Max
  )
{
  LINE  L;

  L.N = 0;
  LStr (&L, "RIL_Version min=");
  LDec (&L, Min);
  LStr (&L, " max=");
  LDec (&L, Max);
  LStr (&L, " -> 1");
  Log (&L);
  return 1;
}

static LONG  gWorkerStarted;

__declspec(dllexport)
DWORD
RIL_Init (
  DWORD  Index
  )
{
  LARGE_INTEGER  Start;
  LONG           Status = 0;
  HANDLE         Thread = NULL;
  CLIENT_ID      Id;
  LINE           L;

  NtQuerySystemTime (&Start);
  if (gStart == 0) {
    gStart = Start.QuadPart;
  }

  EnsureHeap ();
  if (InterlockedCompareExchange (&gWorkerStarted, 1, 0) == 0) {
    // the session with the modem lives in its own thread: RIL_Init returns at once
    Status = NtCreateEvent (&gWake, EVENT_ALL_ACCESS, NULL, W64_SYNCHRONIZATION_EVENT, FALSE);
    if (Status >= 0) {
      Status = RtlCreateUserThread ((HANDLE)-1, NULL, FALSE, 0, 0, 0, Worker, NULL, &Thread, &Id);
      if (Status >= 0) {
        NtClose (Thread);
      }
    }
  }

  L.N = 0;
  LStr (&L, "=== Woa64Ril stage B (modem session; stage A answers until it is online): RIL_Init index=");
  LDec (&L, Index);
  LStr (&L, gHeap == NULL ? " heap FAILED" : "");
  if (Status < 0) {
    LStr (&L, " worker thread FAILED status=0x");
    LHex (&L, (DWORD)Status, 8);
  }

  Log (&L);
  return WOA64RIL_INIT;
}

__declspec(dllexport)
DWORD
RIL_Open (
  DWORD  Init,
  DWORD  Access,
  DWORD  Share
  )
{
  DWORD   S;
  DWORD   Handle = 0;
  OUTBOX  *Out;
  LINE    L;

  EnsureHeap ();
  Out = (gHeap == NULL) ? NULL : (OUTBOX *)RtlAllocateHeap (gHeap, 0, sizeof (OUTBOX));
  RtlAcquireSRWLockExclusive (&gLock);
  for (S = 0; S < MAX_CLIENTS; S++) {
    if (gClients[S].Handle == 0) {
      gSequence++;
      Handle = WOA64RIL_OPEN_TAG | ((gSequence & 0xff) << 8) | (S + 1);
      gClients[S].Handle = Handle;
      gClients[S].Event = NULL;
      gClients[S].Head = NULL;
      gClients[S].Tail = NULL;
      gClients[S].Count = 0;
      break;
    }
  }

  if ((Out != NULL) && (Handle != 0) && !gInitialSent) {
    // the first report a real modem makes once it is up: its operating mode
    gInitialSent = TRUE;
    OutReset (Out);
    Note (Out, RIL_NOTIFY_RADIOEQUIPMENTSTATECHANGED, &gEqState, sizeof (gEqState));
  } else if (Out != NULL) {
    OutReset (Out);
  }

  RtlReleaseSRWLockExclusive (&gLock);

  L.N = 0;
  LStr (&L, "RIL_Open init=0x");
  LHex (&L, Init, 8);
  LStr (&L, " access=0x");
  LHex (&L, Access, 1);
  LStr (&L, " share=0x");
  LHex (&L, Share, 1);
  LStr (&L, " -> 0x");
  LHex (&L, Handle, 8);
  LStr (&L, Handle == 0 ? " (no free client slot)" : "");
  Log (&L);
  if (Out != NULL) {
    LogOut (Out);
    RtlFreeHeap (gHeap, 0, Out);
  }

  return Handle;
}

__declspec(dllexport)
BOOL
RIL_Close (
  DWORD  Open
  )
{
  CLIENT  *C;
  DWORD   Dropped = 0;
  LINE    L;

  RtlAcquireSRWLockExclusive (&gLock);
  C = FindClient (Open);
  if (C != NULL) {
    Dropped = C->Count;
    FreeQueue (C);
    if (C->Event != NULL) {
      NtClose (C->Event);
    }

    C->Event = NULL;
    C->Handle = 0;                                   // (its pending transactions finish unanswered: FindClient fails)
  }

  RtlReleaseSRWLockExclusive (&gLock);

  L.N = 0;
  LStr (&L, "RIL_Close 0x");
  LHex (&L, Open, 8);
  LStr (&L, C == NULL ? " (unknown)" : " queued items dropped=");
  if (C != NULL) {
    LDec (&L, Dropped);
  }

  Log (&L);
  return TRUE;
}

static BOOL
InitNotifications (
  DWORD  Open,
  BYTE   *Out,
  DWORD  OutLength,
  DWORD  *Returned
  )
{
  CLIENT  *C;
  BOOL    Done = FALSE;
  LONG    Status = 0;
  LINE    L;

  if ((Out == NULL) || (OutLength < sizeof (HANDLE)) || (Returned == NULL)) {
    return FALSE;
  }

  *Returned = 0;
  RtlAcquireSRWLockExclusive (&gLock);
  C = FindClient (Open);
  if (C != NULL) {
    if (C->Event == NULL) {
      // signaled from the start if something (the initial equipment state) is already queued
      Status = NtCreateEvent (&C->Event, EVENT_ALL_ACCESS, NULL, W64_NOTIFICATION_EVENT, C->Head != NULL);
      if (Status < 0) {
        C->Event = NULL;
      }
    }

    if (C->Event != NULL) {
      Status = NtDuplicateObject ((HANDLE)-1, C->Event, (HANDLE)-1, (PHANDLE)Out, 0, 0, DUPLICATE_SAME_ACCESS);
      if (Status >= 0) {
        *Returned = sizeof (HANDLE);
        Done = TRUE;
      }
    }
  }

  RtlReleaseSRWLockExclusive (&gLock);

  L.N = 0;
  LStr (&L, "c");
  LDec (&L, ClientIndex (Open));
  LStr (&L, " INITNOTIFICATIONS -> ");
  LStr (&L, Done ? "event" : (C == NULL ? "FALSE (unknown client)" : "FALSE status=0x"));
  if (!Done && (C != NULL)) {
    LHex (&L, (DWORD)Status, 8);
  }

  Log (&L);
  return Done;
}

static BOOL
NextNotification (
  DWORD  Open,
  BYTE   *Out,
  DWORD  OutLength,
  DWORD  *Returned
  )
{
  RILDRVNOTIFICATION  *N = (RILDRVNOTIFICATION *)Out;
  CLIENT              *C;
  ITEM                *I;
  DWORD               Supplied;
  DWORD               Code = 0;
  HRESULT             Tid = 0;
  DWORD               Size = 0;
  DWORD               Left = 0;
  int                 Result;                        // 0 popped, 1 too small, 2 empty, 3 unknown client, 4 bad buffer
  LINE                L;

  if ((Out == NULL) || (Returned == NULL)) {
    return FALSE;
  }

  Supplied = (OutLength >= sizeof (DWORD)) ? N->cbSize : 0;
  if ((OutLength < W64_HDR) || (Supplied != OutLength)) {
    Result = 4;
  } else {
    RtlAcquireSRWLockExclusive (&gLock);
    C = FindClient (Open);
    if (C == NULL) {
      Result = 3;
    } else if (C->Head == NULL) {
      if (C->Event != NULL) {
        NtResetEvent (C->Event, NULL);
      }

      Result = 2;
    } else {
      I = C->Head;
      Code = I->Code;
      Tid = I->Tid;
      Size = I->Size;
      if (I->Size > OutLength) {
        // leave it queued: header only, with the size it needs
        N->cbSize = (OutLength < sizeof (RILDRVNOTIFICATION)) ? OutLength : sizeof (RILDRVNOTIFICATION);
        N->cbSizeNeeded = I->Size;
        N->dwCode = 0;
        N->hrCmdID = 0;
        N->dwDataSize = 0;
        *Returned = N->cbSize;
        Left = C->Count;
        Result = 1;
      } else {
        Copy (Out, I + 1, I->Size);
        *Returned = I->Size;
        C->Head = I->Next;
        if (C->Head == NULL) {
          C->Tail = NULL;
        }

        C->Count--;
        Left = C->Count;
        RtlFreeHeap (gHeap, 0, I);
        if ((C->Head == NULL) && (C->Event != NULL)) {
          NtResetEvent (C->Event, NULL);
        }

        Result = 0;
      }
    }

    RtlReleaseSRWLockExclusive (&gLock);
  }

  L.N = 0;
  LStr (&L, "c");
  LDec (&L, ClientIndex (Open));
  LStr (&L, " POP ");
  switch (Result) {
    case 0:
    case 1:
      LStr (&L, Result == 0 ? "" : "TOO SMALL buf=");
      if (Result == 1) {
        LDec (&L, OutLength);
        LStr (&L, " ");
      }

      LStr (&L, NotifyName (Code));
      LStr (&L, " code=0x");
      LHex (&L, Code, 1);
      LStr (&L, " tid=");
      LDec (&L, (DWORD)Tid);
      LStr (&L, " size=");
      LDec (&L, Size);
      LStr (&L, " left=");
      LDec (&L, Left);
      break;
    case 2:
      LStr (&L, "empty -> FALSE");
      break;
    case 3:
      LStr (&L, "unknown client -> FALSE");
      break;
    default:
      LStr (&L, "bad buffer len=");
      LDec (&L, OutLength);
      LStr (&L, " cbSize=");
      LDec (&L, Supplied);
      LStr (&L, " -> FALSE");
      break;
  }

  Log (&L);
  return (Result <= 1);
}

static BOOL
Request (
  DWORD       Open,
  DWORD       Code,
  const BYTE  *In,
  DWORD       InLength,
  BYTE        *Out,
  DWORD       OutLength,
  DWORD       *Returned
  )
{
  ANSWER   *A;
  OUTBOX   *Box;
  SITREQ   Req[TRANS_SIT];
  DWORD    Count = 0;
  DWORD    TimeoutMs = 0;
  BOOL     Deferred = FALSE;
  CLIENT   *C;
  ITEM     *I = NULL;
  LONG     Tid;
  HRESULT  Sync = S_OK;
  DWORD    K;
  LINE     L;

  if ((Out == NULL) || (OutLength < sizeof (LONG)) || (Returned == NULL)) {
    return FALSE;                                    // no output buffer: nothing to answer in
  }

  Copy (&Tid, Out, sizeof (Tid));
  *Returned = sizeof (LONG);
  A = (ANSWER *)RtlAllocateHeap (gHeap, 0, sizeof (ANSWER) + sizeof (OUTBOX));
  if (A == NULL) {
    Sync = E_OUTOFMEMORY;
    Copy (Out, &Sync, sizeof (Sync));
    return TRUE;
  }

  Box = (OUTBOX *)(A + 1);
  OutReset (Box);
  A->Code = 0;
  A->Error = S_OK;
  A->Size = 0;

  RtlAcquireSRWLockExclusive (&gLock);
  C = FindClient (Open);
  if (C == NULL) {
    Sync = E_HANDLE;
  } else if (Tid <= 0) {
    Sync = E_INVALIDARG;
  } else if (TidQueued (C, Tid) || TidPending (C->Handle, Tid)) {
    Sync = E_INVALIDARG;                             // its first answer is still to come or queued: never answer twice
  } else {
    BOOL  RadioWasWanted = Wanted (gEqState, gRfState, gRfSet);

    Count = Plan (Code, In, InLength, Req, &TimeoutMs);
    if ((Count != 0) && (Submit (C->Handle, Tid, Code, In, InLength, Req, Count, TimeoutMs) != NULL)) {
      Deferred = TRUE;                               // answered by the worker thread
    } else {
      Count = 0;
      Dispatch (Code, In, InLength, A, Box);         // (its notifications are queued already)
      I = NewItem (A->Code, Tid, A->Data, A->Size);
      if (I == NULL) {
        Sync = E_OUTOFMEMORY;
      } else {
        Enqueue (C, I);
      }

      if (gOnline && RadioWasWanted && (gEqState == RIL_EQSTATE_SHUTDOWN)) {
        Ask (SIT_SET_RADIO_POWER, sizeof (gRadioOffParam), gRadioOffParam);
        Deferred = TRUE;                             // (only to wake the worker)
        Count = 0;
      }
    }
  }

  RtlReleaseSRWLockExclusive (&gLock);
  if (Deferred && (gWake != NULL)) {
    NtSetEvent (gWake, NULL);
  }

  if (Sync != S_OK) {
    Copy (Out, &Sync, sizeof (Sync));                // synchronous failure: this TID is never answered
  }

  L.N = 0;
  LStr (&L, "c");
  LDec (&L, ClientIndex (Open));
  LStr (&L, " REQ 0x");
  LHex (&L, Code, 2);
  LStr (&L, " ");
  LStr (&L, CommandName (Code));
  LStr (&L, " tid=");
  LDec (&L, (DWORD)Tid);
  LStr (&L, " in=");
  LDec (&L, InLength);
  if (In != NULL) {
    LDwords (&L, In, InLength, 4);
  }

  if (Sync != S_OK) {
    LStr (&L, " -> SYNC 0x");
    LHex (&L, (DWORD)Sync, 8);
  } else if (Count != 0) {
    LStr (&L, " -> modem");
    for (K = 0; K < Count; K++) {
      LStr (&L, " 0x");
      LHex (&L, Req[K].Id, 4);
    }

    LStr (&L, " (pending)");
  } else if (A->Code == RIL_RESULT_OK) {
    LStr (&L, " -> OK len=");
    LDec (&L, A->Size);
    if (A->Size != 0) {
      LDwords (&L, A->Data, A->Size, 4);
    }
  } else {
    LStr (&L, " -> ERR 0x");
    LHex (&L, (DWORD)A->Error, 8);
  }

  Log (&L);
  LogOut (Box);
  RtlFreeHeap (gHeap, 0, A);
  return TRUE;
}

__declspec(dllexport)
BOOL
RIL_IOControl (
  DWORD  Open,
  DWORD  Code,
  BYTE   *In,
  DWORD  InLength,
  BYTE   *Out,
  DWORD  OutLength,
  DWORD  *Returned
  )
{
  switch (Code) {
    case RIL_COMMAND_INITNOTIFICATIONS:
      return InitNotifications (Open, Out, OutLength, Returned);

    case RIL_COMMAND_GETNEXTNOTIFICATION:
      return NextNotification (Open, Out, OutLength, Returned);

    default:
      return Request (Open, Code, In, InLength, Out, OutLength, Returned);
  }
}
