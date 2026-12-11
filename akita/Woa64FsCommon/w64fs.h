/*
 * w64fs: the shared core of the Woa64 read-only file system drivers (Woa64Ext4, Woa64F2fs). A driver supplies the
 * file system's reader as a table of operations (W64FS_OPS) and calls W64fsDriverEntry; the core is a whole
 * Windows file system driver around it: it registers as a disk file system, mounts the volumes the reader takes
 * (any disk device: Woa64AndroidVol's devices for Android's partitions on this phone), and answers create, read,
 * query information, directory listing and volume queries. Nothing is ever written: every request that would change
 * the volume ends in STATUS_MEDIA_WRITE_PROTECTED.
 *
 * Names: paths are UTF-16 in Windows and bytes (UTF-8) on the disk; a name is looked up as it is first, then
 * ignoring the case of ASCII letters. Symbolic links are followed while a path is resolved (a relative target from
 * its directory, an absolute one from the volume's root), at most 8 per open.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef W64FS_H
#define W64FS_H

#include <ntifs.h>

#define W64FS_TYPE_UNKNOWN  0
#define W64FS_TYPE_FILE     1
#define W64FS_TYPE_DIR      2
#define W64FS_TYPE_LINK     3
#define W64FS_TYPE_OTHER    4       /* devices, pipes, sockets: listed, not opened */

/* what the core knows of one file: the reader fills it in (Private: the reader's own, e.g. its extent root) */
typedef struct _W64FS_STAT {
    ULONG64 Ino;
    ULONG64 Size;
    LONG64  MtimeSec, CtimeSec, AtimeSec;   /* seconds since 1970 */
    ULONG   MtimeNsec;
    ULONG   Type;                           /* W64FS_TYPE_* */
    ULONG   Mode;                           /* the file's Unix mode */
    ULONG   Links;
    UCHAR   Private[96];
} W64FS_STAT;

/* the core's read of the volume: Length bytes at byte Offset (any alignment); 0 or a negative error */
typedef int (*W64FS_READ_FN)(void *Ctx, ULONG64 Offset, void *Buffer, ULONG Length);

/* called for each name of a directory (bytes, not ended); not 0: stop */
typedef int (*W64FS_DIR_FN)(void *Ctx, const UCHAR *Name, ULONG NameLen, ULONG64 Ino, ULONG Type);

typedef struct _W64FS_VOLINFO {
    ULONG64 TotalBytes, FreeBytes;
    ULONG   BlockSize;
    ULONG   Serial;
    WCHAR   Label[32];                      /* ended by a zero if shorter */
} W64FS_VOLINFO;

typedef struct _W64FS_OPS {
    PCWSTR  FsName;                         /* "ext4", FileFsAttributeInformation's name */
    PCWSTR  DeviceName;                     /* the file system's control device, "\\Woa64Ext4" */
    ULONG   StateBytes;                     /* the reader's state for one volume (non-paged) */
    /* the reader on a volume of VolumeBytes: STATUS_SUCCESS or STATUS_UNRECOGNIZED_VOLUME */
    NTSTATUS (*Mount)(void *State, W64FS_READ_FN Read, void *ReadCtx, ULONG64 VolumeBytes, W64FS_VOLINFO *Info);
    ULONG64  (*Root)(void *State);
    NTSTATUS (*Stat)(void *State, ULONG64 Ino, W64FS_STAT *St);
    /* every name of the directory Dir; STATUS_SUCCESS also when Fn stopped it */
    NTSTATUS (*ReadDir)(void *State, const W64FS_STAT *Dir, W64FS_DIR_FN Fn, void *FnCtx);
    /* up to Length bytes of the file at Offset (less at its end): *Done the bytes given */
    NTSTATUS (*Read)(void *State, const W64FS_STAT *St, ULONG64 Offset, void *Buffer, ULONG Length, ULONG *Done);
    /* bring-up traces (the driver's, NULL: none): mounts, and opens that failed */
    void (*Trace)(ULONG Tag, ULONG64 A, ULONG64 B);
} W64FS_OPS;

NTSTATUS W64fsDriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath, const W64FS_OPS *Ops);

#endif
