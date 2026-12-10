/*
 * f2fs_ro: a small read-only reader of the f2fs on-disk format. See f2fs_ro.h.
 *
 * The layout, as the format defines it (all values little-endian, blocks of 4096 bytes):
 *   block 0 and 1    the superblock, twice, at byte 1024 of each
 *   cp_blkaddr       two checkpoint packs, one segment each; a pack's first and last block are the checkpoint
 *                    (version, flags, the NAT's bitmap, a CRC); the newer pack whose two blocks agree is current
 *   nat_blkaddr      the node address table: for a node number, where its block is. Each table block exists twice
 *                    (in neighbouring segments); the checkpoint's bitmap says which. Up to 38 newer entries sit in
 *                    a journal inside the checkpoint pack (in the "hot data" summary) and win over the table
 *   main_blkaddr     node blocks (inodes, direct and indirect nodes: a 24-byte footer names their node and inode)
 *                    and data blocks
 * An inode holds 923 address slots: first the "extra" attributes if it has them, then block addresses, the last
 * slots being inline extended attributes; small files and directories keep their content in those slots instead.
 *
 * Every loop is bounded by a constant or by a size checked first; nothing is trusted from the image.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "f2fs_ro.h"

#define BLK                 F2FS_RO_BLOCK
#define SB_OFFSET           1024u
#define SB_MAGIC            0xf2f52010u
#define SB_CRC_AT           3068u       /* where the superblock's CRC is when it has one */
#define CP_BITMAPS          192u        /* the bitmaps' offset in the checkpoint block */
#define NAT_PER_BLOCK       455u        /* 9-byte entries */
#define NAT_ENTRY           9u
#define JOURNAL_MOST        38u         /* 13-byte entries after a 2-byte count */
#define SUM_ENTRIES_BYTES   3584u       /* 512 summaries of 7 bytes: the journal follows them */
#define INODE_ADDRS         923u
#define INODE_ADDR_AT       360u
#define INODE_NID_AT        4052u
#define NODE_ADDRS          1018u
#define FOOTER_AT           4072u       /* nid, ino, flag, checkpoint version, next block */
#define DEF_XATTR_ADDRS     50u
#define DENTS_PER_BLOCK     214u
#define DENT_BITMAP_BYTES   27u
#define DENT_SIZE           11u
#define NAME_SLOT           8u
#define DIR_BLOCKS_MOST     16384u      /* a directory larger than 64 MiB is not believed */
#define PATH_DEPTH_MOST     32u
#define NAME_MOST           255u

#define ADDR_NULL           0u
#define ADDR_NEW            0xffffffffu
#define ADDR_COMPRESS       0xfffffffeu

#define INL_XATTR           0x01u
#define INL_DATA            0x02u
#define INL_DENTRY          0x04u
#define INL_EXTRA_ATTR      0x20u
#define ADV_ENCRYPT         0x04u
#define FL_COMPR            0x00000004u
#define MODE_TYPE           0xf000u
#define MODE_DIR            0x4000u

static f2u32 le16(const f2u8 *p)
{
    return (f2u32)p[0] | ((f2u32)p[1] << 8);
}

static f2u32 le32(const f2u8 *p)
{
    return (f2u32)p[0] | ((f2u32)p[1] << 8) | ((f2u32)p[2] << 16) | ((f2u32)p[3] << 24);
}

static f2u64 le64(const f2u8 *p)
{
    return (f2u64)le32(p) | ((f2u64)le32(p + 4) << 32);
}

static void copy(f2u8 *dst, const f2u8 *src, f2u32 n)
{
    f2u32 i;

    for (i = 0; i < n; i++) {
        dst[i] = src[i];
    }
}

static void zero(f2u8 *dst, f2u32 n)
{
    f2u32 i;

    for (i = 0; i < n; i++) {
        dst[i] = 0;
    }
}

/* f2fs' checksum: CRC-32 (reflected, polynomial 0xedb88320) started from the magic, not inverted */
static f2u32 crc(const f2u8 *p, f2u32 n)
{
    f2u32 c = SB_MAGIC, i, k;

    for (i = 0; i < n; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++) {
            c = (c & 1u) ? (c >> 1) ^ 0xedb88320u : c >> 1;
        }
    }
    return c;
}

static int rd(f2fs_ro *fs, f2u32 block, f2u8 *buf)
{
    if (fs->dev_blocks != 0 && block >= fs->dev_blocks) {
        return F2E_CORRUPT;
    }
    return fs->rd(fs->ctx, block, buf) == 0 ? 0 : F2E_IO;
}

static int addr_ok(const f2fs_ro *fs, f2u32 addr)
{
    return addr >= fs->main_blkaddr && addr < fs->end_blkaddr;
}

/* ---- the superblock ---- */

/* 0 and the fields taken if the block holds a superblock this reader can use */
static int sb_take(f2fs_ro *fs, const f2u8 *blk)
{
    const f2u8 *sb = blk + SB_OFFSET;
    f2u32 features, lbs, bps, cp, sit, nat, ssa, mainb, nat_segs, payload, root;
    f2u64 blocks;

    if (le32(sb) != SB_MAGIC) {
        return F2E_NOSB;
    }
    features = le32(sb + 2180);
    if (features & F2FS_FEAT_SB_CHKSUM) {
        if (le32(sb + 32) != SB_CRC_AT || crc(sb, SB_CRC_AT) != le32(sb + SB_CRC_AT)) {
            return F2E_NOSB;
        }
    }
    lbs = le32(sb + 20);
    if (le32(sb + 16) != 12 || lbs != 9) {
        return F2E_UNSUPPORTED;                     /* blocks of 4 KiB, segments of 2 MiB: what every f2fs so far has */
    }
    if (le32(sb + 2201 + 68 + 64) != 0) {
        return F2E_UNSUPPORTED;                     /* a second device */
    }
    bps = 1u << lbs;
    blocks = le64(sb + 36);
    nat_segs = le32(sb + 60);
    cp = le32(sb + 76);
    sit = le32(sb + 80);
    nat = le32(sb + 84);
    ssa = le32(sb + 88);
    mainb = le32(sb + 92);
    root = le32(sb + 96);
    payload = le32(sb + 1664);
    if (blocks < 16 || blocks > 0xfffffff0u || cp < 2 || nat_segs < 2 || (nat_segs & 1u) || nat_segs > 0x10000u ||
        payload >= bps - 8) {
        return F2E_CORRUPT;
    }
    if ((f2u64)cp + 2 * bps > sit || sit > nat || (f2u64)nat + (f2u64)nat_segs * bps > ssa || ssa > mainb ||
        mainb >= blocks) {
        return F2E_CORRUPT;
    }
    if (fs->dev_blocks != 0 && blocks > fs->dev_blocks) {
        return F2E_CORRUPT;                         /* larger than what it is on */
    }
    if (root == 0 || root >= (nat_segs / 2) * bps * NAT_PER_BLOCK) {
        return F2E_CORRUPT;
    }
    fs->features = features;
    fs->log_blocks_per_seg = lbs;
    fs->blocks_per_seg = bps;
    fs->cp_blkaddr = cp;
    fs->sit_blkaddr = sit;
    fs->nat_blkaddr = nat;
    fs->ssa_blkaddr = ssa;
    fs->main_blkaddr = mainb;
    fs->segment_count_nat = nat_segs;
    fs->cp_payload = payload;
    fs->root_ino = root;
    fs->nat_blocks = (nat_segs / 2) * bps;
    fs->max_nid = fs->nat_blocks * NAT_PER_BLOCK;
    fs->end_blkaddr = (f2u32)blocks;
    fs->major_ver = (f2u16)le16(sb + 4);
    fs->minor_ver = (f2u16)le16(sb + 6);
    return 0;
}

/* ---- the checkpoint ---- */

/* 0 if blk is a checkpoint block whose CRC holds */
static int cp_block_ok(const f2u8 *blk)
{
    f2u32 at = le32(blk + 164);

    if (at < CP_BITMAPS || at > BLK - 4 || (at & 3u)) {
        return F2E_CORRUPT;
    }
    return crc(blk, at) == le32(blk + at) ? 0 : F2E_CORRUPT;
}

/* pack n's checkpoint into node_buf[0] if its first and last block are valid and of one version */
static int cp_pack_read(f2fs_ro *fs, f2u32 n, f2u64 *version)
{
    f2u32 start = fs->cp_blkaddr + n * fs->blocks_per_seg, total;
    f2u8 *head = fs->node_buf[0], *tail = fs->node_buf[1];
    int r;

    r = rd(fs, start, head);
    if (r != 0) {
        return r;
    }
    if (cp_block_ok(head) != 0) {
        return F2E_CORRUPT;
    }
    total = le32(head + 136);
    if (total < 2 + fs->cp_payload || total > fs->blocks_per_seg) {
        return F2E_CORRUPT;
    }
    r = rd(fs, start + total - 1, tail);
    if (r != 0) {
        return r;
    }
    if (cp_block_ok(tail) != 0 || le64(tail) != le64(head)) {
        return F2E_CORRUPT;
    }
    *version = le64(head);
    return 0;
}

static int cp_take(f2fs_ro *fs)
{
    f2u64 version = 0, best = 0;
    f2u32 n, sit_bytes, nat_bytes, at, block, i, count;
    const f2u8 *j;
    int found = 0, r, io = 0;

    fs->cp_valid = 0;
    for (n = 0; n < 2; n++) {
        r = cp_pack_read(fs, n, &version);
        if (r == F2E_IO) {
            io = 1;
        }
        if (r != 0) {
            continue;
        }
        fs->cp_valid |= 1u << n;
        if (!found || version > best) {
            found = 1;
            best = version;
            fs->cp_pack = n;
            copy(fs->cp, fs->node_buf[0], BLK);
        }
    }
    if (!found) {
        return io ? F2E_IO : F2E_NOCP;
    }
    fs->cp_ver = best;
    fs->cp_flags = le32(fs->cp + 132);
    fs->cp_total = le32(fs->cp + 136);
    fs->cp_start = fs->cp_blkaddr + fs->cp_pack * fs->blocks_per_seg;

    /* the NAT's bitmap: after the SIT's; alone in this block when the SIT's is in the payload blocks; first, behind
       the CRC, with the "large NAT bitmap" layout */
    sit_bytes = le32(fs->cp + 156);
    nat_bytes = le32(fs->cp + 160);
    if (sit_bytes > BLK * 64u || nat_bytes > BLK) {
        return F2E_CORRUPT;
    }
    if (fs->cp_flags & F2FS_CP_LARGE_NAT_BITMAP) {
        at = CP_BITMAPS + 4;
    } else if (fs->cp_payload != 0) {
        at = CP_BITMAPS;
    } else {
        at = CP_BITMAPS + sit_bytes;
    }
    if (at + nat_bytes > BLK) {
        return F2E_UNSUPPORTED;                     /* a bitmap that leaves the block */
    }
    if ((f2u64)nat_bytes * 8 < fs->nat_blocks) {
        return F2E_CORRUPT;
    }
    fs->nat_bitmap_off = at;
    fs->nat_bitmap_bytes = nat_bytes;

    /* the NAT's journal: in the hot data log's summary. Compact summaries: one block at cp_pack_start_sum that
       begins with it. Otherwise whole summary blocks before the pack's last block (three for data, three more
       for nodes after a clean unmount), the hot data log's being the first, the journal after its 512 entries. */
    if (fs->cp_flags & F2FS_CP_COMPACT_SUM) {
        f2u32 sum = le32(fs->cp + 140);

        if (sum == 0 || sum >= fs->cp_total - 1) {
            return F2E_CORRUPT;
        }
        block = fs->cp_start + sum;
        at = 0;
    } else {
        f2u32 back = (fs->cp_flags & F2FS_CP_UMOUNT) ? 7u : 4u;

        if (fs->cp_total <= back) {
            return F2E_CORRUPT;
        }
        block = fs->cp_start + fs->cp_total - back;
        at = SUM_ENTRIES_BYTES;
    }
    r = rd(fs, block, fs->data_buf);
    if (r != 0) {
        return r;
    }
    j = fs->data_buf + at;
    count = le16(j);
    if (count > JOURNAL_MOST) {
        return F2E_CORRUPT;
    }
    for (i = 0; i < count; i++) {
        const f2u8 *e = j + 2 + i * 13;

        fs->journal[i].nid = le32(e);
        fs->journal[i].blk = le32(e + 9);           /* nid, then the entry: version (1), ino (4), block (4) */
    }
    fs->journal_count = count;
    return 0;
}

int f2fs_ro_mount(f2fs_ro *fs, f2fs_ro_read_fn read_fn, void *ctx, f2u64 dev_blocks)
{
    f2u32 n;
    int r, first = F2E_NOSB, taken = 0;

    fs->rd = read_fn;
    fs->ctx = ctx;
    fs->dev_blocks = dev_blocks;
    fs->sb_valid = 0;
    fs->journal_count = 0;
    fs->nat_tag = 0;
    fs->ino_tag = 0;
    fs->node_tag[0] = fs->node_tag[1] = fs->node_tag[2] = 0;
    /* both copies are examined (which ones are valid is worth knowing); copy 0 is used if it is valid, else copy 1
       (sb_take changes nothing when it refuses a block) */
    for (n = 2; n-- > 0;) {
        r = rd(fs, n, fs->data_buf);
        if (r == 0) {
            r = sb_take(fs, fs->data_buf);
        }
        if (r == 0) {
            fs->sb_valid |= 1u << n;
            fs->sb_copy = n;
            taken = 1;
        } else if (n == 0) {
            first = r;
        }
    }
    if (!taken) {
        return first;
    }
    return cp_take(fs);
}

/* ---- nodes ---- */

static int nat_bit(const f2fs_ro *fs, f2u32 n)
{
    return (fs->cp[fs->nat_bitmap_off + (n >> 3)] >> (7 - (n & 7u))) & 1;       /* the first bit is a byte's highest */
}

/* where node nid's block is; F2E_NOENT if it has none */
static int nat_lookup(f2fs_ro *fs, f2u32 nid, f2u32 *addr)
{
    f2u32 i, off, block;
    int r;

    if (nid == 0 || nid >= fs->max_nid) {
        return F2E_CORRUPT;
    }
    *addr = ADDR_NULL;
    for (i = 0; i < fs->journal_count; i++) {
        if (fs->journal[i].nid == nid) {
            *addr = fs->journal[i].blk;
            break;
        }
    }
    if (i == fs->journal_count) {
        off = nid / NAT_PER_BLOCK;
        if ((off >> 3) >= fs->nat_bitmap_bytes) {
            return F2E_CORRUPT;
        }
        /* a table segment and its twin follow each other */
        block = fs->nat_blkaddr + ((off >> fs->log_blocks_per_seg) << (fs->log_blocks_per_seg + 1)) +
                (off & (fs->blocks_per_seg - 1));
        if (nat_bit(fs, off)) {
            block += fs->blocks_per_seg;
        }
        if (block < fs->nat_blkaddr || block >= fs->ssa_blkaddr) {
            return F2E_CORRUPT;
        }
        if (fs->nat_tag != block) {
            fs->nat_tag = 0;
            r = rd(fs, block, fs->nat_buf);
            if (r != 0) {
                return r;
            }
            fs->nat_tag = block;
        }
        *addr = le32(fs->nat_buf + (nid % NAT_PER_BLOCK) * NAT_ENTRY + 5);
    }
    if (*addr == ADDR_NULL) {
        return F2E_NOENT;
    }
    if (!addr_ok(fs, *addr)) {
        return F2E_CORRUPT;                         /* (a node being allocated, 0xffffffff, is not on disk either) */
    }
    return 0;
}

/* node nid's block into buf, checked against its footer; ino 0: any inode's */
static int node_read(f2fs_ro *fs, f2u32 nid, f2u32 ino, f2u8 *buf, f2u32 *tag)
{
    f2u32 addr;
    int r;

    if (*tag == nid) {
        return (ino == 0 || le32(buf + FOOTER_AT + 4) == ino) ? 0 : F2E_CORRUPT;
    }
    *tag = 0;
    r = nat_lookup(fs, nid, &addr);
    if (r != 0) {
        return r;
    }
    r = rd(fs, addr, buf);
    if (r != 0) {
        return r;
    }
    if (le32(buf + FOOTER_AT) != nid || (ino != 0 && le32(buf + FOOTER_AT + 4) != ino)) {
        return F2E_CORRUPT;
    }
    *tag = nid;
    return 0;
}

/* an inode's layout: where its address slots begin and how many there are, where inline content is */
typedef struct geometry {
    f2u32 first;                /* byte offset of the first block address in the inode's block */
    f2u32 addrs;                /* block addresses in the inode */
    f2u32 inline_at, inline_max;
} geometry;

/* inode ino into ino_buf */
static int inode_load(f2fs_ro *fs, f2u32 ino, geometry *g)
{
    const f2u8 *b = fs->ino_buf;
    f2u32 extra = 0, xattr = 0, inl;
    int r;

    r = node_read(fs, ino, ino, fs->ino_buf, &fs->ino_tag);
    if (r != 0) {
        return r;
    }
    if (g == 0) {
        return 0;
    }
    inl = b[3];
    if (inl & INL_EXTRA_ATTR) {
        extra = le16(b + INODE_ADDR_AT);
        if ((extra & 3u) || extra > INODE_ADDRS * 4) {
            return F2E_CORRUPT;
        }
        extra /= 4;
    }
    if (fs->features & F2FS_FEAT_FLEX_XATTR) {
        xattr = (inl & INL_EXTRA_ATTR) ? le16(b + INODE_ADDR_AT + 2) : 0;
    } else if (inl & (INL_XATTR | INL_DENTRY)) {
        xattr = DEF_XATTR_ADDRS;
    }
    if (extra + xattr + 1 > INODE_ADDRS || xattr > INODE_ADDRS) {
        return F2E_CORRUPT;
    }
    g->first = INODE_ADDR_AT + 4 * extra;
    g->addrs = INODE_ADDRS - extra - xattr;
    g->inline_at = g->first + 4;                    /* one slot is kept free before inline content */
    g->inline_max = 4 * (g->addrs - 1);
    return 0;
}

static void file_fill(const f2fs_ro *fs, f2u32 ino, f2fs_ro_file *file)
{
    const f2u8 *b = fs->ino_buf;

    file->ino = ino;
    file->mode = (f2u16)le16(b);
    file->advise = b[2];
    file->inline_flags = b[3];
    file->size = le64(b + 16);
    file->mtime = le64(b + 48);
    file->mtime_nsec = le32(b + 64);
    file->flags = le32(b + 80);
}

int f2fs_ro_stat(f2fs_ro *fs, f2u32 ino, f2fs_ro_file *file)
{
    int r = inode_load(fs, ino, 0);

    if (r == 0) {
        file_fill(fs, ino, file);
    }
    return r;
}

/* an address out of a direct node (slot 0), reached through up to two levels of node numbers (slots 1, 2) */
static int node_addr(f2fs_ro *fs, f2u32 ino, f2u32 nid, f2u32 depth, f2u64 index, f2u32 *addr)
{
    f2u32 level;
    int r;

    *addr = ADDR_NULL;
    for (level = depth; level > 0; level--) {
        f2u64 span = level == 2 ? (f2u64)NODE_ADDRS * NODE_ADDRS : NODE_ADDRS;

        if (nid == 0) {
            return 0;                               /* a hole */
        }
        r = node_read(fs, nid, ino, fs->node_buf[level], &fs->node_tag[level]);
        if (r != 0) {
            return r == F2E_NOENT ? F2E_CORRUPT : r;
        }
        nid = le32(fs->node_buf[level] + 4 * (f2u32)(index / span));
        index %= span;
    }
    if (nid == 0) {
        return 0;
    }
    r = node_read(fs, nid, ino, fs->node_buf[0], &fs->node_tag[0]);
    if (r != 0) {
        return r == F2E_NOENT ? F2E_CORRUPT : r;
    }
    *addr = le32(fs->node_buf[0] + 4 * (f2u32)index);
    return 0;
}

/* where block "index" of the inode in ino_buf is: an address, ADDR_NULL (a hole) or ADDR_NEW (reserved: zeroes) */
static int block_addr(f2fs_ro *fs, f2u32 ino, const geometry *g, f2u64 index, f2u32 *addr)
{
    const f2u8 *b = fs->ino_buf;
    /* after the inode's own addresses: two direct nodes, two indirect ones, a double indirect one */
    static const f2u64 span[5] = { NODE_ADDRS, NODE_ADDRS, (f2u64)NODE_ADDRS * NODE_ADDRS, (f2u64)NODE_ADDRS * NODE_ADDRS,
                                   (f2u64)NODE_ADDRS * NODE_ADDRS * NODE_ADDRS };
    f2u32 n;
    int r;

    if (index < g->addrs) {
        *addr = le32(b + g->first + 4 * (f2u32)index);
        r = 0;
    } else {
        index -= g->addrs;
        for (n = 0; n < 5 && index >= span[n]; n++) {
            index -= span[n];
        }
        if (n == 5) {
            return F2E_RANGE;
        }
        r = node_addr(fs, ino, le32(b + INODE_NID_AT + 4 * n), n / 2, index, addr);
    }
    if (r != 0) {
        return r;
    }
    if (*addr == ADDR_COMPRESS) {
        return F2E_COMPRESSED;
    }
    if (*addr != ADDR_NULL && *addr != ADDR_NEW && !addr_ok(fs, *addr)) {
        return F2E_CORRUPT;
    }
    return 0;
}

/* ---- files ---- */

int f2fs_ro_read(f2fs_ro *fs, const f2fs_ro_file *file, f2u64 offset, void *buf, f2u32 len)
{
    f2u8 *out = (f2u8 *)buf;
    geometry g;
    f2u64 size;
    f2u32 done = 0, inl;
    int r;

    if (len > 0x7fffffffu) {
        return F2E_RANGE;
    }
    r = inode_load(fs, file->ino, &g);
    if (r != 0) {
        return r;
    }
    if ((le16(fs->ino_buf) & MODE_TYPE) == MODE_DIR) {
        return F2E_ISDIR;
    }
    if (fs->ino_buf[2] & ADV_ENCRYPT) {
        return F2E_ENCRYPTED;
    }
    if (le32(fs->ino_buf + 80) & FL_COMPR) {
        return F2E_COMPRESSED;
    }
    size = le64(fs->ino_buf + 16);
    if (offset >= size) {
        return 0;
    }
    if (len > size - offset) {
        len = (f2u32)(size - offset);
    }
    inl = fs->ino_buf[3];
    if (inl & INL_DATA) {
        if (size > g.inline_max) {
            return F2E_CORRUPT;
        }
        copy(out, fs->ino_buf + g.inline_at + (f2u32)offset, len);
        return (int)len;
    }
    while (done < len) {
        f2u64 at = offset + done;
        f2u32 in = (f2u32)(at % BLK), n = BLK - in, addr = ADDR_NULL;

        if (n > len - done) {
            n = len - done;
        }
        r = inode_load(fs, file->ino, 0);           /* (kept: a tag compared) */
        if (r == 0) {
            r = block_addr(fs, file->ino, &g, at / BLK, &addr);
        }
        if (r != 0) {
            return r;
        }
        if (addr == ADDR_NULL || addr == ADDR_NEW) {
            zero(out + done, n);
        } else if (n == BLK) {
            r = rd(fs, addr, out + done);
            if (r != 0) {
                return r;
            }
        } else {
            r = rd(fs, addr, fs->data_buf);
            if (r != 0) {
                return r;
            }
            copy(out + done, fs->data_buf + in, n);
        }
        done += n;
    }
    return (int)done;
}

/* ---- directories ---- */

/* one table of entries: a bitmap of used slots (the first bit is a byte's lowest), 11-byte entries (hash, inode,
   name length, type), 8-byte name slots; a name takes as many following slots as it needs */
static int dents_scan(const f2u8 *bitmap, const f2u8 *dents, const f2u8 *names, f2u32 count, f2fs_ro_dir_fn fn,
                      void *fn_ctx)
{
    f2u32 i = 0;

    while (i < count) {
        const f2u8 *d = dents + i * DENT_SIZE;
        f2u32 name_len, slots;

        if (((bitmap[i >> 3] >> (i & 7u)) & 1u) == 0) {
            i++;
            continue;
        }
        name_len = le16(d + 8);
        if (name_len == 0) {
            i++;
            continue;
        }
        slots = (name_len + NAME_SLOT - 1) / NAME_SLOT;
        if (name_len > NAME_MOST || slots > count - i) {
            return F2E_CORRUPT;
        }
        if (fn(fn_ctx, names + i * NAME_SLOT, name_len, le32(d + 4), d[10]) != 0) {
            return 1;
        }
        i += slots;
    }
    return 0;
}

int f2fs_ro_readdir(f2fs_ro *fs, f2u32 dir_ino, f2fs_ro_dir_fn fn, void *fn_ctx)
{
    geometry g;
    f2u64 size, blocks, index;
    f2u32 addr = ADDR_NULL;
    int r;

    r = inode_load(fs, dir_ino, &g);
    if (r != 0) {
        return r;
    }
    if ((le16(fs->ino_buf) & MODE_TYPE) != MODE_DIR) {
        return F2E_NOTDIR;
    }
    if (fs->ino_buf[2] & ADV_ENCRYPT) {
        return F2E_ENCRYPTED;
    }
    if (fs->ino_buf[3] & INL_DENTRY) {
        /* in the inode: the bitmap, padding, the entries, the names, sized to fill the inline area */
        const f2u8 *area = fs->ino_buf + g.inline_at;
        f2u32 count = g.inline_max * 8 / ((DENT_SIZE + NAME_SLOT) * 8 + 1), bitmap = (count + 7) / 8;
        f2u32 used = (DENT_SIZE + NAME_SLOT) * count + bitmap;

        if (count == 0 || used > g.inline_max) {
            return F2E_CORRUPT;
        }
        return dents_scan(area, area + (g.inline_max - used) + bitmap,
                          area + (g.inline_max - used) + bitmap + count * DENT_SIZE, count, fn, fn_ctx);
    }
    size = le64(fs->ino_buf + 16);
    blocks = (size + BLK - 1) / BLK;
    if (size > (f2u64)DIR_BLOCKS_MOST * BLK) {
        return F2E_CORRUPT;
    }
    for (index = 0; index < blocks; index++) {
        r = inode_load(fs, dir_ino, 0);
        if (r == 0) {
            r = block_addr(fs, dir_ino, &g, index, &addr);
        }
        if (r != 0) {
            return r;
        }
        if (addr == ADDR_NULL || addr == ADDR_NEW) {
            continue;
        }
        r = rd(fs, addr, fs->data_buf);
        if (r != 0) {
            return r;
        }
        r = dents_scan(fs->data_buf, fs->data_buf + DENT_BITMAP_BYTES + 3,
                       fs->data_buf + DENT_BITMAP_BYTES + 3 + DENTS_PER_BLOCK * DENT_SIZE, DENTS_PER_BLOCK, fn, fn_ctx);
        if (r != 0) {
            return r;
        }
    }
    return 0;
}

typedef struct match {
    const f2u8 *name;
    f2u32 name_len, ino;
} match;

static int match_fn(void *ctx, const f2u8 *name, f2u32 name_len, f2u32 ino, f2u8 type)
{
    match *m = (match *)ctx;
    f2u32 i;

    (void)type;
    if (name_len != m->name_len) {
        return 0;
    }
    for (i = 0; i < name_len; i++) {
        if (name[i] != m->name[i]) {
            return 0;
        }
    }
    m->ino = ino;
    return 1;
}

int f2fs_ro_lookup(f2fs_ro *fs, const char *path, f2fs_ro_file *file)
{
    const f2u8 *p = (const f2u8 *)path;
    f2u32 ino = fs->root_ino, depth = 0;
    int r;

    for (;;) {
        match m;

        while (*p == '/') {
            p++;
        }
        if (*p == 0) {
            break;
        }
        m.name = p;
        m.name_len = 0;
        m.ino = 0;
        while (*p != 0 && *p != '/') {
            p++;
            if (++m.name_len > NAME_MOST) {
                return F2E_NAME;
            }
        }
        if (++depth > PATH_DEPTH_MOST) {
            return F2E_NAME;
        }
        r = f2fs_ro_readdir(fs, ino, match_fn, &m);
        if (r < 0) {
            return r;
        }
        if (r == 0) {
            return F2E_NOENT;
        }
        if (m.ino == 0 || m.ino >= fs->max_nid) {
            return F2E_CORRUPT;
        }
        ino = m.ino;
    }
    return f2fs_ro_stat(fs, ino, file);
}
