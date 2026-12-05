#!/usr/bin/env python3
"""Rewrite sda's GPT for Windows (4096-byte sectors): ios_system -> MainOS (in place), ios_* and esp removed,
Data over the freed space, EFIESP (esp's GUID and attributes) at the end. Only entries 35-44 change.
usage: gpt-woa64.py PRIMARY.bin BACKUP_TAIL.bin OUTDIR   (PRIMARY: sectors 0-5; BACKUP_TAIL: the disk's last 6 sectors)
Writes OUTDIR/primary-new.bin, backup-new.bin and layout.txt; it never touches a disk."""
import struct, sys, uuid, zlib, os
SS = 4096
prim = bytearray(open(sys.argv[1], 'rb').read()); tail = bytearray(open(sys.argv[2], 'rb').read())
out = sys.argv[3]
assert len(prim) == 6 * SS and len(tail) == 6 * SS

def hdr(buf, off):
    h = buf[off:off + 92]
    assert h[:8] == b'EFI PART', 'no GPT header'
    f = struct.unpack('<8sIIIIQQQQ16sQIII', h)
    return dict(rev=f[1], size=f[2], crc=f[3], my=f[5], alt=f[6], first=f[7], last=f[8], guid=f[9],
                ent=f[10], n=f[11], esz=f[12], ecrc=f[13])

def entries(raw, n, esz):
    r = []
    for i in range(n):
        e = raw[i * esz:(i + 1) * esz]
        t, u, a, b, attr = struct.unpack('<16s16sQQQ', e[:56])
        name = e[56:128].decode('utf-16-le').split('\0')[0]
        r.append(dict(type=uuid.UUID(bytes_le=t), uniq=uuid.UUID(bytes_le=u), first=a, last=b, attr=attr, name=name))
    return r

def pack(e):
    nm = e['name'].encode('utf-16-le').ljust(72, b'\0')
    return struct.pack('<16s16sQQQ', e['type'].bytes_le, e['uniq'].bytes_le, e['first'], e['last'], e['attr']) + nm

ph = hdr(prim, SS); bh = hdr(tail, 5 * SS)
total = bh['my'] + 1
praw = prim[2 * SS:2 * SS + ph['n'] * ph['esz']]; braw = tail[1 * SS:1 * SS + bh['n'] * bh['esz']]
assert praw == braw, 'primary and backup entry arrays differ'
assert zlib.crc32(praw) == ph['ecrc'], 'entry CRC mismatch'
E = entries(praw, ph['n'], ph['esz'])
def show(E, title):
    print('==', title)
    for i, e in enumerate(E):
        if e['first'] and i >= 32:
            print('  sda%-3d %-10d %-10d %7.2f GiB  %-22s %s %s attr %x' % (i + 1, e['first'], e['last'],
                  (e['last'] - e['first'] + 1) * SS / 2**30, e['name'], e['type'], e['uniq'], e['attr']))
show(E, 'before (disk %d sectors, usable %d-%d)' % (total, ph['first'], ph['last']))

by = {e['name']: i for i, e in enumerate(E) if e['first']}
iosys, esp = by['ios_system'], by['esp']
assert iosys == 34 and E[33]['name'] == 'userdata' and E[33]['last'] + 1 == E[34]['first']
for i, e in enumerate(E):                                 # nothing but ios_* and esp may lie past userdata
    if e['first'] and e['first'] > E[33]['last']:
        assert e['name'].startswith('ios_') or e['name'] == 'esp', e['name']

BASIC = uuid.UUID('ebd0a0a2-b9e5-4433-87c0-68b6b72699c7'); ESPT = uuid.UUID('c12a7328-f81f-11d2-ba4b-00a0c93ec93b')
espe = dict(E[esp])
N = [dict(e) for e in E]
for i in range(34, len(N)):
    if N[i]['first']:
        N[i] = dict(type=uuid.UUID(int=0), uniq=uuid.UUID(int=0), first=0, last=0, attr=0, name='')
main = dict(E[34]); main['name'] = 'MainOS'; main['type'] = BASIC
efi_last = ph['last'] - ((ph['last'] + 1) % 256)        # end on a 1 MiB boundary
efi_first = efi_last - 131072 + 1                        # 512 MiB
N[34] = main
N[35] = dict(type=BASIC, uniq=uuid.uuid4(), first=main['last'] + 1, last=efi_first - 1, attr=0, name='Data')
N[36] = dict(type=ESPT, uniq=espe['uniq'], first=efi_first, last=efi_last, attr=espe['attr'], name='EFIESP')
show(N, 'after')

raw = b''.join(pack(e) for e in N); assert len(raw) == len(praw)
ecrc = zlib.crc32(raw)
def mkhdr(h, my, alt, ent):
    b = bytearray(struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', h['rev'], h['size'], 0, 0, my, alt, h['first'],
                  h['last'], h['guid'], ent, h['n'], h['esz'], ecrc))
    struct.pack_into('<I', b, 16, zlib.crc32(bytes(b[:h['size']])))
    return bytes(b).ljust(SS, b'\0')
newp = bytearray(prim); newp[SS:2 * SS] = mkhdr(ph, 1, total - 1, 2)
newp[2 * SS:2 * SS + len(raw)] = raw
newt = bytearray(tail); newt[5 * SS:6 * SS] = mkhdr(ph, total - 1, 1, total - 5)
newt[1 * SS:1 * SS + len(raw)] = raw
# verify by re-parsing
p2, b2 = hdr(newp, SS), hdr(newt, 5 * SS)
for h, buf, off in ((p2, newp, SS), (b2, newt, 5 * SS)):
    t = bytearray(buf[off:off + h['size']]); struct.pack_into('<I', t, 16, 0)
    assert zlib.crc32(bytes(t)) == h['crc'] and h['ecrc'] == ecrc
assert entries(newp[2 * SS:2 * SS + len(raw)], ph['n'], ph['esz'])[:34] == E[:34], 'entries 1-34 changed!'
assert newp[:SS] == prim[:SS] and newt[:SS] == tail[:SS]
print('verified: CRCs good, entries 1-34 and the MBR unchanged; EFIESP moves %d -> %d' % (espe['first'], efi_first))
os.makedirs(out, exist_ok=True)
open(os.path.join(out, 'primary-new.bin'), 'wb').write(newp)      # sectors 0-5 (write 1-5)
open(os.path.join(out, 'backup-new.bin'), 'wb').write(newt[SS:])  # sectors total-5 .. total-1
open(os.path.join(out, 'layout.txt'), 'w').write('esp_old_first=%d esp_new_first=%d data_first=%d data_last=%d data_guid=%s\n'
    % (espe['first'], efi_first, N[35]['first'], N[35]['last'], N[35]['uniq']))
