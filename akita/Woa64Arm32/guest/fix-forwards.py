"""Clear the Thumb bit lld-link (19) puts on forwarder entries of an ARM32 export table.

usage: fix-forwards.py IN.dll OUT.dll   (OUT may be IN)
lld treats every ARM32 export as Thumb code and ORs 1 into its address, forwards included: a forward whose string
starts at an even address then points one byte into it ("pi-ms-win-...") and the loader cannot resolve it.
"""
import struct, sys
d = bytearray(open(sys.argv[1], 'rb').read())
pe = struct.unpack_from('<I', d, 0x3c)[0]
nsec = struct.unpack_from('<H', d, pe + 6)[0]
optsz = struct.unpack_from('<H', d, pe + 20)[0]
opt = pe + 24
magic = struct.unpack_from('<H', d, opt)[0]
dd = opt + (96 if magic == 0x10b else 112)
erva, esz = struct.unpack_from('<II', d, dd)
secs = [struct.unpack_from('<8sIIII', d, opt + optsz + 40 * i) for i in range(nsec)]
def off(rva):
    for n, vs, va, rs, ro in secs:
        if va <= rva < va + max(vs, rs): return rva - va + ro
    raise ValueError(hex(rva))
nfun, nnames, aof = struct.unpack_from('<III', d, off(erva) + 20)[0:3]
bad = good = 0
for i in range(nfun):
    r = struct.unpack_from('<I', d, off(aof) + 4 * i)[0]
    if erva <= r < erva + esz:
        o = off(r)
        if (r & 1) and d[o - 1] != 0:        # inside a string: lld gave the forward the Thumb bit
            assert d[o - 2] == 0, hex(r)
            bad += 1
            if len(sys.argv) > 2: struct.pack_into('<I', d, off(aof) + 4 * i, r - 1)
            continue
        good += 1
print('%s: %d forwards ok, %d off by one%s' % (sys.argv[1], good, bad, ' (fixed)' if len(sys.argv) > 2 and bad else ''))
if len(sys.argv) > 2: open(sys.argv[2], 'wb').write(d)
