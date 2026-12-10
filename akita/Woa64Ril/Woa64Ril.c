/** @file
  Woa64Ril: the RIL driver of a phone whose modem has no driver yet (stage A).

  Windows 10 Mobile's cellular stack ends in RILAdaptationService.exe (RAS), which loads the modem vendor's RIL driver,
  a DLL named by Services\RILAdaptation\Parameters\0000\RILPath, and hands it every request for the modem. The service
  is a critical process and takes a missing driver as fatal. Until akita's modem (Exynos 5300) has a real driver, this
  one answers like a phone whose radio is present but off and whose SIM slot is empty, without talking to the modem:
  the cellular clients (WwanSvc, UtkService, the SMS transport) then see "nothing to do" and go idle instead of
  retrying failed requests. Notes: docs/w10m-ril-reference.md (sections 1-4).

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
        accepted (TID left as it is, 4 bytes returned) and answered inline: one response (RIL_RESULT_OK or
        RIL_RESULT_ERROR + RILERRORDETAILS) with hrCmdID = TID is queued to the client before RIL_IOControl returns.
        Only a request that cannot be accepted (bad TID, TID still queued, unknown client, no memory) is failed
        synchronously, by writing the HRESULT over the TID; such a TID is never answered.
    Side-effect notifications (RADIOEQUIPMENTSTATECHANGED, EXECUTORRFSTATE) go to every open client, queued before
    the response that caused them. RADIOEQUIPMENTSTATECHANGED(MINIMUM) is sent once, after the first RIL_Open.

  Log: every request (code, TID, first parameter DWORDs, answer), every notification and every pop goes to an
  in-memory ring (gRing) and to C:\Data\SharedData\Woa64Ril\Woa64Ril.log (fallback \SystemRoot\Temp\Woa64Ril.log),
  appended, rate-limited, restarted when over 4 MiB. Times are UTC.

  No C runtime; ntdll imports only: the phone image has no kernel32.dll. Structures and constants come from the SDK's
  rilapitypes.h (10.0.16299, IHVRIL 50, pshpack4); the C_ASSERTs pin the wire offsets this file relies on.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <windows.h>
#include <winternl.h>
#include <rilapitypes.h>

// ---------------------------------------------------------------------------------------------------------------------
// ntdll (the ones winternl.h does not declare)

NTSYSAPI LONG NTAPI NtCreateEvent (PHANDLE Event, ACCESS_MASK Access, PVOID Attributes, ULONG Type, BOOLEAN State);
NTSYSAPI LONG NTAPI NtDuplicateObject (HANDLE SourceProcess, HANDLE Source, HANDLE TargetProcess, PHANDLE Target,
                                       ACCESS_MASK Access, ULONG Attributes, ULONG Options);
NTSYSAPI LONG NTAPI NtSetEvent (HANDLE Event, PLONG PreviousState);
NTSYSAPI LONG NTAPI NtResetEvent (HANDLE Event, PLONG PreviousState);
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
C_ASSERT (sizeof (RILSETEXECUTORCONFIGPARAMS) == 24);
C_ASSERT (sizeof (RILACCESSTECHNOLOGY) == 16);
C_ASSERT (sizeof (RILOPERATORNAMES) == 156);
C_ASSERT (sizeof (RILNETWORKCODE) == 32);
C_ASSERT (FIELD_OFFSET (RILREGSTATUSINFO, dwRegStatus) == 16);
C_ASSERT (FIELD_OFFSET (RILREGSTATUSINFO, ratAccessTechnology) == 20);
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
C_ASSERT (sizeof (HUICCAPP) == 4);
C_ASSERT (RIL_CURRENT_MAJOR_VERSION == 50);

// ---------------------------------------------------------------------------------------------------------------------
// state

#define WOA64RIL_INIT        0x52363457u             // "W46R", RIL_Init's handle
#define WOA64RIL_OPEN_TAG    0x52490000u             // client handle: tag | sequence << 8 | slot + 1
#define MAX_CLIENTS          8
#define MAX_QUEUE            1024                    // notifications beyond this are dropped; responses never
#define MAX_PAYLOAD          1024
#define REVISION             L"Woa64Ril stage A"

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
  DWORD  Data[8];
} NOTE;

typedef struct {
  DWORD  Count;
  NOTE   Note[2];
} NOTES;

C_ASSERT (sizeof (RILREGSTATUSINFO) <= MAX_PAYLOAD);
C_ASSERT (sizeof (RILSYSTEMSELECTIONPREFS_V2) <= MAX_PAYLOAD);
C_ASSERT (sizeof (RILEXECUTORRFSTATE) <= sizeof (((NOTE *)0)->Data));

static RTL_SRWLOCK                 gLock;            // clients, queues, device state
static PVOID                       gHeap;
static CLIENT                      gClients[MAX_CLIENTS];
static DWORD                       gSequence;
static BOOL                        gInitialSent;
static DWORD                       gEqState = RIL_EQSTATE_MINIMUM;
static BOOL                        gRfState;
static RILSYSTEMSELECTIONPREFS_V2  gPrefs;
static BOOL                        gPrefsValid;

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
#define LOG_PARENT       L"\\??\\C:\\Data\\SharedData"
#define LOG_DIRECTORY    L"\\??\\C:\\Data\\SharedData\\Woa64Ril"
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
static HANDLE       gLogFile;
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

  gLogFile = LogOpenFile (LOG_DIRECTORY L"\\Woa64Ril.log");
  if (gLogFile == NULL) {
    gLogFile = LogOpenFile (LOG_FALLBACK);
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
    if (NtWriteFile (gLogFile, NULL, NULL, NULL, &Io, (PVOID)Text, Length, &End, NULL) >= 0) {
      gLogBytes += Length;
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
    case RIL_RESULT_OK:
      return "OK";
    case RIL_RESULT_ERROR:
      return "ERROR";
    default:
      return "?";
  }
}

static DWORD
ClientIndex (
  DWORD  Handle
  )
{
  return (Handle & 0xff);                            // 1-based, for the log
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
  const NOTE  *N                                     // returns the number of clients it reached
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

    I = NewItem (N->Code, S_OK, N->Data, N->Size);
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

// ---------------------------------------------------------------------------------------------------------------------
// answers (docs/w10m-ril-reference.md section 2.3)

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
Note (
  NOTES  *Notes,
  DWORD  Code,
  const void *Data,
  DWORD  Size
  )
{
  if (Notes->Count < sizeof (Notes->Note) / sizeof (Notes->Note[0])) {
    NOTE  *N = &Notes->Note[Notes->Count++];

    N->Code = Code;
    N->Size = Size;
    Copy (N->Data, Data, Size);
  }
}

static void
NoteRfState (
  NOTES  *Notes
  )
{
  RILEXECUTORRFSTATE  S;

  S.cbSize = sizeof (S);
  S.dwParams = RIL_PARAM_GERFS_EXECUTOR | RIL_PARAM_GERFS_STATE;
  S.dwExecutor = 0;
  S.fExecutorRFState = gRfState;
  Note (Notes, RIL_NOTIFY_EXECUTORRFSTATE, &S, sizeof (S));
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
    gPrefs.plmnInfo = P.plmnInfo;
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
      // notification only (section 2.5): no polling while there is nothing to report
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
Dispatch (
  DWORD       Code,
  const BYTE  *In,
  DWORD       InLength,
  ANSWER      *A,
  NOTES       *Notes
  )
{
  DWORD  V = 0;
  DWORD  W = 0;

  switch (Code) {
    case RIL_COMMAND_GETDRIVERVERSION:
      if (!InDword (In, InLength, 0, &V) || !InDword (In, InLength, 1, &W)) {
        Err (A, E_INVALIDARG);
      } else if (((V >> 16) > RIL_CURRENT_MAJOR_VERSION) || ((W >> 16) < RIL_CURRENT_MAJOR_VERSION)) {
        Err (A, (HRESULT)RIL_E_INVALIDDRIVERVERSION);
      } else {
        OkDword (A, (DWORD)RIL_CURRENT_MAJOR_VERSION << 16);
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
          S = REVISION;
          break;
        case RIL_DEVICEINFO_SERIALNUMBER_GW:            // IMEI: not read from the modem yet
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
        // FULL: decision 2.4 option 2, radio "on" with no SIM and no service
        gEqState = V;
        Note (Notes, RIL_NOTIFY_RADIOEQUIPMENTSTATECHANGED, &V, sizeof (V));
        Ok (A);
      } else if (V == RIL_EQSTATE_SHUTDOWN) {
        gEqState = V;
        Note (Notes, RIL_NOTIFY_RADIOEQUIPMENTSTATECHANGED, &V, sizeof (V));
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

    case RIL_COMMAND_ENUMERATESLOTS: {
      RILUICCSLOTINFO  *S = (RILUICCSLOTINFO *)OkPayload (A, (DWORD)FIELD_OFFSET (RILUICCSLOTINFO, dwSlotState) +
                                                             sizeof (RILUICCSLOTSTATE));

      S->cbSize = (DWORD)FIELD_OFFSET (RILUICCSLOTINFO, dwSlotState) + sizeof (RILUICCSLOTSTATE);
      S->dwParams = RIL_PARAM_SLOTINFO_NUMSLOTS | RIL_PARAM_SLOTINFO_SLOTSTATE;
      S->dwNumOfUiccSlots = 1;
      S->dwSlotState[0] = RIL_UICCSLOT_EMPTY;
      break;
    }

    case RIL_COMMAND_GETCARDINFO:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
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
    case RIL_COMMAND_GETEXECUTORCONFIG: {
      RILEXECUTORCONFIG  *E;

      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
        break;
      }

      // SET: success with no app bound (nothing can be); GET: no app
      E = (RILEXECUTORCONFIG *)OkPayload (A, sizeof (RILEXECUTORCONFIG));
      E->cbSize = sizeof (RILEXECUTORCONFIG);
      E->dwFlags = 0;
      E->dwNumApps = 0;
      break;
    }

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

    case RIL_COMMAND_GETCURRENTREGSTATUS: {
      RILREGSTATUSINFO  *R;

      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
        break;
      }

      R = (RILREGSTATUSINFO *)OkPayload (A, sizeof (RILREGSTATUSINFO));
      R->cbSize = sizeof (RILREGSTATUSINFO);
      R->dwParams = RIL_PARAM_REGSI_EXECUTOR | RIL_PARAM_REGSI_REGSTATUS | RIL_PARAM_REGSI_ACCESSTECHNOLOGY;
      R->dwExecutor = 0;
      R->dwRegStatus = RIL_REGSTAT_UNREGISTERED;
      R->ratAccessTechnology.cbSize = sizeof (RILACCESSTECHNOLOGY);
      R->ratAccessTechnology.dwParams = RIL_PARAM_ACCTECH_SYSTEMTYPE;
      R->ratAccessTechnology.dwSystemType = RIL_SYSTEMTYPE_NONE;
      R->ronCurrentOperator.cbSize = sizeof (RILOPERATORNAMES);
      R->rncNetworkCode.cbSize = sizeof (RILNETWORKCODE);
      break;
    }

    case RIL_COMMAND_GETSIGNALQUALITY:
      if (!InDword (In, InLength, 0, &V) || (V != 0)) {
        Err (A, E_INVALIDARG);
      } else {
        Ok (A);                                      // no RILSIGNALQUALITY entry: no system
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
        gRfState = (W != FALSE);
        NoteRfState (Notes);                         // even when unchanged, as a real RIL does
        Ok (A);
      }

      break;

    // everything that needs a UICC application
    case RIL_COMMAND_GETUICCRECORDSTATUS:
    case RIL_COMMAND_SENDRESTRICTEDUICCCMD:
    case RIL_COMMAND_WATCHUICCFILECHANGE:
    case RIL_COMMAND_GETUICCPRLID:
    case RIL_COMMAND_GETIMSI:
    case RIL_COMMAND_GETSUBSCRIBERNUMBERS:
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
      Err (A, (HRESULT)RIL_E_UICCNOTINSERTED);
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
  LDwords (&L, N->Data, N->Size, 4);
  Log (&L);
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

__declspec(dllexport)
DWORD
RIL_Init (
  DWORD  Index
  )
{
  LARGE_INTEGER  Now;
  LINE           L;

  NtQuerySystemTime (&Now);
  if (gStart == 0) {
    gStart = Now.QuadPart;
  }

  EnsureHeap ();
  L.N = 0;
  LStr (&L, "=== Woa64Ril stage A (radio present, off, no SIM): RIL_Init index=");
  LDec (&L, Index);
  LStr (&L, gHeap == NULL ? " heap FAILED" : "");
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
  DWORD  S;
  DWORD  Handle = 0;
  NOTE   N;
  BOOL   Initial = FALSE;
  DWORD  Reached = 0;
  LINE   L;

  N.Code = 0;
  N.Size = 0;
  EnsureHeap ();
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

  if ((Handle != 0) && !gInitialSent) {
    // the first report a real modem makes once it is up: its operating mode
    gInitialSent = TRUE;
    Initial = TRUE;
    N.Code = RIL_NOTIFY_RADIOEQUIPMENTSTATECHANGED;
    N.Size = sizeof (DWORD);
    N.Data[0] = gEqState;
    Reached = Broadcast (&N);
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
  if (Initial) {
    LogNote (0, &N, Reached);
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
    C->Handle = 0;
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
      Status = NtCreateEvent (&C->Event, EVENT_ALL_ACCESS, NULL, 0 /* NotificationEvent */, C->Head != NULL);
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
  ANSWER   A;
  NOTES    Notes;
  DWORD    Reached[2];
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
  Notes.Count = 0;
  Reached[0] = 0;
  Reached[1] = 0;
  A.Code = 0;
  A.Error = S_OK;
  A.Size = 0;

  RtlAcquireSRWLockExclusive (&gLock);
  C = FindClient (Open);
  if (C == NULL) {
    Sync = E_HANDLE;
  } else if (Tid <= 0) {
    Sync = E_INVALIDARG;
  } else if (TidQueued (C, Tid)) {
    Sync = E_INVALIDARG;                             // its first answer is still queued: never answer twice
  } else {
    Dispatch (Code, In, InLength, &A, &Notes);
    I = NewItem (A.Code, Tid, A.Data, A.Size);
    if (I == NULL) {
      Sync = E_OUTOFMEMORY;
    } else {
      // notifications first, then the response
      for (K = 0; K < Notes.Count; K++) {
        Reached[K] = Broadcast (&Notes.Note[K]);
      }

      Enqueue (C, I);
    }
  }

  RtlReleaseSRWLockExclusive (&gLock);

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
  } else if (A.Code == RIL_RESULT_OK) {
    LStr (&L, " -> OK len=");
    LDec (&L, A.Size);
    if (A.Size != 0) {
      LDwords (&L, A.Data, A.Size, 4);
    }
  } else {
    LStr (&L, " -> ERR 0x");
    LHex (&L, (DWORD)A.Error, 8);
  }

  Log (&L);
  for (K = 0; K < Notes.Count; K++) {
    LogNote (0, &Notes.Note[K], Reached[K]);
  }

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
