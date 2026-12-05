"""Split a v1 FFU (single store) into per-partition raw images using its GPT.

Usage: ffu2parts.py <ffu> <outdir>
Layout (FFU v1): SecurityHeader + catalog + hash table, padded to chunk;
ImageHeader + manifest, padded; StoreHeader + validation entries + block data
entries, padded; then payload blocks in block-data-entry order.
"""
import struct, sys, os, uuid

ffu, outdir = sys.argv[1], sys.argv[2]
os.makedirs(outdir, exist_ok=True)
f = open(ffu, 'rb')

def pad(off, chunk):
    return (off + chunk - 1) // chunk * chunk

# SecurityHeader
cbSize, sig, chunkKB, algid, catSize, hashSize = struct.unpack('<I12sIIII', f.read(32))
assert sig == b'SignedImage ', sig
chunk = chunkKB * 1024
off = pad(cbSize + catSize + hashSize, chunk)

# ImageHeader
f.seek(off)
ihSize, isig, manLen, ichunk = struct.unpack('<I12sII', f.read(24))
assert isig == b'ImageFlash  ', isig
manifest = f.read(manLen).decode('ascii', 'replace')
off = pad(off + ihSize + manLen, chunk)

# StoreHeader (v1)
f.seek(off)
sh = f.read(248)
(updType, major, minor, fullMajor, fullMinor) = struct.unpack('<IHHHH', sh[:12])
platId = sh[12:204].split(b'\0')[0].decode()
blockSize, writeDescCount, writeDescLen, valCount, valLen, initTable, initTableLen, flashTable, flashTableLen, finalTable, finalTableLen = struct.unpack('<11I', sh[204:248])
print('platform', platId, 'block', blockSize, 'descs', writeDescCount)
pos = off + 248 + valLen
f.seek(pos)
desc = f.read(writeDescLen)
payload = pad(pos + writeDescLen, chunk)

# Parse block data entries: dwLocationCount, dwBlockCount, then locations (accessMethod, blockIndex)
entries = []
p = 0
for _ in range(writeDescCount):
    locCount, blkCount = struct.unpack_from('<II', desc, p); p += 8
    locs = []
    for _ in range(locCount):
        am, bi = struct.unpack_from('<II', desc, p); p += 8
        locs.append((am, bi))
    entries.append((blkCount, locs))

# Map disk block -> payload offset (last write wins)
total_blocks = 0
blkmap = {}
cur = payload
for blkCount, locs in entries:
    for am, bi in locs:
        if am == 0:
            for k in range(blkCount):
                blkmap[bi + k] = cur + k * blockSize
                total_blocks = max(total_blocks, bi + k + 1)
    cur += blkCount * blockSize
end_blocks = [ (am, bi) for blkCount, locs in entries for am, bi in locs if am == 2 ]
print('blocks from start', total_blocks, 'from end', len(end_blocks))

def read_disk(byte_off, n):
    out = bytearray()
    while n > 0:
        b = byte_off // blockSize; o = byte_off % blockSize
        take = min(n, blockSize - o)
        if b in blkmap:
            f.seek(blkmap[b] + o); out += f.read(take)
        else:
            out += b'\0' * take
        byte_off += take; n -= take
    return bytes(out)

# GPT: sector size from manifest
sector = 512
for line in manifest.splitlines():
    if line.strip().lower().startswith('sectorsize'):
        sector = int(line.split('=')[1])
print('sector', sector)
hdr = read_disk(sector, 92)
assert hdr[:8] == b'EFI PART', hdr[:8]
entLba, entNum, entSize = struct.unpack_from('<QII', hdr, 72)
ents = read_disk(entLba * sector, entNum * entSize)
for i in range(entNum):
    e = ents[i * entSize:(i + 1) * entSize]
    if e[:16] == b'\0' * 16:
        continue
    first, last = struct.unpack_from('<QQ', e, 32)
    name = e[56:128].decode('utf-16-le').split('\0')[0]
    size = (last - first + 1) * sector
    used = [b for b in blkmap if first * sector <= b * blockSize < (last + 1) * sector]
    print(f'{name:10s} lba {first}-{last} size {size // 1048576} MiB, blocks present {len(used)}, guid {uuid.UUID(bytes_le=e[16:32])}')
    if name in ('EFIESP', 'MainOS', 'Data', 'DPP'):
        top = max(used) + 1 if used else 0
        length = min(size, top * blockSize - first * sector) if used else 0
        with open(os.path.join(outdir, name + '.img'), 'wb') as o:
            done = 0
            while done < length:
                n = min(16 << 20, length - done)
                o.write(read_disk(first * sector + done, n)); done += n
            o.truncate(size)
        print('  wrote', name + '.img', 'data up to', length // 1048576, 'MiB')
open(os.path.join(outdir, 'manifest.txt'), 'w').write(manifest)
