/*
 * Woa64Ext4: a read-only ext4 file system driver for Windows 10 Mobile on the Pixel 8a (akita). Any process can read
 * ext4 volumes through it: on this phone Android's partitions, as Woa64AndroidVol presents them (vendor, system,
 * product, the modem's image, ...). The Windows side of it is the shared core (Woa64FsCommon/w64fs.c); this file is
 * the ext4 reader.
 *
 * What it reads: 1, 2 and 4 KiB blocks; 32- and 64-bit group descriptors; files and directories mapped by extent
 * trees (what mke2fs makes for Android's images), holes and unwritten extents as zeros; fast symbolic links (in the
 * inode) and slow ones (in an extent). Directories are read linearly (an htree's index blocks look like empty
 * entries to a linear reader, so hashed directories read too). Not read: the old indirect block maps, inline data,
 * meta_bg layouts (the volume is refused), and encrypted names or contents (read as they are on disk). Nothing is
 * written; the journal is not replayed (a volume Android did not unmount cleanly reads as its last checkpoint left it,
 * which for Android's read-only images is the whole of it).
 *
 * Every number read from the disk is checked before it is used; loops are bounded.
 *
 * Parameters\MonitorTrace = 1: mounts and failed opens are traced to the EL2 bring-up monitor (HVC #0x415A). Never
 * set it without that monitor.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "..\Woa64FsCommon\w64fs.h"

#define EXT4_MAGIC              0xef53u
#define EXT4_EXTENT_MAGIC       0xf30au
#define EXT4_ROOT_INODE         2u
#define INCOMPAT_FILETYPE       0x0002u
#define INCOMPAT_META_BG        0x0010u
#define INCOMPAT_64BIT          0x0080u
#define FLAG_EXTENTS            0x00080000u
#define FLAG_INLINE             0x10000000u
#define MODE_MASK               0xf000u
#define MODE_DIR                0x4000u
#define MODE_FILE               0x8000u
#define MODE_LINK               0xa000u
#define INODE_BYTES             160u
#define MAX_BLOCK               4096u
#define MAX_DEPTH               5u
#define DIR_BLOCKS_MOST         (1u << 20)

typedef struct _E4 {
    W64FS_READ_FN Rd;
    void    *Ctx;
    ULONG64 PartBytes, Blocks, FreeBlocks;
    ULONG   BlockSize, InodesPerGroup, InodeSize, DescSize, FirstDataBlock, Incompat;
    ULONG64 Groups;
    /* the last group descriptor's inode table, and the last block of an inode table read */
    ULONG64 GdGroup, GdTable, ItBlock;
    UCHAR   ItData[MAX_BLOCK];
    UCHAR   Tree[MAX_DEPTH + 1][MAX_BLOCK];     /* extent tree nodes on the way down */
    UCHAR   DirBlock[MAX_BLOCK];
} E4;

/* what the core keeps of an inode (W64FS_STAT.Private) */
typedef struct _E4_PRIVATE {
    ULONG   Flags;
    UCHAR   Block[60];                          /* i_block: the extent tree's root, or a short link's target */
} E4_PRIVATE;

C_ASSERT(sizeof(E4_PRIVATE) <= sizeof(((W64FS_STAT *)0)->Private));

static ULONG Le16(const UCHAR *p) { return (ULONG)p[0] | ((ULONG)p[1] << 8); }
static ULONG Le32(const UCHAR *p) { return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24); }

static NTSTATUS Rd(E4 *F, ULONG64 Offset, void *Buffer, ULONG Length)
{
    if (Offset > F->PartBytes || Length > F->PartBytes - Offset) {
        return STATUS_FILE_CORRUPT_ERROR;
    }
    return F->Rd(F->Ctx, Offset, Buffer, Length) == 0 ? STATUS_SUCCESS : STATUS_DEVICE_DATA_ERROR;
}

static NTSTATUS E4Mount(void *State, W64FS_READ_FN Read, void *ReadCtx, ULONG64 VolumeBytes, W64FS_VOLINFO *Info)
{
    E4 *F = (E4 *)State;
    UCHAR *Sb = F->DirBlock;
    ULONG LogBlock, i;
    NTSTATUS Status;

    F->Rd = Read;
    F->Ctx = ReadCtx;
    F->PartBytes = VolumeBytes;
    F->GdGroup = F->ItBlock = ~0ULL;
    Status = Rd(F, 1024, Sb, 1024);
    if (!NT_SUCCESS(Status) || Le16(Sb + 56) != EXT4_MAGIC) {
        return STATUS_UNRECOGNIZED_VOLUME;
    }
    LogBlock = Le32(Sb + 24);
    F->Incompat = Le32(Sb + 96);
    if (LogBlock > 2 || (F->Incompat & INCOMPAT_META_BG) != 0) {
        return STATUS_UNRECOGNIZED_VOLUME;      /* blocks over 4 KiB, meta_bg: not read here */
    }
    F->BlockSize = 1024u << LogBlock;
    F->FirstDataBlock = Le32(Sb + 20);
    F->InodesPerGroup = Le32(Sb + 40);
    F->InodeSize = Le32(Sb + 76) >= 1 ? Le16(Sb + 88) : 128;
    F->DescSize = ((F->Incompat & INCOMPAT_64BIT) != 0 && Le16(Sb + 254) >= 64) ? Le16(Sb + 254) : 32;
    F->Blocks = Le32(Sb + 4) | ((F->Incompat & INCOMPAT_64BIT) != 0 ? (ULONG64)Le32(Sb + 0x150) << 32 : 0);
    F->FreeBlocks = Le32(Sb + 12) | ((F->Incompat & INCOMPAT_64BIT) != 0 ? (ULONG64)Le32(Sb + 0x158) << 32 : 0);
    if (F->InodesPerGroup == 0 || F->InodeSize < 128 || F->InodeSize > F->BlockSize || F->DescSize > 1024 ||
        (F->DescSize & (F->DescSize - 1)) != 0 || F->Blocks == 0 || F->Blocks > F->PartBytes / F->BlockSize ||
        F->FirstDataBlock > 1 || Le32(Sb + 32) == 0) {
        return STATUS_UNRECOGNIZED_VOLUME;
    }
    F->Groups = (F->Blocks - F->FirstDataBlock + Le32(Sb + 32) - 1) / Le32(Sb + 32);
    Info->TotalBytes = F->Blocks * F->BlockSize;
    Info->FreeBytes = 0;                        /* read only: nothing to write into */
    Info->BlockSize = F->BlockSize;
    Info->Serial = Le32(Sb + 0x68);             /* the UUID's first four bytes */
    for (i = 0; i < 16 && Sb[0x78 + i] >= 0x20 && Sb[0x78 + i] < 0x7f; i++) {
        Info->Label[i] = (WCHAR)Sb[0x78 + i];
    }
    Info->Label[i] = 0;
    return STATUS_SUCCESS;
}

static ULONG64 E4Root(void *State)
{
    UNREFERENCED_PARAMETER(State);
    return EXT4_ROOT_INODE;
}

/* inode Number -> its first INODE_BYTES bytes */
static NTSTATUS InodeRead(E4 *F, ULONG64 Number, UCHAR *Out)
{
    ULONG64 Group, Index, At, Block;
    NTSTATUS Status;
    ULONG Within;

    if (Number == 0 || Number > (ULONG64)F->InodesPerGroup * F->Groups) {
        return STATUS_FILE_CORRUPT_ERROR;
    }
    Group = (Number - 1) / F->InodesPerGroup;
    Index = (Number - 1) % F->InodesPerGroup;
    if (Group != F->GdGroup) {
        UCHAR Desc[64];

        RtlZeroMemory(Desc, sizeof(Desc));
        Status = Rd(F, (ULONG64)(F->FirstDataBlock + 1) * F->BlockSize + Group * F->DescSize, Desc,
                    F->DescSize > 64 ? 64 : F->DescSize);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        F->GdTable = Le32(Desc + 8) | (F->DescSize >= 64 ? (ULONG64)Le32(Desc + 0x28) << 32 : 0);
        F->GdGroup = Group;
    }
    if (F->GdTable == 0 || F->GdTable >= F->Blocks) {
        F->GdGroup = ~0ULL;
        return STATUS_FILE_CORRUPT_ERROR;
    }
    At = F->GdTable * F->BlockSize + Index * F->InodeSize;
    Block = At / F->BlockSize;
    Within = (ULONG)(At % F->BlockSize);
    if (Block != F->ItBlock) {
        F->ItBlock = ~0ULL;
        Status = Rd(F, Block * F->BlockSize, F->ItData, F->BlockSize);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        F->ItBlock = Block;
    }
    RtlZeroMemory(Out, INODE_BYTES);
    RtlCopyMemory(Out, F->ItData + Within, min(F->InodeSize, INODE_BYTES));
    return STATUS_SUCCESS;
}

static NTSTATUS E4Stat(void *State, ULONG64 Ino, W64FS_STAT *St)
{
    E4 *F = (E4 *)State;
    E4_PRIVATE *P = (E4_PRIVATE *)St->Private;
    UCHAR In[INODE_BYTES];
    NTSTATUS Status = InodeRead(F, Ino, In);
    ULONG Mode;

    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Mode = Le16(In);
    if (Mode == 0 || Le16(In + 0x1a) == 0) {
        return STATUS_FILE_CORRUPT_ERROR;       /* a free inode */
    }
    RtlZeroMemory(St, sizeof(*St));
    St->Ino = Ino;
    St->Mode = Mode;
    St->Type = (Mode & MODE_MASK) == MODE_DIR ? W64FS_TYPE_DIR : (Mode & MODE_MASK) == MODE_FILE ? W64FS_TYPE_FILE :
               (Mode & MODE_MASK) == MODE_LINK ? W64FS_TYPE_LINK : W64FS_TYPE_OTHER;
    St->Size = Le32(In + 4) | ((ULONG64)Le32(In + 0x6c) << 32);
    St->AtimeSec = (LONG)Le32(In + 0x08);
    St->CtimeSec = (LONG)Le32(In + 0x0c);
    St->MtimeSec = (LONG)Le32(In + 0x10);
    if (F->InodeSize > 128 && Le16(In + 0x80) >= 0x0c) {      /* i_extra_isize covers i_mtime_extra */
        ULONG Extra = Le32(In + 0x88);

        St->MtimeSec += (LONG64)(Extra & 3) << 32;
        St->MtimeNsec = Extra >> 2;
    }
    St->Links = Le16(In + 0x1a);
    P->Flags = Le32(In + 0x20);
    RtlCopyMemory(P->Block, In + 0x28, 60);
    return STATUS_SUCCESS;
}

/*
 * The file's logical block L: its disk block (*Phys, 0 for a hole) and how many blocks from L on are mapped the same
 * way (*Run: contiguous on the disk, or all a hole).
 */
static NTSTATUS MapBlock(E4 *F, const E4_PRIVATE *P, ULONG64 L, ULONG64 *Phys, ULONG64 *Run)
{
    const UCHAR *Node = P->Block;
    ULONG NodeBytes = 60, Level;

    for (Level = 0; Level <= MAX_DEPTH; Level++) {
        ULONG Entries, Depth, i, Pick = ~0u;

        if (Le16(Node) != EXT4_EXTENT_MAGIC) {
            return STATUS_FILE_CORRUPT_ERROR;
        }
        Entries = Le16(Node + 2);
        Depth = Le16(Node + 6);
        if (12 + Entries * 12 > NodeBytes || Depth > MAX_DEPTH - Level) {
            return STATUS_FILE_CORRUPT_ERROR;
        }
        for (i = 0; i < Entries && Le32(Node + 12 + i * 12) <= L; i++) {
            Pick = i;                           /* the last entry starting at or before L */
        }
        if (Depth == 0) {
            ULONG64 Next = i < Entries ? Le32(Node + 12 + i * 12) : 0x100000000ULL;

            if (Pick != ~0u) {
                const UCHAR *E = Node + 12 + Pick * 12;
                ULONG64 First = Le32(E), Start = ((ULONG64)Le16(E + 6) << 32) | Le32(E + 8);
                ULONG Len = Le16(E + 4);
                BOOLEAN Unwritten = Len > 32768;

                if (Unwritten) {
                    Len -= 32768;
                }
                if (L < First + Len) {
                    if (Start >= F->Blocks || Len > F->Blocks - Start) {
                        return STATUS_FILE_CORRUPT_ERROR;
                    }
                    *Phys = Unwritten ? 0 : Start + (L - First);
                    *Run = First + Len - L;
                    return STATUS_SUCCESS;
                }
            }
            *Phys = 0;                          /* a hole up to the next extent */
            *Run = Next > L ? Next - L : 1;
            return STATUS_SUCCESS;
        } else {
            const UCHAR *E = Node + 12 + (Pick != ~0u ? Pick : 0) * 12;
            ULONG64 Child = ((ULONG64)Le16(E + 8) << 32) | Le32(E + 4);
            NTSTATUS Status;

            if (Entries == 0 || Child == 0 || Child >= F->Blocks) {
                return STATUS_FILE_CORRUPT_ERROR;
            }
            Status = Rd(F, Child * F->BlockSize, F->Tree[Level + 1], F->BlockSize);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            Node = F->Tree[Level + 1];
            NodeBytes = F->BlockSize;
        }
    }
    return STATUS_FILE_CORRUPT_ERROR;
}

static NTSTATUS E4Read(void *State, const W64FS_STAT *St, ULONG64 Offset, void *Buffer, ULONG Length, ULONG *Done)
{
    E4 *F = (E4 *)State;
    const E4_PRIVATE *P = (const E4_PRIVATE *)St->Private;
    UCHAR *Dst = (UCHAR *)Buffer;

    *Done = 0;
    if (Offset >= St->Size) {
        return STATUS_SUCCESS;
    }
    if (Length > St->Size - Offset) {
        Length = (ULONG)(St->Size - Offset);
    }
    if (St->Type == W64FS_TYPE_LINK && St->Size < 60 && (P->Flags & (FLAG_EXTENTS | FLAG_INLINE)) == 0) {
        RtlCopyMemory(Dst, P->Block + Offset, Length);     /* a short link: its target is in the inode */
        *Done = Length;
        return STATUS_SUCCESS;
    }
    if ((P->Flags & FLAG_INLINE) != 0 || (P->Flags & FLAG_EXTENTS) == 0) {
        return STATUS_NOT_SUPPORTED;            /* inline data, indirect block maps */
    }
    while (Length != 0) {
        ULONG64 L = Offset / F->BlockSize, Phys, Run, Bytes;
        ULONG Within = (ULONG)(Offset % F->BlockSize);
        NTSTATUS Status = MapBlock(F, P, L, &Phys, &Run);

        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        Bytes = Run * F->BlockSize - Within;
        if (Bytes > Length) {
            Bytes = Length;
        }
        if (Phys == 0) {
            RtlZeroMemory(Dst, (SIZE_T)Bytes);
        } else {
            Status = Rd(F, Phys * F->BlockSize + Within, Dst, (ULONG)Bytes);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }
        Dst += Bytes;
        Offset += Bytes;
        Length -= (ULONG)Bytes;
        *Done += (ULONG)Bytes;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS E4ReadDir(void *State, const W64FS_STAT *Dir, W64FS_DIR_FN Fn, void *FnCtx)
{
    E4 *F = (E4 *)State;
    ULONG64 At;
    ULONG n = 0;

    if (Dir->Type != W64FS_TYPE_DIR) {
        return STATUS_NOT_A_DIRECTORY;
    }
    for (At = 0; At + F->BlockSize <= Dir->Size && n < DIR_BLOCKS_MOST; At += F->BlockSize, n++) {
        ULONG o = 0, Got = 0;
        NTSTATUS Status = E4Read(F, Dir, At, F->DirBlock, F->BlockSize, &Got);

        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        while (o + 8 <= F->BlockSize) {
            ULONG Ino = Le32(F->DirBlock + o), Record = Le16(F->DirBlock + o + 4), Len = F->DirBlock[o + 6];
            ULONG Ft = (F->Incompat & INCOMPAT_FILETYPE) != 0 ? F->DirBlock[o + 7] : 0, Type;

            if (Record < 8 || (Record & 3) != 0 || o + Record > F->BlockSize) {
                break;
            }
            if (Ino != 0 && Len != 0 && 8 + Len <= Record) {
                Type = Ft == 1 ? W64FS_TYPE_FILE : Ft == 2 ? W64FS_TYPE_DIR : Ft == 7 ? W64FS_TYPE_LINK :
                       Ft == 0 ? W64FS_TYPE_UNKNOWN : W64FS_TYPE_OTHER;
                if (Fn(FnCtx, F->DirBlock + o + 8, Len, Ino, Type) != 0) {
                    return STATUS_SUCCESS;
                }
            }
            o += Record;
        }
    }
    return STATUS_SUCCESS;
}

/* ---- the driver ---- */

extern void Woa64Ext4HvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);

static W64FS_OPS gExt4Ops = {
    L"ext4", L"\\Woa64Ext4", sizeof(E4), E4Mount, E4Root, E4Stat, E4ReadDir, E4Read, NULL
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
        gExt4Ops.Trace = Woa64Ext4HvcTrace;
    }
    return W64fsDriverEntry(DriverObject, RegistryPath, &gExt4Ops);
}
