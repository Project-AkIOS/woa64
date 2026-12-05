/*++

  Woa64Ufs: a Storport miniport for the UFS host of the Google Pixel 8a (Tensor G3, Samsung/Exynos UFS IP).

  The generic UFSHCI path (storufs.sys) does not work on this host: bringing the link up and changing its power
  mode needs Samsung's PHY/UniPro programming, and every request slot needs its "nexus type" set before its
  doorbell. This driver therefore:

  - adopts the controller as the UEFI firmware leaves it (host enabled, link up in its high-speed mode, device
    initialised): it stops the firmware's request lists and installs its own, without resetting the host
  - marks each slot as carrying a SCSI command before ringing its doorbell
  - splits data buffers into PRDT entries of at most 4 KiB, the host's limit

  Only SCSI COMMAND UPIUs are sent; the UFS logical units 0-7 are reported as LUNs 0-7 of target 0.

  SPDX-License-Identifier: BSD-2-Clause-Patent

--*/

#include <ntddk.h>
#include <storport.h>
#include "Ufshci.h"

#define W64U_SLOTS            16                    // request slots used (the host has 32)
#define W64U_LUNS             8
#define W64U_PRDT_MAX         128                   // 128 x 4 KiB per request
#define W64U_MAX_TRANSFER     (64 * PRDT_ENTRY_MAX_BYTES)

//
// One command descriptor (UCD) per slot: command UPIU, response UPIU, PRDT
//
#define UCD_CMD_OFFSET        0x000
#define UCD_RSP_OFFSET        0x200
#define UCD_PRDT_OFFSET       0x400
#define UCD_SIZE              (UCD_PRDT_OFFSET + W64U_PRDT_MAX * sizeof (PRDT_ENTRY))

#define UTRL_SIZE             0x400                 // 32 descriptors; the list must be 1 KiB aligned

typedef struct _W64U_EXTENSION {
    PUCHAR               Hci;                       // the mapped registers
    ULONG                Cap;
    PUTRD                Utrl;
    PHYSICAL_ADDRESS     UtrlPa;
    PUCHAR               Ucd[W64U_SLOTS];
    PHYSICAL_ADDRESS     UcdPa[W64U_SLOTS];
    PSCSI_REQUEST_BLOCK  Srb[W64U_SLOTS];
    ULONG                Busy;                      // slots with a request outstanding
    BOOLEAN              Running;
} W64U_EXTENSION, *PW64U_EXTENSION;

static
ULONG
W64uRead (
    _In_ PW64U_EXTENSION Ext,
    _In_ ULONG Offset
    )
{
    return StorPortReadRegisterUlong (Ext, (PULONG)(Ext->Hci + Offset));
}

static
VOID
W64uWrite (
    _In_ PW64U_EXTENSION Ext,
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    StorPortWriteRegisterUlong (Ext, (PULONG)(Ext->Hci + Offset), Value);
}

static
VOID
W64uBarrier (
    VOID
    )
{
#if defined(_M_ARM64)
    __dmb (0xF /* SY */);                      // descriptors (uncached memory) before the doorbell (device)
#else
    MemoryBarrier ();
#endif
}

static
VOID
W64uPutBe32 (
    _Out_writes_bytes_(4) PUCHAR Out,
    _In_ ULONG Value
    )
{
    Out[0] = (UCHAR)(Value >> 24);
    Out[1] = (UCHAR)(Value >> 16);
    Out[2] = (UCHAR)(Value >> 8);
    Out[3] = (UCHAR)Value;
}

static
ULONG
W64uGetBe32 (
    _In_reads_bytes_(4) const UCHAR *In
    )
{
    return ((ULONG)In[0] << 24) | ((ULONG)In[1] << 16) | ((ULONG)In[2] << 8) | In[3];
}

//
// The controller as the firmware left it: stop its lists, install ours, enable the completion interrupt
//
static
BOOLEAN
W64uStartController (
    _In_ PW64U_EXTENSION Ext
    )
{
    ULONG  Hcs = W64uRead (Ext, UFS_HCS);

    if (((W64uRead (Ext, UFS_HCE) & 1) == 0) || ((Hcs & (HCS_DP | HCS_UTRLRDY)) != (HCS_DP | HCS_UTRLRDY))) {
        StorPortDebugPrint (0, "Woa64Ufs: host not left enabled by the firmware (HCE %x, HCS %x)\n",
                            W64uRead (Ext, UFS_HCE), Hcs);
        return FALSE;
    }

    W64uWrite (Ext, UFS_IE, 0);
    W64uWrite (Ext, UFS_UTRLRSR, 0);
    W64uWrite (Ext, UFS_UTMRLRSR, 0);
    W64uWrite (Ext, UFS_IS, 0xFFFFFFFF);
    W64uWrite (Ext, UFS_UTRIACR, 0);                // no interrupt aggregation
    W64uWrite (Ext, UFS_UTRLBA, Ext->UtrlPa.LowPart);
    W64uWrite (Ext, UFS_UTRLBAU, (ULONG)Ext->UtrlPa.HighPart);
    W64uWrite (Ext, UFS_UTRLRSR, 1);
    W64uWrite (Ext, UFS_IE, IS_UTRCS | IS_ERRORS);
    Ext->Busy    = 0;
    Ext->Running = TRUE;
    StorPortDebugPrint (0, "Woa64Ufs: started (CAP %x, VER %x, HCS %x)\n", Ext->Cap, W64uRead (Ext, UFS_VER), Hcs);
    return TRUE;
}

static
VOID
W64uComplete (
    _In_ PW64U_EXTENSION Ext,
    _In_ ULONG Slot
    )
{
    PSCSI_REQUEST_BLOCK  Srb = Ext->Srb[Slot];
    PUPIU_RESPONSE       Rsp = (PUPIU_RESPONSE)(Ext->Ucd[Slot] + UCD_RSP_OFFSET);
    ULONG                Ocs = Ext->Utrl[Slot].Ocs & 0xFF;
    ULONG                Residual;
    ULONG                SenseLength;

    Ext->Srb[Slot] = NULL;
    Ext->Busy &= ~(1u << Slot);
    if (Srb == NULL) {
        return;
    }

    if ((Ocs != OCS_SUCCESS) || (Rsp->TransactionType != UPIU_TYPE_RESPONSE) || (Rsp->Response != 0)) {
        StorPortDebugPrint (0, "Woa64Ufs: slot %u failed (OCS %x, UPIU %x, response %x)\n", Slot, Ocs,
                            Rsp->TransactionType, Rsp->Response);
        Srb->SrbStatus = SRB_STATUS_ERROR;
    } else if (Rsp->Status == SCSISTAT_GOOD) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Residual = W64uGetBe32 (Rsp->ResidualTransferCount);
        if ((Residual != 0) && (Residual <= Srb->DataTransferLength)) {
            Srb->DataTransferLength -= Residual;
            Srb->SrbStatus = SRB_STATUS_DATA_OVERRUN;   // an underrun, as Storport reports it
        }
    } else {
        Srb->ScsiStatus = Rsp->Status;
        Srb->SrbStatus  = SRB_STATUS_ERROR;
        SenseLength = ((ULONG)Rsp->SenseDataLength[0] << 8) | Rsp->SenseDataLength[1];
        if ((Rsp->Status == SCSISTAT_CHECK_CONDITION) && (SenseLength != 0) && (Srb->SenseInfoBuffer != NULL) &&
            (Srb->SenseInfoBufferLength != 0)) {
            if (SenseLength > sizeof (Rsp->SenseData)) {
                SenseLength = sizeof (Rsp->SenseData);
            }

            if (SenseLength > Srb->SenseInfoBufferLength) {
                SenseLength = Srb->SenseInfoBufferLength;
            }

            StorPortCopyMemory (Srb->SenseInfoBuffer, Rsp->SenseData, SenseLength);
            Srb->SenseInfoBufferLength = (UCHAR)SenseLength;
            Srb->SrbStatus |= SRB_STATUS_AUTOSENSE_VALID;
        }
    }

    StorPortNotification (RequestComplete, Ext, Srb);
}

static
BOOLEAN
W64uExecuteScsi (
    _In_ PW64U_EXTENSION Ext,
    _In_ PSCSI_REQUEST_BLOCK Srb
    )
{
    PSTOR_SCATTER_GATHER_LIST  Sgl = NULL;
    PUPIU_COMMAND              Cmd;
    PPRDT_ENTRY                Prdt;
    PUTRD                      Utrd;
    ULONG                      Slot;
    ULONG                      Entries = 0;
    ULONG                      Index;
    ULONG                      Direction = UTRD_DD_NONE;
    UCHAR                      Flags = 0;
    STOR_LOCK_HANDLE           Lock;

    if ((Srb->PathId != 0) || (Srb->TargetId != 0) || (Srb->Lun >= W64U_LUNS)) {
        Srb->SrbStatus = SRB_STATUS_NO_DEVICE;
        StorPortNotification (RequestComplete, Ext, Srb);
        return TRUE;
    }

    if ((Srb->CdbLength > 16) || (Srb->DataTransferLength > W64U_MAX_TRANSFER)) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        StorPortNotification (RequestComplete, Ext, Srb);
        return TRUE;
    }

    StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        if ((Ext->Busy & (1u << Slot)) == 0) {
            break;
        }
    }

    if (!Ext->Running || (Slot == W64U_SLOTS)) {
        StorPortReleaseSpinLock (Ext, &Lock);
        Srb->SrbStatus = SRB_STATUS_BUSY;
        StorPortNotification (RequestComplete, Ext, Srb);
        return TRUE;
    }

    Ext->Busy |= 1u << Slot;
    Ext->Srb[Slot] = Srb;
    StorPortReleaseSpinLock (Ext, &Lock);

    // the command UPIU
    RtlZeroMemory (Ext->Ucd[Slot], UCD_PRDT_OFFSET);
    if (Srb->DataTransferLength != 0) {
        if (Srb->SrbFlags & SRB_FLAGS_DATA_IN) {
            Direction = UTRD_DD_READ;
            Flags     = UPIU_FLAG_READ;
        } else if (Srb->SrbFlags & SRB_FLAGS_DATA_OUT) {
            Direction = UTRD_DD_WRITE;
            Flags     = UPIU_FLAG_WRITE;
        }
    }

    Cmd = (PUPIU_COMMAND)(Ext->Ucd[Slot] + UCD_CMD_OFFSET);
    Cmd->TransactionType = UPIU_TYPE_COMMAND;
    Cmd->Flags           = Flags;
    Cmd->Lun             = Srb->Lun;
    Cmd->TaskTag         = (UCHAR)Slot;
    W64uPutBe32 (Cmd->ExpectedDataTransferLength, (Direction == UTRD_DD_NONE) ? 0 : Srb->DataTransferLength);
    StorPortCopyMemory (Cmd->Cdb, Srb->Cdb, Srb->CdbLength);

    // the PRDT: each scatter/gather element cut at 4 KiB boundaries
    if (Direction != UTRD_DD_NONE) {
        Sgl  = StorPortGetScatterGatherList (Ext, Srb);
        Prdt = (PPRDT_ENTRY)(Ext->Ucd[Slot] + UCD_PRDT_OFFSET);
        for (Index = 0; (Sgl != NULL) && (Index < Sgl->NumberOfElements); Index++) {
            ULONG64  Address = (ULONG64)Sgl->List[Index].PhysicalAddress.QuadPart;
            ULONG    Left    = Sgl->List[Index].Length;

            while (Left != 0) {
                // at most 4 KiB, and never across a 4 KiB boundary
                ULONG  Piece = PRDT_ENTRY_MAX_BYTES - (ULONG)(Address & (PRDT_ENTRY_MAX_BYTES - 1));

                if (Piece > Left) {
                    Piece = Left;
                }

                if (Entries == W64U_PRDT_MAX) {
                    Sgl = NULL;
                    break;
                }

                Prdt[Entries].Dba      = (ULONG)Address;
                Prdt[Entries].DbaU     = (ULONG)(Address >> 32);
                Prdt[Entries].Reserved = 0;
                Prdt[Entries].Dbc      = Piece - 1;
                Entries++;
                Address += Piece;
                Left    -= Piece;
            }
        }

        if (Sgl == NULL) {
            StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
            Ext->Busy &= ~(1u << Slot);
            Ext->Srb[Slot] = NULL;
            StorPortReleaseSpinLock (Ext, &Lock);
            Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
            StorPortNotification (RequestComplete, Ext, Srb);
            return TRUE;
        }
    }

    // the transfer request descriptor
    Utrd = &Ext->Utrl[Slot];
    Utrd->Dw0        = UTRD_CT_UFS | Direction | UTRD_INTERRUPT;
    Utrd->Dunl       = 0;
    Utrd->Ocs        = OCS_INVALID;
    Utrd->Dunu       = 0;
    Utrd->UcdBa      = Ext->UcdPa[Slot].LowPart;
    Utrd->UcdBaU     = (ULONG)Ext->UcdPa[Slot].HighPart;
    Utrd->RespLength = (USHORT)((UCD_PRDT_OFFSET - UCD_RSP_OFFSET) / 4);   // 512 bytes, as Linux: less fails (OCS 4)
    Utrd->RespOffset = (USHORT)(UCD_RSP_OFFSET / 4);
    Utrd->PrdtLength = (USHORT)Entries;
    Utrd->PrdtOffset = (USHORT)(UCD_PRDT_OFFSET / 4);

    // the slot carries a SCSI command (Samsung's nexus type), then the doorbell
    StorPortAcquireSpinLock (Ext, InterruptLock, NULL, &Lock);
    W64uWrite (Ext, VS_UTRL_NEXUS_TYPE, W64uRead (Ext, VS_UTRL_NEXUS_TYPE) | (1u << Slot));
    W64uBarrier ();
    W64uWrite (Ext, UFS_UTRLDBR, 1u << Slot);
    StorPortReleaseSpinLock (Ext, &Lock);
    return TRUE;
}

//
// Storport callbacks
//
static
ULONG
W64uFindAdapter (
    _In_ PVOID DeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _In_ PBOOLEAN Reserved3
    )
{
    PW64U_EXTENSION  Ext = (PW64U_EXTENSION)DeviceExtension;
    PACCESS_RANGE    Range = &(*ConfigInfo->AccessRanges)[0];
    PUCHAR           Uncached;
    PHYSICAL_ADDRESS Pa;
    ULONG            Length;
    ULONG            Slot;

    UNREFERENCED_PARAMETER (HwContext);
    UNREFERENCED_PARAMETER (BusInformation);
    UNREFERENCED_PARAMETER (ArgumentString);
    UNREFERENCED_PARAMETER (Reserved3);

    if ((ConfigInfo->NumberOfAccessRanges < 1) || (Range->RangeLength < 0x2000)) {
        return SP_RETURN_NOT_FOUND;                 // the vendor HCI block (+0x1100) must be in the range too
    }

    Ext->Hci = (PUCHAR)StorPortGetDeviceBase (Ext, ConfigInfo->AdapterInterfaceType, ConfigInfo->SystemIoBusNumber,
                                              Range->RangeStart, Range->RangeLength, FALSE);
    if (Ext->Hci == NULL) {
        return SP_RETURN_ERROR;
    }

    Ext->Cap = W64uRead (Ext, UFS_CAP);

    ConfigInfo->MaximumTransferLength       = W64U_MAX_TRANSFER;
    ConfigInfo->NumberOfPhysicalBreaks      = W64U_MAX_TRANSFER / PAGE_SIZE;
    ConfigInfo->AlignmentMask               = 0x3;
    ConfigInfo->ScatterGather               = TRUE;
    ConfigInfo->Master                      = TRUE;
    ConfigInfo->CachesData                  = FALSE;
    ConfigInfo->NumberOfBuses               = 1;
    ConfigInfo->MaximumNumberOfTargets      = 1;
    ConfigInfo->MaximumNumberOfLogicalUnits = W64U_LUNS;
    ConfigInfo->InitiatorBusId[0]           = 1;
    ConfigInfo->SynchronizationModel        = StorSynchronizeFullDuplex;
    ConfigInfo->MapBuffers                  = STOR_MAP_NON_READ_WRITE_BUFFERS;
    ConfigInfo->Dma64BitAddresses           = (Ext->Cap & CAP_64AS) ? SCSI_DMA64_MINIPORT_SUPPORTED : 0;

    // the request list and one command descriptor per slot, in uncached memory
    Uncached = (PUCHAR)StorPortGetUncachedExtension (Ext, ConfigInfo, UTRL_SIZE + W64U_SLOTS * UCD_SIZE);
    if (Uncached == NULL) {
        return SP_RETURN_ERROR;
    }

    RtlZeroMemory (Uncached, UTRL_SIZE + W64U_SLOTS * UCD_SIZE);
    Ext->Utrl   = (PUTRD)Uncached;
    Ext->UtrlPa = StorPortGetPhysicalAddress (Ext, NULL, Uncached, &Length);
    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        Ext->Ucd[Slot]   = Uncached + UTRL_SIZE + Slot * UCD_SIZE;
        Pa               = StorPortGetPhysicalAddress (Ext, NULL, Ext->Ucd[Slot], &Length);
        Ext->UcdPa[Slot] = Pa;
    }

    return SP_RETURN_FOUND;
}

static
BOOLEAN
W64uInitialize (
    _In_ PVOID DeviceExtension
    )
{
    return W64uStartController ((PW64U_EXTENSION)DeviceExtension);
}

static
BOOLEAN
W64uStartIo (
    _In_ PVOID DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb
    )
{
    PW64U_EXTENSION  Ext = (PW64U_EXTENSION)DeviceExtension;

    switch (Srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        return W64uExecuteScsi (Ext, Srb);

    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;

    default:
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        break;
    }

    StorPortNotification (RequestComplete, Ext, Srb);
    return TRUE;
}

static
BOOLEAN
W64uInterrupt (
    _In_ PVOID DeviceExtension
    )
{
    PW64U_EXTENSION  Ext = (PW64U_EXTENSION)DeviceExtension;
    ULONG            Is  = W64uRead (Ext, UFS_IS);
    ULONG            Done;
    ULONG            Slot;

    if (Is == 0) {
        return FALSE;
    }

    W64uWrite (Ext, UFS_IS, Is);
    if (Is & IS_ERRORS) {
        StorPortDebugPrint (0, "Woa64Ufs: error interrupt (IS %x, UECPA %x, UECDL %x, UECN %x, UECT %x)\n", Is,
                            W64uRead (Ext, UFS_UECPA), W64uRead (Ext, UFS_UECDL), W64uRead (Ext, UFS_UECN),
                            W64uRead (Ext, UFS_UECT));
    }

    // a slot whose doorbell bit the host cleared has completed
    Done = Ext->Busy & ~W64uRead (Ext, UFS_UTRLDBR);
    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        if (Done & (1u << Slot)) {
            W64uComplete (Ext, Slot);
        }
    }

    return TRUE;
}

static
BOOLEAN
W64uResetBus (
    _In_ PVOID DeviceExtension,
    _In_ ULONG PathId
    )
{
    PW64U_EXTENSION  Ext = (PW64U_EXTENSION)DeviceExtension;
    ULONG            Slot;

    W64uWrite (Ext, UFS_UTRLCLR, ~Ext->Busy);       // a 0 bit clears that slot
    for (Slot = 0; Slot < W64U_SLOTS; Slot++) {
        Ext->Srb[Slot] = NULL;
    }

    Ext->Busy = 0;
    StorPortCompleteRequest (Ext, (UCHAR)PathId, SP_UNTAGGED, SP_UNTAGGED, SRB_STATUS_BUS_RESET);
    return TRUE;
}

static
SCSI_ADAPTER_CONTROL_STATUS
W64uAdapterControl (
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters
    )
{
    PW64U_EXTENSION                  Ext = (PW64U_EXTENSION)DeviceExtension;
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST List;

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes:
        List = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (List->MaxControlType > ScsiQuerySupportedControlTypes) {
            List->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        }

        if (List->MaxControlType > ScsiStopAdapter) {
            List->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }

        if (List->MaxControlType > ScsiRestartAdapter) {
            List->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }

        return ScsiAdapterControlSuccess;

    case ScsiStopAdapter:
        W64uWrite (Ext, UFS_IE, 0);
        Ext->Running = FALSE;
        return ScsiAdapterControlSuccess;

    case ScsiRestartAdapter:
        return W64uStartController (Ext) ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;

    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

ULONG
DriverEntry (
    _In_ PVOID DriverObject,
    _In_ PVOID RegistryPath
    )
{
    HW_INITIALIZATION_DATA  Init;

    RtlZeroMemory (&Init, sizeof (Init));
    Init.HwInitializationDataSize = sizeof (HW_INITIALIZATION_DATA);
    Init.AdapterInterfaceType     = Internal;
#pragma warning(suppress: 4152)            // the field is a PVOID (physical or virtual miniport)
    Init.HwFindAdapter            = W64uFindAdapter;
    Init.HwInitialize             = W64uInitialize;
    Init.HwStartIo                = W64uStartIo;
    Init.HwInterrupt              = W64uInterrupt;
    Init.HwResetBus               = W64uResetBus;
    Init.HwAdapterControl         = W64uAdapterControl;
    Init.DeviceExtensionSize      = sizeof (W64U_EXTENSION);
    Init.NumberOfAccessRanges     = 1;
    Init.MapBuffers               = STOR_MAP_NON_READ_WRITE_BUFFERS;
    Init.NeedPhysicalAddresses    = TRUE;
    Init.TaggedQueuing            = TRUE;
    Init.AutoRequestSense         = TRUE;
    Init.MultipleRequestPerLu     = TRUE;

    return StorPortInitialize (DriverObject, RegistryPath, &Init, NULL);
}
