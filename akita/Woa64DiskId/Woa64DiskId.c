/** @file
  Woa64DiskId: reports the Windows 10 Mobile disk id for the disk that holds MainOS.

  Windows 10 Mobile finds its own disk by a fixed GPT disk GUID, {AE420040-13DD-41F2-AE7F-0DC35854C8D7} (what an FFU
  writes): StorageSvc, for one, looks for EFIESP on "the disk with that id" and does not start without it. A phone
  that shares its UFS with another OS keeps that OS's GPT and disk GUID. This filter sits on top of every disk stack
  and, in the answers to IOCTL_DISK_GET_DRIVE_LAYOUT_EX of a GPT disk that has a partition named MainOS, replaces
  the disk GUID by the Windows one. The way back is covered too: an IOCTL_DISK_SET_DRIVE_LAYOUT_EX that carries the
  Windows id gets the disk's real one, so nothing writes the reported id to the disk. Nothing on the disk changes.

  A plain (non-PnP) boot-start service, so no class filter registration is touched: it attaches to each disk when its
  GUID_DEVINTERFACE_DISK interface arrives. Every other request is passed down untouched.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <ntddk.h>
#include <initguid.h>
#include <wdmguid.h>
#include <ntdddisk.h>
#include <ioevent.h>

// {AE420040-13DD-41F2-AE7F-0DC35854C8D7}
static const GUID  gWindowsDiskId = { 0xAE420040, 0x13DD, 0x41F2, { 0xAE, 0x7F, 0x0D, 0xC3, 0x58, 0x54, 0xC8, 0xD7 } };

#define DISKID_TAG  'dI6W'

typedef struct {
  PDEVICE_OBJECT    Lower;
  IO_REMOVE_LOCK    RemoveLock;
  GUID              RealId;       // the disk's own GPT disk GUID, once a layout with MainOS has been seen
  BOOLEAN           HaveRealId;
} DISKID_EXTENSION;

DRIVER_INITIALIZE                    DriverEntry;
DRIVER_DISPATCH                      Woa64DiskIdPass;
DRIVER_DISPATCH                      Woa64DiskIdControl;
DRIVER_DISPATCH                      Woa64DiskIdPnp;
DRIVER_DISPATCH                      Woa64DiskIdPower;
IO_COMPLETION_ROUTINE                Woa64DiskIdLayoutDone;
DRIVER_NOTIFICATION_CALLBACK_ROUTINE Woa64DiskIdArrival;

static PDRIVER_OBJECT  gDriver;
static PVOID           gNotification;

static BOOLEAN
HasMainOs (
  const DRIVE_LAYOUT_INFORMATION_EX  *Layout,
  ULONG_PTR                          Length
  )
{
  static const WCHAR  Name[] = L"MainOS";
  ULONG               Index;

  for (Index = 0; Index < Layout->PartitionCount; Index++) {
    const PARTITION_INFORMATION_EX  *Entry = &Layout->PartitionEntry[Index];

    if ((ULONG_PTR)((const UCHAR *)(Entry + 1) - (const UCHAR *)Layout) > Length) {
      break;
    }

    if ((Entry->PartitionStyle == PARTITION_STYLE_GPT) &&
        (RtlCompareMemory (Entry->Gpt.Name, Name, sizeof (Name)) == sizeof (Name))) {
      return TRUE;
    }
  }

  return FALSE;
}

NTSTATUS
Woa64DiskIdLayoutDone (
  PDEVICE_OBJECT  Device,
  PIRP            Irp,
  PVOID           Context
  )
{
  DISKID_EXTENSION             *Ext    = (DISKID_EXTENSION *)Device->DeviceExtension;
  DRIVE_LAYOUT_INFORMATION_EX  *Layout = (DRIVE_LAYOUT_INFORMATION_EX *)Irp->AssociatedIrp.SystemBuffer;

  UNREFERENCED_PARAMETER (Context);

  if (Irp->PendingReturned) {
    IoMarkIrpPending (Irp);
  }

  if (!NT_ERROR (Irp->IoStatus.Status) && (Layout != NULL) &&
      (Irp->IoStatus.Information >= (ULONG_PTR)FIELD_OFFSET (DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) &&
      (Layout->PartitionStyle == PARTITION_STYLE_GPT) &&
      (Ext->HaveRealId || HasMainOs (Layout, Irp->IoStatus.Information))) {
    if (!Ext->HaveRealId && !IsEqualGUID (&Layout->Gpt.DiskId, &gWindowsDiskId)) {
      Ext->RealId     = Layout->Gpt.DiskId;
      KeMemoryBarrier ();                                       // the id complete before other CPUs see the flag
      Ext->HaveRealId = TRUE;
    }

    if (Ext->HaveRealId && IsEqualGUID (&Layout->Gpt.DiskId, &Ext->RealId)) {
      Layout->Gpt.DiskId = gWindowsDiskId;
    }
  }

  IoReleaseRemoveLock (&Ext->RemoveLock, Irp);
  return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS
Fail (
  PIRP      Irp,
  NTSTATUS  Status
  )
{
  Irp->IoStatus.Status      = Status;
  Irp->IoStatus.Information = 0;
  IoCompleteRequest (Irp, IO_NO_INCREMENT);
  return Status;
}

NTSTATUS
Woa64DiskIdPass (
  PDEVICE_OBJECT  Device,
  PIRP            Irp
  )
{
  DISKID_EXTENSION  *Ext = (DISKID_EXTENSION *)Device->DeviceExtension;
  NTSTATUS          Status;

  Status = IoAcquireRemoveLock (&Ext->RemoveLock, Irp);
  if (!NT_SUCCESS (Status)) {
    return Fail (Irp, Status);
  }

  IoSkipCurrentIrpStackLocation (Irp);
  Status = IoCallDriver (Ext->Lower, Irp);
  IoReleaseRemoveLock (&Ext->RemoveLock, Irp);
  return Status;
}

NTSTATUS
Woa64DiskIdControl (
  PDEVICE_OBJECT  Device,
  PIRP            Irp
  )
{
  DISKID_EXTENSION    *Ext  = (DISKID_EXTENSION *)Device->DeviceExtension;
  PIO_STACK_LOCATION  Stack = IoGetCurrentIrpStackLocation (Irp);
  ULONG               Code  = Stack->Parameters.DeviceIoControl.IoControlCode;
  NTSTATUS            Status;

  if (Code == IOCTL_DISK_SET_DRIVE_LAYOUT_EX) {
    DRIVE_LAYOUT_INFORMATION_EX  *Layout = (DRIVE_LAYOUT_INFORMATION_EX *)Irp->AssociatedIrp.SystemBuffer;

    if (Ext->HaveRealId && (Layout != NULL) &&
        (Stack->Parameters.DeviceIoControl.InputBufferLength >=
         (ULONG)FIELD_OFFSET (DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) &&
        (Layout->PartitionStyle == PARTITION_STYLE_GPT) && IsEqualGUID (&Layout->Gpt.DiskId, &gWindowsDiskId)) {
      Layout->Gpt.DiskId = Ext->RealId;                        // never let the reported id reach the disk
    }
  }

  if (Code != IOCTL_DISK_GET_DRIVE_LAYOUT_EX) {
    return Woa64DiskIdPass (Device, Irp);
  }

  Status = IoAcquireRemoveLock (&Ext->RemoveLock, Irp);
  if (!NT_SUCCESS (Status)) {
    return Fail (Irp, Status);
  }

  IoCopyCurrentIrpStackLocationToNext (Irp);
  IoSetCompletionRoutine (Irp, Woa64DiskIdLayoutDone, NULL, TRUE, TRUE, TRUE);
  return IoCallDriver (Ext->Lower, Irp);                       // the completion routine releases the lock
}

NTSTATUS
Woa64DiskIdPower (
  PDEVICE_OBJECT  Device,
  PIRP            Irp
  )
{
  DISKID_EXTENSION  *Ext = (DISKID_EXTENSION *)Device->DeviceExtension;
  NTSTATUS          Status;

  Status = IoAcquireRemoveLock (&Ext->RemoveLock, Irp);
  if (!NT_SUCCESS (Status)) {
    PoStartNextPowerIrp (Irp);
    return Fail (Irp, Status);
  }

  PoStartNextPowerIrp (Irp);
  IoSkipCurrentIrpStackLocation (Irp);
  Status = PoCallDriver (Ext->Lower, Irp);
  IoReleaseRemoveLock (&Ext->RemoveLock, Irp);
  return Status;
}

NTSTATUS
Woa64DiskIdPnp (
  PDEVICE_OBJECT  Device,
  PIRP            Irp
  )
{
  DISKID_EXTENSION    *Ext  = (DISKID_EXTENSION *)Device->DeviceExtension;
  PIO_STACK_LOCATION  Stack = IoGetCurrentIrpStackLocation (Irp);
  PDEVICE_OBJECT      Lower = Ext->Lower;
  NTSTATUS            Status;

  if (Stack->MinorFunction != IRP_MN_REMOVE_DEVICE) {
    return Woa64DiskIdPass (Device, Irp);
  }

  Status = IoAcquireRemoveLock (&Ext->RemoveLock, Irp);
  if (!NT_SUCCESS (Status)) {
    return Fail (Irp, Status);
  }

  IoReleaseRemoveLockAndWait (&Ext->RemoveLock, Irp);
  IoSkipCurrentIrpStackLocation (Irp);
  Status = IoCallDriver (Lower, Irp);
  IoDetachDevice (Lower);
  IoDeleteDevice (Device);
  return Status;
}

// a disk's device interface arrived: put a filter device on top of its stack
NTSTATUS
Woa64DiskIdArrival (
  PVOID  NotificationStructure,
  PVOID  Context
  )
{
  DEVICE_INTERFACE_CHANGE_NOTIFICATION  *Change = (DEVICE_INTERFACE_CHANGE_NOTIFICATION *)NotificationStructure;
  PFILE_OBJECT                          File;
  PDEVICE_OBJECT                        Top;
  PDEVICE_OBJECT                        Filter;
  DISKID_EXTENSION                      *Ext;
  NTSTATUS                              Status;

  UNREFERENCED_PARAMETER (Context);

  if (!IsEqualGUID (&Change->Event, &GUID_DEVICE_INTERFACE_ARRIVAL)) {
    return STATUS_SUCCESS;
  }

  Status = IoGetDeviceObjectPointer (Change->SymbolicLinkName, FILE_READ_ATTRIBUTES, &File, &Top);
  if (!NT_SUCCESS (Status)) {
    return STATUS_SUCCESS;
  }

  if (Top->DriverObject != gDriver) {                         // not ours already
    Status = IoCreateDevice (gDriver, sizeof (DISKID_EXTENSION), NULL, Top->DeviceType,
                             Top->Characteristics & FILE_DEVICE_SECURE_OPEN, FALSE, &Filter);
    if (NT_SUCCESS (Status)) {
      Ext = (DISKID_EXTENSION *)Filter->DeviceExtension;
      RtlZeroMemory (Ext, sizeof (*Ext));
      IoInitializeRemoveLock (&Ext->RemoveLock, DISKID_TAG, 0, 0);
      Filter->Flags |= Top->Flags & (DO_DIRECT_IO | DO_BUFFERED_IO | DO_POWER_PAGABLE);
      Status         = IoAttachDeviceToDeviceStackSafe (Filter, Top, &Ext->Lower);
      if (NT_SUCCESS (Status)) {
        Filter->Flags &= ~DO_DEVICE_INITIALIZING;
      } else {
        IoDeleteDevice (Filter);
      }
    }
  }

  ObDereferenceObject (File);
  return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry (
  PDRIVER_OBJECT   DriverObject,
  PUNICODE_STRING  RegistryPath
  )
{
  ULONG  Index;

  UNREFERENCED_PARAMETER (RegistryPath);

  gDriver = DriverObject;
  for (Index = 0; Index <= IRP_MJ_MAXIMUM_FUNCTION; Index++) {
    DriverObject->MajorFunction[Index] = Woa64DiskIdPass;
  }

  DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = Woa64DiskIdControl;
  DriverObject->MajorFunction[IRP_MJ_PNP]            = Woa64DiskIdPnp;
  DriverObject->MajorFunction[IRP_MJ_POWER]          = Woa64DiskIdPower;

  return IoRegisterPlugPlayNotification (EventCategoryDeviceInterfaceChange,
                                         PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
                                         (PVOID)&GUID_DEVINTERFACE_DISK, DriverObject, Woa64DiskIdArrival, NULL,
                                         &gNotification);
}
