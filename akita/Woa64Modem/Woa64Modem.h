/*
 * Woa64Modem.h: what user mode (Woa64Ril, the RIL driver in RILAdaptationService) asks the modem's kernel driver.
 *
 * The device is \Device\Woa64Modem (\\.\Woa64Modem from Win32, \??\Woa64Modem for NtCreateFile). Every request is a
 * buffered device control. The driver knows the modem's frames and channels, not what is in them: the command protocol
 * ("SIT") on channels 245 (SIM 1's stack) and 246 (SIM 2's) is user mode's.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef WOA64MODEM_H
#define WOA64MODEM_H

#define WOA64MODEM_NT_DEVICE    L"\\Device\\Woa64Modem"
#define WOA64MODEM_DOS_DEVICE   L"\\DosDevices\\Woa64Modem"

#define WOA64MODEM_VERSION      1u
#define WOA64MODEM_CH_SIM1      245u            /* the command protocol, SIM 1's stack */
#define WOA64MODEM_CH_SIM2      246u
#define WOA64MODEM_DATA_MOST    0xf00u          /* a frame's payload at most (the command queues are 4 KB) */

/* the modem's state (WOA64MODEM_STATE.State) */
#define WOA64MODEM_IDLE         0u              /* nothing was started (Parameters\Steps 0, or not asked yet) */
#define WOA64MODEM_STARTING     1u              /* the steps are running */
#define WOA64MODEM_ONLINE       2u              /* step 9: frames go both ways */
#define WOA64MODEM_STOPPED      3u              /* the steps ended before step 9 (Steps reached, or a failure) */
#define WOA64MODEM_CRASHED      4u              /* it was online and its "active" pin fell */

typedef struct _WOA64MODEM_STATE {
    ULONG   Version;            /* WOA64MODEM_VERSION */
    ULONG   State;              /* WOA64MODEM_... */
    ULONG   Steps;              /* how far the driver may go */
    ULONG   Step;               /* the step it is in, or ended in */
    ULONG   Failure;            /* step * 100 + n; 0: none */
    ULONG   BootStage;          /* the ROM's word (0x3fff: it took the loader) */
    ULONG   LinkStatus;         /* the root port's link status register (speed 19:16, width 25:20) */
    ULONG   Endpoint;           /* the modem's vendor and device (0xa5a5144d) */
    ULONG   CpCapabilities;
    ULONG   CpMessage;          /* the modem's last word (cp2ap_msg) */
    ULONG   CpStatus;
    ULONG   RxFrames;           /* frames taken from the modem's two queues */
    ULONG   TxFrames;
    ULONG   RxDropped;          /* command frames nobody fetched in time */
    ULONG   NvSaved[2];         /* bytes of the normal and the protected NV file the modem last saved */
} WOA64MODEM_STATE;

/* a frame's payload on a channel, as sent to or received from the modem */
typedef struct _WOA64MODEM_FRAME {
    UCHAR   Channel;
    UCHAR   Reserved[3];
    ULONG   Length;             /* bytes of Data */
    UCHAR   Data[1];
} WOA64MODEM_FRAME;
#define WOA64MODEM_FRAME_HEAD   8u

/* out: WOA64MODEM_STATE */
#define IOCTL_WOA64MODEM_GET_STATE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* in: WOA64MODEM_FRAME (channel 245 or 246); queued, sent by the driver's thread; STATUS_DEVICE_NOT_READY unless online */
#define IOCTL_WOA64MODEM_SEND       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)
/* out: WOA64MODEM_FRAME; completes when the modem has said something on a command channel (pends until then) */
#define IOCTL_WOA64MODEM_RECEIVE    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
/* in: ULONG, the steps to perform (1 to 9); starts the sequence if it is not running (STATUS_DEVICE_BUSY if it is) */
#define IOCTL_WOA64MODEM_START      CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#endif
