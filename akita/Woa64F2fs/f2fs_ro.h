/*
 * f2fs_ro: a small read-only reader of the f2fs on-disk format (4 KiB blocks), with no dependency on any operating
 * system or C library: the caller gives a "read one block" function and the memory (one f2fs_ro structure, about
 * 37 KiB: do not put it on a small stack).
 *
 * What it reads: the superblock (either copy), the checkpoint (the newer valid pack of the two), node addresses
 * through the NAT (the journal kept in the checkpoint first, then the NAT block copy the checkpoint's bitmap
 * names), inodes, file data through the inode's addresses and its direct, indirect and double indirect nodes,
 * inline data, directories (inline and in blocks, scanned linearly), paths.
 *
 * What it does not: write anything; replay nodes written by fsync after the last checkpoint (the file system is seen
 * as of its last checkpoint); encrypted or compressed files (refused); several devices; follow symbolic links.
 *
 * Written from the format's public description (the kernel's Documentation/filesystems/f2fs.rst and the on-disk
 * layout it defines); no code of the Linux kernel or of f2fs-tools is in it.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef F2FS_RO_H
#define F2FS_RO_H

typedef unsigned char       f2u8;
typedef unsigned short      f2u16;
typedef unsigned int        f2u32;
typedef unsigned long long  f2u64;

#define F2FS_RO_BLOCK       4096u

/* results: 0 or a count, or one of these */
#define F2E_IO              (-1)        /* the read function failed */
#define F2E_NOSB            (-2)        /* neither superblock copy is one */
#define F2E_UNSUPPORTED     (-3)        /* a block size, layout or feature this reader does not know */
#define F2E_NOCP            (-4)        /* neither checkpoint pack is valid */
#define F2E_CORRUPT         (-5)        /* a value out of its bounds */
#define F2E_NOENT           (-6)        /* no such name */
#define F2E_NOTDIR          (-7)
#define F2E_ISDIR           (-8)
#define F2E_ENCRYPTED       (-9)
#define F2E_COMPRESSED      (-10)
#define F2E_RANGE           (-11)       /* an offset beyond what a file can hold */
#define F2E_NAME            (-12)       /* a path this reader does not take (too long, too deep) */

/* superblock features (f2fs_ro.features) */
#define F2FS_FEAT_ENCRYPT       0x0001u
#define F2FS_FEAT_BLKZONED      0x0002u
#define F2FS_FEAT_ATOMIC_WRITE  0x0004u
#define F2FS_FEAT_EXTRA_ATTR    0x0008u
#define F2FS_FEAT_PRJQUOTA      0x0010u
#define F2FS_FEAT_INODE_CHKSUM  0x0020u
#define F2FS_FEAT_FLEX_XATTR    0x0040u
#define F2FS_FEAT_QUOTA_INO     0x0080u
#define F2FS_FEAT_INODE_CRTIME  0x0100u
#define F2FS_FEAT_LOST_FOUND    0x0200u
#define F2FS_FEAT_VERITY        0x0400u
#define F2FS_FEAT_SB_CHKSUM     0x0800u
#define F2FS_FEAT_CASEFOLD      0x1000u
#define F2FS_FEAT_COMPRESSION   0x2000u
#define F2FS_FEAT_RO            0x4000u

/* checkpoint flags (f2fs_ro.cp_flags) */
#define F2FS_CP_UMOUNT          0x0001u     /* written at a clean unmount */
#define F2FS_CP_COMPACT_SUM     0x0004u
#define F2FS_CP_ERROR           0x0008u
#define F2FS_CP_FSCK            0x0010u
#define F2FS_CP_LARGE_NAT_BITMAP 0x0400u

/* reads block number "block" (4096 bytes) of the file system into buf; 0: done */
typedef int (*f2fs_ro_read_fn)(void *ctx, f2u32 block, void *buf);

/* called for each name of a directory; not 0: stop (f2fs_ro_readdir returns 1). Must not call the reader. */
typedef int (*f2fs_ro_dir_fn)(void *ctx, const f2u8 *name, f2u32 name_len, f2u32 ino, f2u8 type);

typedef struct f2fs_ro_file {
    f2u32   ino;
    f2u16   mode;               /* 0xf000: 0x8000 a file, 0x4000 a directory */
    f2u8    inline_flags;       /* i_inline */
    f2u8    advise;
    f2u32   flags;              /* i_flags */
    f2u64   size;
    f2u64   mtime;              /* seconds since 1970 */
    f2u32   mtime_nsec;
} f2fs_ro_file;

typedef struct f2fs_ro {
    f2fs_ro_read_fn rd;
    void    *ctx;
    f2u64   dev_blocks;
    /* the superblock */
    f2u32   sb_copy;            /* which copy was taken (0, 1) */
    f2u32   sb_valid;           /* bit n: copy n is valid */
    f2u32   features;
    f2u32   log_blocks_per_seg, blocks_per_seg;
    f2u32   cp_blkaddr, sit_blkaddr, nat_blkaddr, ssa_blkaddr, main_blkaddr;
    f2u32   segment_count_nat, cp_payload;
    f2u32   root_ino;
    f2u32   max_nid, nat_blocks;
    f2u32   end_blkaddr;        /* one past the last block a file or node may be in */
    f2u16   major_ver, minor_ver;
    /* the checkpoint */
    f2u32   cp_pack;            /* which pack was taken (0, 1) */
    f2u32   cp_valid;           /* bit n: pack n is valid */
    f2u64   cp_ver;
    f2u32   cp_flags, cp_start, cp_total;
    f2u32   nat_bitmap_off, nat_bitmap_bytes;
    f2u32   journal_count;
    struct {
        f2u32 nid, blk;
    } journal[38];
    /* blocks kept */
    f2u32   nat_tag, ino_tag, node_tag[3];
    f2u8    cp[F2FS_RO_BLOCK];
    f2u8    nat_buf[F2FS_RO_BLOCK];
    f2u8    ino_buf[F2FS_RO_BLOCK];
    f2u8    node_buf[3][F2FS_RO_BLOCK];
    f2u8    data_buf[F2FS_RO_BLOCK];
} f2fs_ro;

/* dev_blocks: the device's size in 4 KiB blocks (0: unknown); a file system larger than it is refused */
int f2fs_ro_mount(f2fs_ro *fs, f2fs_ro_read_fn rd, void *ctx, f2u64 dev_blocks);
int f2fs_ro_stat(f2fs_ro *fs, f2u32 ino, f2fs_ro_file *file);
/* path: names separated by '/', from the root ("/a/b", "a/b"); bytes are compared as they are */
int f2fs_ro_lookup(f2fs_ro *fs, const char *path, f2fs_ro_file *file);
/* the bytes read (less than len at the file's end, 0 beyond it), or an error */
int f2fs_ro_read(f2fs_ro *fs, const f2fs_ro_file *file, f2u64 offset, void *buf, f2u32 len);
/* 0: every name was given; 1: fn stopped it; or an error */
int f2fs_ro_readdir(f2fs_ro *fs, f2u32 dir_ino, f2fs_ro_dir_fn fn, void *fn_ctx);

#endif
