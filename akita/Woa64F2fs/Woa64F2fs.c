/*
 * Woa64F2fs: a read-only f2fs file system driver for Windows 10 Mobile on the Pixel 8a (akita). Any process can read
 * f2fs volumes through it: on this phone Android's own small f2fs partitions as Woa64AndroidVol presents them (efs,
 * efs_backup, persist, modem_userdata, metadata). The Windows side is the shared core (Woa64FsCommon/w64fs.c); the
 * f2fs reader is f2fs_ro.c (what it reads, and what not, is said there: no encrypted or compressed contents, no
 * zoned devices). Nothing is written, and no roll-forward recovery is done: a volume reads as its last checkpoint.
 *
 * Android's userdata is not one of these volumes: it is encrypted below the file system (metadata encryption), so
 * there is no f2fs to see on it without the key.
 *
 * Parameters\MonitorTrace = 1: mounts and failed opens are traced to the EL2 bring-up monitor (HVC #0x415A). Never
 * set it without that monitor.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "..\Woa64FsCommon\w64fs.h"
#include "f2fs_ro.h"

typedef struct _F2 {
    f2fs_ro       Fs;
    W64FS_READ_FN Rd;
    void          *Ctx;
} F2;

C_ASSERT(sizeof(f2fs_ro_file) <= sizeof(((W64FS_STAT *)0)->Private));

typedef struct _DIRCTX {
    W64FS_DIR_FN Fn;
    void         *FnCtx;
} DIRCTX;

static NTSTATUS StatusOf(int R)
{
    switch (R) {
    case F2E_IO:            return STATUS_DEVICE_DATA_ERROR;
    case F2E_NOENT:         return STATUS_OBJECT_NAME_NOT_FOUND;
    case F2E_NOTDIR:        return STATUS_NOT_A_DIRECTORY;
    case F2E_ISDIR:         return STATUS_FILE_IS_A_DIRECTORY;
    case F2E_ENCRYPTED:     return STATUS_ACCESS_DENIED;
    case F2E_COMPRESSED:
    case F2E_UNSUPPORTED:   return STATUS_NOT_SUPPORTED;
    case F2E_NAME:          return STATUS_OBJECT_NAME_INVALID;
    default:                return STATUS_FILE_CORRUPT_ERROR;
    }
}

/* f2fs_ro's "read a block" */
static int BlockRead(void *Ctx, f2u32 Block, void *Buffer)
{
    F2 *S = (F2 *)Ctx;

    return S->Rd(S->Ctx, (ULONG64)Block * F2FS_RO_BLOCK, Buffer, F2FS_RO_BLOCK);
}

static NTSTATUS F2Mount(void *State, W64FS_READ_FN Read, void *ReadCtx, ULONG64 VolumeBytes, W64FS_VOLINFO *Info)
{
    F2 *S = (F2 *)State;
    int R;

    S->Rd = Read;
    S->Ctx = ReadCtx;
    R = f2fs_ro_mount(&S->Fs, BlockRead, S, VolumeBytes / F2FS_RO_BLOCK);
    if (R != 0) {
        return STATUS_UNRECOGNIZED_VOLUME;
    }
    Info->TotalBytes = (ULONG64)S->Fs.end_blkaddr * F2FS_RO_BLOCK;
    Info->FreeBytes = 0;
    Info->BlockSize = F2FS_RO_BLOCK;
    Info->Serial = (ULONG)S->Fs.cp_ver;
    Info->Label[0] = 0;
    return STATUS_SUCCESS;
}

static ULONG64 F2Root(void *State)
{
    return ((F2 *)State)->Fs.root_ino;
}

static NTSTATUS F2Stat(void *State, ULONG64 Ino, W64FS_STAT *St)
{
    F2 *S = (F2 *)State;
    f2fs_ro_file File;
    int R;

    if (Ino == 0 || Ino > 0xffffffffULL) {
        return STATUS_FILE_CORRUPT_ERROR;
    }
    RtlZeroMemory(&File, sizeof(File));
    R = f2fs_ro_stat(&S->Fs, (f2u32)Ino, &File);
    if (R != 0) {
        return StatusOf(R);
    }
    RtlZeroMemory(St, sizeof(*St));
    St->Ino = Ino;
    St->Mode = File.mode;
    St->Type = (File.mode & 0xf000) == 0x4000 ? W64FS_TYPE_DIR : (File.mode & 0xf000) == 0x8000 ? W64FS_TYPE_FILE :
               (File.mode & 0xf000) == 0xa000 ? W64FS_TYPE_LINK : W64FS_TYPE_OTHER;
    St->Size = File.size;
    St->MtimeSec = St->CtimeSec = St->AtimeSec = (LONG64)File.mtime;
    St->MtimeNsec = File.mtime_nsec;
    St->Links = 1;
    RtlCopyMemory(St->Private, &File, sizeof(File));
    return STATUS_SUCCESS;
}

static int DirFn(void *Ctx, const f2u8 *Name, f2u32 NameLen, f2u32 Ino, f2u8 Type)
{
    DIRCTX *D = (DIRCTX *)Ctx;
    ULONG T = Type == 1 ? W64FS_TYPE_FILE : Type == 2 ? W64FS_TYPE_DIR : Type == 7 ? W64FS_TYPE_LINK :
              Type == 0 ? W64FS_TYPE_UNKNOWN : W64FS_TYPE_OTHER;

    return D->Fn(D->FnCtx, Name, NameLen, Ino, T);
}

static NTSTATUS F2ReadDir(void *State, const W64FS_STAT *Dir, W64FS_DIR_FN Fn, void *FnCtx)
{
    F2 *S = (F2 *)State;
    DIRCTX D;
    int R;

    D.Fn = Fn;
    D.FnCtx = FnCtx;
    R = f2fs_ro_readdir(&S->Fs, (f2u32)Dir->Ino, DirFn, &D);
    return R < 0 ? StatusOf(R) : STATUS_SUCCESS;
}

static NTSTATUS F2Read(void *State, const W64FS_STAT *St, ULONG64 Offset, void *Buffer, ULONG Length, ULONG *Done)
{
    F2 *S = (F2 *)State;
    f2fs_ro_file File;
    UCHAR *Dst = (UCHAR *)Buffer;

    *Done = 0;
    RtlCopyMemory(&File, St->Private, sizeof(File));
    while (Length != 0) {
        ULONG Chunk = min(Length, 0x40000000u);
        int R = f2fs_ro_read(&S->Fs, &File, Offset, Dst, Chunk);

        if (R < 0) {
            return StatusOf(R);
        }
        if (R == 0) {
            break;
        }
        *Done += (ULONG)R;
        Dst += R;
        Offset += (ULONG)R;
        Length -= (ULONG)R;
    }
    return STATUS_SUCCESS;
}

/* ---- the driver ---- */

extern void Woa64F2fsHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);

static W64FS_OPS gF2fsOps = {
    L"f2fs", L"\\Woa64F2fs", sizeof(F2), F2Mount, F2Root, F2Stat, F2ReadDir, F2Read, NULL
};

static ULONG ParameterOf(PUNICODE_STRING RegistryPath, PCWSTR Value)
{
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    KEY_VALUE_PARTIAL_INFORMATION *V = (KEY_VALUE_PARTIAL_INFORMATION *)Buffer;
    UNICODE_STRING Name, Sub;
    OBJECT_ATTRIBUTES Oa;
    HANDLE Service, Key;
    ULONG Result = 0, Got;

    InitializeObjectAttributes(&Oa, RegistryPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&Service, KEY_READ, &Oa))) {
        return 0;
    }
    RtlInitUnicodeString(&Sub, L"Parameters");
    InitializeObjectAttributes(&Oa, &Sub, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, Service, NULL);
    if (NT_SUCCESS(ZwOpenKey(&Key, KEY_READ, &Oa))) {
        RtlInitUnicodeString(&Name, Value);
        if (NT_SUCCESS(ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, V, sizeof(Buffer), &Got)) &&
            V->Type == REG_DWORD && V->DataLength == sizeof(ULONG)) {
            Result = *(ULONG *)V->Data;
        }
        ZwClose(Key);
    }
    ZwClose(Service);
    return Result;
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    if (ParameterOf(RegistryPath, L"MonitorTrace") == 1) {
        gF2fsOps.Trace = Woa64F2fsHvcTrace;
    }
    return W64fsDriverEntry(DriverObject, RegistryPath, &gF2fsOps);
}
