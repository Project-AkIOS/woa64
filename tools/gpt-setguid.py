#!/usr/bin/env python3
"""Change the unique GUID of one GPT entry (by name) on a 4096-byte-sector disk; nothing else changes.
Used to give akita's Windows partitions the FFU's partition GUIDs (the image's mount points, e.g. C:\\Data ->
Volume{<FFU Data GUID>}, only resolve if the partition carries that GUID, as an FFU flash would write it).
usage: gpt-setguid.py PRIMARY.bin BACKUP_TAIL.bin NAME NEW-GUID OUTDIR
  PRIMARY.bin: the disk's sectors 0-5; BACKUP_TAIL.bin: its last 6 sectors.
  writes OUTDIR/primary-new.bin (sectors 0-5; write back sectors 1-5) and OUTDIR/backup-new.bin (last 5 sectors)."""
import os, struct, sys, uuid, zlib

SS = 4096
prim = bytearray(open(sys.argv[1], 'rb').read()); tail = bytearray(open(sys.argv[2], 'rb').read())
name, new, out = sys.argv[3], uuid.UUID(sys.argv[4]), sys.argv[5]
assert len(prim) == 6 * SS and len(tail) == 6 * SS
FMT = '<8sIIIIQQQQ16sQIII'


def hdr(buf, off):
    f = struct.unpack(FMT, bytes(buf[off:off + 92]))
    assert f[0] == b'EFI PART', 'no GPT header at %d' % off
    h = dict(size=f[2], crc=f[3], my=f[5], alt=f[6], ent=f[10], n=f[11], esz=f[12], ecrc=f[13])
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
alen = ph['n'] * ph['esz']
praw, braw = prim[2 * SS:2 * SS + alen], tail[SS:SS + alen]
assert praw == braw and zlib.crc32(bytes(praw)) == ph['ecrc'] == bh['ecrc'], 'entry arrays differ or bad CRC'

hits = [i for i in range(ph['n']) if praw[i * 128 + 56:i * 128 + 128].decode('utf-16-le').split('\0')[0] == name]
assert len(hits) == 1, 'need exactly one entry named %s, found %s' % (name, hits)
i = hits[0]
old = uuid.UUID(bytes_le=bytes(praw[i * 128 + 16:i * 128 + 32]))
for j in range(ph['n']):                                          # the new GUID must not be in use already
    assert uuid.UUID(bytes_le=bytes(praw[j * 128 + 16:j * 128 + 32])) != new, 'GUID already used by entry %d' % (j + 1)
print('entry %d (%s): %s -> %s' % (i + 1, name, old, new))

raw = bytearray(praw); raw[i * 128 + 16:i * 128 + 32] = new.bytes_le
ecrc = zlib.crc32(bytes(raw))
newp = bytearray(prim); newp[2 * SS:2 * SS + alen] = raw; fix(newp, SS, ecrc)
newt = bytearray(tail); newt[SS:SS + alen] = raw; fix(newt, 5 * SS, ecrc)

# verify: re-parse, and only the 16 GUID bytes, the two header CRCs and the entry CRCs differ
hdr(newp, SS); hdr(newt, 5 * SS)
diff = lambda a, b: [k for k in range(len(a)) if a[k] != b[k]]
okp = set(range(2 * SS + i * 128 + 16, 2 * SS + i * 128 + 32)) | set(range(SS + 16, SS + 20)) | set(range(SS + 88, SS + 92))
okt = set(range(SS + i * 128 + 16, SS + i * 128 + 32)) | set(range(5 * SS + 16, 5 * SS + 20)) | set(range(5 * SS + 88, 5 * SS + 92))
assert set(diff(prim, newp)) <= okp and set(diff(tail, newt)) <= okt, 'unexpected bytes changed'
assert newp[:SS] == prim[:SS], 'MBR changed'
os.makedirs(out, exist_ok=True)
open(os.path.join(out, 'primary-new.bin'), 'wb').write(newp)
open(os.path.join(out, 'backup-new.bin'), 'wb').write(newt[SS:])
print('verified: CRCs good; only entry %d\'s GUID, the header CRCs and the entry-array CRCs differ' % (i + 1))
