#!/usr/bin/env python3
"""Add one basic-data partition to a GPT on a 4096-byte-sector disk, in the free space between the last partition
and the last usable sector; no existing entry changes. Used for akita's DPP (Windows' device provisioning
partition: the image's C:\\DPP mount point is Volume{<DPP GUID>}, and AccountProvSvc needs it to resolve).
usage: gpt-addpart.py PRIMARY.bin BACKUP_TAIL.bin NAME GUID OUTDIR
  PRIMARY.bin: the disk's sectors 0-5; BACKUP_TAIL.bin: its last 6 sectors.
  writes OUTDIR/primary-new.bin (sectors 0-5; write back sectors 1-5) and OUTDIR/backup-new.bin (last 5 sectors)."""
import os, struct, sys, uuid, zlib

SS = 4096
prim = bytearray(open(sys.argv[1], 'rb').read()); tail = bytearray(open(sys.argv[2], 'rb').read())
name, new, out = sys.argv[3], uuid.UUID(sys.argv[4]), sys.argv[5]
assert len(prim) == 6 * SS and len(tail) == 6 * SS
FMT = '<8sIIIIQQQQ16sQIII'
BASIC = uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7')


def hdr(buf, off):
    f = struct.unpack(FMT, bytes(buf[off:off + 92]))
    assert f[0] == b'EFI PART', 'no GPT header at %d' % off
    h = dict(size=f[2], crc=f[3], my=f[5], alt=f[6], first=f[7], last=f[8], ent=f[10], n=f[11], esz=f[12], ecrc=f[13])
    t = bytearray(buf[off:off + h['size']]); struct.pack_into('<I', t, 16, 0)
    assert zlib.crc32(bytes(t)) == h['crc'], 'header CRC mismatch at %d' % off
    return h


def fix(buf, off, ecrc):
    struct.pack_into('<I', buf, off + 88, ecrc)                  # PartitionEntryArrayCRC32
    struct.pack_into('<I', buf, off + 16, 0)
    size = struct.unpack_from('<I', buf, off + 12)[0]
    struct.pack_into('<I', buf, off + 16, zlib.crc32(bytes(buf[off:off + size])))


ph, bh = hdr(prim, SS), hdr(tail, 5 * SS)
assert ph['ent'] == 2 and bh['my'] == ph['alt'] and bh['ent'] == bh['my'] - 4, (ph, bh)
assert ph['esz'] == 128
alen = ph['n'] * ph['esz']
praw, braw = prim[2 * SS:2 * SS + alen], tail[SS:SS + alen]
assert praw == braw and zlib.crc32(bytes(praw)) == ph['ecrc'] == bh['ecrc'], 'entry arrays differ or bad CRC'

used, slot = [], None
for i in range(ph['n']):
    e = praw[i * 128:(i + 1) * 128]
    if e[:16] == bytes(16):
        assert e == bytes(128), 'entry %d: no type but not empty' % (i + 1)
        if slot is None:
            slot = i
        continue
    a, z = struct.unpack_from('<QQ', e, 32)
    used.append((a, z))
    assert e[56:128].decode('utf-16-le').split('\0')[0] != name, 'a partition named %s exists (entry %d)' % (name, i + 1)
    assert uuid.UUID(bytes_le=bytes(e[16:32])) != new, 'GUID already used by entry %d' % (i + 1)
assert slot is not None, 'no free entry'
first = max(z for a, z in used) + 1
last = ph['last']
assert first % 256 == 0, 'free space does not start on a 1 MiB boundary'
assert last >= first + 127, 'less than 512 KiB free at the end of the disk'
assert all(z < first for a, z in used)

entry = struct.pack('<16s16sQQQ', BASIC.bytes_le, new.bytes_le, first, last, 0) + name.encode('utf-16-le').ljust(72, b'\0')
print('entry %d: %s %s LBA %d..%d (%d sectors, %d KiB)' % (slot + 1, name, new, first, last, last - first + 1,
                                                          (last - first + 1) * SS // 1024))

raw = bytearray(praw); raw[slot * 128:(slot + 1) * 128] = entry
ecrc = zlib.crc32(bytes(raw))
newp = bytearray(prim); newp[2 * SS:2 * SS + alen] = raw; fix(newp, SS, ecrc)
newt = bytearray(tail); newt[SS:SS + alen] = raw; fix(newt, 5 * SS, ecrc)

# verify: re-parse, and only the new entry, the two header CRCs and the entry CRCs differ
hdr(newp, SS); hdr(newt, 5 * SS)
diff = lambda a, b: [k for k in range(len(a)) if a[k] != b[k]]
okp = set(range(2 * SS + slot * 128, 2 * SS + (slot + 1) * 128)) | set(range(SS + 16, SS + 20)) | set(range(SS + 88, SS + 92))
okt = set(range(SS + slot * 128, SS + (slot + 1) * 128)) | set(range(5 * SS + 16, 5 * SS + 20)) | set(range(5 * SS + 88, 5 * SS + 92))
assert set(diff(prim, newp)) <= okp and set(diff(tail, newt)) <= okt, 'unexpected bytes changed'
assert newp[:SS] == prim[:SS], 'MBR changed'
os.makedirs(out, exist_ok=True)
open(os.path.join(out, 'primary-new.bin'), 'wb').write(newp)
open(os.path.join(out, 'backup-new.bin'), 'wb').write(newt[SS:])
print('verified: CRCs good; only entry %d, the header CRCs and the entry-array CRCs differ' % (slot + 1))
