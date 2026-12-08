/** @file
  Woa64Ril: the RIL driver of a phone whose modem has no driver yet.

  Windows 10 Mobile's cellular stack ends in RILAdaptationService.exe, which loads the modem vendor's RIL driver, a
  DLL named by Services\RILAdaptation\Parameters\0000\RILPath, and hands it every request for the modem. The
  service is a critical process and takes a missing driver as fatal: with none, the system stops 29 s after start
  (bugcheck 0xEF). This is that driver for akita until its modem (Exynos 5300) has a real one: it accepts being
  loaded and opened and refuses every request, so the stack above sees a modem that can do nothing.

  The interface, as RILAdaptationService.exe 10.0.15254 uses it:
    RIL_Version (Min, Max)   the interface version, 1
    RIL_Init (Index)         Index is Parameters\0000\RILInitIndex; a non-zero handle
    RIL_Open (Init, 0, 0)    a non-zero handle for RIL_IOControl and RIL_Close
    RIL_IOControl            FALSE is fatal to the service.
      code 1 (once, after RIL_Open): in, an event of the service's (8 bytes); out, an event of the driver's (8 bytes)
        that the driver sets when it has a notification, which the service then fetches with code 2. Ours is never
        set: no answers, no notifications.
      any other code is a request: in/out is its 4-byte transaction id. Left as it is, the answer follows as a
        notification; replaced by a failure HRESULT, the service itself answers the requester with that error.
        That is what happens to all of them here.
    RIL_Close (Open)

  No C runtime and two imports (ntdll's NtCreateEvent, NtDuplicateObject): the phone image has no kernel32.dll.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <windows.h>

NTSYSAPI LONG NTAPI NtCreateEvent (PHANDLE Event, ACCESS_MASK Access, PVOID Attributes, ULONG Type, BOOLEAN State);
NTSYSAPI LONG NTAPI NtDuplicateObject (HANDLE SourceProcess, HANDLE Source, HANDLE TargetProcess, PHANDLE Target,
                                       ACCESS_MASK Access, ULONG Attributes, ULONG Options);

#define WOA64RIL_HANDLE  0x52363457u              // "W46R"
#define WOA64RIL_ERROR   ((LONG)0x80004001L)      // E_NOTIMPL

static HANDLE  gNotification;                     // never set

__declspec(dllexport)
DWORD
RIL_Version (
  DWORD  Min,
  DWORD  Max
  )
{
  UNREFERENCED_PARAMETER (Min);
  UNREFERENCED_PARAMETER (Max);
  return 1;
}

__declspec(dllexport)
DWORD
RIL_Init (
  DWORD  Index
  )
{
  UNREFERENCED_PARAMETER (Index);
  return WOA64RIL_HANDLE;
}

__declspec(dllexport)
DWORD
RIL_Open (
  DWORD  Init,
  DWORD  Access,
  DWORD  Share
  )
{
  UNREFERENCED_PARAMETER (Init);
  UNREFERENCED_PARAMETER (Access);
  UNREFERENCED_PARAMETER (Share);
  return WOA64RIL_HANDLE;
}

__declspec(dllexport)
BOOL
RIL_Close (
  DWORD  Open
  )
{
  UNREFERENCED_PARAMETER (Open);
  return TRUE;
}

__declspec(dllexport)
BOOL
RIL_IOControl (
  DWORD       Open,
  DWORD       Code,
  const BYTE  *In,
  DWORD       InLength,
  BYTE        *Out,
  DWORD       OutLength,
  DWORD       *Returned
  )
{
  UNREFERENCED_PARAMETER (Open);
  UNREFERENCED_PARAMETER (In);
  UNREFERENCED_PARAMETER (InLength);

  if (Returned != NULL) {
    *Returned = 0;
  }

  if (Code == 1) {
    if ((Out == NULL) || (OutLength < sizeof (HANDLE))) {
      return FALSE;
    }

    if ((gNotification == NULL) &&
        (NtCreateEvent (&gNotification, EVENT_ALL_ACCESS, NULL, 0 /* NotificationEvent */, FALSE) < 0)) {
      gNotification = NULL;
      return FALSE;
    }

    // each caller its own handle: if the service closes what it got (RIL_Close, a restart), the next open still
    // gets a valid one
    if (NtDuplicateObject ((HANDLE)-1, gNotification, (HANDLE)-1, (PHANDLE)Out, 0, 0, DUPLICATE_SAME_ACCESS) < 0) {
      return FALSE;
    }

    if (Returned != NULL) {
      *Returned = sizeof (HANDLE);
    }

    return TRUE;
  }

  if ((Out != NULL) && (OutLength >= sizeof (LONG))) {
    *(LONG *)Out = WOA64RIL_ERROR;
    if (Returned != NULL) {
      *Returned = sizeof (LONG);
    }
  }

  return TRUE;
}
