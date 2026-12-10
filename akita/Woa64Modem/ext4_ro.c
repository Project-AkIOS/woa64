/*
 * ext4_ro: see ext4_ro.h. Every offset and count read from the disk is checked before it is used; loops are bounded.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "ext4_ro.h"

#define EXT4_MAGIC              0xef53u
#define EXT4_EXTENT_MAGIC       0xf30au
#define EXT4_ROOT_INODE         2u
#define EXT4_INCOMPAT_64BIT     0x80u
#define EXT4_FLAG_EXTENTS       0x00080000u
#define EXT4_FLAG_INLINE        0x10000000u
#define EXT4_MODE_MASK          0xf000u
#define EXT4_MODE_DIR           0x4000u
#define EXT4_MODE_FILE          0x8000u
#define EXT4_MODE_LINK          0xa000u
#define INODE_BYTES             160u
#define PATH_MOST               256u
#define LINKS_MOST              4u
#define DIR_BLOCKS_MOST         65536u

static e4u32 Le16(const e4u8 *p) { return (e4u32)p[0] | ((e4u32)p[1] << 8); }
static e4u32 Le32(const e4u8 *p) { return (e4u32)p[0] | ((e4u32)p[1] << 8) | ((e4u32)p[2] << 16) | ((e4u32)p[3] << 24); }

static void Zero(void *d, e4u32 n) { e4u8 *p = (e4u8 *)d; while (n--) *p++ = 0; }
static void Copy(void *d, const void *s, e4u32 n) { e4u8 *p = (e4u8 *)d; const e4u8 *q = (const e4u8 *)s; while (n--) *p++ = *q++; }

static int Rd(ext4_ro_file *F, e4u64 Offset, void *Buffer, e4u32 Length)
{
    if (Offset > F->PartBytes || Length > F->PartBytes - Offset) {
        return E4E_CORRUPT;
    }
    return F->Read(F->Context, Offset, Buffer, Length) == 0 ? 0 : E4E_IO;
}

static int Mount(ext4_ro_file *F)
{
    e4u8 *Sb = F->Scratch[0];
    e4u32 LogBlock, Incompat;
    int R = Rd(F, 1024, Sb, 1024);

    if (R != 0) {
        return R;
    }
    if (Le16(Sb + 56) != EXT4_MAGIC) {
        return E4E_NOFS;
    }
    LogBlock = Le32(Sb + 24);
    if (LogBlock > 2) {                                 /* 1, 2 or 4 KiB */
        return E4E_UNSUPPORTED;
    }
    Incompat = Le32(Sb + 96);
    F->BlockSize = 1024u << LogBlock;
    F->FirstDataBlock = Le32(Sb + 20);
    F->InodesPerGroup = Le32(Sb + 40);
    F->InodeSize = Le32(Sb + 76) >= 1 ? Le16(Sb + 88) : 128;   /* (revision 0 has no field for it) */
    F->DescSize = ((Incompat & EXT4_INCOMPAT_64BIT) != 0 && Le16(Sb + 254) >= 64) ? Le16(Sb + 254) : 32;
    F->Blocks = Le32(Sb + 4) | (((Incompat & EXT4_INCOMPAT_64BIT) != 0) ? (e4u64)Le32(Sb + 0x150) << 32 : 0);
    if (F->InodesPerGroup == 0 || F->InodeSize < 128 || F->InodeSize > F->BlockSize || F->DescSize > 1024 ||
        F->Blocks == 0 || F->Blocks > F->PartBytes / F->BlockSize || F->FirstDataBlock > 1) {
        return E4E_CORRUPT;
    }
    return 0;
}

/* inode Number -> its first 160 bytes (mode, size, flags, i_block) */
static int Inode(ext4_ro_file *F, e4u32 Number, e4u8 *Out)
{
    e4u8 Desc[64];
    e4u32 Group, Index;
    e4u64 Table;
    int R;

    if (Number == 0) {
        return E4E_CORRUPT;
    }
    Group = (Number - 1) / F->InodesPerGroup;
    Index = (Number - 1) % F->InodesPerGroup;
    Zero(Desc, sizeof(Desc));
    R = Rd(F, (e4u64)(F->FirstDataBlock + 1) * F->BlockSize + (e4u64)Group * F->DescSize, Desc,
           F->DescSize > 64 ? 64 : F->DescSize);
    if (R != 0) {
        return R;
    }
    Table = Le32(Desc + 8) | (F->DescSize >= 64 ? (e4u64)Le32(Desc + 0x28) << 32 : 0);
    if (Table == 0 || Table >= F->Blocks) {
        return E4E_CORRUPT;
    }
    Zero(Out, INODE_BYTES);
    return Rd(F, Table * F->BlockSize + (e4u64)Index * F->InodeSize, Out,
              F->InodeSize < INODE_BYTES ? F->InodeSize : INODE_BYTES);
}

/* the extents under one node (60 bytes of the inode, or a block), appended in the file's order */
static int Extents(ext4_ro_file *F, const e4u8 *Node, e4u32 NodeBytes, e4u32 Level)
{
    e4u32 Entries, Depth, i;

    if (Level > EXT4_RO_MAX_DEPTH || Le16(Node) != EXT4_EXTENT_MAGIC) {
        return E4E_CORRUPT;
    }
    Entries = Le16(Node + 2);
    Depth = Le16(Node + 6);
    if (12 + Entries * 12 > NodeBytes) {
        return E4E_CORRUPT;
    }
    for (i = 0; i < Entries; i++) {
        const e4u8 *E = Node + 12 + i * 12;

        if (Depth == 0) {
            e4u32 Blocks = Le16(E + 4);
            ext4_ro_extent *X;

            if (Blocks > 32768 || F->ExtentCount == EXT4_RO_MAX_EXTENTS) {   /* unwritten extents: not in firmware */
                return E4E_UNSUPPORTED;
            }
            X = &F->Extents[F->ExtentCount];
            X->FileBlock = Le32(E);
            X->DiskBlock = ((e4u64)Le16(E + 6) << 32) | Le32(E + 8);
            X->Blocks = Blocks;
            if (X->DiskBlock >= F->Blocks || Blocks > F->Blocks - X->DiskBlock) {
                return E4E_CORRUPT;
            }
            F->ExtentCount++;
        } else {
            e4u64 Child = ((e4u64)Le16(E + 8) << 32) | Le32(E + 4);
            e4u8 *Block = F->Scratch[Level + 1];
            int R;

            if (Child >= F->Blocks) {
                return E4E_CORRUPT;
            }
            R = Rd(F, Child * F->BlockSize, Block, F->BlockSize);
            if (R == 0) {
                R = Extents(F, Block, F->BlockSize, Level + 1);
            }
            if (R != 0) {
                return R;
            }
        }
    }
    return 0;
}

static int FileOf(ext4_ro_file *F, const e4u8 *In)
{
    e4u32 Flags = Le32(In + 0x20);

    F->Size = Le32(In + 4) | ((e4u64)Le32(In + 0x6c) << 32);
    F->ExtentCount = 0;
    if ((Flags & EXT4_FLAG_EXTENTS) == 0 || (Flags & EXT4_FLAG_INLINE) != 0) {
        return E4E_UNSUPPORTED;                         /* block maps and inline data: not what mke2fs makes here */
    }
    return Extents(F, In + 0x28, 60, 0);
}

int ext4_ro_pread(ext4_ro_file *F, e4u64 Offset, void *Buffer, e4u32 Length)
{
    e4u8 *Dst = (e4u8 *)Buffer;

    if (Offset > F->Size || Length > F->Size - Offset) {
        return E4E_RANGE;
    }
    while (Length != 0) {
        e4u64 Block = Offset / F->BlockSize, Within = Offset % F->BlockSize, Chunk = F->BlockSize - Within;
        const ext4_ro_extent *Found = 0;
        e4u32 i;

        for (i = 0; i < F->ExtentCount; i++) {
            if (Block >= F->Extents[i].FileBlock && Block < F->Extents[i].FileBlock + F->Extents[i].Blocks) {
                Found = &F->Extents[i];
                break;
            }
        }
        if (Found != 0) {                               /* as much of the run as is asked for, in one read */
            Chunk = (Found->FileBlock + Found->Blocks - Block) * F->BlockSize - Within;
        }
        if (Chunk > Length) {
            Chunk = Length;
        }
        if (Found == 0) {
            Zero(Dst, (e4u32)Chunk);
        } else {
            int R = Rd(F, (Found->DiskBlock + (Block - Found->FileBlock)) * F->BlockSize + Within, Dst, (e4u32)Chunk);

            if (R != 0) {
                return R;
            }
        }
        Offset += Chunk;
        Dst += Chunk;
        Length -= (e4u32)Chunk;
    }
    return 0;
}

/* a name in a directory: its inode number, 0 if not there (the directory's extents use F's list for the while) */
static e4u32 Lookup(ext4_ro_file *F, const e4u8 *Dir, const char *Name, e4u32 NameLen, int *Error)
{
    e4u8 *Block = F->Scratch[0];
    e4u64 At;
    e4u32 n = 0;

    *Error = FileOf(F, Dir);
    if (*Error != 0) {
        return 0;
    }
    for (At = 0; At + F->BlockSize <= F->Size && n < DIR_BLOCKS_MOST; At += F->BlockSize, n++) {
        e4u32 o = 0;

        *Error = ext4_ro_pread(F, At, Block, F->BlockSize);
        if (*Error != 0) {
            return 0;
        }
        while (o + 8 <= F->BlockSize) {
            e4u32 Ino = Le32(Block + o), Record = Le16(Block + o + 4), Len = Block[o + 6], k;

            if (Record < 8 || o + Record > F->BlockSize) {
                break;
            }
            if (Ino != 0 && Len == NameLen && o + 8 + Len <= F->BlockSize) {
                for (k = 0; k < Len && Block[o + 8 + k] == (e4u8)Name[k]; k++) {
                }
                if (k == Len) {
                    return Ino;
                }
            }
            o += Record;
        }
    }
    *Error = E4E_NOENT;
    return 0;
}

int ext4_ro_open(ext4_ro_file *F, ext4_ro_read_fn Read, void *Context, e4u64 PartBytes, const char *Path)
{
    e4u8 In[INODE_BYTES], Parent[INODE_BYTES];
    char Rest[PATH_MOST], Joined[PATH_MOST];
    e4u32 Links = 0, Steps = 0, Len, i;
    char *p;
    int R;

    Zero(F, (e4u32)((e4u8 *)&F->Extents - (e4u8 *)F));
    F->Read = Read;
    F->Context = Context;
    F->PartBytes = PartBytes;
    for (Len = 0; Path[Len] != 0; Len++) {
        if (Len + 1 >= PATH_MOST) {
            return E4E_NAME;
        }
    }
    Copy(Rest, Path, Len + 1);
    R = Mount(F);
    if (R == 0) {
        R = Inode(F, EXT4_ROOT_INODE, In);
    }
    if (R != 0) {
        return R;
    }
    for (p = Rest; *p != 0 && Steps < 64; Steps++) {
        char *End = p;
        e4u32 Number;

        while (*End != 0 && *End != '/') {
            End++;
        }
        Len = (e4u32)(End - p);
        if (Len == 0) {                                 /* "a//b", a leading "/" */
            p = *End != 0 ? End + 1 : End;
            continue;
        }
        if ((Le16(In) & EXT4_MODE_MASK) != EXT4_MODE_DIR) {
            return E4E_NOENT;
        }
        Number = Lookup(F, In, p, Len, &R);
        if (Number == 0) {
            return R != 0 ? R : E4E_NOENT;
        }
        Copy(Parent, In, INODE_BYTES);
        R = Inode(F, Number, In);
        if (R != 0) {
            return R;
        }
        p = *End != 0 ? End + 1 : End;
        if ((Le16(In) & EXT4_MODE_MASK) == EXT4_MODE_LINK) {
            /* a short link's target is in i_block itself: it replaces the name, the rest of the path follows it */
            e4u32 Target = Le32(In + 4), RestLen = 0, j = 0;

            while (p[RestLen] != 0) {
                RestLen++;
            }
            if (Target == 0 || Target >= 60 || (Le32(In + 0x20) & EXT4_FLAG_EXTENTS) != 0 || In[0x28] == '/' ||
                ++Links > LINKS_MOST || Target + 1 + RestLen + 1 > PATH_MOST) {
                return E4E_NAME;
            }
            for (i = 0; i < Target; i++) {
                Joined[j++] = (char)In[0x28 + i];
            }
            if (RestLen != 0) {
                Joined[j++] = '/';
                for (i = 0; i < RestLen; i++) {
                    Joined[j++] = p[i];
                }
            }
            Joined[j] = 0;
            Copy(Rest, Joined, j + 1);
            p = Rest;
            Copy(In, Parent, INODE_BYTES);
        }
    }
    if (*p != 0) {
        return E4E_NAME;
    }
    if ((Le16(In) & EXT4_MODE_MASK) != EXT4_MODE_FILE) {
        return E4E_NOTFILE;
    }
    return FileOf(F, In);
}
