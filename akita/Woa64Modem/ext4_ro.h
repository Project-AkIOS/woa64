/*
 * ext4_ro: the little of ext4 that reads one file out of Android's modem_a partition (images/default/modem.bin,
 * "default" a symbolic link to the build's directory), with no dependency on any operating system or C library.
 * Ported from AkIOS's reader (xnu/bsd/dev/hakios.akita_modem_fs.c, the project's own): superblock, group
 * descriptors (32 or 64 bytes), inodes, directories searched block by block (a hashed directory keeps its entries in
 * ordinary blocks too), extent trees of any depth up to 5, short symbolic links (target in the inode, relative).
 * No journal replay, no block maps, no inline data, nothing written. Written from ext4's documented on-disk format.
 * The caller gives a "read bytes" function and the memory (one ext4_ro_file, about 45 KiB: not on a small stack).
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef EXT4_RO_H
#define EXT4_RO_H

typedef unsigned char       e4u8;
typedef unsigned short      e4u16;
typedef unsigned int        e4u32;
typedef unsigned long long  e4u64;

#define EXT4_RO_MAX_EXTENTS     1024u
#define EXT4_RO_MAX_BLOCK       4096u       /* larger blocks are refused (mke2fs makes 4096 here) */
#define EXT4_RO_MAX_DEPTH       5u

/* results: 0, or one of these */
#define E4E_IO          (-1)        /* the read function failed */
#define E4E_NOFS        (-2)        /* no ext4 superblock */
#define E4E_UNSUPPORTED (-3)        /* a block size or layout this reader does not take */
#define E4E_CORRUPT     (-4)        /* a value out of its bounds */
#define E4E_NOENT       (-5)        /* no such name */
#define E4E_NOTFILE     (-6)        /* the path ends at something that is not a regular file */
#define E4E_RANGE       (-7)        /* a read beyond the file */
#define E4E_NAME        (-8)        /* a path or link this reader does not take */

/* read Length bytes at byte Offset of the partition into Buffer: 0, or nonzero on failure */
typedef int (*ext4_ro_read_fn)(void *Context, e4u64 Offset, void *Buffer, e4u32 Length);

typedef struct {
    e4u64 FileBlock, DiskBlock;
    e4u32 Blocks;
} ext4_ro_extent;

typedef struct {
    ext4_ro_read_fn Read;
    void   *Context;
    e4u64  PartBytes;               /* the partition's size: nothing beyond it is read */
    e4u32  BlockSize, InodesPerGroup, InodeSize, DescSize, FirstDataBlock;
    e4u64  Blocks;
    e4u64  Size;                    /* the open file's */
    e4u32  ExtentCount;
    ext4_ro_extent Extents[EXT4_RO_MAX_EXTENTS];
    e4u8   Scratch[EXT4_RO_MAX_DEPTH + 1][EXT4_RO_MAX_BLOCK];   /* directory and extent-tree blocks */
} ext4_ro_file;

/* opens Path (names from the root, '/'-separated) into File; 0 or E4E_* */
int ext4_ro_open(ext4_ro_file *File, ext4_ro_read_fn Read, void *Context, e4u64 PartBytes, const char *Path);

/* Length bytes at Offset of the open file (holes read as zeros); 0 or E4E_* */
int ext4_ro_pread(ext4_ro_file *File, e4u64 Offset, void *Buffer, e4u32 Length);

#endif
